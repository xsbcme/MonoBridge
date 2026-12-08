#pragma once

#include <monobridge/backend.hpp>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace monobridge::mono::bridge {

// Frame ABI 2 targets Windows x64 little-endian. Layout is fixed by offset asserts;
// managed Protocol.cs mirrors these constants and offsets.
// ABI 2 adds caller_id: a managed-allocated identity that makes request ids unique
// across independent native modules statically linked into one process.
constexpr std::uint32_t kAbiVersion = 2;
constexpr std::uint32_t kMaxInputBytes = 1u << 20;
constexpr std::uint32_t kMaxOutputBytes = 1u << 20;
constexpr std::uint32_t kMaxStringBytes = 1u << 16;

enum class Opcode : std::uint32_t {
    OpenSession = 1,
    CloseSession = 2,
    MakeWeak = 3,
    PromoteWeak = 4,
    Release = 5,
    BindMethod = 6,
    BindField = 7,
    Invoke = 8,
    ReadField = 9,
    WriteField = 10,
    GetCapabilities = 11,
    // Caller registration returns a globally unique, never-reused caller id.
    RegisterCaller = 12,
    // Ledger maintenance: a committed request is confirmed for reclamation once
    // the caller has consumed its response; an unconfirmed request can be queried
    // or cancelled to recover its owner after a lost response.
    Acknowledge = 13,
    QueryRequest = 14,
    CancelRequest = 15
};

enum class Status : std::int32_t {
    Ok = 0,
    InvalidArgument = -1,
    ProtocolError = -2,
    NotSupported = -3,
    ObjectCollected = -4,
    ObjectExpired = -5,
    WrongRuntime = -6,
    BackendFailure = -7,
    ManagedException = -8,
    Overflow = -9,
    OutOfMemory = -10,
    // Fine-grained object failures. Distinct from ObjectCollected (weak target gone)
    // and ObjectExpired (session torn down).
    ObjectNotFound = -11,
    ObjectTypeMismatch = -12,
    IdExhausted = -13,
    // Caller-side recovery states.
    ResultUndetermined = -14, // request in flight or response lost; outcome unknown
    LedgerFull = -15,         // unconfirmed ledger capacity exhausted; apply backpressure
    RequestMismatch = -16,    // same (caller, request) reused with different op/input
    RequestNotFound = -17,    // query/cancel target has no ledger record
    CallerExpired = -18,      // caller id retired after its session closed
    Cancelled = -19           // a creation was cancelled after it committed
};

// Member-operation payloads use little-endian scalar fields. Each name is encoded
// as u32 byte length followed by UTF-8 bytes. BindMethod carries assembly,
// namespace, type, and member names, then result ValueKind, static flag (0/1),
// parameter count, and one ValueKind per parameter. BindField carries the same
// names, field ValueKind, and static flag. Both return a u64 binding id.
// Invoke carries binding id, target object id (zero for static), argument count,
// and encoded values. ReadField carries binding and target ids. WriteField adds
// one encoded value. Value records are ValueKind, byte length, and payload.
enum class ValueKind : std::uint32_t {
    Null = 0,
    Boolean = 1,
    Int32 = 2,
    Int64 = 3,
    Float32 = 4,
    Float64 = 5,
    String = 6,
    ObjectId = 7
};

#pragma pack(push, 1)
struct BridgeFrame {
    std::uint32_t abi_version;
    std::uint32_t frame_size;
    std::uint32_t opcode;
    std::uint32_t flags;
    std::uint64_t caller_id;        // managed-allocated caller identity (ABI 2)
    std::uint64_t session_id;
    std::uint64_t request_id;
    std::uint64_t input_address;
    std::uint32_t input_size;
    std::uint32_t output_capacity;
    std::uint64_t output_address;
    std::uint32_t output_size;
    std::int32_t status;
};
#pragma pack(pop)

