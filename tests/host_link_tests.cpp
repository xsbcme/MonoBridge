#include <monobridge/mono.hpp>
#include <iostream>
#include <stdexcept>

// This executable deliberately links only MonoBridge::Mono.Host. Referencing the host factory
// pulls in the backend object and verifies it has no unresolved default worker dependency.
int main() {
    try {
        auto backend = monobridge::make_mono_backend_with_executor({});
        std::cerr << "host factory accepted a missing executor\n";
        return 1;
    } catch (const std::invalid_argument&) {
        std::cout << "host-only factory linked and rejected missing executor\n";
        return 0;
    }
}
