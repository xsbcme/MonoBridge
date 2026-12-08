#include "detail/runtime_state.hpp"

#include <algorithm>

namespace monobridge {
namespace detail {

void account_pending(RuntimeState& state, const TaskState& task, bool added) noexcept {
    auto adjust = [added](std::size_t& count) { if (added) ++count; else --count; };
    adjust(state.pending);
    for (auto current = task.scope; current; current = current->parent) {
        adjust(current->pending);
        if (task.options.priority == TaskPriority::Normal) adjust(current->normal_pending);
    }
    auto& lane = *task.binding->lane;
    if (task.options.priority == TaskPriority::Control) {
        adjust(state.control_pending);
        adjust(lane.control_pending);
    } else {
        adjust(state.normal_pending);
        adjust(lane.normal_pending);
    }
}
void cancel_pending(RuntimeState& state, const std::shared_ptr<TaskState>& task,
                    ErrorCode code, Stage stage) noexcept {
    std::lock_guard<std::mutex> lock(task->mutex);
    auto terminal = std::move(task->failure_context);
    terminal.code = code;
    terminal.stage = stage;
    task->result.emplace(std::move(terminal));
    task->status = code == ErrorCode::DeadlineExceeded ? TaskStatus::DeadlineExceeded
                                                     : TaskStatus::Cancelled;
    account_pending(state, *task, false);
    record(state, stage, task->id, task->scope->id, code, {}, task->binding.get());
}
void cancel_scope(RuntimeState& state, const std::shared_ptr<ScopeState>& scope) noexcept {
    for (const auto& lane : state.lanes) {
        auto it = lane->queue.begin();
        while (it != lane->queue.end()) {
            if (descendant((*it)->scope, scope) || descendant((*it)->binding->scope, scope)) {
                cancel_pending(state, *it, ErrorCode::ScopeClosed, Stage::Close);
                it = lane->queue.erase(it);
            } else {
                ++it;
            }
        }
    }
}
TaskStatus task_status(const std::shared_ptr<TaskState>& task) {
    if (!task) return TaskStatus::Failed;
    std::lock_guard<std::mutex> lock(task->mutex);
    return task->status;
}
std::optional<Result<Value>> task_result(const std::shared_ptr<TaskState>& task) {
    if (!task) return Result<Value>(Error{ErrorCode::InvalidArgument, Stage::Submit, "task handle is empty"});
    std::lock_guard<std::mutex> lock(task->mutex);
    return task->result;
}
std::uint64_t task_id(const std::shared_ptr<TaskState>& task) noexcept {
    return task ? task->id : 0;
}
CancelOutcome cancel_task(const std::shared_ptr<TaskState>& task) noexcept {
    if (!task) return CancelOutcome::AlreadyFinished;
    auto state = task->owner.lock();
    if (!state) return CancelOutcome::AlreadyFinished;
    std::lock_guard<std::mutex> lock(state->mutex);
    {
        std::lock_guard<std::mutex> task_lock(task->mutex);
        if (task->status == TaskStatus::Running) return CancelOutcome::AlreadyRunning;
        if (task->status != TaskStatus::Pending) return CancelOutcome::AlreadyFinished;
    }
    auto& queue = task->binding->lane->queue;
    auto it = std::find(queue.begin(), queue.end(), task);
    if (it == queue.end()) return CancelOutcome::AlreadyFinished;
    cancel_pending(*state, task, ErrorCode::Cancelled, Stage::Cancel);
    queue.erase(it);
    return CancelOutcome::Cancelled;
}

namespace {
bool has_capacity(const RuntimeState& state, const LaneState& lane,
                  const std::shared_ptr<ScopeState>& scope, TaskPriority priority) {
    if (priority == TaskPriority::Control)
        return state.control_pending < state.options.control_queue_capacity &&
               lane.control_pending < lane.options.control_capacity;
    const auto capacity = lane.options.queue_capacity == 0 ? state.options.queue_capacity
                                                          : lane.options.queue_capacity;
    if (lane.normal_pending >= capacity) return false;
    std::size_t reserved_elsewhere = 0;
    for (const auto& other : state.lanes) {
        if (other.get() != &lane && other->normal_pending < other->options.reserved_capacity)
            reserved_elsewhere += other->options.reserved_capacity - other->normal_pending;
    }
    if (state.normal_pending >= state.options.queue_capacity - reserved_elsewhere) return false;
    for (auto current = scope; current; current = current->parent)
        if (current->capacity != 0 && current->normal_pending >= current->capacity) return false;
    return true;
}
auto next_task(LaneState& lane) {
    // Four control tasks may run before one normal task. FIFO is preserved per
    // scope and priority, while scopes alternate whenever another is waiting.
    const bool control = lane.control_pending != 0 &&
                         (lane.normal_pending == 0 || lane.control_streak < 4);
    const auto priority = control ? TaskPriority::Control : TaskPriority::Normal;
    auto& previous = control ? lane.last_control_scope : lane.last_normal_scope;
    auto first = lane.queue.end();
    auto selected = lane.queue.end();
    for (auto it = lane.queue.begin(); it != lane.queue.end(); ++it) {
        if ((*it)->options.priority != priority) continue;
        const auto id = (*it)->scope->id;
        if (first == lane.queue.end() || id < (*first)->scope->id) first = it;
        if (id > previous && (selected == lane.queue.end() || id < (*selected)->scope->id))
            selected = it;
    }
    if (selected == lane.queue.end()) selected = first;
    previous = (*selected)->scope->id;
    lane.control_streak = control ? (std::min)(std::size_t{4}, lane.control_streak + 1) : 0;
    return selected;
}
} // namespace
} // namespace detail

using namespace detail;

Result<std::shared_ptr<TaskState>> Runtime::submit_erased(
    const std::shared_ptr<BindingState>& method, std::vector<Value> arguments,
    SubmitOptions options, const Scope* scope) {
    if (!state_) return Error{ErrorCode::NotRunning, Stage::Submit, "runtime is empty"};
    auto state = state_;
    auto task = std::make_shared<TaskState>();
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!method || method->owner.lock() != state)
        return failure(*state, ErrorCode::WrongRuntime, Stage::Submit, "method belongs to another runtime");
    if (scope && (scope->owner_.lock() != state || !scope->state_))
        return failure(*state, ErrorCode::WrongRuntime, Stage::Submit, "operation scope belongs to another runtime");
    auto operation_scope = scope ? scope->state_ : method->scope;
    if (state->phase != RuntimePhase::Running)
        return failure(*state, ErrorCode::NotRunning, Stage::Submit, "runtime is stopping", 0, operation_scope->id, method.get());
    if (closed(operation_scope) || closed(method->scope))
        return failure(*state, ErrorCode::ScopeClosed, Stage::Submit, "operation or binding scope is closed", 0, operation_scope->id, method.get());
    if (method->lane->closed)
        return failure(*state, ErrorCode::LaneClosed, Stage::Submit, "lane is closed", 0, operation_scope->id, method.get());
    if (!has_capacity(*state, *method->lane, operation_scope, options.priority))
        return failure(*state, ErrorCode::QueueFull, Stage::Submit, "task quota or reserved queue capacity reached", 0, operation_scope->id, method.get());
    task->owner = state;
    task->id = next_operation_id(*state);
    task->binding = method;
    task->scope = std::move(operation_scope);
    task->arguments = std::move(arguments);
    task->options = options;
    task->failure_context = {ErrorCode::BackendFailure, Stage::Invoke,
        "task execution did not complete", task->id, method_target(method->spec), method->lane->name};
    method->lane->queue.push_back(task);
    account_pending(*state, *task, true);
    record(*state, Stage::Submit, task->id, task->scope->id, {}, method->spec.name.name, method.get());
    return task;
}
Result<PumpResult> Runtime::pump(const Lane& lane, std::size_t max_tasks) {
    return pump(lane, PumpOptions{max_tasks, {}}, {});
}
Result<PumpResult> Runtime::pump(const Lane& lane, PumpOptions options, std::string_view phase) {
    if (options.time_budget && *options.time_budget < std::chrono::steady_clock::duration::zero())
        return Error{ErrorCode::InvalidArgument, Stage::Enter, "pump time budget must be nonnegative"};
    auto context = enter(lane, phase);
    if (!context) return std::move(context).error();
    auto state = context.value().state_->owner;
    auto lane_state = context.value().state_->lane;
    PumpResult outcome;
    const auto started = state->options.clock();
    for (std::size_t consumed = 0; consumed < options.max_tasks; ++consumed) {
        const auto now = state->options.clock();
        if (options.time_budget && now - started >= *options.time_budget) {
            outcome.budget_exhausted = true;
            break;
        }
        std::shared_ptr<TaskState> task;
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            if (state->phase != RuntimePhase::Running || lane_state->queue.empty()) break;
            auto next = next_task(*lane_state);
            task = *next;
            lane_state->queue.erase(next);
            if (task->options.deadline && now >= *task->options.deadline) {
                cancel_pending(*state, task, ErrorCode::DeadlineExceeded, Stage::Invoke);
                ++outcome.expired;
                continue;
            }
            if (closed(task->scope) || closed(task->binding->scope)) {
                cancel_pending(*state, task, ErrorCode::ScopeClosed, Stage::Close);
                continue;
            }
            account_pending(*state, *task, false);
            {
                std::lock_guard<std::mutex> task_lock(task->mutex);
                task->status = TaskStatus::Running;
            }
            add_active(*state, task->scope, task->binding->scope, task->binding->lane);
        }
        Operation lease{state, task->scope, task->binding->scope, task->binding->lane};
        Result<Value> result = std::move(task->failure_context);
        try {
            result = call_backend(*state, *task->binding, task->arguments, task->id);
        } catch (...) {
            // Accepted tasks retain a preallocated terminal error under allocation failure.
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            record_result(*state, *task->binding, task->id, task->scope->id, result);
            std::lock_guard<std::mutex> task_lock(task->mutex);
            task->status = result ? TaskStatus::Succeeded : TaskStatus::Failed;
            task->result.emplace(std::move(result));
        }
        ++outcome.executed;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        outcome.remaining = lane_state->queue.size();
    }
    return outcome;
}
} // namespace monobridge