static_assert(sizeof(BridgeFrame) == 72, "BridgeFrame layout changed");
static_assert(offsetof(BridgeFrame, abi_version) == 0, "BridgeFrame abi_version offset");
static_assert(offsetof(BridgeFrame, frame_size) == 4, "BridgeFrame frame_size offset");
static_assert(offsetof(BridgeFrame, opcode) == 8, "BridgeFrame opcode offset");
static_assert(offsetof(BridgeFrame, flags) == 12, "BridgeFrame flags offset");
static_assert(offsetof(BridgeFrame, caller_id) == 16, "BridgeFrame caller_id offset");
static_assert(offsetof(BridgeFrame, session_id) == 24, "BridgeFrame session_id offset");
static_assert(offsetof(BridgeFrame, request_id) == 32, "BridgeFrame request_id offset");
static_assert(offsetof(BridgeFrame, input_address) == 40, "BridgeFrame input_address offset");
static_assert(offsetof(BridgeFrame, input_size) == 48, "BridgeFrame input_size offset");
static_assert(offsetof(BridgeFrame, output_capacity) == 52, "BridgeFrame output_capacity offset");
static_assert(offsetof(BridgeFrame, output_address) == 56, "BridgeFrame output_address offset");
static_assert(offsetof(BridgeFrame, output_size) == 64, "BridgeFrame output_size offset");
static_assert(offsetof(BridgeFrame, status) == 68, "BridgeFrame status offset");

// Flags carried on every admitted request. A pending creation records the
// caller-supplied flag set so a replayed Query/Cancel/Ack targets the same op.
enum class FrameFlag : std::uint32_t {
    None = 0,
    // Set on Acknowledge/Query/Cancel: the frame's request_id names the target
    // request recorded in the caller ledger, not a new logical request.
    TargetsRequest = 1u << 0
};

inline const char* status_name(Status status) noexcept {
    switch (status) {
    case Status::Ok: return "ok";
    case Status::InvalidArgument: return "invalid_argument";
    case Status::ProtocolError: return "protocol_error";
    case Status::NotSupported: return "not_supported";
    case Status::ObjectCollected: return "object_collected";
    case Status::ObjectExpired: return "object_expired";
    case Status::WrongRuntime: return "wrong_runtime";
    case Status::BackendFailure: return "backend_failure";
    case Status::ManagedException: return "managed_exception";
    case Status::Overflow: return "overflow";
    case Status::OutOfMemory: return "out_of_memory";
    case Status::ObjectNotFound: return "object_not_found";
    case Status::ObjectTypeMismatch: return "object_type_mismatch";
    case Status::IdExhausted: return "id_exhausted";
    case Status::ResultUndetermined: return "result_undetermined";
    case Status::LedgerFull: return "ledger_full";
    case Status::RequestMismatch: return "request_mismatch";
    case Status::RequestNotFound: return "request_not_found";
    case Status::CallerExpired: return "caller_expired";
    case Status::Cancelled: return "cancelled";
    }
    return "unknown";
}

inline ErrorCode error_code(Status status) noexcept {
    switch (status) {
    case Status::InvalidArgument: return ErrorCode::InvalidArgument;
    case Status::ProtocolError: return ErrorCode::SignatureMismatch;
    case Status::NotSupported: return ErrorCode::CapabilityUnavailable;
    case Status::ObjectCollected: return ErrorCode::ObjectCollected;
    case Status::ObjectExpired: return ErrorCode::ObjectExpired;
    case Status::WrongRuntime: return ErrorCode::WrongRuntime;
    case Status::BackendFailure: return ErrorCode::BackendFailure;
    case Status::ManagedException: return ErrorCode::ManagedException;
    case Status::Overflow: return ErrorCode::SignatureMismatch;
    case Status::OutOfMemory: return ErrorCode::BackendFailure;
    case Status::ObjectNotFound: return ErrorCode::ObjectExpired;
    case Status::ObjectTypeMismatch: return ErrorCode::ObjectTypeMismatch;
    case Status::IdExhausted: return ErrorCode::BackendFailure;
    case Status::ResultUndetermined: return ErrorCode::ResultUndetermined;
    case Status::LedgerFull: return ErrorCode::LedgerFull;
    case Status::RequestMismatch: return ErrorCode::RequestMismatch;
    case Status::RequestNotFound: return ErrorCode::ObjectExpired;
    case Status::CallerExpired: return ErrorCode::WrongRuntime;
    case Status::Cancelled: return ErrorCode::Cancelled;
    case Status::Ok: break;
    }
    return ErrorCode::BackendFailure;
}

