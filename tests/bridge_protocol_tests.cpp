#include "bridge_session.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace monobridge;
using namespace monobridge::mono;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #condition); } while (false)
template <class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
template <class T> void code(const Result<T>& result, ErrorCode expected) {
    CHECK(!result);
    CHECK(result.error().code == expected);
}

namespace {

void frame_layout_and_value_roundtrip() {
    std::vector<std::uint8_t> bytes;
    CHECK(bridge::append_value(bytes, Value(std::int32_t(-42))));
    CHECK(bridge::append_value(bytes, Value(std::int64_t(9007199254740993LL))));
    CHECK(bridge::append_value(bytes, Value(std::string("mono"))));
    CHECK(bridge::append_value(bytes, Value(3.5)));
    CHECK(!bridge::append_value(bytes, Value(ObjectRef{})));

    bridge::Reader reader(bytes.data(), bytes.size());
    Value value;
    CHECK(bridge::read_value(reader, value));
    CHECK(std::get<std::int32_t>(value) == -42);
    CHECK(bridge::read_value(reader, value));
    CHECK(std::get<std::int64_t>(value) == 9007199254740993LL);
    CHECK(bridge::read_value(reader, value));
    CHECK(std::get<std::string>(value) == "mono");
    CHECK(bridge::read_value(reader, value));
    CHECK(std::get<double>(value) == 3.5);
    CHECK(reader.remaining() == 0);

    const auto a = bridge::request_fingerprint(bridge::Opcode::MakeWeak, bridge::U64(1));
    const auto b = bridge::request_fingerprint(bridge::Opcode::MakeWeak, bridge::U64(1));
    const auto c = bridge::request_fingerprint(bridge::Opcode::MakeWeak, bridge::U64(2));
    CHECK(a == b && a != c);
    CHECK(a != bridge::request_fingerprint(bridge::Opcode::PromoteWeak, bridge::U64(1)));
}

// In-process stand-in for the managed EntryPoint. It mirrors the real protocol:
// caller ids are monotonic, request ids are recorded per caller with a fingerprint,
// unconfirmed creation records are retained until acknowledged or cancelled.
class FakeManagedInvoker final : public FrameInvoker {
public:
    void dispatch(bridge::BridgeFrame& frame,
                  const std::vector<std::uint8_t>& input,
                  std::vector<std::uint8_t>& output) override {
        if (frame.abi_version != bridge::kAbiVersion ||
            frame.frame_size != sizeof(bridge::BridgeFrame) ||
            frame.input_size != input.size() ||
            frame.output_capacity != output.size()) {
            fail(frame, bridge::Status::ProtocolError);
            return;
        }
        const auto opcode = static_cast<bridge::Opcode>(frame.opcode);
        ++dispatches_;

        switch (opcode) {
        case bridge::Opcode::RegisterCaller: {
            std::uint64_t id = next_caller_++;
            Registration record;
            record.caller = id;
            registrations_[frame.request_id] = record;
            write(bridge::U64(id), output, frame);
            return;
        }
        case bridge::Opcode::Acknowledge:
        case bridge::Opcode::QueryRequest:
        case bridge::Opcode::CancelRequest: {
            const auto key = std::make_pair(frame.caller_id, frame.request_id);
            auto found = ledger_.find(key);
            if (opcode == bridge::Opcode::Acknowledge) {
                if (found == ledger_.end()) { fail(frame, bridge::Status::RequestNotFound); return; }
                confirmed_.insert(key);
                write({}, output, frame);
                return;
            }
            if (opcode == bridge::Opcode::QueryRequest) {
                if (found == ledger_.end()) { fail(frame, bridge::Status::RequestNotFound); return; }
                write(found->second, output, frame);
                return;
            }
            // CancelRequest: remove the record and (for creation results) the object.
            if (found != ledger_.end()) {
                ledger_.erase(found);
                if (found->second.size() == 8) {
                    std::uint64_t id = 0;
                    bridge::Reader reader(found->second.data(), found->second.size());
                    if (reader.u64(id)) removed_objects_.insert(id);
                }
            }
            write({}, output, frame);
            return;
        }
        default:
            break;
        }

        if (!check_caller(frame)) return;
        sessions_.push_back(frame.session_id);

        const auto key = std::make_pair(frame.caller_id, frame.request_id);
        if (bridge::is_creation(opcode)) {
            auto found = ledger_.find(key);
            if (found != ledger_.end()) {
                write(found->second, output, frame);
                ++replays_;
                return;
            }
        }
        if (!check_session(frame, opcode)) return;

        switch (opcode) {
        case bridge::Opcode::OpenSession: {
            const auto id = next_session_++;
            Table table;
            add_root(table);
            tables_[id] = table;
            write(bridge::U64(id), output, frame);
            if (frame.status == static_cast<std::int32_t>(bridge::Status::Ok))
                ledger_[key] = std::vector<std::uint8_t>(output.begin(),
                    output.begin() + frame.output_size);
            return;
        }
        case bridge::Opcode::MakeWeak: {
            std::uint64_t strong = 0;
            if (!read_id(input, strong)) { fail(frame, bridge::Status::InvalidArgument); return; }
            Table& table = tables_[frame.session_id];
            const auto found = table.entries.find(strong);
            if (found == table.entries.end()) { fail(frame, bridge::Status::ObjectNotFound); return; }
            if (!found->second.strong) { fail(frame, bridge::Status::ObjectTypeMismatch); return; }
            const auto weak = allocate(table);
            if (weak == 0) { fail(frame, bridge::Status::IdExhausted); return; }
            Entry entry;
            entry.strong = false;
            entry.target = strong;
            table.entries[weak] = entry;
            write(bridge::U64(weak), output, frame);
            if (frame.status == static_cast<std::int32_t>(bridge::Status::Ok))
                ledger_[key] = std::vector<std::uint8_t>(output.begin(),
                    output.begin() + frame.output_size);
            return;
        }
        case bridge::Opcode::PromoteWeak: {
            std::uint64_t weak = 0;
            if (!read_id(input, weak)) { fail(frame, bridge::Status::InvalidArgument); return; }
            Table& table = tables_[frame.session_id];
            const auto found = table.entries.find(weak);
            if (found == table.entries.end()) { fail(frame, bridge::Status::ObjectNotFound); return; }
            if (found->second.strong) { fail(frame, bridge::Status::ObjectTypeMismatch); return; }
            if (table.entries.count(found->second.target) == 0) {
                fail(frame, bridge::Status::ObjectCollected);
                return;
            }
            const auto strong = allocate(table);
            if (strong == 0) { fail(frame, bridge::Status::IdExhausted); return; }
            Entry entry;
            entry.strong = true;
            entry.target = found->second.target;
            table.entries[strong] = entry;
            write(bridge::U64(strong), output, frame);
            if (frame.status == static_cast<std::int32_t>(bridge::Status::Ok))
                ledger_[key] = std::vector<std::uint8_t>(output.begin(),
                    output.begin() + frame.output_size);
            return;
        }
        case bridge::Opcode::Release: {
            std::uint64_t id = 0;
            if (!read_id(input, id)) { fail(frame, bridge::Status::InvalidArgument); return; }
            tables_[frame.session_id].entries.erase(id);
            write({}, output, frame);
            return;
        }
        case bridge::Opcode::CloseSession:
            tables_.erase(frame.session_id);
            retired_.insert(frame.session_id);
            // Managed close retires the caller ledger: stale ids are gone.
            for (auto it = ledger_.begin(); it != ledger_.end();) {
                if (it->first.first == frame.caller_id) it = ledger_.erase(it);
                else ++it;
            }
            write({}, output, frame);
            return;
        default:
            fail(frame, bridge::Status::NotSupported);
            return;
        }

    }

