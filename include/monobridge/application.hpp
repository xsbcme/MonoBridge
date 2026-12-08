#pragma once

#include "runtime.hpp"

#include <map>
#include <mutex>

namespace monobridge {

struct Capability {
    bool available = false;
    std::uint64_t revision = 0;
    std::string reason;
};

// Adapters publish a revision after binding and validating a business capability.
class CapabilityRegistry {
public:
    Result<void> publish(std::string id, bool available, std::string reason = {});
    std::map<std::string, Capability> snapshot() const;
private:
    mutable std::mutex mutex_;
    std::uint64_t revision_ = 0;
    std::map<std::string, Capability> capabilities_;
};

namespace detail {
struct ResourceState;
struct LedgerState;
}

struct ResourceSnapshot {
    bool closing = false;
    bool running = false;
    std::size_t remaining = 0;
    std::optional<Error> last_error;
    bool completed() const noexcept { return closing && !running && remaining == 0; }
};

// Each action must own its dependencies and tolerate a retry after partial failure.
using CleanupAction = std::function<Result<void>(const ExecutionContext&)>;

class ResourceScope {
public:
    ResourceScope() = default;
    ~ResourceScope();
    ResourceScope(ResourceScope&&) noexcept;
    ResourceScope& operator=(ResourceScope&&) noexcept;
    ResourceScope(const ResourceScope&) = delete;
    ResourceScope& operator=(const ResourceScope&) = delete;
    Result<void> defer(std::string name, CleanupAction action);
    void close() noexcept;
    ResourceSnapshot snapshot() const;
private:
    friend class ResourceLedger;
    explicit ResourceScope(std::shared_ptr<detail::ResourceState> state);
    std::shared_ptr<detail::ResourceState> state_;
};

struct CleanupProgress {
    std::size_t completed_actions = 0;
    std::size_t failed_actions = 0;
    std::size_t pending_owners = 0;
};

// Keep the runtime, lane and ledger alive through explicit cleanup draining.
// Destructors enqueue cleanup. Only drain() executes host operations.
class ResourceLedger {
public:
    ResourceLedger(Runtime& runtime, Lane lane);
    ~ResourceLedger();
    ResourceLedger(const ResourceLedger&) = delete;
    ResourceLedger& operator=(const ResourceLedger&) = delete;
    ResourceScope create(ScopeView operations = {});
    Result<void> check_context(const ExecutionContext& context) const;
    Result<CleanupProgress> drain(const ExecutionContext& context, std::size_t max_actions = 16);
    std::size_t pending_owners() const;
private:
    Runtime& runtime_;
    Lane lane_;
    std::shared_ptr<detail::LedgerState> state_;
};

struct FeatureContext {
    const ExecutionContext& execution;
    const Scope& operations;
    ResourceScope& resources;
};

// Implementations receive their product services through constructor injection.
class Feature {
public:
    virtual ~Feature() = default;
    virtual Result<void> start(FeatureContext& context) = 0;
    virtual Result<void> update(FeatureContext&) { return {}; }
};

struct FeatureSpec {
    std::string id;
    std::vector<std::string> requirements;
    ScopeOptions tasks;
};

enum class FeaturePhase { Disabled, Blocked, Starting, Running, Stopping, Failed };

struct FeatureSnapshot {
    std::string id;
    bool desired_enabled = false;
    FeaturePhase phase = FeaturePhase::Disabled;
    std::optional<Error> last_error;
    ResourceSnapshot resources;
};

// add() and tick() run on the creating thread in the registered host lane.
// request_enabled(), request_shutdown() and snapshot() may run on UI threads.
class FeatureHost {
public:
    static Result<std::unique_ptr<FeatureHost>> create(Runtime& runtime, const Scope& session,
        Lane lane, CapabilityRegistry& capabilities, ResourceLedger& resources);
    ~FeatureHost();
    FeatureHost(const FeatureHost&) = delete;
    FeatureHost& operator=(const FeatureHost&) = delete;
    Result<void> add(FeatureSpec spec, std::unique_ptr<Feature> feature);
    // Repeating an enable request explicitly retries a failed activation.
    Result<void> request_enabled(const std::string& id, bool enabled);
    void request_shutdown() noexcept;
    Result<void> tick(const ExecutionContext& context);
    std::vector<FeatureSnapshot> snapshot() const;
    bool shutdown_completed() const noexcept;
private:
    struct State;
    FeatureHost(Runtime& runtime, Scope scope, Lane lane,
        CapabilityRegistry& capabilities, ResourceLedger& resources);
    std::unique_ptr<State> state_;
};

} // namespace monobridge
