#include <monobridge/mono.hpp>

int main() {
    // Construction and destruction link the default worker without loading Mono.
    auto backend = monobridge::make_mono_backend({});
    return backend ? 0 : 1;
}
