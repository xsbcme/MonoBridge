#include <monobridge/application.hpp>

namespace monobridge {
Result<void> CapabilityRegistry::publish(std::string id, bool available, std::string reason) {
    if (id.empty()) return Error{ErrorCode::InvalidArgument, Stage::Bind, "capability id is empty"};
    std::lock_guard<std::mutex> lock(mutex_);
    capabilities_[std::move(id)] = Capability{available, ++revision_, std::move(reason)};
    return {};
}
std::map<std::string, Capability> CapabilityRegistry::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return capabilities_;
}
} // namespace monobridge
