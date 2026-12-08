#pragma once
#include <monobridge/application.hpp>

namespace layered_counter {
// Stable business contract consumed by feature modules.
class CounterService {
public:
    virtual ~CounterService() = default;
    virtual monobridge::Result<std::int32_t> read(const monobridge::ExecutionContext& context,
                                                 const monobridge::Scope& operations) = 0;
    virtual monobridge::Result<void> contribute(const monobridge::ExecutionContext& context,
        const monobridge::Scope& operations, monobridge::ResourceScope& resources, std::int32_t amount) = 0;
};
} // namespace layered_counter
