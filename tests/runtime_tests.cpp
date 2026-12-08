#include "counter_backend.hpp"
#include <future>
#include <iostream>
#include <mutex>
#include <vector>

using namespace monobridge;
using counter_sample::name;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #condition); } while (false)
template <class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
template <class T> void code(const Result<T>& result, ErrorCode expected) {
    CHECK(!result);
    CHECK(result.error().code == expected);
}
struct Fixture {
    std::shared_ptr<counter_sample::State> backend = std::make_shared<counter_sample::State>();
    Runtime runtime;
    Scope scope;
    Lane lane;
    explicit Fixture(Options options = {}) : runtime(take(Runtime::connect(counter_sample::backend(backend), std::move(options)))),
        scope(take(runtime.create_scope())), lane(take(runtime.create_lane("test-main"))) {}
    template <class Signature> auto bind(std::string method) {
        return take(runtime.bind<Signature>(scope, lane, name(std::move(method))));
    }
};
void connect_contract() {
    code(Runtime::connect(nullptr), ErrorCode::InvalidArgument);
    auto state = std::make_shared<counter_sample::State>();
    state->fail_connect = true;
    code(Runtime::connect(counter_sample::backend(state)), ErrorCode::BackendUnavailable);
    CHECK(state->disconnections == 1);
    Options options; options.queue_capacity = 0;
    code(Runtime::connect(counter_sample::backend(), options), ErrorCode::InvalidArgument);
}
void values_and_sync() {
    Fixture f;
    auto read = f.bind<std::int32_t()>("Read");
    auto no = f.bind<bool()>("False");
    auto add = f.bind<std::int32_t(std::int32_t)>("Add");
    auto reset = f.bind<void()>("Reset");
    auto echo = f.bind<std::string(std::string)>("Echo");
    auto context = take(f.runtime.enter(f.lane));
    CHECK(take(f.runtime.invoke(context, read)) == 0);
    CHECK(!take(f.runtime.invoke(context, no)));
    CHECK(f.runtime.invoke(context, reset));
    CHECK(take(f.runtime.invoke(context, echo, std::string{})).empty());
    const std::string embedded("a\0b", 3);
    CHECK(take(f.runtime.invoke(context, echo, embedded)) == embedded);
    auto other_lane = take(f.runtime.create_lane("other"));
    auto other = take(f.runtime.bind<std::int32_t()>(f.scope, other_lane, name("Read")));
    code(f.runtime.invoke(context, other), ErrorCode::InvalidArgument);
    const auto maximum = (std::numeric_limits<std::int32_t>::max)();
    CHECK(take(f.runtime.invoke(context, add, maximum)) == maximum);
    code(f.runtime.invoke(context, add, 1), ErrorCode::InvalidArgument);
    CHECK(take(f.runtime.invoke(context, read)) == maximum);
}
void queue_success() {
    Fixture f;
    auto add = f.bind<std::int32_t(std::int32_t)>("Add");
    auto task = take(f.runtime.submit(add, 4));
    CHECK(!task.poll());
    CHECK(task.status() == TaskStatus::Pending);
    CHECK(take(f.runtime.pump(f.lane)).executed == 1);
    CHECK(task.status() == TaskStatus::Succeeded);
    CHECK(take(*task.poll()) == 4);
    CHECK(task.cancel() == CancelOutcome::AlreadyFinished);
    const auto snapshot = f.runtime.snapshot();
    bool traced = false;
    for (const auto& event : snapshot.events)
        if (event.operation_id == task.operation_id() && event.stage == Stage::Invoke) traced = true;
    CHECK(traced);
    CHECK(snapshot.events.back().target == "CounterSample/Sample.Counter.Add");
    CHECK(snapshot.events.back().lane == "test-main");
}
void moved_task_queries() {
    Fixture f;
    auto read = f.bind<std::int32_t()>("Read");
    auto original = take(f.runtime.submit(read));
    const auto id = original.operation_id();
    auto moved = std::move(original);
    CHECK(original.operation_id() == 0);
    CHECK(original.status() == TaskStatus::Failed);
    code(*original.poll(), ErrorCode::InvalidArgument);
    CHECK(original.cancel() == CancelOutcome::AlreadyFinished);
    CHECK(moved.operation_id() == id);
    CHECK(moved.cancel() == CancelOutcome::Cancelled);
}
void ownership() {
    Fixture a, b;
    auto method = a.bind<std::int32_t()>("Read");
    code(b.runtime.submit(method), ErrorCode::WrongRuntime);
    code(b.runtime.enter(a.lane), ErrorCode::WrongRuntime);
    code(b.runtime.create_scope(a.scope), ErrorCode::WrongRuntime);
    code(b.runtime.bind<std::int32_t()>(a.scope, b.lane, name("Read")), ErrorCode::WrongRuntime);
    auto context = take(b.runtime.enter(b.lane));
    code(b.runtime.invoke(context, method), ErrorCode::WrongRuntime);
}
void parent_close() {
    Fixture f;
    auto child = take(f.runtime.create_scope(f.scope));
    auto method = take(f.runtime.bind<std::int32_t()>(child, f.lane, name("Read")));
    auto task = take(f.runtime.submit(method));
    CHECK(f.scope.close().closed);
    CHECK(child.snapshot().closed);
    CHECK(task.status() == TaskStatus::Cancelled);
    code(*task.poll(), ErrorCode::ScopeClosed);
    CHECK(f.runtime.snapshot().pending == 0);
    code(f.runtime.submit(method), ErrorCode::ScopeClosed);
    code(f.runtime.create_scope(child), ErrorCode::ScopeClosed);
    CHECK(take(f.runtime.pump(f.lane)).executed == 0);
}
void entry_thread_and_reentrance() {
    Fixture f;
    auto method = f.bind<std::int32_t()>("Read");
    auto context = take(f.runtime.enter(f.lane));
    code(f.runtime.enter(f.lane), ErrorCode::ReentrantEntry);
    code(f.runtime.pump(f.lane), ErrorCode::ReentrantEntry);
    auto worker = std::async(std::launch::async, [&] {
        code(f.runtime.enter(f.lane), ErrorCode::WrongThread);
        code(f.runtime.invoke(context, method), ErrorCode::WrongThread);
    });
    worker.get();
}
void queue_capacity_and_cancel() {
    Options options; options.queue_capacity = 1;
    Fixture f(options);
    auto read = f.bind<std::int32_t()>("Read");
    auto first = take(f.runtime.submit(read));
    code(f.runtime.submit(read), ErrorCode::QueueFull);
    CHECK(first.cancel() == CancelOutcome::Cancelled);
    code(*first.poll(), ErrorCode::Cancelled);
    auto next = take(f.runtime.submit(read));
    CHECK(take(f.runtime.pump(f.lane)).executed == 1);
    CHECK(next.poll()->has_value());
}
void deadlines() {
    auto now = std::chrono::steady_clock::time_point{};
    Options options; options.clock = [&] { return now; };
    Fixture f(options);
    auto read = f.bind<std::int32_t()>("Read");
    auto task = take(f.runtime.submit_with({now + std::chrono::seconds(1)}, read));
    now += std::chrono::seconds(1);
    auto outcome = take(f.runtime.pump(f.lane));
    CHECK(outcome.expired == 1 && outcome.executed == 0);
    CHECK(task.status() == TaskStatus::DeadlineExceeded);
    code(*task.poll(), ErrorCode::DeadlineExceeded);
    CHECK(f.backend->calls == 0);
}
void backend_failures() {
    Fixture f;
    code(f.runtime.bind<bool()>(f.scope, f.lane, name("Read")), ErrorCode::SignatureMismatch);
    code(f.runtime.bind<void()>(f.scope, f.lane, name("Absent")), ErrorCode::BindingNotFound);
    auto failure = f.bind<std::int32_t()>("Failure");
    auto mismatch = f.bind<std::int32_t()>("Mismatch");
    auto first = take(f.runtime.submit(failure));
    auto second = take(f.runtime.submit(mismatch));
    CHECK(take(f.runtime.pump(f.lane)).executed == 2);
    code(*first.poll(), ErrorCode::BackendFailure);
    code(*second.poll(), ErrorCode::SignatureMismatch);
    CHECK(first.poll()->error().operation_id == first.operation_id());
    CHECK(first.poll()->error().target == "CounterSample/Sample.Counter.Failure");
    CHECK(first.poll()->error().lane == "test-main");
}
void stop_waits_for_entry() {
    Fixture f;
    auto read = f.bind<std::int32_t()>("Read");
    auto queued = take(f.runtime.submit(read));
    auto context = take(f.runtime.enter(f.lane));
    auto ticket = f.runtime.stop();
    CHECK(!ticket.completed());
    CHECK(f.backend->disconnections == 0);
    CHECK(queued.status() == TaskStatus::Cancelled);
    code(*queued.poll(), ErrorCode::NotRunning);
    code(f.runtime.submit(read), ErrorCode::NotRunning);
    code(f.runtime.invoke(context, read), ErrorCode::NotRunning);
    context = ExecutionContext{};
    CHECK(ticket.completed());
    CHECK(f.backend->disconnections == 1);
    CHECK(f.runtime.stop().completed());
    CHECK(f.backend->disconnections == 1);
}
void running_cancel_and_stop() {
    Fixture f;
    auto read = f.bind<std::int32_t()>("Read");
    auto task = take(f.runtime.submit(read));
    std::optional<ShutdownTicket> ticket;
    f.backend->on_invoke = [&] {
        CHECK(task.status() == TaskStatus::Running);
        CHECK(task.cancel() == CancelOutcome::AlreadyRunning);
        CHECK(f.scope.snapshot().active_operations == 1);
        ticket = f.runtime.stop();
        CHECK(!ticket->completed());
        CHECK(f.backend->disconnections == 0);
    };
    CHECK(take(f.runtime.pump(f.lane)).executed == 1);
    CHECK(take(*task.poll()) == 0);
    CHECK(ticket->completed());
    CHECK(f.backend->disconnections == 1);
}
void close_during_bind() {
    Fixture f;
    f.backend->on_bind = [&] { CHECK(f.scope.close().active_operations == 1); };
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name("Read")), ErrorCode::ScopeClosed);
    CHECK(f.scope.snapshot().active_operations == 0);
}
void stop_during_bind() {
    Fixture f;
    std::optional<ShutdownTicket> ticket;
    f.backend->on_bind = [&] { ticket = f.runtime.stop(); CHECK(!ticket->completed()); };
    code(f.runtime.bind<std::int32_t()>(f.scope, f.lane, name("Read")), ErrorCode::NotRunning);
    CHECK(ticket->completed());
    CHECK(f.backend->disconnections == 1);
}
void diagnostics_overflow() {
    Options options; options.diagnostic_capacity = 2;
    Fixture f(options);
    auto read = f.bind<std::int32_t()>("Read");
    auto task = take(f.runtime.submit(read));
    take(f.runtime.pump(f.lane));
    const auto snapshot = f.runtime.snapshot();
    CHECK(snapshot.events.size() == 2);
    CHECK(snapshot.lost_events > 0);
    CHECK(snapshot.events[0].sequence < snapshot.events[1].sequence);
    CHECK(take(*task.poll()) == 0);
}
void task_and_ticket_outlive_runtime() {
    std::optional<Task<std::int32_t>> task;
    std::optional<ShutdownTicket> ticket;
    {
        Fixture f;
        auto read = f.bind<std::int32_t()>("Read");
        task = take(f.runtime.submit(read));
        ticket = f.runtime.stop();
    }
    CHECK(ticket->completed());
    code(*task->poll(), ErrorCode::NotRunning);
    CHECK(task->cancel() == CancelOutcome::AlreadyFinished);
}
void move_and_scope_raii() {
    Fixture f;
    auto read = f.bind<std::int32_t()>("Read");
    auto task = take(f.runtime.submit(read));
    auto old_scope = std::move(f.scope);
    CHECK(f.scope.snapshot().closed);
    old_scope = Scope{};
    code(*task.poll(), ErrorCode::ScopeClosed);
    auto moved = std::move(f.runtime);
    code(f.runtime.create_scope(), ErrorCode::NotRunning);
    CHECK(moved.stop().completed());
}
void cross_thread_active_shutdown() {
    Fixture f;
    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future().share();
    f.backend->on_invoke = [&] { entered.set_value(); released.wait(); };
    auto worker = std::async(std::launch::async, [&] {
        auto lane = take(f.runtime.create_lane("worker"));
        auto method = take(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")));
        auto context = take(f.runtime.enter(lane));
        return take(f.runtime.invoke(context, method));
    });
    const bool did_enter = entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    auto ticket = f.runtime.stop();
    const bool waiting = !ticket.completed();
    const auto active = f.scope.close().active_operations;
    release.set_value();
    const auto result = worker.get();
    CHECK(did_enter && waiting && active == 1);
    CHECK(result == 0);
    CHECK(ticket.completed());
    CHECK(f.backend->disconnections == 1);
}
void concurrent_submit_stop() {
    Options options; options.queue_capacity = 4096;
    Fixture f(options);
    auto read = f.bind<std::int32_t()>("Read");
    std::vector<Task<std::int32_t>> accepted;
    accepted.push_back(take(f.runtime.submit(read)));
    std::mutex accepted_mutex;
    std::vector<std::future<void>> workers;
    std::promise<void> start;
    auto ready = start.get_future().share();
    for (int n = 0; n < 4; ++n) {
        workers.push_back(std::async(std::launch::async, [&, ready] {
            ready.wait();
            for (int i = 0; i < 150; ++i) {
                auto task = f.runtime.submit(read);
                if (task) {
                    std::lock_guard<std::mutex> lock(accepted_mutex);
                    accepted.push_back(std::move(task).value());
                } else code(task, ErrorCode::NotRunning);
            }
        }));
    }
    start.set_value();
    for (int i = 0; i < 20; ++i) take(f.runtime.pump(f.lane, 8));
    auto ticket = f.runtime.stop();
    for (auto& worker : workers) worker.get();
    CHECK(ticket.completed());
    for (const auto& task : accepted) {
        CHECK(task.poll().has_value());
        CHECK(task.status() == TaskStatus::Succeeded || task.status() == TaskStatus::Cancelled);
    }
    CHECK(f.backend->disconnections == 1);
}
void independent_operation_scopes() {
    Fixture f;
    auto method = f.bind<std::int32_t()>("Read");
    auto first = take(f.runtime.create_scope());
    auto second = take(f.runtime.create_scope());
    auto a = take(f.runtime.submit_in(first, method));
    auto b = take(f.runtime.submit_in(second, method));
    CHECK(first.snapshot().pending == 1 && second.snapshot().pending == 1);
    first.close();
    CHECK(a.status() == TaskStatus::Cancelled && b.status() == TaskStatus::Pending);
    CHECK(take(f.runtime.pump(f.lane)).executed == 1);
    CHECK(b.poll()->has_value() && second.snapshot().pending == 0);
    auto dependent = take(f.runtime.submit_in(second, method));
    f.scope.close();
    CHECK(dependent.status() == TaskStatus::Cancelled);
    CHECK(second.snapshot().pending == 0);
    Fixture other;
    code(other.runtime.submit_in(second, other.bind<std::int32_t()>("Read")), ErrorCode::WrongRuntime);
}
void active_scope_union() {
    Fixture f;
    auto parent = take(f.runtime.create_scope());
    auto binding_scope = take(f.runtime.create_scope(parent));
    auto operation_scope = take(f.runtime.create_scope(parent));
    auto method = take(f.runtime.bind<std::int32_t()>(binding_scope, f.lane, name("Read")));
    f.backend->on_invoke = [&] {
        CHECK(parent.snapshot().active_operations == 1);
        CHECK(binding_scope.snapshot().active_operations == 1);
        CHECK(operation_scope.snapshot().active_operations == 1);
        CHECK(f.runtime.snapshot().active_operations == 1);
    };
    {
        auto context = take(f.runtime.enter(f.lane));
        take(f.runtime.invoke_in(context, operation_scope, method));
        f.backend->on_invoke = [&] {
            CHECK(parent.snapshot().active_operations == 1);
            CHECK(binding_scope.snapshot().active_operations == 1);
            CHECK(operation_scope.snapshot().active_operations == 0);
        };
        take(f.runtime.invoke_in(context, parent, method));
    }
    // In the second call, only the binding and parent scopes participate.
    f.backend->on_invoke = {};
    CHECK(parent.snapshot().active_operations == 0);
    CHECK(binding_scope.snapshot().active_operations == 0);
    CHECK(operation_scope.snapshot().active_operations == 0);
}
void scoped_queue_quotas() {
    Fixture f;
    auto method = f.bind<std::int32_t()>("Read");
    auto parent = take(f.runtime.create_scope(ScopeOptions{2}));
    auto a = take(f.runtime.create_scope(parent));
    auto b = take(f.runtime.create_scope(parent));
    auto one = take(f.runtime.submit_in(a, method));
    auto two = take(f.runtime.submit_in(b, method));
    code(f.runtime.submit_in(a, method), ErrorCode::QueueFull);
    CHECK(parent.snapshot().pending == 2);
    CHECK(one.cancel() == CancelOutcome::Cancelled);
    auto three = take(f.runtime.submit_in(b, method));
    parent.close();
    CHECK(two.status() == TaskStatus::Cancelled && three.status() == TaskStatus::Cancelled);
    CHECK(parent.snapshot().pending == 0);
}
void lane_reservations() {
    Options options; options.queue_capacity = 5;
    Fixture f(options);
    auto unreserved = f.bind<std::int32_t()>("Read");
    LaneOptions reserved; reserved.reserved_capacity = 2;
    auto protected_lane = take(f.runtime.create_lane("protected", reserved));
    auto protected_method = take(f.runtime.bind<std::int32_t()>(f.scope, protected_lane, name("Read")));
    auto one = take(f.runtime.submit(unreserved));
    auto two = take(f.runtime.submit(unreserved));
    code(f.runtime.create_lane("late", reserved), ErrorCode::QueueFull);
    auto three = take(f.runtime.submit(unreserved));
    code(f.runtime.submit(unreserved), ErrorCode::QueueFull);
    take(f.runtime.submit(protected_method));
    take(f.runtime.submit(protected_method));
    CHECK(f.runtime.snapshot().pending == 5);
    one.cancel(); two.cancel(); three.cancel();
    take(f.runtime.create_lane("late", reserved));
    take(f.runtime.submit(unreserved));
    code(f.runtime.submit(unreserved), ErrorCode::QueueFull);
}
void fair_three_scopes() {
    Fixture f;
    auto method = f.bind<std::int32_t()>("Read");
    auto a = take(f.runtime.create_scope());
    auto b = take(f.runtime.create_scope());
    auto c = take(f.runtime.create_scope());
    std::vector<Task<std::int32_t>> tasks;
    for (int n = 0; n < 3; ++n) tasks.push_back(take(f.runtime.submit_in(a, method)));
    for (int n = 0; n < 3; ++n) tasks.push_back(take(f.runtime.submit_in(b, method)));
    for (int n = 0; n < 3; ++n) tasks.push_back(take(f.runtime.submit_in(c, method)));
    take(f.runtime.pump(f.lane, 1)); CHECK(tasks[0].poll() && !tasks[3].poll());
    take(f.runtime.pump(f.lane, 1)); CHECK(tasks[3].poll() && !tasks[6].poll());
    take(f.runtime.pump(f.lane, 1)); CHECK(tasks[6].poll() && !tasks[1].poll());
    take(f.runtime.pump(f.lane, 1)); CHECK(tasks[1].poll());
    take(f.runtime.pump(f.lane));
    for (const auto& task : tasks) CHECK(task.poll()->has_value());
}
void control_queue_progress() {
    Options options; options.queue_capacity = 1; options.control_queue_capacity = 5;
    Fixture f(options);
    auto method = f.bind<std::int32_t()>("Read");
    auto normal = take(f.runtime.submit(method));
    SubmitOptions control; control.priority = TaskPriority::Control;
    std::vector<Task<std::int32_t>> controls;
    for (int n = 0; n < 5; ++n) controls.push_back(take(f.runtime.submit_with(control, method)));
    code(f.runtime.submit_with(control, method), ErrorCode::QueueFull);
    take(f.runtime.pump(f.lane, 4));
    CHECK(!normal.poll() && controls[3].poll() && !controls[4].poll());
    take(f.runtime.pump(f.lane, 1));
    CHECK(normal.poll() && !controls[4].poll());
    take(f.runtime.pump(f.lane)); CHECK(controls[4].poll());
}
void phase_and_time_budget() {
    auto now = std::chrono::steady_clock::time_point{};
    Options options; options.clock = [&] { return now; };
    Fixture f(options);
    LaneOptions lane_options; lane_options.phase = "Update";
    auto lane = take(f.runtime.create_lane("update", lane_options));
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")));
    code(f.runtime.enter(lane), ErrorCode::InvalidArgument);
    code(f.runtime.pump(lane), ErrorCode::InvalidArgument);
    std::vector<Task<std::int32_t>> tasks;
    for (int n = 0; n < 3; ++n) tasks.push_back(take(f.runtime.submit(method)));
    f.backend->on_invoke = [&] { now += std::chrono::milliseconds(3); };
    PumpOptions pump; pump.time_budget = std::chrono::milliseconds(5);
    auto result = take(f.runtime.pump(lane, pump, "Update"));
    CHECK(result.executed == 2 && result.remaining == 1 && result.budget_exhausted);
    pump.time_budget = std::chrono::milliseconds(0);
    CHECK(take(f.runtime.pump(lane, pump, "Update")).executed == 0);
    pump.time_budget = std::chrono::milliseconds(-1);
    code(f.runtime.pump(lane, pump, "Update"), ErrorCode::InvalidArgument);
    auto context = take(f.runtime.enter(lane, "Update"));
    CHECK(f.runtime.check_context(context, lane));
    code(f.runtime.check_context(context, f.lane), ErrorCode::InvalidArgument);
    Fixture foreign;
    code(foreign.runtime.check_context(context, foreign.lane), ErrorCode::WrongRuntime);
}
void host_entry_validation() {
    Fixture f;
    bool allowed = false;
    bool nested_rejected = false;
    Lane lane;
    LaneOptions options;
    options.validate_entry = [&]() -> Result<void> {
        code(f.runtime.enter(lane), ErrorCode::ReentrantEntry);
        nested_rejected = true;
        if (!allowed) return Error{ErrorCode::InvalidArgument, Stage::Invoke, "host phase unavailable"};
        return {};
    };
    lane = take(f.runtime.create_lane("host", options));
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")));
    auto task = take(f.runtime.submit(method));
    auto denied = f.runtime.pump(lane);
    code(denied, ErrorCode::InvalidArgument);
    CHECK(denied.error().stage == Stage::Enter && denied.error().lane == "host");
    CHECK(nested_rejected && !task.poll());
    allowed = true;
    CHECK(take(f.runtime.pump(lane)).executed == 1 && task.poll());

    LaneOptions throwing;
    throwing.validate_entry = []() -> Result<void> { throw std::runtime_error("host failure"); };
    auto throwing_lane = take(f.runtime.create_lane("throwing", throwing));
    code(f.runtime.enter(throwing_lane), ErrorCode::BackendFailure);
    code(f.runtime.enter(throwing_lane), ErrorCode::BackendFailure);

    Lane changing_lane;
    LaneOptions changing_options;
    changing_options.validate_entry = [&]() -> Result<void> {
        changing_lane = Lane{};
        return Error{ErrorCode::InvalidArgument, Stage::Enter, "host revoked its handle"};
    };
    changing_lane = take(f.runtime.create_lane("changing", changing_options));
    auto changed = f.runtime.enter(changing_lane);
    code(changed, ErrorCode::InvalidArgument);
    CHECK(changed.error().lane == "changing");

    Fixture stopping;
    ShutdownTicket ticket;
    LaneOptions stop_options;
    stop_options.validate_entry = [&]() -> Result<void> {
        ticket = stopping.runtime.stop();
        CHECK(!ticket.completed());
        return {};
    };
    auto stop_lane = take(stopping.runtime.create_lane("stopping", stop_options));
    code(stopping.runtime.enter(stop_lane), ErrorCode::NotRunning);
    CHECK(ticket.completed());
}
void lane_lifecycle() {
    Options settings;
    settings.queue_capacity = 2;
    Fixture f(settings);
    LaneOptions options;
    options.reserved_capacity = 2;
    auto lane = take(f.runtime.create_lane("old-thread", options));
    auto copy = lane;
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")));
    auto task = take(f.runtime.submit(method));
    auto context = take(f.runtime.enter(lane));
    CHECK(f.runtime.close_lane(copy));
    CHECK(f.runtime.close_lane(lane));
    CHECK(copy.snapshot().closed && copy.snapshot().active_entries == 1);
    CHECK(!copy.snapshot().drained() && copy.snapshot().pending == 0);
    code(*task.poll(), ErrorCode::LaneClosed);
    code(f.runtime.enter(lane), ErrorCode::LaneClosed);
    code(f.runtime.check_context(context, lane), ErrorCode::LaneClosed);
    code(f.runtime.invoke(context, method), ErrorCode::LaneClosed);
    code(f.runtime.submit(method), ErrorCode::LaneClosed);
    code(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")), ErrorCode::LaneClosed);
    context = ExecutionContext{};
    CHECK(copy.snapshot().drained());
    auto replacement = take(f.runtime.create_lane("new-thread", options));
    auto replacement_method = take(f.runtime.bind<std::int32_t()>(f.scope, replacement, name("Read")));
    CHECK(take(f.runtime.pump(replacement)).executed == 0);
    auto new_context = take(f.runtime.enter(replacement));
    CHECK(take(f.runtime.invoke(new_context, replacement_method)) == 0);
    Fixture foreign;
    code(foreign.runtime.close_lane(replacement), ErrorCode::WrongRuntime);
}
void lane_close_during_operations() {
    Fixture f;
    Lane lane = take(f.runtime.create_lane("binding"));
    f.backend->on_bind = [&] {
        CHECK(f.runtime.close_lane(lane));
        auto snapshot = lane.snapshot();
        CHECK(snapshot.active_operations == 1 && !snapshot.drained());
    };
    code(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")), ErrorCode::LaneClosed);
    f.backend->on_bind = {};
    CHECK(lane.snapshot().drained());

    auto active_lane = take(f.runtime.create_lane("active"));
    auto active_method = take(f.runtime.bind<std::int32_t()>(f.scope, active_lane, name("Read")));
    auto active_task = take(f.runtime.submit(active_method));
    auto pending_task = take(f.runtime.submit(active_method));
    f.backend->on_invoke = [&] { CHECK(f.runtime.close_lane(active_lane)); };
    CHECK(take(f.runtime.pump(active_lane)).executed == 1);
    CHECK(take(*active_task.poll()) == 0);
    code(*pending_task.poll(), ErrorCode::LaneClosed);
    f.backend->on_invoke = {};

    auto changing_scope = take(f.runtime.create_scope());
    auto changing_lane = take(f.runtime.create_lane("changing-bind"));
    f.backend->on_bind = [&] {
        changing_scope = Scope{};
        changing_lane = Lane{};
    };
    code(f.runtime.bind<std::int32_t()>(changing_scope, changing_lane, name("Read")), ErrorCode::ScopeClosed);
    f.backend->on_bind = {};

    Lane validating;
    LaneOptions options;
    options.validate_entry = [&]() -> Result<void> { return f.runtime.close_lane(validating); };
    validating = take(f.runtime.create_lane("validating", options));
    code(f.runtime.enter(validating), ErrorCode::LaneClosed);

    Lane changing;
    LaneOptions change_options;
    change_options.validate_entry = [&]() -> Result<void> { changing = Lane{}; return {}; };
    changing = take(f.runtime.create_lane("changing-pump", change_options));
    auto method = take(f.runtime.bind<std::int32_t()>(f.scope, changing, name("Read")));
    auto task = take(f.runtime.submit(method));
    CHECK(take(f.runtime.pump(changing)).executed == 1);
    CHECK(take(*task.poll()) == 0);
}
void lane_close_concurrent_invoke() {
    Fixture f;
    std::promise<Lane> lane_ready;
    auto lane_future = lane_ready.get_future();
    std::promise<void> entered;
    auto entered_future = entered.get_future();
    std::promise<void> release;
    auto released = release.get_future().share();
    f.backend->on_invoke = [&] { entered.set_value(); released.wait(); };
    auto worker = std::async(std::launch::async, [&] {
        auto lane = take(f.runtime.create_lane("worker-close"));
        auto method = take(f.runtime.bind<std::int32_t()>(f.scope, lane, name("Read")));
        auto context = take(f.runtime.enter(lane));
        lane_ready.set_value(lane);
        return f.runtime.invoke(context, method);
    });
    auto lane = lane_future.get();
    const bool did_enter = entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    auto closed_lane = f.runtime.close_lane(lane);
    auto during = lane.snapshot();
    auto ticket = f.runtime.stop();
    const bool waiting = !ticket.completed();
    release.set_value();
    auto result = worker.get();
    CHECK(did_enter && closed_lane && waiting);
    CHECK(during.closed && during.active_operations == 1 && during.active_entries == 1 && !during.drained());
    CHECK(lane.snapshot().drained());
    CHECK(take(std::move(result)) == 0);
    CHECK(ticket.completed());
}
int main() {
    const std::pair<const char*, void(*)()> tests[] = {
        {"independent_operation_scopes", independent_operation_scopes},
        {"active_scope_union", active_scope_union}, {"scoped_queue_quotas", scoped_queue_quotas},
        {"lane_reservations", lane_reservations}, {"fair_three_scopes", fair_three_scopes},
        {"control_queue_progress", control_queue_progress}, {"phase_and_time_budget", phase_and_time_budget},
        {"host_entry_validation", host_entry_validation}, {"lane_lifecycle", lane_lifecycle},
        {"lane_close_during_operations", lane_close_during_operations},
        {"lane_close_concurrent_invoke", lane_close_concurrent_invoke},
        {"connect_contract", connect_contract}, {"values_and_sync", values_and_sync},
        {"queue_success", queue_success}, {"moved_task_queries", moved_task_queries}, {"ownership", ownership},
        {"parent_close", parent_close}, {"entry_thread_and_reentrance", entry_thread_and_reentrance},
        {"queue_capacity_and_cancel", queue_capacity_and_cancel}, {"deadlines", deadlines},
        {"backend_failures", backend_failures}, {"stop_waits_for_entry", stop_waits_for_entry},
        {"running_cancel_and_stop", running_cancel_and_stop}, {"close_during_bind", close_during_bind},
        {"stop_during_bind", stop_during_bind}, {"diagnostics_overflow", diagnostics_overflow},
        {"task_and_ticket_outlive_runtime", task_and_ticket_outlive_runtime},
        {"move_and_scope_raii", move_and_scope_raii},
        {"cross_thread_active_shutdown", cross_thread_active_shutdown},
        {"concurrent_submit_stop", concurrent_submit_stop}
    };
    int failures = 0;
    for (const auto& test : tests) {
        try { test.second(); std::cout << "PASS " << test.first << '\n'; }
        catch (const std::exception& exception) {
            ++failures; std::cerr << "FAIL " << test.first << " - " << exception.what() << '\n';
        }
    }
    std::cout << "contracts=" << std::size(tests) << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
