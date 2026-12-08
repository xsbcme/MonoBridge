#include "bridge_session.hpp"

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <random>
#include <utility>

namespace monobridge::mono {
namespace {

Result<std::uint64_t> decode_id(Result<std::vector<std::uint8_t>> result, Stage stage) {
    if (!result) return std::move(result).error();
    auto bytes = std::move(result).value();
    bridge::Reader reader(bytes.data(), bytes.size());
    std::uint64_t id = 0;
    if (!reader.u64(id) || reader.remaining() != 0)
        return Error{ErrorCode::SignatureMismatch, stage, "bridge returned an invalid object id"};
    return id;
}

Error session_error(Stage stage, const char* message) noexcept {
    return {ErrorCode::WrongRuntime, stage, message};
}

// A nonce unique enough that two statically linked modules in one process do not
// collide on RegisterCaller. The managed side returns a monotonic caller id;
// retries of RegisterCaller reuse the nonce so the same caller id comes back.
std::uint64_t make_registration_nonce() noexcept {
    static std::atomic<std::uint64_t> counter{1};
    const auto now = static_cast<std::uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    std::random_device device;
    const std::uint64_t entropy = (static_cast<std::uint64_t>(device()) << 32)
        | static_cast<std::uint64_t>(device());
    std::uint64_t nonce = now ^ entropy
        ^ (counter.fetch_add(1, std::memory_order_relaxed) * 0x9e3779b97f4a7c15ull);
    return nonce == 0 ? 1 : nonce;
}

// A failure after dispatch left native control may mean the managed side
// committed and only the response was lost. Well-formed status errors are
// authoritative and are not retried.
bool response_may_be_lost(const Error& error, bool dispatch_threw) noexcept {
    if (dispatch_threw) return true;
    return error.code == ErrorCode::BackendFailure
        || error.code == ErrorCode::ManagedException;
}

} // namespace

// Each admitted call increments active_ while holding mutex_. The destructor
// decrements under the same mutex and wakes close()'s idle wait.
class BridgeSession::Operation {
public:
    explicit Operation(BridgeSession& owner, std::uint64_t request_id = 0) noexcept
        : owner_(owner), request_id_(request_id) { ++owner_.active_; }
    ~Operation() {
        {
            std::lock_guard<std::mutex> lock(owner_.mutex_);
            if (request_id_ != 0) {
                auto found = owner_.pending_.find(request_id_);
                if (found != owner_.pending_.end())
                    found->second.operation = PendingOperation::Idle;
            }
            --owner_.active_;
        }
        owner_.idle_.notify_all();
    }
    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;

private:
    BridgeSession& owner_;
    std::uint64_t request_id_;
};

BridgeSession::BridgeSession(std::shared_ptr<FrameInvoker> invoker,
                             std::uint64_t registration_nonce)
    : invoker_(std::move(invoker)),
      registration_nonce_(registration_nonce ? registration_nonce : make_registration_nonce()) {}

Result<std::vector<std::uint8_t>> BridgeSession::call(const CallOptions& options,
    const std::vector<std::uint8_t>& input, std::uint32_t expected_output, Stage stage) {
    if (!invoker_) return Error{ErrorCode::BackendFailure, stage, "frame invoker is empty"};
    if (input.size() > bridge::kMaxInputBytes)
        return Error{ErrorCode::InvalidArgument, stage, "bridge input exceeds protocol limit"};
    if (expected_output < bridge::min_output_size(options.opcode))
        return Error{ErrorCode::InvalidArgument, stage, "bridge output buffer is too small"};
    if (expected_output > bridge::kMaxOutputBytes)
        return Error{ErrorCode::InvalidArgument, stage, "bridge output exceeds protocol limit"};

    std::unique_ptr<Operation> operation;
    std::uint64_t request = options.request_id;
    std::uint64_t caller = 0;
    std::uint64_t session = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // RegisterCaller runs inside open() before a session exists; it belongs to
        // the opening phase and must pass the same gate as OpenSession.
        const bool open_call = options.opcode == bridge::Opcode::OpenSession
            || options.opcode == bridge::Opcode::RegisterCaller;
        if (!options.closing_call && !open_call && cleanup_failed_)
            return Error{ErrorCode::NotRunning, stage,
                         "bridge cleanup failed; only close may be retried"};
        if (!options.closing_call && !open_call
            && (closing_ || opening_ || closed_))
            return Error{ErrorCode::NotRunning, stage, "bridge session is transitioning"};
        if (options.session_required && (closed_ || session_id_ == 0))
            return session_error(stage, "bridge session is not open");

        if (request == 0) {
            if (request_ids_exhausted_)
                return Error{ErrorCode::RequestIdExhausted, stage,
                             "per-caller request sequence is exhausted"};
            if (next_request_id_ == 0) {
                request_ids_exhausted_ = true;
                return Error{ErrorCode::RequestIdExhausted, stage,
                             "per-caller request sequence is exhausted"};
            }
            request = next_request_id_;
            if (next_request_id_ == UINT64_MAX) next_request_id_ = 0;
            else ++next_request_id_;
        }
        caller = caller_id_;
        session = (options.session_required || options.closing_call) ? session_id_ : 0;

        if (options.pending_creation) {
            PendingCreation pending;
            pending.opcode = options.opcode;
            pending.input = input;
            pending.expected_output = expected_output;
            pending.stage = stage;
            auto inserted = pending_.emplace(request, std::move(pending));
            // A request id is never reused; a collision is a caller bug.
            if (!inserted.second)
                return Error{ErrorCode::RequestMismatch, stage,
                             "pending creation request id was reused"};
        }
        operation.reset(new Operation(*this));
    }