    bool object_exists(std::uint64_t session, std::uint64_t id) const {
        const auto found = tables_.find(session);
        return found != tables_.end() && found->second.entries.count(id) != 0;
    }
    std::size_t dispatch_count() const { return dispatches_; }
    std::size_t replay_count() const { return replays_; }
    const std::vector<std::uint64_t>& sessions() const { return sessions_; }
    void exhaust_ids() {
        for (auto& item : tables_) item.second.exhausted = true;
    }
    bool was_removed(std::uint64_t id) const { return removed_objects_.count(id) != 0; }

    bridge::Status raw_release(std::uint64_t session, std::uint64_t id) {
        const auto input = bridge::U64(id);
        std::vector<std::uint8_t> output;
        bridge::BridgeFrame frame{};
        frame.abi_version = bridge::kAbiVersion;
        frame.frame_size = static_cast<std::uint32_t>(sizeof(frame));
        frame.opcode = static_cast<std::uint32_t>(bridge::Opcode::Release);
        frame.caller_id = 1;
        frame.session_id = session;
        frame.input_address = reinterpret_cast<std::uint64_t>(input.data());
        frame.input_size = static_cast<std::uint32_t>(input.size());
        dispatch(frame, input, output);
        return static_cast<bridge::Status>(frame.status);
    }

private:
    struct Entry { bool strong = true; std::uint64_t target = 0; };
    struct Table {
        std::map<std::uint64_t, Entry> entries;
        std::uint64_t next = 2;
        bool exhausted = false;
    };
    struct Registration { std::uint64_t caller = 0; };

    static void add_root(Table& table) {
        Entry root;
        root.strong = true;
        root.target = 1;
        table.entries[1] = root;
    }

    bool check_caller(bridge::BridgeFrame& frame) const {
        if (frame.caller_id == 0 || frame.caller_id >= next_caller_) {
            fail(frame, bridge::Status::CallerExpired);
            return false;
        }
        return true;
    }

