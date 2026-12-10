#include <monobridge/hooks.hpp>

#include "counter_backend.hpp"

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace monobridge;
#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("check failed at line " + std::to_string(__LINE__) + ": " #condition); } while (false)
template <class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}

struct FakeHooks final : HookProvider {
    std::int64_t next_hook = 1;
    int removes = 0;
    int closes = 0;
    int shutdown_closes = 0;
    int fail_remove = 0;
    int pending_remove = 0;
    int fail_close = 0;
    int pending_close = 0;
    int pending_shutdown_close = 0;
    bool capability = true;
    int creates = 0;
    std::function<void()> on_create;
    std::function<void()> on_remove;
    std::function<void()> on_shutdown_close;

    Result<std::int32_t> capabilities(const ExecutionContext&) override {
        return capability ? 1 : 0;
    }
    Result<std::int64_t> create_session(const ExecutionContext&) override { ++creates; if(on_create) on_create(); return 41; }
    Result<std::int64_t> install(const ExecutionContext&, std::int64_t session,
        const std::string& target, const std::string& replacement) override {
        if (session != 41 || target.empty() || replacement.empty())
            return Error{ErrorCode::InvalidArgument, Stage::Invoke, "bad hook request"};
        return next_hook++;
    }
    Result<bool> remove(const ExecutionContext&, std::int64_t, std::int64_t) override {
        ++removes;
        if (on_remove) on_remove();
        if (fail_remove) { --fail_remove; return Error{ErrorCode::BackendFailure, Stage::Close, "remove failed"}; }
        if (pending_remove) { --pending_remove; return false; }
        return true;
    }
    Result<bool> close_session(const ExecutionContext&, std::int64_t) override {
        ++closes;
        if (fail_close) { --fail_close; return Error{ErrorCode::BackendFailure, Stage::Close, "close failed"}; }
        if (pending_close) { --pending_close; return false; }
        return true;
    }
    Result<bool> close_session_for_shutdown(ShutdownContext&, std::int64_t) override {
        ++shutdown_closes;
        if (on_shutdown_close) on_shutdown_close();
        if (pending_shutdown_close) { --pending_shutdown_close; return false; }
        return true;
    }
};

struct Fixture {
    std::shared_ptr<counter_sample::State> backend_state = std::make_shared<counter_sample::State>();
    Runtime runtime = take(Runtime::connect(counter_sample::backend(backend_state)));
    Scope scope = take(runtime.create_scope());
    Lane lane = take(runtime.create_lane("hooks-test"));
    ExecutionContext enter() { return take(runtime.enter(lane)); }
};

struct BridgeToken final : MethodToken { MethodSpec spec; explicit BridgeToken(MethodSpec value) : spec(std::move(value)) {} };
struct BridgeBackend final : Backend {
    std::vector<MethodSpec> bindings;
    int disconnections = 0;
    Result<void> connect() override { return {}; }
    Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec& spec) override {
        bindings.push_back(spec);
        return std::shared_ptr<const MethodToken>(std::make_shared<BridgeToken>(spec));
    }
    Result<Value> invoke(const MethodToken& token, const std::vector<Value>& args) override {
        const auto& spec = static_cast<const BridgeToken&>(token).spec;
        if (spec.name.name == "Capabilities") return Value(std::int32_t{1});
        if (spec.name.name == "CreateSession") return Value(std::int64_t{77});
        if (spec.name.name == "Install") return Value(std::int64_t{88});
        if ((spec.name.name == "Remove" && args.size() == 2) ||
            (spec.name.name == "CloseSession" && args.size() == 1)) return Value(true);
        return Error{ErrorCode::SignatureMismatch, Stage::Invoke, "unexpected Bridge call"};
    }
    Result<Value> invoke_instance(const MethodToken&, const ObjectToken&, const std::vector<Value>&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "instance calls not used"};
    }
    Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec&) override {
        return Error{ErrorCode::UnsupportedValueType, Stage::Bind, "fields not used"};
    }
    Result<Value> read_field(const FieldToken&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "fields not used"}; }
    Result<Value> read_field_instance(const FieldToken&, const ObjectToken&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "fields not used"}; }
    Result<void> write_field(const FieldToken&, const Value&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "fields not used"}; }
    Result<void> write_field_instance(const FieldToken&, const ObjectToken&, const Value&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Invoke, "fields not used"}; }
    Result<ObjectRef> retain_object(const Value&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Object, "objects not used"}; }
    Result<WeakRef> make_weak(const ObjectRef&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Object, "objects not used"}; }
    Result<ObjectRef> promote_weak(const WeakRef&) override { return Error{ErrorCode::UnsupportedValueType, Stage::Object, "objects not used"}; }
    void disconnect() override { ++disconnections; }
};

