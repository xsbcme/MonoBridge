#include <monobridge/executor.hpp>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>

namespace monobridge {
namespace {
class SerialExecutor final : public Executor {
    struct State {
        std::mutex mutex;
        std::condition_variable changed;
        std::deque<Task> tasks;
        std::thread::id worker_id;
        std::size_t running = 0;
        bool stopping = false;
        bool exited = false;
        std::function<void(std::exception_ptr)> failure_handler;
    };
public:
    explicit SerialExecutor(std::function<void(std::exception_ptr)> failure_handler)
        : state_(std::make_shared<State>()) {
        state_->failure_handler = std::move(failure_handler);
        auto state = state_;
        worker_ = std::thread([state] { run(state); });
        std::unique_lock<std::mutex> lock(state_->mutex);
        state_->changed.wait(lock, [&] { return state_->worker_id != std::thread::id{}; });
    }

    ~SerialExecutor() override {
        (void)shutdown();
        if (!worker_.joinable()) return;
        if (is_current_thread()) worker_.detach();
        else {
            std::lock_guard<std::mutex> lock(join_mutex_);
            if (worker_.joinable()) worker_.join();
        }
    }

    Result<void> post(Task task) override {
        if (!task) return Error{ErrorCode::InvalidArgument, Stage::Submit, "executor task is empty"};
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            if (state_->stopping)
                return Error{ErrorCode::NotRunning, Stage::Submit, "executor is shutting down"};
            state_->tasks.push_back(std::move(task));
        }
        state_->changed.notify_all();
        return {};
    }

    bool is_current_thread() const noexcept override {
        return std::this_thread::get_id() == thread_id();
    }

    std::thread::id thread_id() const noexcept override {
        std::lock_guard<std::mutex> lock(state_->mutex);
        return state_->worker_id;
    }

    Result<std::size_t> pump(std::size_t max_tasks) override {
        if (!is_current_thread())
            return Error{ErrorCode::WrongThread, Stage::Submit,
                         "executor tasks can only be pumped on its worker thread"};
        std::size_t completed = 0;
        while (completed < max_tasks) {
            Task task;
            {
                std::lock_guard<std::mutex> lock(state_->mutex);
                if (state_->tasks.empty()) break;
                task = std::move(state_->tasks.front());
                state_->tasks.pop_front();
                ++state_->running;
            }
            execute_task(state_, task);
            ++completed;
        }
        return completed;
    }

    Result<void> drain() override {
        std::unique_lock<std::mutex> lock(state_->mutex);
        if (state_->worker_id == std::this_thread::get_id())
            return Error{ErrorCode::ReentrantEntry, Stage::Releasing,
                         "executor cannot drain itself from its worker thread"};
        state_->changed.wait(lock, [&] { return state_->tasks.empty() && state_->running == 0; });
        return {};
    }

    Result<void> shutdown() override {
        {
            std::lock_guard<std::mutex> lock(state_->mutex);
            state_->stopping = true;
        }
        state_->changed.notify_all();
        if (is_current_thread()) return {};
        {
            std::unique_lock<std::mutex> lock(state_->mutex);
            state_->changed.wait(lock, [&] { return state_->exited; });
        }
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (worker_.joinable()) worker_.join();
        return {};
    }

    void report_failure(std::exception_ptr failure) noexcept override {
        if (!state_->failure_handler) return;
        try { state_->failure_handler(std::move(failure)); } catch (...) {}
    }

private:
    static void execute_task(const std::shared_ptr<State>& state, Task& task) noexcept {
        try { task(); }
        catch (...) {
            if (state->failure_handler) {
                try { state->failure_handler(std::current_exception()); } catch (...) {}
            }
        }
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            --state->running;
        }
        state->changed.notify_all();
    }

    static void run(const std::shared_ptr<State>& state) noexcept {
        {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->worker_id = std::this_thread::get_id();
        }
        state->changed.notify_all();
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->changed.wait(lock, [&] { return state->stopping || !state->tasks.empty(); });
                if (state->tasks.empty() && state->stopping) {
                    state->exited = true;
                    lock.unlock();
                    state->changed.notify_all();
                    return;
                }
                task = std::move(state->tasks.front());
                state->tasks.pop_front();
                ++state->running;
            }
            execute_task(state, task);
        }
    }

    std::shared_ptr<State> state_;
    std::thread worker_;
    std::mutex join_mutex_;
};
} // namespace

std::shared_ptr<Executor> make_serial_executor(
    std::function<void(std::exception_ptr)> failure_handler) {
    return std::make_shared<SerialExecutor>(std::move(failure_handler));
}
} // namespace monobridge