    bool check_session(bridge::BridgeFrame& frame, bridge::Opcode opcode) const {
        if (opcode == bridge::Opcode::OpenSession) {
            if (frame.session_id != 0) { fail(frame, bridge::Status::WrongRuntime); return false; }
            return true;
        }
        if (opcode == bridge::Opcode::CloseSession && retired_.count(frame.session_id) != 0)
            return true; // idempotent retry after a lost close response
        if (tables_.count(frame.session_id) == 0) {
            fail(frame, bridge::Status::WrongRuntime);
            return false;
        }
        return true;
    }

    static std::uint64_t allocate(Table& table) {
        if (table.exhausted || table.next == 0) return 0;
        return table.next++;
    }
    static void fail(bridge::BridgeFrame& frame, bridge::Status status) noexcept {
        frame.status = static_cast<std::int32_t>(status);
        frame.output_size = 0;
    }
    static bool read_id(const std::vector<std::uint8_t>& input, std::uint64_t& id) noexcept {
        bridge::Reader reader(input.data(), input.size());
        return reader.u64(id) && reader.remaining() == 0;
    }
    static void write(const std::vector<std::uint8_t>& bytes,
                      std::vector<std::uint8_t>& output, bridge::BridgeFrame& frame) {
        if (bytes.size() > output.size()) { fail(frame, bridge::Status::Overflow); return; }
        std::copy(bytes.begin(), bytes.end(), output.begin());
        frame.output_size = static_cast<std::uint32_t>(bytes.size());
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
    }

    std::map<std::uint64_t, Table> tables_;
    std::set<std::uint64_t> retired_;
    std::map<std::uint64_t, Registration> registrations_;
    using Key = std::pair<std::uint64_t, std::uint64_t>;
    std::map<Key, std::vector<std::uint8_t>> ledger_;
    std::set<Key> confirmed_;
    std::set<std::uint64_t> removed_objects_;
    std::uint64_t next_caller_ = 1;
    std::uint64_t next_session_ = 1;
    std::size_t dispatches_ = 0;
    std::size_t replays_ = 0;
    std::vector<std::uint64_t> sessions_;
};

class ThrowingInvoker final : public FrameInvoker {
public:
    void dispatch(bridge::BridgeFrame&, const std::vector<std::uint8_t>&,
                  std::vector<std::uint8_t>&) override {
        throw std::runtime_error("invoker exploded");
    }
};

// Managed side commits a creation on the first dispatch but throws before the
// response reaches native. Replay by (caller, request) returns the committed bytes.
class LostCreationResponseInvoker final : public FrameInvoker {
public:
    void dispatch(bridge::BridgeFrame& frame,
                  const std::vector<std::uint8_t>& input,
                  std::vector<std::uint8_t>& output) override {
        (void)input;
        const auto opcode = static_cast<bridge::Opcode>(frame.opcode);
        if (opcode == bridge::Opcode::RegisterCaller) {
            write(bridge::U64(1), output, frame);
            return;
        }
        const bool creation = bridge::is_creation(opcode);
        const auto key = std::make_pair(frame.caller_id, frame.request_id);
        if (creation && committed_.count(key) != 0) {
            const auto& bytes = committed_[key];
            std::copy(bytes.begin(), bytes.end(), output.begin());
            frame.output_size = static_cast<std::uint32_t>(bytes.size());
            frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
            ++replays_;
            return;
        }
        if (creation) {
            write(bridge::U64(1), output, frame);
            committed_[key] = std::vector<std::uint8_t>(output.begin(),
                                                        output.begin() + frame.output_size);
            ++creates_;
            throw std::runtime_error("creation response lost after commit");
        }
        if (opcode == bridge::Opcode::Release || opcode == bridge::Opcode::Acknowledge
            || opcode == bridge::Opcode::CancelRequest || opcode == bridge::Opcode::CloseSession) {
            write({}, output, frame);
            return;
        }
        frame.status = static_cast<std::int32_t>(bridge::Status::NotSupported);
        frame.output_size = 0;
    }

    int replays() const { return replays_; }
    int creates() const { return creates_; }

private:
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::vector<std::uint8_t>> committed_;
    int replays_ = 0;
    int creates_ = 0;