void install_remove_are_idempotent() {
    Fixture f;
    auto provider = std::make_shared<FakeHooks>();
    {
        auto context = f.enter();
        auto session = take(HookSession::open(f.runtime, context, provider));
        auto hook = take(session.install(context, "approved.target", "approved.replacement"));
        CHECK(hook.id() == 1);
        CHECK(take(hook.remove(context)));
        CHECK(take(hook.remove(context)));
        CHECK(provider->removes == 1);
        CHECK(take(session.remove(context, hook.id())));
        CHECK(take(session.close(context)));
        CHECK(take(session.close(context)));
    }
    CHECK(provider->closes == 1);
    CHECK(f.runtime.stop().completed());
}

void failures_remain_retryable() {
    Fixture f;
    auto provider = std::make_shared<FakeHooks>();
    {
        auto context = f.enter();
        auto session = take(HookSession::open(f.runtime, context, provider));
        auto hook = take(session.install(context, "target", "replacement"));
        provider->fail_remove = 1;
        CHECK(!hook.remove(context));
        CHECK(take(hook.remove(context)));
        provider->fail_close = 1;
        CHECK(!session.close(context));
        CHECK(take(session.close(context)));
    }
    CHECK(f.runtime.stop().completed());
}

void pending_remove_and_close_preserve_state() {
    Fixture f;
    auto provider = std::make_shared<FakeHooks>();
    {
        auto context = f.enter();
        auto session = take(HookSession::open(f.runtime, context, provider));
        auto hook = take(session.install(context, "target", "replacement"));
        provider->pending_remove = 1;
        CHECK(!take(session.close(context)));
        CHECK(take(session.close(context)));
        CHECK(hook.id() > 0);
    }
    CHECK(f.runtime.stop().completed());
}

void dropped_wrapper_is_cleaned_before_disconnect_and_retried() {
    Fixture f;
    auto provider = std::make_shared<FakeHooks>();
    provider->pending_shutdown_close = 1;
    provider->on_shutdown_close = [&] { CHECK(f.backend_state->disconnections == 0); };
    {
        auto context = f.enter();
        auto session = take(HookSession::open(f.runtime, context, provider));
        take(session.install(context, "target", "replacement"));
    }
    auto failed = f.runtime.stop();
    CHECK(!failed.completed());
    CHECK(f.runtime.snapshot().phase == RuntimePhase::CleanupFailed);
    CHECK(f.backend_state->disconnections == 0);
    provider->on_shutdown_close = {};
    CHECK(f.runtime.stop().completed());
    CHECK(provider->shutdown_closes == 2);
    CHECK(f.backend_state->disconnections == 1);
}

void stop_from_provider_does_not_reenter_cleanup() {
    Fixture f;
    auto provider = std::make_shared<FakeHooks>();
    {
        auto context = f.enter();
        auto session = take(HookSession::open(f.runtime, context, provider));
        provider->on_remove = [&] { CHECK(!f.runtime.stop().completed()); };
        auto hook = take(session.install(context, "target", "replacement"));
        CHECK(take(hook.remove(context)));
    }
    provider->on_remove = {};
    CHECK(f.runtime.snapshot().phase == RuntimePhase::Stopped);
    CHECK(provider->shutdown_closes == 1);
}

void installs_are_rejected_after_stop_begins() {
    Fixture f;
    auto provider = std::make_shared<FakeHooks>();
    {
        auto context = f.enter();
        auto session = take(HookSession::open(f.runtime, context, provider));
        CHECK(!f.runtime.stop().completed()); // The entered context is still draining.
        auto rejected = session.install(context, "target", "replacement");
        CHECK(!rejected);
        CHECK(rejected.error().code == ErrorCode::NotRunning);
    }
    CHECK(f.runtime.snapshot().phase == RuntimePhase::Stopped);
}

void managed_factory_binds_the_exact_bridge_contract() {
    auto backend = std::make_unique<BridgeBackend>();
    auto* inspect = backend.get();
    Runtime runtime = take(Runtime::connect(std::move(backend)));
    auto scope = take(runtime.create_scope());
    auto lane = take(runtime.create_lane("managed-hooks"));
    {
        auto context = take(runtime.enter(lane));
        auto session = take(HookSession::create_managed(runtime, scope, lane, context));
        CHECK(session.id() == 77);
        CHECK(inspect->bindings.size() == 5);
        const std::vector<std::string> names = {
            "Capabilities", "CreateSession", "Install", "Remove", "CloseSession"};
        for (std::size_t i = 0; i < names.size(); ++i) {
            const auto& spec = inspect->bindings[i];
            CHECK(spec.name.owner.assembly == "MonoBridge.Hooks");
            CHECK(spec.name.owner.name_space == "MonoBridge.Hooks");
            CHECK(spec.name.owner.name == "Bridge");
            CHECK(spec.name.name == names[i]);
            CHECK(spec.kind == MethodKind::Static);
        }
        auto hook = take(session.install(context, "approved-target", "approved-replacement"));
        CHECK(hook.id() == 88);
        CHECK(take(session.close(context)));
    }
    CHECK(runtime.stop().completed());
}


