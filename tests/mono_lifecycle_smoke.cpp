// Starts an isolated Mono domain and loads only the owned fixture. No remote
// process, method interception or platform code modification is involved.
#include <Windows.h>
#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace monobridge;
namespace {
int checks = 0;
void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
    ++checks;
}
template<class T> T take(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
template<class T> T symbol(HMODULE module, const char* name) {
    auto address = GetProcAddress(module, name);
    if (!address) throw std::runtime_error(name);
    return reinterpret_cast<T>(address);
}
}
int main(int argc, char** argv) {
    if (argc != 5) return 2;
    HMODULE module = LoadLibraryExA(argv[1], nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) return 3;
    void* domain = nullptr;
    std::uint32_t host_root = 0;
    void (*cleanup)(void*) = nullptr;
    void (*free_root)(std::uint32_t) = nullptr;
    try {
        const auto set_dirs = symbol<void(*)(const char*,const char*)>(module,"mono_set_dirs");
        const auto set_paths = symbol<void(*)(const char*)>(module,"mono_set_assemblies_path");
        const auto parse = symbol<void(*)(const char*)>(module,"mono_config_parse");
        const auto init = symbol<void*(*)(const char*,const char*)>(module,"mono_jit_init_version");
        cleanup = symbol<void(*)(void*)>(module,"mono_jit_cleanup");
        const auto open = symbol<void*(*)(void*,const char*)>(module,"mono_domain_assembly_open");
        const auto get_image = symbol<void*(*)(void*)>(module,"mono_assembly_get_image");
        const auto get_class = symbol<void*(*)(void*,const char*,const char*)>(module,"mono_class_from_name");
        const auto get_method = symbol<void*(*)(void*,const char*,int)>(module,"mono_class_get_method_from_name");
        const auto invoke = symbol<void*(*)(void*,void*,void**,void**)>(module,"mono_runtime_invoke");
        const auto root = symbol<std::uint32_t(*)(void*,int)>(module,"mono_gchandle_new");
        const auto target = symbol<void*(*)(std::uint32_t)>(module,"mono_gchandle_get_target");
        free_root = symbol<void(*)(std::uint32_t)>(module,"mono_gchandle_free");
        set_dirs(argv[3],argv[2]); set_paths(argv[3]); parse(nullptr);
        domain = init("MonoBridge.OwnedLifecycle", "v4.0.30319");
        check(domain != nullptr,"domain init failed");
        auto assembly = open(domain,argv[4]); check(assembly != nullptr,"owned fixture load failed");
        auto image = get_image(assembly);
        auto klass = get_class(image,"Owned","LifecycleFixture"); check(klass != nullptr,"fixture type missing");
        auto create = get_method(klass,"Create",0); check(create != nullptr,"fixture method missing");
        void* exception = nullptr;
        auto object = invoke(create,nullptr,nullptr,&exception);
        check(object && !exception,"fixture allocation failed");
        host_root = root(object,1); check(host_root != 0,"host root failed");
        {
            MonoOptions options;
            options.symbols = take(retain_loaded_mono_module(std::wstring(argv[1],argv[1]+std::strlen(argv[1]))));
            options.domain = domain;
            options.image_resolver = [image](void*,const std::string& name)->Result<void*> {
                if (name != "OwnedLifecycleFixture")
                    return Error{ErrorCode::BindingNotFound,Stage::Bind,"only owned fixture is allowed"};
                return image;
            };
            auto epoch = std::make_shared<std::atomic<std::uint64_t>>(0);
            options.metadata_epoch = epoch;
            options.stable_bindings = true;
            auto runtime = take(Runtime::connect(make_mono_backend(std::move(options))));
            auto scope = take(runtime.create_scope());
            auto lane = take(runtime.create_lane("owned-main"));
            auto method = take(runtime.bind<ObjectRef()>(scope,lane,
                {{"OwnedLifecycleFixture","Owned","LifecycleFixture"},"Create"}));
            FieldSpec spec{{{"OwnedLifecycleFixture","Owned","Box"},"Number"},ValueType::Int32,FieldKind::Instance};
            auto field = take(runtime.bind_field<std::int32_t>(scope,lane,spec.name));
            auto adapter = take(runtime.hook_safe_backend());
            auto callback_field = take(adapter->bind_field(spec));
            ShutdownTicket ticket;
            {
                auto context = take(runtime.enter(lane));
                auto owned = take(runtime.invoke(context,method));
                check(take(runtime.read_field(context,field,owned)) == 17,"field initial value");
                check(runtime.write_field(context,field,owned,std::int32_t{29},WritePolicy{}).has_value(),"verified field write");
                check(take(runtime.read_field(context,field,owned)) == 29,"field updated value");
                check(take(adapter->read_i32(callback_field,target(host_root))) == 17,"callback initial value");
                check(adapter->write_i32(callback_field,target(host_root),45).has_value(),"callback write");
                check(take(adapter->read_i32(callback_field,target(host_root))) == 45,"callback updated value");
                ++*epoch;
                auto expired = runtime.read_field(context,field,owned);
                check(!expired && expired.error().code == ErrorCode::BindingExpired,"normal stale binding admitted");
                auto stale = adapter->read_i32(callback_field,target(host_root));
                check(!stale && stale.error().code == ErrorCode::BindingExpired,"callback stale binding admitted");
                auto rebound = take(runtime.bind_field<std::int32_t>(scope,lane,spec.name));
                check(take(runtime.read_field(context,rebound,owned)) == 29,"rebound normal field");
                callback_field = take(adapter->bind_field(spec));
                check(take(adapter->read_i32(callback_field,target(host_root))) == 45,"rebound callback field");
                ticket = runtime.stop();
                check(!ticket.completed(),"stop completed before context exit");
            }
            check(ticket.completed(),"stop failed to drain");
            auto rejected = adapter->read_i32(callback_field,target(host_root));
            check(!rejected && rejected.error().code == ErrorCode::NotRunning,"stopped access admitted");
        }
        free_root(host_root); host_root = 0;
        cleanup(domain); domain = nullptr;
        FreeLibrary(module);
        std::printf("real_mono_lifecycle_checks=%d failures=0\n",checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"real Mono lifecycle failure: %s\n",error.what());
        if (host_root && free_root) free_root(host_root);
        if (domain && cleanup) cleanup(domain);
        FreeLibrary(module);
        return 1;
    }
}
