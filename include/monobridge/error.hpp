#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace monobridge {

enum class ErrorCode {
    InvalidArgument,
    NotRunning,
    ScopeClosed,
    WrongRuntime,
    WrongThread,
    ReentrantEntry,
    QueueFull,
    BindingNotFound,
    AmbiguousBinding,
    SignatureMismatch,
    BackendUnavailable,
    BackendFailure,
    ManagedException,
    NullResult,
    EncodingError,
    Cancelled,
    DeadlineExceeded,
    LaneClosed,
    NullObject,
    ObjectCollected,
    ObjectTypeMismatch,
    ReadOnlyField,
    VerificationFailed,
    BindingExpired,
    UnsupportedValueType,
    // A wrapper object exists but its handle was invalidated by shutdown. The last
    // native copy only frees the local control block and never reaches Mono again.
    ObjectExpired,
    // The target runtime lacks a verified capability or a required export symbol.
    CapabilityUnavailable,
    // A creation request left native control but no authoritative response came
    // back. The result may or may not have committed; a request id is retained so
    // the caller can query, replay or cancel it.
    ResultUndetermined,
    // The managed request ledger has no room for another unconfirmed record.
    // Callers must confirm/cancel a result or retry later (backpressure).
    LedgerFull,
    // The same (caller, request_id) was reused with a different opcode or input.
    RequestMismatch,
    // The per-caller request sequence reached ulong.MaxValue; no id can be reused.
    RequestIdExhausted
};

enum class Stage { Connect, Bind, Submit, Enter, Invoke, Cancel, Close, Stop, Object, Releasing };

struct Error {
    ErrorCode code = ErrorCode::BackendFailure;
    Stage stage = Stage::Invoke;
    std::string message;
    std::uint64_t operation_id = 0;
    std::string target;
    std::string lane;
};

const char* error_code_name(ErrorCode code) noexcept;
const char* stage_name(Stage stage) noexcept;

template <class T>
class [[nodiscard]] Result {
public:
    Result(T value) : data_(std::in_place_index<0>, std::move(value)) {}
    Result(Error error) : data_(std::in_place_index<1>, std::move(error)) {}

    bool has_value() const noexcept { return data_.index() == 0; }
    explicit operator bool() const noexcept { return has_value(); }
    T& value() & { return std::get<0>(data_); }
    const T& value() const& { return std::get<0>(data_); }
    T&& value() && { return std::get<0>(std::move(data_)); }
    const Error& error() const& { return std::get<1>(data_); }
    Error&& error() && { return std::get<1>(std::move(data_)); }

private:
    std::variant<T, Error> data_;
};

template <>
class [[nodiscard]] Result<void> {
public:
    Result() = default;
    Result(Error error) : error_(std::move(error)) {}
    bool has_value() const noexcept { return !error_; }
    explicit operator bool() const noexcept { return has_value(); }
    const Error& error() const& { return error_.value(); }
    Error&& error() && { return std::move(error_.value()); }

private:
    std::optional<Error> error_;
};

} // namespace monobridge