void foreign_runtime_open_is_rejected_before_provider() {
    Fixture a,b; auto provider=std::make_shared<FakeHooks>(); auto context=b.enter();
    auto opened=HookSession::open(a.runtime,context,provider);
    CHECK(!opened && opened.error().code==ErrorCode::WrongRuntime);
    CHECK(provider->creates==0); CHECK(a.runtime.snapshot().active_operations==0);
}
void foreign_operations_and_lane_are_rejected() {
    Fixture a,b; auto provider=std::make_shared<FakeHooks>(); auto ca=a.enter(), cb=b.enter();
    auto session=take(HookSession::open(a.runtime,ca,provider)); auto hook=take(session.install(ca,"t","r"));
    auto install=session.install(cb,"t","r"); CHECK(!install && install.error().code==ErrorCode::WrongRuntime);
    auto remove=hook.remove(cb); CHECK(!remove && remove.error().code==ErrorCode::WrongRuntime);
    auto close=session.close(cb); CHECK(!close && close.error().code==ErrorCode::WrongRuntime);
    auto lane=take(a.runtime.create_lane("other")); auto other=take(a.runtime.enter(lane));
    auto wrong_lane=session.close(other); CHECK(!wrong_lane && wrong_lane.error().code==ErrorCode::InvalidArgument);
    CHECK(provider->closes==0 && provider->removes==0);
    CHECK(take(session.install(ca,"another","replacement")).id()>0); CHECK(take(session.close(ca)));
}
void stop_during_create_retains_cleanup_owner() {
    Fixture f; auto provider=std::make_shared<FakeHooks>();
    provider->on_create=[&]{CHECK(!f.runtime.stop().completed());};
    {
        auto context=f.enter(); auto result=HookSession::open(f.runtime,context,provider);
        CHECK(!result && result.error().code==ErrorCode::NotRunning);
        CHECK(provider->creates==1 && provider->shutdown_closes==0);
    }
    CHECK(provider->shutdown_closes==1); CHECK(f.runtime.snapshot().phase==RuntimePhase::Stopped);
}
void provider_exception_does_not_leave_session_busy() {
    Fixture f; auto provider=std::make_shared<FakeHooks>(); auto context=f.enter();
    auto session=take(HookSession::open(f.runtime,context,provider)); auto hook=take(session.install(context,"t","r"));
    provider->on_remove=[]{throw std::runtime_error("remove callback failed");};
    auto failure=session.close(context); CHECK(!failure && failure.error().code==ErrorCode::BackendFailure);
    provider->on_remove={}; CHECK(take(session.close(context))); CHECK(provider->removes==2);
}
void ticket_retries_provider_after_wrapper_destruction() {
    auto fixture=std::make_unique<Fixture>(); auto provider=std::make_shared<FakeHooks>(); provider->pending_shutdown_close=2;
    {auto context=fixture->enter(); auto session=take(HookSession::open(fixture->runtime,context,provider));}
    auto ticket=fixture->runtime.stop(); CHECK(!ticket.completed()); fixture.reset();
    CHECK(provider->shutdown_closes==2); ticket.retry(); CHECK(ticket.completed()); CHECK(provider->shutdown_closes==3);
}
int main() {
    const std::vector<std::pair<const char*, void(*)()>> tests = {
        {"foreign_runtime_open_is_rejected_before_provider", foreign_runtime_open_is_rejected_before_provider},
        {"foreign_operations_and_lane_are_rejected", foreign_operations_and_lane_are_rejected},
        {"stop_during_create_retains_cleanup_owner", stop_during_create_retains_cleanup_owner},
        {"provider_exception_does_not_leave_session_busy", provider_exception_does_not_leave_session_busy},
        {"ticket_retries_provider_after_wrapper_destruction", ticket_retries_provider_after_wrapper_destruction},

        {"install_remove_are_idempotent", install_remove_are_idempotent},
        {"failures_remain_retryable", failures_remain_retryable},
        {"pending_remove_and_close_preserve_state", pending_remove_and_close_preserve_state},
        {"dropped_wrapper_is_cleaned_before_disconnect_and_retried", dropped_wrapper_is_cleaned_before_disconnect_and_retried},
        {"stop_from_provider_does_not_reenter_cleanup", stop_from_provider_does_not_reenter_cleanup},
        {"installs_are_rejected_after_stop_begins", installs_are_rejected_after_stop_begins},
        {"managed_factory_binds_the_exact_bridge_contract", managed_factory_binds_the_exact_bridge_contract},
    };
    for (const auto& test : tests) {
        try { test.second(); }
        catch (const std::exception& e) { std::cerr << test.first << ": " << e.what() << '\n'; return 1; }
    }
    std::cout << "hook_contract_cases=" << tests.size() << " failures=0\n";
    return 0;
}