    const bool retryable = (bridge::is_replayable(options.opcode) || options.pending_creation)
        && options.response_attempts > 1;
    const int attempts = retryable ? options.response_attempts : 1;
    Error last_error{ErrorCode::ResultUndetermined, stage,
                     "creation result is undetermined; query or cancel the request"};

    for (int attempt = 0; attempt < attempts; ++attempt) {
        // Fresh buffers per attempt: a failed dispatch may have partially written output.
        std::vector<std::uint8_t> output(expected_output);
        bridge::BridgeFrame frame{};
        frame.abi_version = bridge::kAbiVersion;
        frame.frame_size = static_cast<std::uint32_t>(sizeof(frame));
        frame.opcode = static_cast<std::uint32_t>(options.opcode);
        frame.flags = options.targets_request
            ? static_cast<std::uint32_t>(bridge::FrameFlag::TargetsRequest) : 0;
        frame.caller_id = caller;
        frame.session_id = session;
        frame.request_id = request;
        frame.input_address = reinterpret_cast<std::uint64_t>(input.data());
        frame.input_size = static_cast<std::uint32_t>(input.size());
        frame.output_capacity = static_cast<std::uint32_t>(output.size());
        frame.output_address = reinterpret_cast<std::uint64_t>(output.data());
        frame.output_size = 0;
        frame.status = static_cast<std::int32_t>(bridge::Status::Ok);

        bool transport_failure = false;
        try {
            invoker_->dispatch(frame, input, output);
        } catch (const std::exception& exception) {
            last_error = Error{ErrorCode::BackendFailure, stage, exception.what()};
            transport_failure = true;
        } catch (...) {
            last_error = Error{ErrorCode::BackendFailure, stage,
                               "frame invoker threw a C++ exception"};
            transport_failure = true;
        }
        if (transport_failure) continue;

        if (frame.abi_version != bridge::kAbiVersion)
            return Error{ErrorCode::CapabilityUnavailable, stage, "bridge ABI version mismatch"};
        if (frame.frame_size != sizeof(frame))
            return Error{ErrorCode::SignatureMismatch, stage, "bridge frame size mismatch"};
        if (frame.caller_id != caller && options.opcode != bridge::Opcode::RegisterCaller)
            return session_error(stage, "bridge frame caller was rewritten");
        if (frame.session_id != session)
            return session_error(stage, "bridge frame session was rewritten");
        const auto status = static_cast<bridge::Status>(frame.status);
        if (status != bridge::Status::Ok) {
            auto error = Error{bridge::error_code(status), stage, bridge::status_name(status)};
            // LedgerFull is real backpressure, not a lost response: never replay it.
            if (options.pending_creation)
                error.message = bridge::status_name(status);
            return error;
        }
        if (frame.output_size > output.size())
            return Error{ErrorCode::SignatureMismatch, stage, "bridge output size exceeds capacity"};
        output.resize(frame.output_size);

        if (options.pending_creation) {
            std::lock_guard<std::mutex> lock(mutex_);
            auto found = pending_.find(request);
            if (found != pending_.end()) {
                found->second.committed = true;
                found->second.result = output;
            }
        }
        return output;
    }

    // All attempts failed after leaving native control. For a creation the request
    // id and fingerprint stay in pending_, so the caller can recover the result.
    if (options.pending_creation) {
        last_error.code = ErrorCode::ResultUndetermined;
        last_error.stage = stage;
        last_error.message = "creation result is undetermined; query or cancel the request";
    }
    return last_error;
}