    static void write(const std::vector<std::uint8_t>& bytes,
                      std::vector<std::uint8_t>& output, bridge::BridgeFrame& frame) {
        if (bytes.size() > output.size()) {
            frame.status = static_cast<std::int32_t>(bridge::Status::Overflow);
            frame.output_size = 0;
            return;
        }
        std::copy(bytes.begin(), bytes.end(), output.begin());
        frame.output_size = static_cast<std::uint32_t>(bytes.size());
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
    }
};

// Holds an admitted MakeWeak open until the test releases it.
class BlockingInvoker final : public FrameInvoker {
public:
    void dispatch(bridge::BridgeFrame& frame,
                  const std::vector<std::uint8_t>& input,
                  std::vector<std::uint8_t>& output) override {
        (void)input;
        const auto opcode = static_cast<bridge::Opcode>(frame.opcode);
        if (opcode == bridge::Opcode::RegisterCaller || opcode == bridge::Opcode::OpenSession) {
            write(bridge::U64(1), output, frame);
            return;
        }
        if (opcode == bridge::Opcode::MakeWeak) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                entered_ = true;
            }
            entered_cv_.notify_all();
            std::unique_lock<std::mutex> lock(mutex_);
            proceed_cv_.wait(lock, [this] { return proceed_; });
            lock.unlock();
            write(bridge::U64(2), output, frame);
            {
                std::lock_guard<std::mutex> done_lock(mutex_);
                operation_finished_ = true;
            }
            return;
        }
        if (opcode == bridge::Opcode::CloseSession) {
            std::lock_guard<std::mutex> lock(mutex_);
            close_saw_finished_ = operation_finished_;
            write({}, output, frame);
            return;
        }
        write({}, output, frame);
    }

    void wait_entered() {
        std::unique_lock<std::mutex> lock(mutex_);
        entered_cv_.wait(lock, [this] { return entered_; });
    }
    void proceed() {
        std::lock_guard<std::mutex> lock(mutex_);
        proceed_ = true;
        proceed_cv_.notify_all();
    }
    bool close_saw_finished() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return close_saw_finished_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable entered_cv_;
    std::condition_variable proceed_cv_;
    bool entered_ = false;
    bool proceed_ = false;
    bool operation_finished_ = false;
    bool close_saw_finished_ = false;

    static void write(const std::vector<std::uint8_t>& bytes,
                      std::vector<std::uint8_t>& output, bridge::BridgeFrame& frame) {
        if (bytes.size() > output.size()) {
            frame.status = static_cast<std::int32_t>(bridge::Status::Overflow);
            frame.output_size = 0;
            return;
        }
        std::copy(bytes.begin(), bytes.end(), output.begin());
        frame.output_size = static_cast<std::uint32_t>(bytes.size());
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
    }
};

class FailingCloseInvoker final : public FrameInvoker {
public:
    explicit FailingCloseInvoker(bool execute_before_throw)
        : execute_before_throw_(execute_before_throw) {}

    void dispatch(bridge::BridgeFrame& frame,
                  const std::vector<std::uint8_t>& input,
                  std::vector<std::uint8_t>& output) override {
        (void)input;
        const auto opcode = static_cast<bridge::Opcode>(frame.opcode);
        if (opcode == bridge::Opcode::RegisterCaller || opcode == bridge::Opcode::OpenSession) {
            write(bridge::U64(1), output, frame);
            return;
        }
        if (opcode == bridge::Opcode::CloseSession) {
            ++close_calls_;
            if (execute_before_throw_) executed_ = true;
            if (close_calls_ == 1) throw std::runtime_error("close response lost");
            executed_ = true;
            write({}, output, frame);
            return;
        }
        write({}, output, frame);
    }

    int close_calls() const { return close_calls_; }
    bool executed() const { return executed_; }

private:
    bool execute_before_throw_;
    int close_calls_ = 0;
    bool executed_ = false;

    static void write(const std::vector<std::uint8_t>& bytes,
                      std::vector<std::uint8_t>& output, bridge::BridgeFrame& frame) {
        if (bytes.size() > output.size()) {
            frame.status = static_cast<std::int32_t>(bridge::Status::Overflow);
            frame.output_size = 0;
            return;
        }
        std::copy(bytes.begin(), bytes.end(), output.begin());
        frame.output_size = static_cast<std::uint32_t>(bytes.size());
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
    }
};

void session_object_id_lifecycle() {
    auto invoker = std::make_shared<FakeManagedInvoker>();
    BridgeSession session(invoker, 1001);
    const auto opened = take(session.open(1));
    CHECK(opened == 1);
    CHECK(session.caller_id() != 0);
    CHECK(session.session_id() == opened);
    CHECK(session.close_state() == BridgeSession::CloseState::Open);

    const auto weak = take(session.make_weak(opened));
    CHECK(weak == 2);
    const auto strong = take(session.promote_weak(weak));
    CHECK(strong == 3);
    CHECK(static_cast<bool>(session.release(weak)));
    code(session.make_weak(999), ErrorCode::ObjectExpired);
    code(session.promote_weak(weak), ErrorCode::ObjectExpired);
    CHECK(static_cast<bool>(session.close()));
    CHECK(session.is_closed());
    CHECK(session.close_state() == BridgeSession::CloseState::Closed);
    const auto dispatches_after_close = invoker->dispatch_count();
    code(session.make_weak(opened), ErrorCode::NotRunning);
    CHECK(static_cast<bool>(session.close()));   // idempotent
    CHECK(static_cast<bool>(session.close()));   // terminal close remains idempotent
    CHECK(invoker->dispatch_count() == dispatches_after_close);
    CHECK(invoker->sessions().size() >= 5);
    CHECK(invoker->sessions()[0] == 0);          // OpenSession alone carries zero
    for (std::size_t i = 1; i < invoker->sessions().size(); ++i)
        CHECK(invoker->sessions()[i] == opened);
}

