#include <monobridge/mono.hpp>
#include <iostream>
#include <stdexcept>

int main() {
    try {
        auto backend = monobridge::make_mono_backend_with_executor({});
        std::cerr << "host factory accepted a missing executor\n";
        return 1;
    } catch (const std::invalid_argument&) {
        std::cout << "installed host backend linked without the default worker\n";
        return 0;
    }
}
