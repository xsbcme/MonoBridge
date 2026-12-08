#include <monobridge/mono.hpp>
#include <utility>
namespace monobridge {
std::unique_ptr<Backend> make_mono_backend(MonoOptions options) {
    if (!options.executor) options.executor = make_serial_executor();
    return make_mono_backend_with_executor(std::move(options));
}
}
