#include "counter_adapter.hpp"

#include <iostream>
#include <stdexcept>

using namespace monobridge;
using namespace layered_counter;
template <class T> T require(Result<T> result) {
    if (!result) throw std::runtime_error(result.error().message);
    return std::move(result).value();
}
void require(Result<void> result) { if (!result) throw std::runtime_error(result.error().message); }

class OffsetFeature final : public Feature {
public:
    OffsetFeature(std::shared_ptr<CounterService> service, std::int32_t offset)
        : service_(std::move(service)), offset_(offset) {}
    Result<void> start(FeatureContext& context) override {
        return service_->contribute(context.execution, context.operations, context.resources, offset_);
    }
private:
    std::shared_ptr<CounterService> service_;
    std::int32_t offset_;
};
int main() {
    try {
        auto runtime = require(Runtime::connect(counter_sample::backend()));
        auto session = require(runtime.create_scope());
        LaneOptions options; options.phase = "Update";
        auto lane = require(runtime.create_lane("main", options));
        ResourceLedger resources(runtime, lane);
        CapabilityRegistry capabilities;
        auto service = require(CounterAdapter::create(runtime, session, lane));
        require(capabilities.publish("counter.offset", true));
        auto features = require(FeatureHost::create(runtime, session, lane, capabilities, resources));
        require(features->add({"first", {"counter.offset"}, {4}}, std::make_unique<OffsetFeature>(service, 10)));
        require(features->add({"second", {"counter.offset"}, {4}}, std::make_unique<OffsetFeature>(service, 20)));
        auto frame = [&] {
            auto context = require(runtime.enter(lane, "Update"));
            require(features->tick(context));
            return require(service->read(context, session));
        };
        if (frame() != 0) throw std::runtime_error("initial counter mismatch");
        require(features->request_enabled("first", true));
        require(features->request_enabled("second", true));
        auto both = frame();
        if (both != 30) throw std::runtime_error("combined contribution mismatch");
        require(features->request_enabled("first", false)); frame();
        auto second = frame();
        if (second != 20) throw std::runtime_error("remaining contribution mismatch");
        features->request_shutdown();
        std::int32_t restored = second;
        for (int n = 0; n < 8 && !features->shutdown_completed(); ++n) restored = frame();
        if (!features->shutdown_completed() || restored != 0 || resources.pending_owners() != 0)
            throw std::runtime_error("feature shutdown did not finish restoration");
        session.close();
        if (!runtime.stop().completed()) throw std::runtime_error("runtime shutdown incomplete");
        std::cout << "combined=" << both << " remaining=" << second << " restored=" << restored << '\n';
        return 0;
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << '\n';
        return 1;
    }
}
