// Exercises the production provider with a fake resource implementation.
// Deliberately does not link NativeMethodHook.cpp or modify executable memory.
#include <monobridge/hooks/NativeHookProvider.hpp>
#include <monobridge/hooks/HookDiagnostics.hpp>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <condition_variable>
#include <thread>
using namespace monobridge;
using namespace monobridge::hooks;
#define CHECK(x) do { if(!(x)) throw std::runtime_error("line "+std::to_string(__LINE__)+": " #x); }while(false)
template<class T> T take(Result<T> r) { if(!r) throw std::runtime_error(r.error().message);return std::move(r).value(); }
struct Driver {
    int created=0,installed=0,removed=0,active=0,abandoned=0;
    bool throw_install=false,throw_remove=false,fail_install=false;
    std::map<int,int> failures;
    std::function<void()> on_install,on_remove;
} driver;
namespace monobridge::hooks {
struct NativeHookState { bool active=false; int id=0; NativeHookResult result; };
NativeMethodHook::NativeMethodHook() noexcept:state_(std::make_unique<NativeHookState>()){state_->id=++driver.created;}
NativeMethodHook::~NativeMethodHook(){if(state_ && state_->active) ++driver.abandoned;}
bool NativeMethodHook::installed() const noexcept{return state_ && state_->active;}
const NativeHookResult& NativeMethodHook::last_result() const noexcept{return state_->result;}
NativeHookResult NativeMethodHook::install(const NativeHookRequest&) {
    ++driver.installed;
    if(driver.fail_install) {NativeHookResult r;r.status=NativeHookStatus::failed;return r;}
    state_->active=true;++driver.active;
    if(driver.on_install) driver.on_install();
    if(driver.throw_install) throw std::runtime_error("failure after resource acquisition");
    NativeHookResult r;r.status=NativeHookStatus::ok;return r;
}
NativeHookResult NativeMethodHook::remove() {
    ++driver.removed;if(driver.on_remove) driver.on_remove();
    if(driver.throw_remove) throw std::runtime_error("remove threw");
    NativeHookResult r;
    if(driver.failures[state_->id]>0){--driver.failures[state_->id];r.status=NativeHookStatus::restore_failed;return r;}
    if(!state_->active){r.status=NativeHookStatus::not_installed;return r;}
    state_->active=false;--driver.active;r.status=NativeHookStatus::ok;return r;
}
const char* native_hook_status_text(NativeHookStatus) noexcept{return "fake-resource-status";}
}
void unknown_session_has_no_side_effect(){
    driver={};NativeHookProvider provider;ExecutionContext context;
    auto result=provider.install(context,999,"entry:1","entry:2");
    CHECK(!result && result.error().code==ErrorCode::NotRunning);CHECK(driver.installed==0 && driver.created==0);
}
void failed_close_preserves_resources_for_retry(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    take(provider.install(context,session,"entry:1","entry:2"));driver.failures[1]=2;
    CHECK(!provider.close_session(context,session));CHECK(provider.active_hook_count()==1 && driver.active==1 && driver.abandoned==0);
    CHECK(!provider.close_session(context,session));CHECK(provider.active_hook_count()==1 && driver.abandoned==0);
    CHECK(take(provider.close_session(context,session)));CHECK(provider.active_hook_count()==0 && driver.active==0 && driver.removed==3);
    CHECK(take(provider.close_session(context,session)));CHECK(driver.removed==3);
}
void mixed_close_only_retries_failed_resource(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    take(provider.install(context,session,"entry:1","entry:2"));take(provider.install(context,session,"entry:3","entry:4"));driver.failures[1]=1;
    CHECK(!provider.close_session(context,session));CHECK(provider.active_hook_count()==1 && driver.active==1 && driver.removed==2);
    CHECK(take(provider.close_session(context,session)));CHECK(driver.removed==3 && driver.active==0 && driver.abandoned==0);
}
void close_during_operation_remains_pending(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    bool pending=false;driver.on_install=[&]{auto r=provider.close_session(context,session);pending=r && !r.value();};
    take(provider.install(context,session,"entry:1","entry:2"));CHECK(pending && provider.active_hook_count()==1);
    auto rejected=provider.install(context,session,"entry:3","entry:4");CHECK(!rejected && rejected.error().code==ErrorCode::NotRunning);
    driver.on_install={};CHECK(take(provider.close_session(context,session)));CHECK(driver.active==0);
}
void remove_exception_keeps_owner_and_resets_busy(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    auto hook=take(provider.install(context,session,"entry:1","entry:2"));driver.throw_remove=true;
    bool threw=false;try{(void)provider.remove(context,session,hook);}catch(const std::exception&){threw=true;}
    CHECK(threw && provider.active_hook_count()==1 && driver.abandoned==0);driver.throw_remove=false;
    CHECK(take(provider.remove(context,session,hook)));CHECK(take(provider.close_session(context,session)));CHECK(driver.active==0);
}
void install_exception_keeps_acquired_resource(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));driver.throw_install=true;
    bool threw=false;try{(void)provider.install(context,session,"entry:1","entry:2");}catch(const std::exception&){threw=true;}
    CHECK(threw && provider.active_hook_count()==1 && driver.active==1 && driver.abandoned==0);driver.throw_install=false;
    CHECK(take(provider.close_session(context,session)));CHECK(driver.active==0 && driver.abandoned==0);
}
void failed_install_releases_empty_record(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));driver.fail_install=true;
    CHECK(!provider.install(context,session,"entry:1","entry:2"));CHECK(provider.active_hook_count()==0 && driver.active==0);
    driver.fail_install=false;CHECK(provider.install(context,session,"entry:1","entry:2"));CHECK(take(provider.close_session(context,session)));
}
void reentrant_close_never_reports_completion(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    auto hook=take(provider.install(context,session,"entry:1","entry:2"));bool pending=false;
    driver.on_remove=[&]{auto result=provider.close_session(context,session);pending=result && !result.value();};
    CHECK(take(provider.remove(context,session,hook)));CHECK(pending);driver.on_remove={};CHECK(take(provider.close_session(context,session)));
}
void diagnostic_exceptions_are_isolated(){
    struct Sink final:IHookDiagnosticSink{void write(const HookDiagnosticRecord&)override{throw std::runtime_error("diagnostic failure");}}sink;
    set_hook_diagnostic_sink(&sink);emit_hook_diagnostic(HookDiagnosticRecord{});set_hook_diagnostic_sink(nullptr);
}
void parallel_close_waits_for_resource_operation(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    std::mutex mutex;std::condition_variable cv;bool entered=false,finish=false,installed=false;
    driver.on_install=[&]{std::unique_lock<std::mutex> lock(mutex);entered=true;cv.notify_all();cv.wait(lock,[&]{return finish;});};
    std::thread worker([&]{installed=provider.install(context,session,"entry:1","entry:2").has_value();});
    {std::unique_lock<std::mutex> lock(mutex);cv.wait(lock,[&]{return entered;});}
    auto pending=provider.close_session(context,session);
    const auto count=provider.active_hook_count();
    {std::lock_guard<std::mutex> lock(mutex);finish=true;}cv.notify_all();worker.join();
    CHECK(pending && !pending.value() && count==1 && installed);
    driver.on_install={};CHECK(take(provider.close_session(context,session)));
    CHECK(driver.active==0 && driver.abandoned==0);
}
void batch_close_exception_keeps_only_remaining_owners(){
    driver={};NativeHookProvider provider;ExecutionContext context;auto session=take(provider.create_session(context));
    take(provider.install(context,session,"entry:1","entry:2"));take(provider.install(context,session,"entry:3","entry:4"));
    driver.on_remove=[]{if(driver.removed==2)throw std::runtime_error("second release interrupted");};
    bool threw=false;try{(void)provider.close_session(context,session);}catch(const std::exception&){threw=true;}
    CHECK(threw && provider.active_hook_count()==1 && driver.active==1 && driver.abandoned==0);
    driver.on_remove={};CHECK(take(provider.close_session(context,session)));
    CHECK(driver.removed==3 && driver.active==0 && driver.abandoned==0);
}
int main(){
    static_assert(!std::is_move_assignable_v<NativeMethodHook>);
    static_assert(!std::is_copy_constructible_v<NativeHookProvider>);
    static_assert(!std::is_copy_assignable_v<NativeHookProvider>);
    const std::pair<const char*,void(*)()> tests[]={
        {"unknown_session_has_no_side_effect",unknown_session_has_no_side_effect},
        {"failed_close_preserves_resources_for_retry",failed_close_preserves_resources_for_retry},
        {"mixed_close_only_retries_failed_resource",mixed_close_only_retries_failed_resource},
        {"close_during_operation_remains_pending",close_during_operation_remains_pending},
        {"remove_exception_keeps_owner_and_resets_busy",remove_exception_keeps_owner_and_resets_busy},
        {"install_exception_keeps_acquired_resource",install_exception_keeps_acquired_resource},
        {"failed_install_releases_empty_record",failed_install_releases_empty_record},
        {"reentrant_close_never_reports_completion",reentrant_close_never_reports_completion},
        {"diagnostic_exceptions_are_isolated",diagnostic_exceptions_are_isolated},
        {"parallel_close_waits_for_resource_operation",parallel_close_waits_for_resource_operation},
        {"batch_close_exception_keeps_only_remaining_owners",batch_close_exception_keeps_only_remaining_owners},
    };
    int passed=0;
    for(const auto& test:tests){try{test.second();++passed;std::cout<<"PASS "<<test.first<<'\n';}
    catch(const std::exception& e){std::cerr<<"FAIL "<<test.first<<": "<<e.what()<<'\n';return 1;}}
    std::cout<<"provider_lifecycle_cases="<<passed<<" failures=0\n";
}
