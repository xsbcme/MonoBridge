#pragma once
#include "counter_service.hpp"
#include "counter_backend.hpp"

#include <limits>
#include <map>

namespace layered_counter {
using namespace monobridge;

// This service coordinates all feature contributions to its exclusively owned counter.
class CounterAdapter final : public CounterService, public std::enable_shared_from_this<CounterAdapter> {
public:
    static Result<std::shared_ptr<CounterAdapter>> create(Runtime& runtime, const Scope& session, Lane lane) {
        auto read = runtime.bind<std::int32_t()>(session, lane, counter_sample::name("Read"));
        if (!read) return std::move(read).error();
        auto reset = runtime.bind<void()>(session, lane, counter_sample::name("Reset"));
        if (!reset) return std::move(reset).error();
        auto add = runtime.bind<std::int32_t(std::int32_t)>(session, lane, counter_sample::name("Add"));
        if (!add) return std::move(add).error();
        return std::shared_ptr<CounterAdapter>(new CounterAdapter(runtime, std::move(lane),
            std::move(read).value(), std::move(reset).value(), std::move(add).value()));
    }
    Result<std::int32_t> read(const ExecutionContext& context, const Scope& operations) override {
        return runtime_.invoke_in(context, operations, read_);
    }
    Result<void> contribute(const ExecutionContext& context, const Scope& operations,
                           ResourceScope& resources, std::int32_t amount) override {
        auto valid = runtime_.check_context(context, lane_);
        if (!valid) return std::move(valid).error();
        if (contributions_.empty()) {
            auto initial = read(context, operations);
            if (!initial) return std::move(initial).error();
            baseline_ = initial.value();
        }
        const auto id = next_id_++;
        contributions_.emplace(id, amount);
        auto target = desired_value();
        if (!target) { contributions_.erase(id); return std::move(target).error(); }
        auto registered = resources.defer("counter contribution", [service = shared_from_this(), id](const ExecutionContext& cleanup) {
            return service->release(cleanup, id);
        });
        if (!registered) { contributions_.erase(id); return registered; }
        return write(context, target.value(), &operations);
    }
private:
    CounterAdapter(Runtime& runtime, Lane lane, Method<std::int32_t()> read, Method<void()> reset,
                   Method<std::int32_t(std::int32_t)> add)
        : runtime_(runtime), lane_(std::move(lane)), read_(std::move(read)),
          reset_(std::move(reset)), add_(std::move(add)) {}
    Result<std::int32_t> desired_value(std::uint64_t excluding = 0) const {
        std::int64_t total = baseline_;
        for (const auto& contribution : contributions_) {
            if (contribution.first == excluding) continue;
            // Each accepted intermediate value fits Int32, so Int64 addition stays bounded.
            total += contribution.second;
            if (total < (std::numeric_limits<std::int32_t>::min)() ||
                total > (std::numeric_limits<std::int32_t>::max)())
                return Error{ErrorCode::InvalidArgument, Stage::Invoke, "combined counter contribution exceeds Int32"};
        }
        return static_cast<std::int32_t>(total);
    }
    Result<void> write(const ExecutionContext& context, std::int32_t value, const Scope* operations = nullptr) {
        auto reset = operations ? runtime_.invoke_in(context, *operations, reset_) : runtime_.invoke(context, reset_);
        if (!reset) return reset;
        auto result = operations ? runtime_.invoke_in(context, *operations, add_, value) : runtime_.invoke(context, add_, value);
        if (!result) return std::move(result).error();
        return {};
    }
    Result<void> release(const ExecutionContext& context, std::uint64_t id) {
        auto valid = runtime_.check_context(context, lane_);
        if (!valid) return std::move(valid).error();
        if (contributions_.count(id) == 0) return {};
        auto target = desired_value(id);
        if (!target) return std::move(target).error();
        auto restored = write(context, target.value());
        if (!restored) return restored;
        contributions_.erase(id);
        return {};
    }
    Runtime& runtime_;
    Lane lane_;
    Method<std::int32_t()> read_;
    Method<void()> reset_;
    Method<std::int32_t(std::int32_t)> add_;
    std::map<std::uint64_t, std::int32_t> contributions_;
    std::int32_t baseline_ = 0;
    std::uint64_t next_id_ = 1;
};
} // namespace layered_counter