void caller_identity_defines_request_scope() {
    auto invoker = std::make_shared<FakeManagedInvoker>();
    BridgeSession first(invoker, 2001);
    BridgeSession second(invoker, 2002);
    const auto a = take(first.open(1));
    const auto b = take(second.open(1));
    CHECK(a != b);
    CHECK(first.caller_id() != second.caller_id());
    // Two modules with identical per-caller request sequences never collide: the
    // caller id is part of the ledger key on the managed side.
    // Each session seeds one root object with local id 1.
    const auto wa = take(first.make_weak(1));
    const auto wb = take(second.make_weak(1));
    CHECK(wa == 2 && wb == 2);
}

void stale_session_cannot_touch_new_table() {
    auto shared = std::make_shared<FakeManagedInvoker>();
    BridgeSession old_session(shared, 3001);
    const auto old_id = take(old_session.open(1));
    CHECK(shared->object_exists(old_id, 1));
    CHECK(static_cast<bool>(old_session.close()));

    BridgeSession fresh(shared, 3002);
    const auto new_id = take(fresh.open(1));
    CHECK(new_id != old_id);
    CHECK(shared->object_exists(new_id, 1));

    const auto before = shared->dispatch_count();
    code(old_session.release(1), ErrorCode::NotRunning);
    CHECK(shared->dispatch_count() == before);
    CHECK(shared->raw_release(old_id, 1) == bridge::Status::WrongRuntime);
    CHECK(shared->object_exists(new_id, 1));
}

void reopen_after_close_is_rejected() {
    BridgeSession unopened(std::make_shared<FakeManagedInvoker>(), 4000);
    code(unopened.close(), ErrorCode::InvalidArgument);
    BridgeSession session(std::make_shared<FakeManagedInvoker>(), 4001);
    const auto opened = take(session.open(1));
    CHECK(static_cast<bool>(session.close()));
    code(session.open(1), ErrorCode::InvalidArgument);
    CHECK(session.session_id() == opened);
    CHECK(session.is_closed());
}

void session_error_codes_are_distinct() {
    auto invoker = std::make_shared<FakeManagedInvoker>();
    BridgeSession session(invoker, 5001);
    const auto opened = take(session.open(1));
    code(session.make_weak(999), ErrorCode::ObjectExpired);
    const auto weak = take(session.make_weak(opened));
    code(session.promote_weak(opened), ErrorCode::ObjectTypeMismatch);
    invoker->exhaust_ids();
    code(session.promote_weak(weak), ErrorCode::BackendFailure);
}

