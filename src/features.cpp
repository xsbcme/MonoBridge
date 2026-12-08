#include <monobridge/application.hpp>

#include <algorithm>
#include <exception>

namespace monobridge {
namespace {
Result<void> call_feature(Feature& feature, bool starting, FeatureContext& context) {
    try {
        return starting ? feature.start(context) : feature.update(context);
    } catch (const std::exception& exception) {
        return Error{ErrorCode::BackendFailure, Stage::Invoke, exception.what()};
    } catch (...) {
        return Error{ErrorCode::BackendFailure, Stage::Invoke, "feature threw a C++ exception"};
    }
}
}
struct FeatureHost::State {
    struct Request { bool enabled = false; std::uint64_t generation = 0; };
    struct Entry {
        FeatureSpec spec;
        std::unique_ptr<Feature> feature;
        FeaturePhase phase = FeaturePhase::Disabled;
        std::optional<Scope> operations;
        ResourceScope resources;
        std::vector<std::uint64_t> revisions;
        std::optional<Error> failure;
        std::uint64_t failed_generation = 0;
    };
    Runtime& runtime;
    Scope scope;
    Lane lane;
    CapabilityRegistry& capabilities;
    ResourceLedger& resources;
    std::thread::id thread = std::this_thread::get_id();
    std::vector<std::unique_ptr<Entry>> entries;
    mutable std::mutex mutex;
    std::map<std::string, Request> requests;
    std::vector<FeatureSnapshot> published;
    bool shutting_down = false;
    bool completed = false;
    bool ticking = false;

    State(Runtime& runtime_value, Scope scope_value, Lane lane_value,
          CapabilityRegistry& capabilities_value, ResourceLedger& resources_value)
        : runtime(runtime_value), scope(std::move(scope_value)), lane(std::move(lane_value)),
          capabilities(capabilities_value), resources(resources_value) {}

