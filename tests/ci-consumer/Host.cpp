#include <monobridge/mono.hpp>
#include <stdexcept>

int main() {
    try {
        auto backend = monobridge::make_mono_backend_with_executor({});
        return 1;
    } catch (const std::invalid_argument&) {
        return 0;
    }
}