void close_waits_for_admitted_operation() {
    auto invoker = std::make_shared<BlockingInvoker>();
    BridgeSession session(invoker, 6001);
    CHECK(take(session.open(1)) == 1);

    std::promise<void> weak_done;
    auto weak_future = weak_done.get_future();
    std::thread worker([&] {
        auto result = session.make_weak(1);
        weak_done.set_value();
        if (!result) throw std::runtime_error("make_weak failed");
    });

    invoker->wait_entered();
    CHECK(session.active_operations() == 1);

    std::promise<void> close_done;
    auto close_future = close_done.get_future();
    std::thread closer([&] {
        auto result = session.close();
        close_done.set_value();
        if (!result) throw std::runtime_error("close failed");
    });

    CHECK(close_future.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    invoker->proceed();
    weak_future.wait();
    close_future.wait();
    worker.join();
    closer.join();
    CHECK(session.active_operations() == 0);
    CHECK(session.is_closed());
    CHECK(invoker->close_saw_finished());
}

void close_failure_states(bool execute_before_throw) {
    auto invoker = std::make_shared<FailingCloseInvoker>(execute_before_throw);
    BridgeSession session(invoker, 7001);
    CHECK(take(session.open(1)) == 1);

    code(session.close(), ErrorCode::BackendFailure);
    CHECK(session.close_state() == BridgeSession::CloseState::CleanupFailed);
    CHECK(session.cleanup_failed());
    CHECK(!session.is_closed());
    CHECK(invoker->executed() == execute_before_throw);
    code(session.make_weak(1), ErrorCode::NotRunning);
    CHECK(invoker->close_calls() == 1);

    CHECK(static_cast<bool>(session.close()));
    CHECK(session.close_state() == BridgeSession::CloseState::Closed);
    CHECK(!session.cleanup_failed());
    CHECK(invoker->close_calls() == 2);
    CHECK(static_cast<bool>(session.close()));
    CHECK(invoker->close_calls() == 2);
    CHECK(invoker->executed());
}

void close_not_executed_is_retryable() { close_failure_states(false); }
void close_response_lost_is_retryable() { close_failure_states(true); }

void session_invoker_exception_is_typed() {
    BridgeSession session(std::make_shared<ThrowingInvoker>(), 8001);
    code(session.open(1), ErrorCode::BackendFailure);
}

// Two consecutive lost responses exhaust retries. The native side must report a
// definite undetermined state and keep the request id recoverable.
class DoubleLostCreationInvoker final : public FrameInvoker {
public:
    void dispatch(bridge::BridgeFrame& frame,
                  const std::vector<std::uint8_t>& input,
                  std::vector<std::uint8_t>& output) override {
        (void)input;
        const auto opcode = static_cast<bridge::Opcode>(frame.opcode);
        if (opcode == bridge::Opcode::RegisterCaller) { write(bridge::U64(9), output, frame); return; }
        if (bridge::is_creation(opcode)) {
            ++creates_;
            known_.insert(std::make_pair(frame.caller_id, frame.request_id));
            throw std::runtime_error("response lost");
        }
        // Ledger maintenance targets a request that was actually seen; unknown ids
        // are a typed error, matching the managed EntryPoint contract.
        const auto key = std::make_pair(frame.caller_id, frame.request_id);
        if (opcode == bridge::Opcode::QueryRequest || opcode == bridge::Opcode::Acknowledge
            || opcode == bridge::Opcode::CancelRequest) {
            if (known_.count(key) == 0) {
                frame.status = static_cast<std::int32_t>(bridge::Status::RequestNotFound);
                frame.output_size = 0;
                return;
            }
            if (opcode == bridge::Opcode::QueryRequest) write(bridge::U64(7), output, frame);
            else write({}, output, frame);
            return;
        }
        if (opcode == bridge::Opcode::Release || opcode == bridge::Opcode::CloseSession) {
            write({}, output, frame);
            return;
        }
        write({}, output, frame);
    }
    int creates() const { return creates_; }
private:
    int creates_ = 0;
    std::set<std::pair<std::uint64_t, std::uint64_t>> known_;
    static void write(const std::vector<std::uint8_t>& bytes,
                      std::vector<std::uint8_t>& output, bridge::BridgeFrame& frame) {
        std::copy(bytes.begin(), bytes.end(), output.begin());
        frame.output_size = static_cast<std::uint32_t>(bytes.size());
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
    }
};

void cancelled_open_session_control_block_is_single_use() {
    auto invoker = std::make_shared<DoubleLostCreationInvoker>();
    BridgeSession session(invoker, 8002);
    auto first_open = session.open(1);
    if (first_open) throw std::runtime_error("lost OpenSession unexpectedly succeeded");
    if (first_open.error().code != ErrorCode::ResultUndetermined)
        throw std::runtime_error("unexpected first open error: " + first_open.error().message);
    const auto pending = session.pending_creations();
    CHECK(pending.size() == 1);
    CHECK(static_cast<bool>(session.cancel_creation(pending.front())));
    CHECK(session.is_closed());
    auto reopened = session.open(1);
    CHECK(!reopened);
    CHECK(reopened.error().code == ErrorCode::InvalidArgument);
    CHECK(session.pending_creations().empty());
    CHECK(static_cast<bool>(session.close()));
    CHECK(static_cast<bool>(session.close()));
    CHECK(session.close_state() == BridgeSession::CloseState::Closed);
    CHECK(session.session_id() == 0);
    CHECK(session.pending_creations().empty());
    CHECK(!session.cleanup_failed());
}

class BlockingRecoveryInvoker final : public FrameInvoker {
public:
    explicit BlockingRecoveryInvoker(bridge::Opcode blocked_opcode, bool lose_open = true,
                                     bool fail_acknowledge = false)
        : blocked_opcode_(blocked_opcode), lose_open_(lose_open),
          fail_acknowledge_(fail_acknowledge) {}

    void dispatch(bridge::BridgeFrame& frame,
                  const std::vector<std::uint8_t>& input,
                  std::vector<std::uint8_t>& output) override {
        (void)input;
        const auto opcode = static_cast<bridge::Opcode>(frame.opcode);
        if (opcode == bridge::Opcode::RegisterCaller) {
            write(bridge::U64(19), output, frame);
            return;
        }
        if (opcode == bridge::Opcode::OpenSession) {
            if (lose_open_) throw std::runtime_error("open response lost");
            write(bridge::U64(7), output, frame);
            return;
        }
        if (opcode == bridge::Opcode::MakeWeak && !lose_open_) {
            throw std::runtime_error("creation response lost");
        }
        if (opcode == bridge::Opcode::Acknowledge && fail_acknowledge_) {
            frame.status = static_cast<std::int32_t>(bridge::Status::ManagedException);
            frame.output_size = 0;
            return;
        }
        if (opcode == bridge::Opcode::CloseSession) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++close_calls_;
            write({}, output, frame);
            return;
        }
        if (opcode == bridge::Opcode::QueryRequest || opcode == bridge::Opcode::CancelRequest) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (opcode == blocked_opcode_) {
                blocked_ = true;
                entered_.notify_all();
                proceed_.wait(lock, [this] { return released_; });
            }
            if (opcode == bridge::Opcode::CancelRequest) {
                ++cancel_calls_;
                remote_alive_ = false;
            } else if (!remote_alive_) {
                frame.status = static_cast<std::int32_t>(bridge::Status::RequestNotFound);
                frame.output_size = 0;
                return;
            }
            lock.unlock();
            if (opcode == bridge::Opcode::QueryRequest) write(bridge::U64(7), output, frame);
            else write({}, output, frame);
            return;
        }
        write({}, output, frame);
    }

    void wait_until_blocked() {
        std::unique_lock<std::mutex> lock(mutex_);
        entered_.wait(lock, [this] { return blocked_; });
    }

    void unblock() {
        std::lock_guard<std::mutex> lock(mutex_);
        released_ = true;
        proceed_.notify_all();
    }

    int cancel_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return cancel_calls_;
    }

    bool remote_alive() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return remote_alive_;
    }

    int close_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return close_calls_;
    }

