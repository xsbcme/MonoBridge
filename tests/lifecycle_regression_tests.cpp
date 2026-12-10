#include <monobridge/runtime.hpp>
#include <monobridge/AccessDiagnostics.hpp>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>

using namespace monobridge;
#define CHECK(x) do { if (!(x)) throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #x); } while(false)
template<class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
template<class T> void code(const Result<T>& result, ErrorCode expected) {
    CHECK(!result); CHECK(result.error().code == expected);
}
struct State {
    std::atomic<std::uint64_t> generation{1};
    int binds=0, calls=0, field_binds=0, reads=0, writes=0, disconnects=0;
    int disconnect_failures=0;
    bool corrupt=false, throw_access=false;
    Value stored=std::int32_t{19};
    std::function<void()> on_bind, on_field_bind, on_access, on_disconnect;
};
struct MethodData final : MethodToken { std::uint64_t epoch; explicit MethodData(std::uint64_t n):epoch(n){} };
struct FieldData final : FieldToken {};
struct CallbackBackend final : HookSafeAccessBackend {
    std::shared_ptr<State> state;
    explicit CallbackBackend(std::shared_ptr<State> value):state(std::move(value)){}
    Result<HookSafeFieldBinding> bind_field(const FieldSpec& spec) override {
        return HookSafeFieldBinding{state->generation.load(), spec.value_type, state.get(), std::make_shared<FieldData>()};
    }
    template<class T> Result<T> read() {
        ++state->reads;
        if(state->on_access) state->on_access();
        if(state->throw_access) throw std::runtime_error("access failure");
        return T{19};
    }
    Result<std::int32_t> read_i32(const HookSafeFieldBinding&,void*) override { return read<std::int32_t>(); }
    Result<std::int64_t> read_i64(const HookSafeFieldBinding&,void*) override { return read<std::int64_t>(); }
    Result<float> read_f32(const HookSafeFieldBinding&,void*) override { return read<float>(); }
    Result<double> read_f64(const HookSafeFieldBinding&,void*) override { return read<double>(); }
    Result<void> write_i32(const HookSafeFieldBinding&,void*,std::int32_t) override { ++state->writes; return {}; }
    Result<void> write_i64(const HookSafeFieldBinding&,void*,std::int64_t) override { ++state->writes; return {}; }
    Result<void> write_f32(const HookSafeFieldBinding&,void*,float) override { ++state->writes; return {}; }
    Result<void> write_f64(const HookSafeFieldBinding&,void*,double) override { ++state->writes; return {}; }
};
struct MockBackend final : Backend {
    std::shared_ptr<State> state;
    explicit MockBackend(std::shared_ptr<State> value):state(std::move(value)){}
    Result<void> connect() override { return {}; }
    void disconnect() override {
        ++state->disconnects;
        if(state->on_disconnect) state->on_disconnect();
        if(state->disconnect_failures>0) { --state->disconnect_failures; throw std::runtime_error("release failed"); }
    }
    std::uint64_t binding_generation() const noexcept override { return state->generation.load(); }
    bool stable_bindings() const noexcept override { return true; }
    Result<std::shared_ptr<const MethodToken>> bind(const MethodSpec&) override {
        ++state->binds; if(state->on_bind) state->on_bind();
        return std::shared_ptr<const MethodToken>(std::make_shared<MethodData>(state->generation.load()));
    }
    Result<Value> invoke(const MethodToken&,const std::vector<Value>&) override { ++state->calls; return Value(std::int32_t{19}); }
    Result<Value> invoke_instance(const MethodToken& token,const ObjectToken&,const std::vector<Value>& args) override { return invoke(token,args); }
    Result<std::shared_ptr<const FieldToken>> bind_field(const FieldSpec&) override {
        ++state->field_binds; if(state->on_field_bind) state->on_field_bind();
        return std::shared_ptr<const FieldToken>(std::make_shared<FieldData>());
    }
    Result<Value> read_field(const FieldToken&) override { ++state->reads; return state->stored; }
    Result<Value> read_field_instance(const FieldToken& token,const ObjectToken&) override { return read_field(token); }
    Result<void> write_field(const FieldToken&,const Value& value) override { ++state->writes; state->stored=state->corrupt?Value(std::int32_t{0}):value; return {}; }
    Result<void> write_field_instance(const FieldToken& token,const ObjectToken&,const Value& value) override { return write_field(token,value); }
    Result<ObjectRef> retain_object(const Value&) override { return Error{ErrorCode::UnsupportedValueType,Stage::Object,"unused"}; }
    Result<WeakRef> make_weak(const ObjectRef&) override { return Error{ErrorCode::UnsupportedValueType,Stage::Object,"unused"}; }
    Result<ObjectRef> promote_weak(const WeakRef&) override { return Error{ErrorCode::UnsupportedValueType,Stage::Object,"unused"}; }
    Result<std::shared_ptr<HookSafeAccessBackend>> hook_safe_backend() override { return std::shared_ptr<HookSafeAccessBackend>(std::make_shared<CallbackBackend>(state)); }
};
struct Fixture {
    std::shared_ptr<State> state=std::make_shared<State>();
    Runtime runtime=take(Runtime::connect(std::make_unique<MockBackend>(state)));
    Scope scope=take(runtime.create_scope());
    Lane lane=take(runtime.create_lane("regression"));
    MethodName method_name{{"OwnedFixture","Tests","Example"},"Read"};
    FieldSpec field_spec{{{"OwnedFixture","Tests","Example"},"Value"},ValueType::Int32,FieldKind::Static};
    auto bind() { return take(runtime.bind<std::int32_t()>(scope,lane,method_name)); }
    auto field() { return take(runtime.bind_field<std::int32_t>(scope,lane,field_spec.name,FieldKind::Static)); }
};
void direct_and_context_reject_stale() {
    Fixture f; auto method=f.bind(); auto context=take(f.runtime.enter(f.lane));
    CHECK(take(Runtime::invoke_context(context,method))==19); f.state->calls=0;
    ++f.state->generation;
    code(f.runtime.invoke(context,method),ErrorCode::BindingExpired);
    code(Runtime::invoke_context(context,method),ErrorCode::BindingExpired);
    CHECK(f.state->calls==0);
}
void queued_call_rechecks_at_execution() {
    Fixture f; auto method=f.bind(); auto task=take(f.runtime.submit(method)); ++f.state->generation;
    CHECK(take(f.runtime.pump(f.lane)).executed==1);
    CHECK(task.poll()); code(*task.poll(),ErrorCode::BindingExpired);
    CHECK(task.status()==TaskStatus::Failed); CHECK(f.state->calls==0);
}
void stale_field_has_no_side_effect() {
    Fixture f; auto field=f.field(); auto context=take(f.runtime.enter(f.lane)); ++f.state->generation;
    code(f.runtime.read_field(context,field),ErrorCode::BindingExpired);
    code(f.runtime.write_field(context,field,std::int32_t{4}),ErrorCode::BindingExpired);
    CHECK(f.state->reads==0 && f.state->writes==0);
}
void bind_retries_generation_change() {
    Fixture f; f.state->on_bind=[&]{ if(f.state->binds==1) ++f.state->generation; };
    auto method=f.bind(); CHECK(f.state->binds==2); auto context=take(f.runtime.enter(f.lane));
    CHECK(take(f.runtime.invoke(context,method))==19);
}
void field_bind_retries_generation_change() {
    Fixture f; f.state->on_field_bind=[&]{ if(f.state->field_binds==1) ++f.state->generation; };
    auto field=f.field(); CHECK(f.state->field_binds==2); auto context=take(f.runtime.enter(f.lane));
    CHECK(take(f.runtime.read_field(context,field))==19);
}
void unstable_bind_does_not_publish() {
    Fixture f; f.state->on_bind=[&]{ ++f.state->generation; };
    code(f.runtime.bind<std::int32_t()>(f.scope,f.lane,f.method_name),ErrorCode::BindingExpired);
    CHECK(f.state->binds==2); f.state->on_bind={};
    auto method=f.bind(); CHECK(f.state->binds==3);
    auto context=take(f.runtime.enter(f.lane)); CHECK(take(f.runtime.invoke(context,method))==19);
}
void shutdown_call_rechecks_generation() {
    Fixture f;
    struct Participant final : ShutdownParticipant {
        Method<std::int32_t()> method;
        bool release=false;
        explicit Participant(Method<std::int32_t()> value):method(std::move(value)){}
        Result<bool> shutdown(ShutdownContext& context) override {
            if(release) return true;
            auto result=context.invoke(method); if(!result) return result.error(); return true;
        }
    };
    auto participant=std::make_shared<Participant>(f.bind()); CHECK(f.runtime.register_shutdown_participant(participant));
    ++f.state->generation; auto ticket=f.runtime.stop();
    CHECK(ticket.snapshot().phase==RuntimePhase::CleanupFailed); CHECK(f.state->calls==0 && f.state->disconnects==0);
    participant->release=true; ticket.retry(); CHECK(ticket.completed()); CHECK(f.state->disconnects==1);
}
void retry_outlives_runtime_wrapper() {
    auto state=std::make_shared<State>(); state->disconnect_failures=2; ShutdownTicket ticket;
    { auto runtime=take(Runtime::connect(std::make_unique<MockBackend>(state))); ticket=runtime.stop(); CHECK(!ticket.completed()); }
    CHECK(state->disconnects==2); ticket.retry(); CHECK(ticket.completed()); CHECK(state->disconnects==3);
    ticket.retry(); CHECK(state->disconnects==3); ShutdownTicket{}.retry();
}
void parallel_ticket_retries_have_one_cleanup_owner() {
    Fixture f;f.state->disconnect_failures=1;auto ticket=f.runtime.stop();
    CHECK(ticket.snapshot().phase==RuntimePhase::CleanupFailed);
    std::mutex mutex;std::condition_variable cv;bool entered=false,finish=false;
    f.state->on_disconnect=[&]{std::unique_lock<std::mutex> lock(mutex);entered=true;cv.notify_all();cv.wait(lock,[&]{return finish;});};
    std::thread worker([&]{ticket.retry();});
    {std::unique_lock<std::mutex> lock(mutex);cv.wait(lock,[&]{return entered;});}
    ticket.retry();const bool releasing=ticket.snapshot().phase==RuntimePhase::Releasing && !ticket.completed();
    {std::lock_guard<std::mutex> lock(mutex);finish=true;}cv.notify_all();worker.join();
    CHECK(releasing && ticket.completed() && f.state->disconnects==2);
    ticket.retry();CHECK(f.state->disconnects==2);
}
void callback_stop_waits_for_admitted_access() {
    Fixture f; auto adapter=take(f.runtime.hook_safe_backend()); auto field=take(adapter->bind_field(f.field_spec));
    f.state->on_access=[&] { auto ticket=f.runtime.stop(); CHECK(!ticket.completed()); CHECK(f.runtime.snapshot().active_operations==1); };
    CHECK(take(adapter->read_i32(field,f.state.get()))==19);
    CHECK(f.runtime.snapshot().phase==RuntimePhase::Stopped); CHECK(f.state->disconnects==1);
    code(adapter->read_i32(field,f.state.get()),ErrorCode::NotRunning);
    code(adapter->bind_field(f.field_spec),ErrorCode::NotRunning); CHECK(f.state->reads==1);
}
void callback_parallel_drain_is_deterministic() {
    Fixture f; auto adapter=take(f.runtime.hook_safe_backend()); auto field=take(adapter->bind_field(f.field_spec));
    std::mutex mutex; std::condition_variable cv; bool entered=false,finish=false,ok=false;
    f.state->on_access=[&]{ std::unique_lock<std::mutex> lock(mutex); entered=true; cv.notify_all(); cv.wait(lock,[&]{return finish;}); };
    std::thread worker([&]{ ok=adapter->read_i32(field,f.state.get()).has_value(); });
    { std::unique_lock<std::mutex> lock(mutex); cv.wait(lock,[&]{return entered;}); }
    auto ticket=f.runtime.stop(); const bool pending=!ticket.completed() && f.state->disconnects==0;
    { std::lock_guard<std::mutex> lock(mutex); finish=true; } cv.notify_all(); worker.join();
    CHECK(pending); CHECK(ok); CHECK(ticket.completed()); CHECK(f.state->disconnects==1);
}
void retained_callback_rejects_destroyed_runtime() {
    std::shared_ptr<HookSafeAccessBackend> adapter; HookSafeFieldBinding field; auto state=std::make_shared<State>();
    { auto runtime=take(Runtime::connect(std::make_unique<MockBackend>(state))); adapter=take(runtime.hook_safe_backend());
      field=take(adapter->bind_field(FieldSpec{{{"OwnedFixture","Tests","Example"},"Value"},ValueType::Int32})); }
    code(adapter->read_i32(field,state.get()),ErrorCode::NotRunning); CHECK(state->reads==0 && state->disconnects==1);
}
void callback_rejects_foreign_modified_and_stale_fields() {
    Fixture a,b; auto first=take(a.runtime.hook_safe_backend()), second=take(b.runtime.hook_safe_backend());
    auto field=take(first->bind_field(a.field_spec));
    code(second->read_i32(field,a.state.get()),ErrorCode::WrongRuntime);
    auto tampered=field; tampered.native_field=nullptr;
    code(first->read_i32(tampered,a.state.get()),ErrorCode::InvalidArgument);
    ++a.state->generation; code(first->read_i32(field,a.state.get()),ErrorCode::BindingExpired);
    code(first->write_i32(field,a.state.get(),8),ErrorCode::BindingExpired);
    CHECK(a.state->reads==0 && a.state->writes==0 && b.state->reads==0);
}
void callback_exceptions_release_activity() {
    Fixture f; auto adapter=take(f.runtime.hook_safe_backend()); auto field=take(adapter->bind_field(f.field_spec));
    f.state->throw_access=true; code(adapter->read_i32(field,f.state.get()),ErrorCode::BackendFailure);
    CHECK(f.runtime.snapshot().active_operations==0); CHECK(f.runtime.stop().completed());
}
void all_callback_scalar_paths() {
    Fixture f; auto adapter=take(f.runtime.hook_safe_backend()); auto field=take(adapter->bind_field(f.field_spec));
    CHECK(take(adapter->read_i32(field,f.state.get()))==19); CHECK(adapter->write_i32(field,f.state.get(),3));
    f.field_spec.value_type=ValueType::Int64; field=take(adapter->bind_field(f.field_spec));
    CHECK(take(adapter->read_i64(field,f.state.get()))==19); CHECK(adapter->write_i64(field,f.state.get(),3));
    f.field_spec.value_type=ValueType::Float32; field=take(adapter->bind_field(f.field_spec));
    CHECK(take(adapter->read_f32(field,f.state.get()))==19); CHECK(adapter->write_f32(field,f.state.get(),3));
    f.field_spec.value_type=ValueType::Float64; field=take(adapter->bind_field(f.field_spec));
    CHECK(take(adapter->read_f64(field,f.state.get()))==19); CHECK(adapter->write_f64(field,f.state.get(),3));
    CHECK(f.state->reads==4 && f.state->writes==4);
    code(adapter->read_i32(field,f.state.get()),ErrorCode::SignatureMismatch);
    CHECK(f.state->reads==4);
}
void default_write_does_not_add_reads() {
    Fixture f; auto field=f.field(); auto context=take(f.runtime.enter(f.lane));
    CHECK(f.runtime.write_field(context,field,std::int32_t{8})); CHECK(f.state->reads==0 && f.state->writes==1);
    f.state->corrupt=true;
    code(f.runtime.write_field(context,field,std::int32_t{8},WritePolicy{}),ErrorCode::VerificationFailed);
    CHECK(f.state->reads==1 && f.state->writes==2);
}
void nan_and_float_edges_roundtrip() {
    for(auto value : {Value(std::numeric_limits<float>::quiet_NaN()),Value(std::numeric_limits<double>::quiet_NaN()),
                      Value(-0.0f),Value(std::numeric_limits<double>::infinity())}) {
        int writes=0; CHECK(apply_write_policy(WritePolicy{},value,[&]{return Result<Value>(value);},[&]{++writes;return Result<void>{};})); CHECK(writes==1);
    }
}
struct Object final : ObjectToken { int id; explicit Object(int n):id(n){} bool is_null() const override {return id==0;} };
void object_identity_is_explicit() {
    Value requested=ObjectRef(std::make_shared<Object>(7)), observed=ObjectRef(std::make_shared<Object>(7));
    auto read=[&]{return Result<Value>(observed);}; int writes=0; auto write=[&]{++writes; return Result<void>{};};
    code(apply_write_policy(WritePolicy{},requested,read,write),ErrorCode::CapabilityUnavailable);
    WritePolicy policy; policy.equivalent=[](const Value& a,const Value& b)->Result<bool>{
        return static_cast<const Object&>(*std::get<ObjectRef>(a).token()).id==static_cast<const Object&>(*std::get<ObjectRef>(b).token()).id;
    };
    CHECK(apply_write_policy(policy,requested,read,write)); CHECK(writes==2);
    observed=ObjectRef(std::make_shared<Object>(9)); code(apply_write_policy(policy,requested,read,write),ErrorCode::VerificationFailed);
}
void null_objects_are_equal() {
    Value value=ObjectRef(std::make_shared<Object>(0));
    CHECK(apply_write_policy(WritePolicy{},Value(ObjectRef{}),[&]{return Result<Value>(value);},[]{return Result<void>{};}));
}
void expected_old_mismatch_prevents_write() {
    WritePolicy policy; policy.check_expected_old=true; policy.expected_old=std::int32_t{1}; int writes=0;
    code(apply_write_policy(policy,Value(std::int32_t{3}),[]{return Result<Value>(Value(std::int32_t{2}));},[&]{++writes;return Result<void>{};}),ErrorCode::VerificationFailed);
    CHECK(writes==0);
}
void postwrite_failure_reports_commit() {
    int writes=0; auto result=apply_write_policy(WritePolicy{},Value(std::int32_t{3}),
        []{return Result<Value>(Error{ErrorCode::BackendFailure,Stage::Invoke,"read failed"});},[&]{++writes;return Result<void>{};});
    code(result,ErrorCode::BackendFailure); CHECK(writes==1); CHECK(result.error().message.find("write committed")!=std::string::npos);
}
void comparator_exceptions_are_results() {
    WritePolicy policy; policy.equivalent=[](const Value&,const Value&)->Result<bool>{throw std::runtime_error("compare failed");};
    auto result=apply_write_policy(policy,Value(std::int32_t{3}),[]{return Result<Value>(Value(std::int32_t{3}));},[]{return Result<void>{};});
    code(result,ErrorCode::BackendFailure); CHECK(result.error().message.find("write committed")!=std::string::npos);
}
void diagnostics_cannot_change_results() {
    struct Sink final : IAccessDiagnosticSink { void write(const AccessDiagnosticRecord&) override {throw std::runtime_error("sink failure");} } sink;
    set_access_diagnostic_sink(&sink);
    try { Fixture f; auto method=f.bind(); auto context=take(f.runtime.enter(f.lane)); CHECK(take(f.runtime.invoke(context,method))==19); }
    catch(...) {set_access_diagnostic_sink(nullptr);throw;}
    set_access_diagnostic_sink(nullptr);
}
int main() {
    const std::pair<const char*,void(*)()> tests[]={
        {"direct_and_context_reject_stale",direct_and_context_reject_stale},
        {"queued_call_rechecks_at_execution",queued_call_rechecks_at_execution},
        {"stale_field_has_no_side_effect",stale_field_has_no_side_effect},
        {"bind_retries_generation_change",bind_retries_generation_change},
        {"field_bind_retries_generation_change",field_bind_retries_generation_change},
        {"unstable_bind_does_not_publish",unstable_bind_does_not_publish},
        {"shutdown_call_rechecks_generation",shutdown_call_rechecks_generation},
        {"retry_outlives_runtime_wrapper",retry_outlives_runtime_wrapper},
        {"parallel_ticket_retries_have_one_cleanup_owner",parallel_ticket_retries_have_one_cleanup_owner},
        {"callback_stop_waits_for_admitted_access",callback_stop_waits_for_admitted_access},
        {"callback_parallel_drain_is_deterministic",callback_parallel_drain_is_deterministic},
        {"retained_callback_rejects_destroyed_runtime",retained_callback_rejects_destroyed_runtime},
        {"callback_rejects_foreign_modified_and_stale_fields",callback_rejects_foreign_modified_and_stale_fields},
        {"callback_exceptions_release_activity",callback_exceptions_release_activity},
        {"all_callback_scalar_paths",all_callback_scalar_paths},
        {"default_write_does_not_add_reads",default_write_does_not_add_reads},
        {"nan_and_float_edges_roundtrip",nan_and_float_edges_roundtrip},
        {"object_identity_is_explicit",object_identity_is_explicit},
        {"null_objects_are_equal",null_objects_are_equal},
        {"expected_old_mismatch_prevents_write",expected_old_mismatch_prevents_write},
        {"postwrite_failure_reports_commit",postwrite_failure_reports_commit},
        {"comparator_exceptions_are_results",comparator_exceptions_are_results},
        {"diagnostics_cannot_change_results",diagnostics_cannot_change_results},
    };
    int passed=0;
    for(const auto& test:tests) { try {test.second();++passed;std::cout<<"PASS "<<test.first<<'\n';}
        catch(const std::exception& e){std::cerr<<"FAIL "<<test.first<<": "<<e.what()<<'\n';return 1;} }
    std::cout<<"lifecycle_regressions="<<passed<<" failures=0\n";
}