// Minimum output size per opcode. EntryPoint checks this before dispatch so a
// request cannot mutate the session and then fail to write its result back.
inline std::uint32_t min_output_size(Opcode opcode) noexcept {
    switch (opcode) {
    case Opcode::OpenSession:
    case Opcode::MakeWeak:
    case Opcode::PromoteWeak:
        return 8;
    case Opcode::GetCapabilities:
        return 4;
    case Opcode::RegisterCaller:
        return 8;   // caller_id
    case Opcode::QueryRequest:
        return 8;   // committed result bytes (id) or zero when undetermined
    default:        // Acknowledge / CancelRequest / Close / Release
        return 0;
    }
}

inline bool is_creation(Opcode opcode) noexcept {
    return opcode == Opcode::OpenSession
        || opcode == Opcode::MakeWeak
        || opcode == Opcode::PromoteWeak;
}

// Creation requests plus RegisterCaller are the only operations that may be
// replayed after a lost response; ledger maintenance opcodes target an existing
// request and are themselves idempotent.
inline bool is_replayable(Opcode opcode) noexcept {
    return is_creation(opcode) || opcode == Opcode::RegisterCaller;
}

// Wire primitives are explicit little-endian bytes. memcpy is used only for IEEE
// float storage after the kind/length record has been validated.
inline void append_u32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
    out.push_back(static_cast<std::uint8_t>(value >> 16));
    out.push_back(static_cast<std::uint8_t>(value >> 24));
}
inline void append_u64(std::vector<std::uint8_t>& out, std::uint64_t value) {
    append_u32(out, static_cast<std::uint32_t>(value));
    append_u32(out, static_cast<std::uint32_t>(value >> 32));
}
inline std::vector<std::uint8_t> U64(std::uint64_t value) {
    std::vector<std::uint8_t> out;
    out.reserve(8);
    append_u64(out, value);
    return out;
}

// FNV-1a 64 of (opcode || input). The ledger records this fingerprint so a
// request id cannot be reused for a different operation or payload.
inline std::uint64_t request_fingerprint(Opcode opcode,
                                         const std::vector<std::uint8_t>& input) noexcept {
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&hash](std::uint8_t byte) {
        hash ^= byte;
        hash *= 1099511628211ull;
    };
    const std::uint32_t raw = static_cast<std::uint32_t>(opcode);
    for (int shift = 0; shift < 32; shift += 8)
        mix(static_cast<std::uint8_t>(raw >> shift));
    for (std::uint8_t byte : input) mix(byte);
    return hash;
}

class Reader {
public:
    Reader(const std::uint8_t* data, std::size_t size) noexcept : data_(data), size_(size) {}
    bool u32(std::uint32_t& value) noexcept {
        if (remaining() < 4) return false;
        value = static_cast<std::uint32_t>(data_[position_])
            | (static_cast<std::uint32_t>(data_[position_ + 1]) << 8)
            | (static_cast<std::uint32_t>(data_[position_ + 2]) << 16)
            | (static_cast<std::uint32_t>(data_[position_ + 3]) << 24);
        position_ += 4;
        return true;
    }
    bool u64(std::uint64_t& value) noexcept {
        std::uint32_t low = 0;
        std::uint32_t high = 0;
        if (!u32(low) || !u32(high)) return false;
        value = static_cast<std::uint64_t>(low) | (static_cast<std::uint64_t>(high) << 32);
        return true;
    }
    bool bytes(std::uint8_t* destination, std::size_t count) noexcept {
        if (remaining() < count) return false;
        std::memcpy(destination, data_ + position_, count);
        position_ += count;
        return true;
    }
    std::size_t remaining() const noexcept { return size_ - position_; }
private:
    const std::uint8_t* data_;
    std::size_t size_;
    std::size_t position_ = 0;
};