private:
    const bridge::Opcode blocked_opcode_;
    const bool lose_open_;
    const bool fail_acknowledge_;
    mutable std::mutex mutex_;
    std::condition_variable entered_;
    std::condition_variable proceed_;
    bool blocked_ = false;
    bool released_ = false;
    bool remote_alive_ = true;
    int cancel_calls_ = 0;
    int close_calls_ = 0;

    static void write(const std::vector<std::uint8_t>& bytes,
                      std::vector<std::uint8_t>& output, bridge::BridgeFrame& frame) {
        std::copy(bytes.begin(), bytes.end(), output.begin());
        frame.output_size = static_cast<std::uint32_t>(bytes.size());
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);
    }
};

void close_converges_after_open_cancellation() {
    auto invoker = std::make_shared<BlockingRecoveryInvoker>(bridge::Opcode::CancelRequest);
    BridgeSession session(invoker, 9001);
    code(session.open(1), ErrorCode::ResultUndetermined);
    const auto request = session.pending_creations().front();
    CHECK(take(session.query_creation(request)).size() == 8);
    CHECK(session.session_id() == 7);

    auto cancel = std::async(std::launch::async, [&] { return session.cancel_creation(request); });
    invoker->wait_until_blocked();
    auto close = std::async(std::launch::async, [&] { return session.close(); });
    CHECK(close.wait_for(std::chrono::milliseconds(80)) == std::future_status::timeout);
    invoker->unblock();

    CHECK(static_cast<bool>(cancel.get()));
    CHECK(static_cast<bool>(close.get()));
    CHECK(session.is_closed());
    CHECK(!session.cleanup_failed());
    CHECK(session.session_id() == 0);
    CHECK(invoker->close_calls() == 0);
    CHECK(static_cast<bool>(session.close()));
    CHECK(static_cast<bool>(session.close()));
    CHECK(session.close_state() == BridgeSession::CloseState::Closed);
    CHECK(!session.cleanup_failed());
    CHECK(invoker->close_calls() == 0);
}

void cancel_open_with_unacknowledged_result_is_idempotently_closed() {
    auto invoker = std::make_shared<BlockingRecoveryInvoker>(
        bridge::Opcode::QueryRequest, false, true);
    BridgeSession session(invoker, 9003);
    CHECK(take(session.open(1)) == 7);
    const auto pending = session.pending_creations();
    CHECK(pending.size() == 1);
    CHECK(static_cast<bool>(session.cancel_creation(pending.front())));
    CHECK(session.session_id() == 0);
    CHECK(session.is_closed());
    CHECK(session.pending_creations().empty());
    CHECK(static_cast<bool>(session.close()));
    CHECK(static_cast<bool>(session.close()));
    CHECK(session.close_state() == BridgeSession::CloseState::Closed);
    CHECK(!session.cleanup_failed());
    CHECK(invoker->close_calls() == 0);
}

