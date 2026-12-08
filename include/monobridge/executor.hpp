#pragma once

#include "error.hpp"

#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <thread>

namespace monobridge {

// A host executor serializes tasks onto the thread where Mono permits access.
// Calls made away from this thread are posted and synchronously awaited. A host
// must therefore keep its queue pumping while a MonoBridge call is in progress.
// post() must remain available until all dependent MonoBridge objects are released.
class Executor {
public:
    using Task = std::function<void()>;

    virtual ~Executor() = default;
    virtual Result<void> post(Task task) = 0;
    virtual bool is_current_thread() const noexcept = 0;
    virtual std::thread::id thread_id() const noexcept = 0;
    // Runs up to max_tasks queued tasks on the current executor thread. Host-driven
    // executors use this from their loop. The serial worker also supports explicit
    // nested pumping from one of its tasks.
    virtual Result<std::size_t> pump(std::size_t max_tasks) = 0;
    // Waits until all previously posted tasks finish. Calling drain() from the
    // executor thread returns ReentrantEntry instead of waiting on itself.
    virtual Result<void> drain() = 0;
    // Stops accepting tasks and drains accepted work. This request is idempotent and
    // never blocks when called by the executor thread itself.
    virtual Result<void> shutdown() = 0;
    // Executors should route unhandled asynchronous task exceptions to their host log.
    virtual void report_failure(std::exception_ptr failure) noexcept = 0;
};

// Creates a FIFO executor backed by one library-owned worker thread.
// Unhandled task failures are forwarded to failure_handler when supplied.
// Link MonoBridge::Executor.Serial (also included by the default MonoBridge::Mono factory target).
std::shared_ptr<Executor> make_serial_executor(
    std::function<void(std::exception_ptr)> failure_handler = {});

} // namespace monobridge