Result<std::uint64_t> BridgeSession::ensure_caller() {
    if (caller_id_ != 0) return caller_id_;
    CallOptions options;
    options.opcode = bridge::Opcode::RegisterCaller;
    options.request_id = registration_nonce_;
    options.session_required = false;
    options.response_attempts = 3;
    auto result = decode_id(call(options, {}, 8, Stage::Connect), Stage::Connect);
    if (!result) return std::move(result).error();
    const auto id = result.value();
    if (id == 0) return session_error(Stage::Connect, "bridge returned a zero caller id");
    caller_id_ = id;
    return id;
}

Result<std::uint64_t> BridgeSession::open(std::uint32_t capabilities) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A control block is single-use. Reopening would reuse request ids under a
        // fresh session and let stale references hit new objects; create a new
        // BridgeSession instead.
        if (opening_ || closing_ || closed_ || session_id_ != 0)
            return Error{ErrorCode::InvalidArgument, Stage::Connect,
                         "bridge session control block cannot be reopened"};
        opening_ = true;
    }
    auto caller = ensure_caller();
    if (!caller) {
        std::lock_guard<std::mutex> lock(mutex_);
        opening_ = false;
        return std::move(caller).error();
    }

    std::vector<std::uint8_t> input;
    input.reserve(8);
    bridge::append_u64(input, capabilities);
    CallOptions options;
    options.opcode = bridge::Opcode::OpenSession;
    options.session_required = false;
    options.response_attempts = 3;
    options.pending_creation = true;
    auto result = decode_id(call(options, input, 8, Stage::Connect), Stage::Connect);

    std::lock_guard<std::mutex> lock(mutex_);
    opening_ = false;
    if (!result) return std::move(result).error();
    const auto id = result.value();
    if (id == 0) return session_error(Stage::Connect, "bridge returned a zero session id");
    session_id_ = id;
    closed_ = false;
    return id;
}

Result<void> BridgeSession::close() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (closed_) return {};
    if (session_id_ == 0)
        return Error{ErrorCode::InvalidArgument, Stage::Stop, "bridge session is not open"};
    if (closing_) return Error{ErrorCode::NotRunning, Stage::Stop, "bridge close already in progress"};
    closing_ = true;
    // Admitted operations hold an Operation lease; wait for them to leave before
    // the managed session is torn down.
    idle_.wait(lock, [this] { return active_ == 0; });
    // Cancellation may retire an unresolved OpenSession while close() waits for
    // its recovery operation. In that case cancellation already closed the block.
    if (closed_ && session_id_ == 0) {
        closing_ = false;
        cleanup_failed_ = false;
        pending_.clear();
        return {};
    }
    lock.unlock();

    CallOptions options;
    options.opcode = bridge::Opcode::CloseSession;
    options.closing_call = true;
    options.response_attempts = 2;
    auto result = call(options, {}, 0, Stage::Stop);

    lock.lock();
    closing_ = false;
    if (!result) {
        auto error = std::move(result).error();
        // The remote side may already have completed the close and lost the
        // response. Keep the block in CleanupFailed: no ordinary operation may
        // enter, and a retry of close() is safe because managed close is idempotent.
        cleanup_failed_ = true;
        return error;
    }
    closed_ = true;
    cleanup_failed_ = false;
    // A closed session cannot own unconfirmed creations any more. Drop the local
    // table; the managed session close already released their resources.
    pending_.clear();
    return {};
}

Result<std::uint64_t> BridgeSession::make_weak(std::uint64_t strong_id) {
    std::vector<std::uint8_t> input;
    input.reserve(8);
    bridge::append_u64(input, strong_id);
    CallOptions options;
    options.opcode = bridge::Opcode::MakeWeak;
    options.response_attempts = 3;
    options.pending_creation = true;
    return decode_id(call(options, input, 8, Stage::Object), Stage::Object);
}

Result<std::uint64_t> BridgeSession::promote_weak(std::uint64_t weak_id) {
    std::vector<std::uint8_t> input;
    input.reserve(8);
    bridge::append_u64(input, weak_id);
    CallOptions options;
    options.opcode = bridge::Opcode::PromoteWeak;
    options.response_attempts = 3;
    options.pending_creation = true;
    return decode_id(call(options, input, 8, Stage::Object), Stage::Object);
}

Result<void> BridgeSession::release(std::uint64_t object_id) {
    std::vector<std::uint8_t> input;
    input.reserve(8);
    bridge::append_u64(input, object_id);
    CallOptions options;
    options.opcode = bridge::Opcode::Release;
    auto result = call(options, input, 0, Stage::Object);
    if (!result) return std::move(result).error();
    return {};
}