void query_and_cancel_are_mutually_exclusive() {
    {
        auto invoker = std::make_shared<BlockingRecoveryInvoker>(bridge::Opcode::QueryRequest);
        BridgeSession session(invoker, 9002);
        code(session.open(1), ErrorCode::ResultUndetermined);
        const auto request = session.pending_creations().front();
        auto query = std::async(std::launch::async, [&] { return session.query_creation(request); });
        invoker->wait_until_blocked();
        code(session.cancel_creation(request), ErrorCode::NotRunning);
        CHECK(invoker->cancel_calls() == 0);
        invoker->unblock();
        auto recovered = take(query.get());
        CHECK(recovered.size() == 8);
        CHECK(session.session_id() == 7);
        CHECK(invoker->remote_alive());
        CHECK(static_cast<bool>(session.acknowledge_creation(request)));
    }
    {
        auto invoker = std::make_shared<BlockingRecoveryInvoker>(bridge::Opcode::CancelRequest);
        BridgeSession session(invoker, 9003);
        code(session.open(1), ErrorCode::ResultUndetermined);
        const auto request = session.pending_creations().front();
        auto cancel = std::async(std::launch::async, [&] { return session.cancel_creation(request); });
        invoker->wait_until_blocked();
        code(session.query_creation(request), ErrorCode::NotRunning);
        CHECK(invoker->cancel_calls() == 0);
        invoker->unblock();
        CHECK(static_cast<bool>(cancel.get()));
        CHECK(invoker->cancel_calls() == 1);
        CHECK(!invoker->remote_alive());
        CHECK(session.session_id() == 0);
        CHECK(session.is_closed());
        CHECK(session.pending_creations().empty());
    }
    {
        auto invoker = std::make_shared<BlockingRecoveryInvoker>(bridge::Opcode::QueryRequest, false);
        BridgeSession session(invoker, 9004);
        CHECK(take(session.open(1)) == 7);
        code(session.make_weak(1), ErrorCode::ResultUndetermined);
        const auto request = session.pending_creations().front();
        auto query = std::async(std::launch::async, [&] { return session.query_creation(request); });
        invoker->wait_until_blocked();
        auto close = std::async(std::launch::async, [&] { return session.close(); });
        CHECK(close.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
        CHECK(invoker->close_calls() == 0);
        invoker->unblock();
        auto query_result = take(query.get());
        CHECK(query_result.size() == 8);
        CHECK(static_cast<bool>(close.get()));
        CHECK(invoker->close_calls() == 1);
        CHECK(session.is_closed());
    }
}

void lost_creation_stays_recoverable() {
    auto invoker = std::make_shared<DoubleLostCreationInvoker>();
    BridgeSession session(invoker, 9001);
    code(session.open(1), ErrorCode::ResultUndetermined);
    const auto pending = session.pending_creations();
    CHECK(pending.size() == 1);
    const auto request = pending.front();
    // Recovery by the original request id returns the committed result.
    auto recovered = take(session.query_creation(request));
    CHECK(recovered.size() == 8);
    CHECK(session.session_id() == 7);
    CHECK(static_cast<bool>(session.acknowledge_creation(request)));
    CHECK(session.pending_creations().empty());
    CHECK(static_cast<bool>(session.close()));
    CHECK(session.is_closed());
    // Cancelling an unknown request id is a typed error.
    code(session.cancel_creation(123456), ErrorCode::ObjectExpired);
}

void creation_response_loss_replays_idempotently() {
    auto invoker = std::make_shared<LostCreationResponseInvoker>();
    BridgeSession session(invoker, 10001);

    CHECK(take(session.open(1)) == 1);
    CHECK(invoker->creates() == 1);
    CHECK(invoker->replays() == 1);
    CHECK(static_cast<bool>(session.acknowledge_creation(session.pending_creations().front())));

    const auto weak = take(session.make_weak(1));
    CHECK(weak == 1);
    CHECK(invoker->creates() == 2);
    CHECK(invoker->replays() == 2);
    CHECK(static_cast<bool>(session.acknowledge_creation(session.pending_creations().front())));

    const auto strong = take(session.promote_weak(weak));
    CHECK(strong == 1);
    CHECK(invoker->creates() == 3);
    CHECK(invoker->replays() == 3);
    CHECK(static_cast<bool>(session.acknowledge_creation(session.pending_creations().front())));

    CHECK(static_cast<bool>(session.release(weak)));
    CHECK(invoker->replays() == 3);
}

} // namespace

int main() {
    const std::pair<const char*, void(*)()> tests[] = {
        {"frame_layout_and_value_roundtrip", frame_layout_and_value_roundtrip},
        {"session_object_id_lifecycle", session_object_id_lifecycle},
        {"caller_identity_defines_request_scope", caller_identity_defines_request_scope},
        {"stale_session_cannot_touch_new_table", stale_session_cannot_touch_new_table},
        {"reopen_after_close_is_rejected", reopen_after_close_is_rejected},
        {"session_error_codes_are_distinct", session_error_codes_are_distinct},
        {"close_waits_for_admitted_operation", close_waits_for_admitted_operation},
        {"close_not_executed_is_retryable", close_not_executed_is_retryable},
        {"close_response_lost_is_retryable", close_response_lost_is_retryable},
        {"session_invoker_exception_is_typed", session_invoker_exception_is_typed},
        {"cancelled_open_session_control_block_is_single_use", cancelled_open_session_control_block_is_single_use},
        {"lost_creation_stays_recoverable", lost_creation_stays_recoverable},
        {"query_and_cancel_are_mutually_exclusive", query_and_cancel_are_mutually_exclusive},
        {"close_converges_after_open_cancellation", close_converges_after_open_cancellation},
        {"cancel_open_with_unacknowledged_result_is_idempotently_closed", cancel_open_with_unacknowledged_result_is_idempotently_closed},
        {"creation_response_loss_replays_idempotently", creation_response_loss_replays_idempotently},
    };
    int failures = 0;
    for (const auto& test : tests) {
        try { test.second(); std::cout << "PASS " << test.first << '\n'; }
        catch (const std::exception& exception) {
            ++failures;
            std::cerr << "FAIL " << test.first << " - " << exception.what() << '\n';
        }
    }
    std::cout << "bridge_protocol=" << std::size(tests) << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
