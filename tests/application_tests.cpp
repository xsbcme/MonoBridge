#include <monobridge/application.hpp>
#include "counter_backend.hpp"

#include <future>
#include <iostream>
#include <stdexcept>

using namespace monobridge;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #condition); } while (false)
template <class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
void take(Result<void> result) { if (!result) throw std::runtime_error(result.error().message); }
template <class T> void code(const Result<T>& result, ErrorCode expected) {
    CHECK(!result && result.error().code == expected);
}
struct Probe {
    int starts = 0;
    int updates = 0;
    int cleanup_attempts = 0;
    int active_resources = 0;
    int cleanup_failures = 0;
    bool fail_start = false;
    bool fail_update = false;
};
class ProbeFeature final : public Feature {
public:
    explicit ProbeFeature(std::shared_ptr<Probe> probe) : probe_(std::move(probe)) {}
    Result<void> start(FeatureContext& context) override {
        ++probe_->starts;
        auto registered = context.resources.defer("probe restoration", [probe = probe_](const ExecutionContext&) -> Result<void> {
            ++probe->cleanup_attempts;
            if (probe->cleanup_failures > 0) {
                --probe->cleanup_failures;
                return Error{ErrorCode::BackendFailure, Stage::Close, "restoration temporarily unavailable"};
            }
            --probe->active_resources;
            return {};
        });
        if (!registered) return registered;
        ++probe_->active_resources;
        if (probe_->fail_start) return Error{ErrorCode::BackendFailure, Stage::Invoke, "activation failed"};
        return {};
    }
    Result<void> update(FeatureContext&) override {
        ++probe_->updates;
        if (probe_->fail_update) throw std::runtime_error("update failed");
        return {};
    }
private:
    std::shared_ptr<Probe> probe_;
};
struct Fixture {
    std::shared_ptr<counter_sample::State> backend = std::make_shared<counter_sample::State>();
    Runtime runtime = take(Runtime::connect(counter_sample::backend(backend)));
    Scope session = take(runtime.create_scope());
    Lane lane = take(runtime.create_lane("main"));
    CapabilityRegistry capabilities;
    ResourceLedger ledger{runtime, lane};
    std::unique_ptr<FeatureHost> host = take(FeatureHost::create(runtime, session, lane, capabilities, ledger));
    std::shared_ptr<Probe> add(std::string id, std::vector<std::string> requirements = {}) {
        auto probe = std::make_shared<Probe>();
        take(host->add({std::move(id), std::move(requirements), {}}, std::make_unique<ProbeFeature>(probe)));
        return probe;
    }
    void tick() { auto context = take(runtime.enter(lane)); take(host->tick(context)); }
    FeatureSnapshot status(const std::string& id) {
        for (auto entry : host->snapshot()) if (entry.id == id) return entry;
        throw std::runtime_error("missing feature");
    }
    void shutdown() {
        host->request_shutdown();
        for (int n = 0; n < 10 && !host->shutdown_completed(); ++n) tick();
        CHECK(host->shutdown_completed());
        CHECK(ledger.pending_owners() == 0);
    }
};
void capability_gated_activation() {
    Fixture f;
    auto probe = f.add("feature", {"player.read"});
    take(f.host->request_enabled("feature", true));
    f.tick(); CHECK(probe->starts == 0 && f.status("feature").phase == FeaturePhase::Blocked);
    take(f.capabilities.publish("player.read", true));
    f.tick(); CHECK(probe->starts == 1 && probe->updates == 1);
    CHECK(f.status("feature").phase == FeaturePhase::Running);
    take(f.host->request_enabled("feature", false));
    f.tick(); CHECK(f.status("feature").phase == FeaturePhase::Stopping);
    f.tick(); CHECK(probe->active_resources == 0 && probe->cleanup_attempts == 1);
    CHECK(f.status("feature").phase == FeaturePhase::Disabled);
    f.shutdown();
}
void affected_capability_restarts() {
    Fixture f;
    auto a = f.add("a", {"a.read"}); auto b = f.add("b", {"b.read"});
    take(f.capabilities.publish("a.read", true)); take(f.capabilities.publish("b.read", true));
    take(f.host->request_enabled("a", true)); take(f.host->request_enabled("b", true));
    f.tick();
    take(f.capabilities.publish("a.read", true));
    f.tick(); CHECK(f.status("a").phase == FeaturePhase::Stopping && b->starts == 1);
    f.tick(); CHECK(a->starts == 2 && a->active_resources == 1 && b->starts == 1);
    take(f.capabilities.publish("a.read", false, "member missing"));
    f.tick(); f.tick();
    CHECK(f.status("a").phase == FeaturePhase::Blocked && f.status("a").desired_enabled);
    CHECK(a->active_resources == 0 && b->active_resources == 1);
    take(f.capabilities.publish("a.read", true)); f.tick(); CHECK(a->starts == 3);
    f.shutdown();
}
void startup_rollback_and_retry() {
    Fixture f; auto probe = f.add("a"); probe->fail_start = true;
    take(f.host->request_enabled("a", true));
    f.tick(); CHECK(probe->active_resources == 1);
    f.tick(); CHECK(probe->active_resources == 0 && f.status("a").phase == FeaturePhase::Failed);
    f.tick(); CHECK(probe->starts == 1 && f.status("a").desired_enabled);
    probe->fail_start = false;
    take(f.host->request_enabled("a", true)); f.tick(); CHECK(probe->starts == 2);
    f.shutdown();
}
void failed_feature_isolation() {
    Fixture f; auto a = f.add("a"); auto b = f.add("b"); a->fail_update = true;
    take(f.host->request_enabled("a", true)); take(f.host->request_enabled("b", true));
    f.tick(); f.tick();
    CHECK(f.status("a").phase == FeaturePhase::Failed && a->active_resources == 0);
    CHECK(f.status("b").phase == FeaturePhase::Running && b->updates == 2);
    f.shutdown();
}
void retryable_cleanup() {
    Fixture f; auto a = f.add("a"); auto b = f.add("b"); a->cleanup_failures = 2;
    take(f.host->request_enabled("a", true)); take(f.host->request_enabled("b", true)); f.tick();
    take(f.host->request_enabled("a", false)); f.tick(); f.tick();
    CHECK(f.status("a").phase == FeaturePhase::Stopping);
    CHECK(f.status("a").resources.last_error && a->active_resources == 1 && b->updates == 3);
    take(f.host->request_enabled("a", true)); f.tick();
    CHECK(a->starts == 1 && a->cleanup_attempts == 2);
    f.tick(); CHECK(a->starts == 2 && a->active_resources == 1);
    f.shutdown();
}
void cleanup_survives_feature_destruction() {
    Fixture f; auto probe = f.add("a");
    take(f.host->request_enabled("a", true)); f.tick();
    f.host.reset(); CHECK(probe->active_resources == 1 && f.ledger.pending_owners() == 1);
    auto context = take(f.runtime.enter(f.lane));
    CHECK(take(f.ledger.drain(context)).completed_actions == 1);
    CHECK(probe->active_resources == 0 && f.ledger.pending_owners() == 0);
}
void lifo_failure_and_owner_isolation() {
    Fixture f; std::vector<int> order; bool fail = true;
    auto a = f.ledger.create(); auto b = f.ledger.create();
    take(a.defer("first", [&](const ExecutionContext&) -> Result<void> { order.push_back(1); return {}; }));
    take(a.defer("second", [&](const ExecutionContext&) -> Result<void> {
        if (fail) return Error{ErrorCode::BackendFailure, Stage::Close, "retry"};
        order.push_back(2); return {};
    }));
    take(b.defer("other", [&](const ExecutionContext&) -> Result<void> { order.push_back(3); return {}; }));
    a.close(); b.close();
    auto context = take(f.runtime.enter(f.lane));
    auto first = take(f.ledger.drain(context));
    CHECK(first.failed_actions == 1 && first.completed_actions == 1 && order == std::vector<int>{3});
    CHECK(a.snapshot().remaining == 2 && a.snapshot().last_error->target == "second");
    code(a.defer("late", [](const ExecutionContext&) -> Result<void> { return {}; }), ErrorCode::ScopeClosed);
    fail = false; take(f.ledger.drain(context));
    CHECK(order == std::vector<int>({3, 2, 1}) && a.snapshot().completed());
}
void cleanup_exceptions_and_fair_budget() {
    Fixture f; bool throws = true; std::vector<int> order;
    auto first = f.ledger.create(); auto second = f.ledger.create();
    for (int n = 0; n < 3; ++n)
        take(first.defer("first", [&](const ExecutionContext&) -> Result<void> {
            if (throws) throw std::runtime_error("cleanup threw");
            order.push_back(1); return {};
        }));
    take(second.defer("second", [&](const ExecutionContext&) -> Result<void> { order.push_back(2); return {}; }));
    first.close(); second.close();
    auto context = take(f.runtime.enter(f.lane));
    CHECK(take(f.ledger.drain(context, 1)).failed_actions == 1);
    CHECK(!first.snapshot().running && first.snapshot().remaining == 3);
    throws = false;
    take(f.ledger.drain(context, 1)); CHECK(order == std::vector<int>{2});
    take(f.ledger.drain(context, 1)); CHECK(order == std::vector<int>({2, 1}));
    take(f.ledger.drain(context)); CHECK(first.snapshot().completed() && f.ledger.pending_owners() == 0);
}
void cleanup_waits_for_active_operations() {
    Fixture f;
    auto operations = take(f.runtime.create_scope());
    auto resources = f.ledger.create(operations.view());
    bool cleaned = false;
    take(resources.defer("active", [&](const ExecutionContext&) -> Result<void> { cleaned = true; return {}; }));
    std::promise<void> entered, release;
    auto entered_future = entered.get_future(); auto released = release.get_future().share();
    f.backend->on_invoke = [&] { entered.set_value(); released.wait(); };
    auto worker = std::async(std::launch::async, [&] {
        auto lane = take(f.runtime.create_lane("worker"));
        auto method = take(f.runtime.bind<std::int32_t()>(f.session, lane, counter_sample::name("Read")));
        auto context = take(f.runtime.enter(lane));
        return take(f.runtime.invoke_in(context, operations, method));
    });
    const bool started = entered_future.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    operations.close(); resources.close();
    auto context = take(f.runtime.enter(f.lane));
    auto progress = take(f.ledger.drain(context));
    const bool waited = !cleaned && progress.completed_actions == 0;
    release.set_value(); worker.get();
    take(f.ledger.drain(context)); CHECK(started && waited && cleaned);
}
void context_and_request_contracts() {
    Fixture f; auto probe = f.add("a");
    code(f.host->request_enabled("missing", true), ErrorCode::InvalidArgument);
    code(f.host->add({"a", {}, {}}, std::make_unique<ProbeFeature>(probe)), ErrorCode::InvalidArgument);
    auto request = std::async(std::launch::async, [&] { return f.host->request_enabled("a", true); });
    take(request.get()); CHECK(f.status("a").desired_enabled);
    auto other = take(f.runtime.create_lane("other"));
    {
        auto context = take(f.runtime.enter(other));
        code(f.host->tick(context), ErrorCode::InvalidArgument);
        code(f.ledger.drain(context), ErrorCode::InvalidArgument);
        CHECK(probe->starts == 0);
    }
    f.tick(); f.shutdown();
    code(f.host->request_enabled("a", true), ErrorCode::NotRunning);
}
class TaskFeature final : public Feature {
public:
    TaskFeature(Runtime& runtime, Method<std::int32_t()> method, std::optional<Task<std::int32_t>>& task)
        : runtime_(runtime), method_(std::move(method)), task_(task) {}
    Result<void> start(FeatureContext& context) override {
        auto result = runtime_.submit_in(context.operations, method_);
        if (!result) return std::move(result).error();
        task_ = std::move(result).value(); return {};
    }
private:
    Runtime& runtime_;
    Method<std::int32_t()> method_;
    std::optional<Task<std::int32_t>>& task_;
};
void feature_task_isolation() {
    Fixture f;
    auto method = take(f.runtime.bind<std::int32_t()>(f.session, f.lane, counter_sample::name("Read")));
    std::optional<Task<std::int32_t>> a, b;
    take(f.host->add({"a", {}, {}}, std::make_unique<TaskFeature>(f.runtime, method, a)));
    take(f.host->add({"b", {}, {}}, std::make_unique<TaskFeature>(f.runtime, method, b)));
    take(f.host->request_enabled("a", true)); take(f.host->request_enabled("b", true)); f.tick();
    take(f.host->request_enabled("a", false)); f.tick();
    CHECK(a->status() == TaskStatus::Cancelled && b->status() == TaskStatus::Pending);
    CHECK(take(f.runtime.pump(f.lane)).executed == 1 && b->poll()->has_value());
    f.tick(); f.shutdown();
}
int main() {
    const std::pair<const char*, void(*)()> tests[] = {
        {"capability_gated_activation", capability_gated_activation},
        {"affected_capability_restarts", affected_capability_restarts},
        {"startup_rollback_and_retry", startup_rollback_and_retry},
        {"failed_feature_isolation", failed_feature_isolation}, {"retryable_cleanup", retryable_cleanup},
        {"cleanup_survives_feature_destruction", cleanup_survives_feature_destruction},
        {"lifo_failure_and_owner_isolation", lifo_failure_and_owner_isolation},
        {"cleanup_exceptions_and_fair_budget", cleanup_exceptions_and_fair_budget},
        {"cleanup_waits_for_active_operations", cleanup_waits_for_active_operations},
        {"context_and_request_contracts", context_and_request_contracts},
        {"feature_task_isolation", feature_task_isolation}
    };
    int failures = 0;
    for (const auto& test : tests) {
        try { test.second(); std::cout << "PASS " << test.first << '\n'; }
        catch (const std::exception& exception) { ++failures; std::cerr << "FAIL " << test.first << " - " << exception.what() << '\n'; }
    }
    std::cout << "application_contracts=" << std::size(tests) << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
