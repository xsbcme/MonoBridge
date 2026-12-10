#include <monobridge/mono.hpp>
#include <monobridge/runtime.hpp>
#include <iostream>

int main() {
    auto backend = monobridge::make_mono_backend({});
    if (!backend) return 1;
    auto runtime = monobridge::Runtime::connect(std::move(backend));
    if (runtime) {
        std::cerr << "empty symbol source unexpectedly connected\n";
        return 1;
    }
    std::cout << "installed Full linked without Hooks and rejected missing symbols\n";
    return 0;
}