    static void stop(Entry& entry) noexcept {
        if (entry.operations) entry.operations->close();
        entry.resources.close();
        entry.phase = FeaturePhase::Stopping;
    }
    static void fail(Entry& entry, Error error, const Request& request) {
        entry.failure = std::move(error);
        entry.failed_generation = request.generation;
        if (entry.operations) stop(entry);
        else entry.phase = FeaturePhase::Failed;
    }
    void reconcile(Entry& entry, const Request& request,
                   const std::map<std::string, Capability>& available,
                   const ExecutionContext& context) {
        std::vector<std::uint64_t> revisions;
        std::optional<Error> unavailable;
        for (const auto& id : entry.spec.requirements) {
            const auto capability = available.find(id);
            revisions.push_back(capability == available.end() ? 0 : capability->second.revision);
            if (capability == available.end() || !capability->second.available) {
                unavailable = Error{ErrorCode::BindingNotFound, Stage::Bind,
                    capability == available.end() ? "capability has not been published" : capability->second.reason,
                    0, id};
            }
        }
        if (entry.phase == FeaturePhase::Starting)
            fail(entry, Error{ErrorCode::BackendFailure, Stage::Invoke, "activation was interrupted"}, request);
        if (entry.phase == FeaturePhase::Running &&
            (!request.enabled || unavailable || revisions != entry.revisions)) stop(entry);
        if (entry.phase == FeaturePhase::Stopping) {
            if (!entry.resources.snapshot().completed() ||
                (entry.operations && entry.operations->snapshot().active_operations != 0)) return;
            entry.operations.reset();
            entry.resources = {};
            entry.phase = entry.failure ? FeaturePhase::Failed : FeaturePhase::Disabled;
        }
        if (!request.enabled) {
            entry.phase = FeaturePhase::Disabled;
            entry.failure.reset();
            return;
        }
        if (entry.phase == FeaturePhase::Failed && entry.failed_generation == request.generation &&
            entry.revisions == revisions) return;
        if (unavailable) {
            entry.phase = FeaturePhase::Blocked;
            entry.failure = std::move(unavailable);
            return;
        }
        if (entry.phase != FeaturePhase::Running) {
            entry.failure.reset();
            entry.revisions = revisions;
            auto operations = runtime.create_scope(scope, entry.spec.tasks);
            if (!operations) { fail(entry, std::move(operations).error(), request); return; }
            entry.operations.emplace(std::move(operations).value());
            entry.resources = resources.create(entry.operations->view());
            entry.phase = FeaturePhase::Starting;
            FeatureContext feature_context{context, *entry.operations, entry.resources};
            auto result = call_feature(*entry.feature, true, feature_context);
            if (!result) { fail(entry, std::move(result).error(), request); return; }
            entry.phase = FeaturePhase::Running;
        }
        FeatureContext feature_context{context, *entry.operations, entry.resources};
        auto result = call_feature(*entry.feature, false, feature_context);
        if (!result) fail(entry, std::move(result).error(), request);
    }
};
FeatureHost::FeatureHost(Runtime& runtime, Scope scope, Lane lane,
    CapabilityRegistry& capabilities, ResourceLedger& resources)
    : state_(std::make_unique<State>(runtime, std::move(scope), std::move(lane), capabilities, resources)) {}
FeatureHost::~FeatureHost() {
    state_->scope.close();
    // Ledger-owned actions outlive the feature instances and execute during drain().
    for (auto& entry : state_->entries) State::stop(*entry);
}
Result<std::unique_ptr<FeatureHost>> FeatureHost::create(Runtime& runtime, const Scope& session,
    Lane lane, CapabilityRegistry& capabilities, ResourceLedger& resources) {
    auto scope = runtime.create_scope(session);
    if (!scope) return std::move(scope).error();
    return std::unique_ptr<FeatureHost>(new FeatureHost(runtime, std::move(scope).value(),
        std::move(lane), capabilities, resources));
}
Result<void> FeatureHost::add(FeatureSpec spec, std::unique_ptr<Feature> feature) {
    auto& state = *state_;
    if (state.thread != std::this_thread::get_id())
        return Error{ErrorCode::WrongThread, Stage::Bind, "features register on the host thread"};
    if (state.ticking) return Error{ErrorCode::ReentrantEntry, Stage::Bind, "feature registration during tick"};
    if (!feature || spec.id.empty() || std::any_of(spec.requirements.begin(), spec.requirements.end(),
                                                [](const auto& id) { return id.empty(); }))
        return Error{ErrorCode::InvalidArgument, Stage::Bind, "feature, id and capability ids are required"};
    auto entry = std::make_unique<State::Entry>();
    entry->spec = std::move(spec);
    entry->feature = std::move(feature);
    std::lock_guard<std::mutex> lock(state.mutex);
    if (state.shutting_down) return Error{ErrorCode::NotRunning, Stage::Bind, "feature host is shutting down"};
    if (state.requests.count(entry->spec.id) != 0)
        return Error{ErrorCode::InvalidArgument, Stage::Bind, "feature id is already registered"};
    auto inserted = state.requests.emplace(entry->spec.id, State::Request{});
    try {
        state.published.push_back({entry->spec.id, false, FeaturePhase::Disabled, {}, {}});
        try { state.entries.push_back(std::move(entry)); }
        catch (...) { state.published.pop_back(); throw; }
    } catch (...) { state.requests.erase(inserted.first); throw; }
    return {};
}
Result<void> FeatureHost::request_enabled(const std::string& id, bool enabled) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->shutting_down) return Error{ErrorCode::NotRunning, Stage::Submit, "feature host is shutting down"};
    const auto found = state_->requests.find(id);
    if (found == state_->requests.end())
        return Error{ErrorCode::InvalidArgument, Stage::Submit, "unknown feature id", 0, id};
    found->second.enabled = enabled;
    ++found->second.generation;
    return {};
}
void FeatureHost::request_shutdown() noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->shutting_down = true;
    for (auto& request : state_->requests) request.second.enabled = false;
}
Result<void> FeatureHost::tick(const ExecutionContext& context) {
    auto& state = *state_;
    auto valid = state.runtime.check_context(context, state.lane);
    if (!valid) return std::move(valid).error();
    if (state.thread != std::this_thread::get_id())
        return Error{ErrorCode::WrongThread, Stage::Enter, "feature host tick requires its creating thread"};
    if (state.ticking) return Error{ErrorCode::ReentrantEntry, Stage::Enter, "feature host tick is reentrant"};
    state.ticking = true;
    struct TickGuard { bool& ticking; ~TickGuard() { ticking = false; } } guard{state.ticking};
    auto cleaned = state.resources.drain(context);
    if (!cleaned) return std::move(cleaned).error();
    const auto capabilities = state.capabilities.snapshot();
    if (state.scope.snapshot().closed) request_shutdown();
    std::map<std::string, State::Request> requests;
    bool shutting_down;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        requests = state.requests;
        shutting_down = state.shutting_down;
    }
    std::vector<FeatureSnapshot> published;
    bool completed = shutting_down;
    for (auto& entry : state.entries) {
        const auto request = requests.at(entry->spec.id);
        state.reconcile(*entry, request, capabilities, context);
        completed = completed && entry->phase == FeaturePhase::Disabled;
        published.push_back({entry->spec.id, request.enabled, entry->phase,
                             entry->failure, entry->resources.snapshot()});
    }
    if (completed) state.scope.close();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        state.published = std::move(published);
        state.completed = completed;
    }
    return {};
}
std::vector<FeatureSnapshot> FeatureHost::snapshot() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto result = state_->published;
    for (auto& entry : result) entry.desired_enabled = state_->requests.at(entry.id).enabled;
    return result;
}
bool FeatureHost::shutdown_completed() const noexcept {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->completed;
}
} // namespace monobridge