inline void append_record(std::vector<std::uint8_t>& out, ValueKind kind,
                          const std::uint8_t* data, std::uint32_t size) {
    append_u32(out, static_cast<std::uint32_t>(kind));
    append_u32(out, size);
    if (size) out.insert(out.end(), data, data + size);
}

inline bool append_value(std::vector<std::uint8_t>& out, const Value& value) {
    if (std::holds_alternative<std::monostate>(value)) {
        append_record(out, ValueKind::Null, nullptr, 0);
        return true;
    }
    if (auto* item = std::get_if<bool>(&value)) {
        const std::uint8_t byte = *item ? 1u : 0u;
        append_record(out, ValueKind::Boolean, &byte, 1);
        return true;
    }
    if (auto* item = std::get_if<std::int32_t>(&value)) {
        append_u32(out, static_cast<std::uint32_t>(ValueKind::Int32));
        append_u32(out, 4);
        append_u32(out, static_cast<std::uint32_t>(*item));
        return true;
    }
    if (auto* item = std::get_if<std::int64_t>(&value)) {
        append_u32(out, static_cast<std::uint32_t>(ValueKind::Int64));
        append_u32(out, 8);
        append_u64(out, static_cast<std::uint64_t>(*item));
        return true;
    }
    if (auto* item = std::get_if<float>(&value)) {
        append_record(out, ValueKind::Float32,
            reinterpret_cast<const std::uint8_t*>(item), sizeof(float));
        return true;
    }
    if (auto* item = std::get_if<double>(&value)) {
        append_record(out, ValueKind::Float64,
            reinterpret_cast<const std::uint8_t*>(item), sizeof(double));
        return true;
    }
    if (auto* item = std::get_if<std::string>(&value)) {
        const auto size = item->size();
        if (size > kMaxStringBytes) return false;
        append_record(out, ValueKind::String,
            reinterpret_cast<const std::uint8_t*>(item->data()), static_cast<std::uint32_t>(size));
        return true;
    }
    // ObjectRef values are encoded by the session as u64 object IDs. A raw ObjectRef
    // cannot cross the frame because its control block is a native-only lifetime token.
    return false;
}

inline bool read_value(Reader& reader, Value& value) {
    std::uint32_t raw_kind = 0;
    std::uint32_t size = 0;
    if (!reader.u32(raw_kind) || !reader.u32(size)) return false;
    const auto kind = static_cast<ValueKind>(raw_kind);
    if (kind == ValueKind::Null && size == 0) {
        value = std::monostate{};
        return true;
    }
    if (kind == ValueKind::Boolean && size == 1) {
        std::uint8_t byte = 0;
        if (!reader.bytes(&byte, 1)) return false;
        value = byte != 0;
        return true;
    }
    if (kind == ValueKind::Int32 && size == 4) {
        std::uint32_t bits = 0;
        if (!reader.u32(bits)) return false;
        value = static_cast<std::int32_t>(bits);
        return true;
    }
    if (kind == ValueKind::Int64 && size == 8) {
        std::uint64_t bits = 0;
        if (!reader.u64(bits)) return false;
        value = static_cast<std::int64_t>(bits);
        return true;
    }
    if (kind == ValueKind::Float32 && size == sizeof(float)) {
        float number = 0;
        if (!reader.bytes(reinterpret_cast<std::uint8_t*>(&number), sizeof(number))) return false;
        value = number;
        return true;
    }
    if (kind == ValueKind::Float64 && size == sizeof(double)) {
        double number = 0;
        if (!reader.bytes(reinterpret_cast<std::uint8_t*>(&number), sizeof(number))) return false;
        value = number;
        return true;
    }
    if (kind == ValueKind::String && size <= kMaxStringBytes) {
        std::vector<std::uint8_t> bytes(size);
        if (!reader.bytes(bytes.data(), bytes.size())) return false;
        value = std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return true;
    }
    return false;
}

} // namespace monobridge::mono::bridge
