#include <monobridge/error.hpp>

namespace monobridge {

const char* error_code_name(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::InvalidArgument: return "InvalidArgument";
    case ErrorCode::NotRunning: return "NotRunning";
    case ErrorCode::ScopeClosed: return "ScopeClosed";
    case ErrorCode::LaneClosed: return "LaneClosed";
    case ErrorCode::WrongRuntime: return "WrongRuntime";
    case ErrorCode::WrongThread: return "WrongThread";
    case ErrorCode::ReentrantEntry: return "ReentrantEntry";
    case ErrorCode::QueueFull: return "QueueFull";
    case ErrorCode::BindingNotFound: return "BindingNotFound";
    case ErrorCode::AmbiguousBinding: return "AmbiguousBinding";
    case ErrorCode::SignatureMismatch: return "SignatureMismatch";
    case ErrorCode::BackendUnavailable: return "BackendUnavailable";
    case ErrorCode::BackendFailure: return "BackendFailure";
    case ErrorCode::ManagedException: return "ManagedException";
    case ErrorCode::NullResult: return "NullResult";
    case ErrorCode::EncodingError: return "EncodingError";
    case ErrorCode::Cancelled: return "Cancelled";
    case ErrorCode::DeadlineExceeded: return "DeadlineExceeded";
    case ErrorCode::NullObject: return "NullObject";
    case ErrorCode::ObjectCollected: return "ObjectCollected";
    case ErrorCode::ObjectTypeMismatch: return "ObjectTypeMismatch";
    case ErrorCode::ReadOnlyField: return "ReadOnlyField";
    case ErrorCode::VerificationFailed: return "VerificationFailed";
    case ErrorCode::BindingExpired: return "BindingExpired";
    case ErrorCode::UnsupportedValueType: return "UnsupportedValueType";
    case ErrorCode::ObjectExpired: return "ObjectExpired";
    case ErrorCode::CapabilityUnavailable: return "CapabilityUnavailable";
    case ErrorCode::ResultUndetermined: return "ResultUndetermined";
    case ErrorCode::LedgerFull: return "LedgerFull";
    case ErrorCode::RequestMismatch: return "RequestMismatch";
    case ErrorCode::RequestIdExhausted: return "RequestIdExhausted";
    }
    return "UnknownError";
}

const char* stage_name(Stage stage) noexcept {
    switch (stage) {
    case Stage::Connect: return "connect";
    case Stage::Bind: return "bind";
    case Stage::Submit: return "submit";
    case Stage::Enter: return "enter";
    case Stage::Invoke: return "invoke";
    case Stage::Cancel: return "cancel";
    case Stage::Close: return "close";
    case Stage::Stop: return "stop";
    case Stage::Object: return "object";
    case Stage::Releasing: return "releasing";
    }
    return "unknown";
}

} // namespace monobridge
