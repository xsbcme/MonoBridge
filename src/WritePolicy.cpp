#include <monobridge/WritePolicy.hpp>

#include <string>
#include <cmath>

namespace monobridge {
namespace {

Result<bool> same_value(const Value& left, const Value& right) {
    if (detail::value_type(left) != detail::value_type(right)) return false;
    if (auto* value = std::get_if<std::int32_t>(&left)) return *value == std::get<std::int32_t>(right);
    if (auto* value = std::get_if<std::int64_t>(&left)) return *value == std::get<std::int64_t>(right);
    if (auto* value = std::get_if<bool>(&left)) return *value == std::get<bool>(right);
    if (auto* value = std::get_if<float>(&left)) {
        auto other = std::get<float>(right);
        return *value == other || (std::isnan(*value) && std::isnan(other));
    }
    if (auto* value = std::get_if<double>(&left)) {
        auto other = std::get<double>(right);
        return *value == other || (std::isnan(*value) && std::isnan(other));
    }
    if (auto* value = std::get_if<std::string>(&left)) return *value == std::get<std::string>(right);
    if (auto* value = std::get_if<ObjectRef>(&left)) {
        const auto& other = std::get<ObjectRef>(right);
        if (value->is_null() || other.is_null()) return value->is_null() == other.is_null();
        if (value->token() == other.token()) return true;
        return Error{ErrorCode::CapabilityUnavailable, Stage::Invoke,
                     "object verification requires backend identity comparison"};
    }
    return std::holds_alternative<std::monostate>(left) &&
           std::holds_alternative<std::monostate>(right);
}

} // namespace

Result<void> apply_write_policy(const WritePolicy& policy,
                                const Value& requested,
                                const std::function<Result<Value>()>& read,
                                const std::function<Result<void>()>& write) {
    bool committed = false;
    try {
    const auto equal = [&](const Value& left, const Value& right) {
        return policy.equivalent ? policy.equivalent(left, right) : same_value(left, right);
    };
    if (policy.check_expected_old) {
        Result<Value> current = read();
        if (!current) return std::move(current).error();
        auto matches = equal(current.value(), policy.expected_old);
        if (!matches) return matches.error();
        if (!matches.value()) {
            return Error{ErrorCode::VerificationFailed, Stage::Invoke,
                         "field did not contain the expected old value"};
        }
    }

    Result<void> written = write();
    if (!written) return written;
    committed = true;

    if (!policy.verify) return {};
    Result<Value> observed = read();
    if (!observed) {
        auto failure = observed.error();
        failure.message = "write committed; verification read failed: " + failure.message;
        return failure;
    }
    auto matches = equal(observed.value(), requested);
    if (!matches) {
        auto failure = matches.error();
        failure.message = "write committed; verification unavailable: " + failure.message;
        return failure;
    }
    if (!matches.value()) {
        return Error{ErrorCode::VerificationFailed, Stage::Invoke,
                     "write committed; field read-back differs from the requested value"};
    }
    return {};
    } catch (const std::exception& exception) {
        return Error{ErrorCode::BackendFailure, Stage::Invoke,
                     std::string(committed ? "write committed; verification threw: " :
                                            "write outcome unknown; callback threw: ") + exception.what()};
    } catch (...) {
        return Error{ErrorCode::BackendFailure, Stage::Invoke,
                     committed ? "write committed; verification threw" : "write outcome unknown; callback threw"};
    }
}

} // namespace monobridge
