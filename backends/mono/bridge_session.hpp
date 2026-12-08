#pragma once

#include "bridge_protocol.hpp"

#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace monobridge::mono {

// Native side of the fixed-frame bridge. The invoker owns thread attachment and the
// actual mono_runtime_invoke call; unit tests supply a deterministic in-process fake.
class FrameInvoker {
public:
    virtual ~FrameInvoker() = default;
    virtual void dispatch(bridge::BridgeFrame& frame,
                          const std::vector<std::uint8_t>& input,
                          std::vector<std::uint8_t>& output) = 0;
};

// Session-bound bridge channel. Caller identity is allocated by the managed
// entry point (RegisterCaller) so independent statically linked native modules
// cannot collide; request ids are monotonic within one caller and never reused.
// A creation whose response is lost stays in a pending table so the caller can
// query, replay, or cancel it instead of silently orphaning a managed resource.
class BridgeSession {
public:
    // CleanupFailed means the remote state is uncertain. Only another close() may
    // be issued; ordinary object operations stay rejected until close succeeds.
    enum class CloseState { Unopened, Open, Closing, CleanupFailed, Closed };

    // A creation request that has left native control. It is retained until the
    // result is acknowledged or cancelled, so a lost response can be recovered.
    enum class PendingOperation { Idle, Querying, Acknowledging, Cancelling };

    struct PendingCreation {
        bridge::Opcode opcode = bridge::Opcode::OpenSession;
        std::vector<std::uint8_t> input;
        std::uint32_t expected_output = 0;
        Stage stage = Stage::Object;
        std::vector<std::uint8_t> result;   // filled once a definitive reply arrives
        bool committed = false;             // managed side returned Ok
        bool acknowledged = false;          // committed and reclaimed by managed side
        PendingOperation operation = PendingOperation::Idle;
    };

    explicit BridgeSession(std::shared_ptr<FrameInvoker> invoker,
                           std::uint64_t registration_nonce = 0);

    Result<std::uint64_t> open(std::uint32_t capabilities);
    Result<void> close();
    Result<std::uint64_t> make_weak(std::uint64_t strong_id);
    Result<std::uint64_t> promote_weak(std::uint64_t weak_id);
    Result<void> release(std::uint64_t object_id);

    // Recovery surface for creation requests. All three target the original
    // (caller_id, request_id), never a freshly allocated id.
    Result<std::vector<std::uint8_t>> query_creation(std::uint64_t request_id);
    Result<void> cancel_creation(std::uint64_t request_id);
    Result<void> acknowledge_creation(std::uint64_t request_id);
    std::vector<std::uint64_t> pending_creations() const;

    std::uint64_t caller_id() const;
    std::uint64_t session_id() const;
    std::uint64_t active_operations() const;
    bool is_closed() const;
    bool cleanup_failed() const;
    bool request_ids_exhausted() const;
    CloseState close_state() const;

private:
    class Operation;

    struct CallOptions {
        bridge::Opcode opcode = bridge::Opcode::GetCapabilities;
        std::uint64_t request_id = 0;   // 0 allocates a fresh monotonic id
        bool session_required = true;
        bool closing_call = false;
        int response_attempts = 1;
        // A creation records its pending state under this id before dispatch.
        bool pending_creation = false;
        // Ledger maintenance targets an existing request id.
        bool targets_request = false;
        // Recovery may run while the session is still opening (lost OpenSession
        // response) or after close; it only touches the caller ledger.
        bool recovery_call = false;
    };

    Result<std::vector<std::uint8_t>> call(const CallOptions& options,
                                           const std::vector<std::uint8_t>& input,
                                           std::uint32_t expected_output, Stage stage);
    Result<std::uint64_t> ensure_caller();
    Result<void> acknowledge(std::uint64_t request_id, Stage stage);

    std::shared_ptr<FrameInvoker> invoker_;
    mutable std::mutex mutex_;
    std::condition_variable idle_;
    std::uint64_t registration_nonce_ = 0;
    std::uint64_t caller_id_ = 0;
    std::uint64_t session_id_ = 0;
    std::uint64_t next_request_id_ = 1;
    std::uint64_t active_ = 0;
    bool opening_ = false;
    bool closing_ = false;
    bool closed_ = false;
    bool cleanup_failed_ = false;
    bool request_ids_exhausted_ = false;
    std::map<std::uint64_t, PendingCreation> pending_;
};

} // namespace monobridge::mono