Result<std::vector<std::uint8_t>> BridgeSession::query_creation(std::uint64_t request_id) {
    std::unique_ptr<Operation> operation;
    bool restores_session = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = pending_.find(request_id);
        if (found == pending_.end())
            return Error{ErrorCode::ObjectExpired, Stage::Object,
                         "creation request is not pending"};
        if (found->second.operation != PendingOperation::Idle)
            return Error{ErrorCode::NotRunning, Stage::Object,
                         "creation request recovery is already in progress"};
        operation.reset(new Operation(*this, request_id));
        found->second.operation = PendingOperation::Querying;
        restores_session = found->second.opcode == bridge::Opcode::OpenSession;
    }

    CallOptions options;
    options.opcode = bridge::Opcode::QueryRequest;
    options.request_id = request_id;
    options.targets_request = true;
    options.recovery_call = true;
    options.session_required = false;
    auto result = call(options, {}, 8, Stage::Object);

    std::lock_guard<std::mutex> lock(mutex_);
    if (!result) return std::move(result).error();
    if (restores_session) {
        bridge::Reader reader(result.value().data(), result.value().size());
        std::uint64_t recovered_id = 0;
        if (!reader.u64(recovered_id) || reader.remaining() != 0 || recovered_id == 0)
            return Error{ErrorCode::SignatureMismatch, Stage::Connect,
                         "recovered OpenSession result is invalid"};
        if (session_id_ != 0 && session_id_ != recovered_id)
            return Error{ErrorCode::InvalidArgument, Stage::Connect,
                         "recovered session conflicts with the active session"};
        session_id_ = recovered_id;
        closed_ = false;
    }
    return std::move(result).value();
}

Result<void> BridgeSession::cancel_creation(std::uint64_t request_id) {
    std::unique_ptr<Operation> operation;
    bool cancels_session = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = pending_.find(request_id);
        if (found == pending_.end())
            return Error{ErrorCode::ObjectExpired, Stage::Cancel,
                         "creation request is not pending"};
        if (found->second.operation != PendingOperation::Idle)
            return Error{ErrorCode::NotRunning, Stage::Cancel,
                         "creation request recovery is already in progress"};
        operation.reset(new Operation(*this, request_id));
        found->second.operation = PendingOperation::Cancelling;
        cancels_session = found->second.opcode == bridge::Opcode::OpenSession;
    }
    CallOptions options;
    options.opcode = bridge::Opcode::CancelRequest;
    options.request_id = request_id;
    options.targets_request = true;
    options.recovery_call = true;
    options.session_required = false;
    options.response_attempts = 2;
    auto result = call(options, {}, 0, Stage::Cancel);
    if (!result) return std::move(result).error();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancels_session) {
            session_id_ = 0;
            closed_ = true;
        }
        pending_.erase(request_id);
    }
    return {};
}

Result<void> BridgeSession::acknowledge_creation(std::uint64_t request_id) {
    std::unique_ptr<Operation> operation;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto found = pending_.find(request_id);
        if (found == pending_.end())
            return Error{ErrorCode::ObjectExpired, Stage::Object,
                         "creation request is not pending"};
        if (found->second.operation != PendingOperation::Idle)
            return Error{ErrorCode::NotRunning, Stage::Object,
                         "creation request recovery is already in progress"};
        operation.reset(new Operation(*this, request_id));
        found->second.operation = PendingOperation::Acknowledging;
    }
    auto result = acknowledge(request_id, Stage::Object);
    if (!result) return std::move(result).error();
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.erase(request_id);
    return {};
}

Result<void> BridgeSession::acknowledge(std::uint64_t request_id, Stage stage) {
    CallOptions options;
    options.opcode = bridge::Opcode::Acknowledge;
    options.request_id = request_id;
    options.targets_request = true;
    options.recovery_call = true;
    options.session_required = false;
    options.response_attempts = 2;
    auto result = call(options, {}, 0, stage);
    if (!result) return std::move(result).error();
    return {};
}

std::vector<std::uint64_t> BridgeSession::pending_creations() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::uint64_t> ids;
    ids.reserve(pending_.size());
    for (const auto& item : pending_) ids.push_back(item.first);
    return ids;
}

std::uint64_t BridgeSession::caller_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return caller_id_;
}

std::uint64_t BridgeSession::session_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return session_id_;
}

std::uint64_t BridgeSession::active_operations() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_;
}

bool BridgeSession::is_closed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return closed_;
}

bool BridgeSession::cleanup_failed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cleanup_failed_;
}

bool BridgeSession::request_ids_exhausted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return request_ids_exhausted_;
}

BridgeSession::CloseState BridgeSession::close_state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (closed_) return CloseState::Closed;
    if (cleanup_failed_) return CloseState::CleanupFailed;
    if (closing_) return CloseState::Closing;
    return session_id_ == 0 ? CloseState::Unopened : CloseState::Open;
}

} // namespace monobridge::mono
