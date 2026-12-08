using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace MonoBridge.Managed
{
    // Native calls a single static method with the address of a BridgeFrame.
    // Identity model:
    //   caller_id   - allocated once per RegisterCaller, monotonic, never reused.
    //   request_id  - per-caller monotonic sequence owned by the native caller.
    // All identity state lives behind registrySync. Each caller owns a request
    // ledger and at most one Session; each Session owns an independent monitor.
    // Fixed lock order: registrySync -> caller ledger Sync -> session sync.
    public static class EntryPoint
    {
        private static readonly object registrySync = new object();
        private static readonly Dictionary<ulong, RequestLedger> ledgers =
            new Dictionary<ulong, RequestLedger>();
        private static readonly Dictionary<ulong, Session> sessions =
            new Dictionary<ulong, Session>();
        private static readonly Dictionary<ulong, ulong> retiredSessions =
            new Dictionary<ulong, ulong>();
        private static readonly Queue<ulong> retiredSessionOrder = new Queue<ulong>();
        private static readonly Dictionary<ulong, ulong> registrations =
            new Dictionary<ulong, ulong>();   // nonce -> caller id (replay of RegisterCaller)
        private static readonly Queue<ulong> registrationOrder = new Queue<ulong>();
        private static ulong nextCallerId = 1;
        private static ulong nextSessionId = 1;
        private static bool callerIdsExhausted;
        private static bool sessionIdsExhausted;
        private const int RegistrationCapacity = 64;
        private const int RetiredSessionCapacity = 256;

        private static int RequiredOutput(Protocol.Opcode opcode)
        {
            switch (opcode)
            {
            case Protocol.Opcode.OpenSession:
            case Protocol.Opcode.MakeWeak:
            case Protocol.Opcode.PromoteWeak:
            case Protocol.Opcode.RegisterCaller:
            case Protocol.Opcode.QueryRequest:
                return 8;
            case Protocol.Opcode.GetCapabilities:
                return 4;
            default:
                return 0;
            }
        }

        private static bool IsCreation(Protocol.Opcode opcode)
        {
            return opcode == Protocol.Opcode.OpenSession
                || opcode == Protocol.Opcode.MakeWeak
                || opcode == Protocol.Opcode.PromoteWeak;
        }

        private static bool IsLedgerMaintenance(Protocol.Opcode opcode)
        {
            return opcode == Protocol.Opcode.Acknowledge
                || opcode == Protocol.Opcode.QueryRequest
                || opcode == Protocol.Opcode.CancelRequest;
        }

        // Highest session id ever issued. [1, IssuedHigh] minus live sessions is
        // the retired set, so no unbounded closed-id collection is needed.
        private static ulong IssuedHigh
        {
            get { return sessionIdsExhausted ? ulong.MaxValue : nextSessionId - 1; }
        }

        // Deterministic test hooks; production code never calls them.
        internal static void SealSessionIdsForTest()
        {
            lock (registrySync)
            {
                nextSessionId = ulong.MaxValue;
                sessionIdsExhausted = false;
            }
        }

        internal static void ResetForTest()
        {
            lock (registrySync)
            {
                ledgers.Clear();
                sessions.Clear();
                retiredSessions.Clear();
                retiredSessionOrder.Clear();
                registrations.Clear();
                registrationOrder.Clear();
                nextCallerId = 1;
                nextSessionId = 1;
                callerIdsExhausted = false;
                sessionIdsExhausted = false;
            }
        }

        internal static int LedgerCountForTest(ulong caller)
        {
            lock (registrySync)
            {
                RequestLedger ledger;
                return ledgers.TryGetValue(caller, out ledger) ? ledger.UnconfirmedCount : 0;
            }
        }

        internal static int ReclaimedCountForTest(ulong caller)
        {
            lock (registrySync)
            {
                RequestLedger ledger;
                return ledgers.TryGetValue(caller, out ledger) ? ledger.ReclaimedCount : 0;
            }
        }

        internal static Session GetSessionForTest(ulong id)
        {
            lock (registrySync)
            {
                Session session;
                return sessions.TryGetValue(id, out session) ? session : null;
            }
        }

        internal static RequestLedger GetLedgerForTest(ulong caller)
        {
            lock (registrySync)
            {
                RequestLedger ledger;
                return ledgers.TryGetValue(caller, out ledger) ? ledger : null;
            }
        }

        internal static void SetCallerForTest(ulong id)
        {
            lock (registrySync)
            {
                if (!ledgers.ContainsKey(id)) ledgers.Add(id, new RequestLedger());
            }
        }

        private static void WriteStatus(IntPtr frame, Protocol.Status status)
        {
            try
            {
                Protocol.WriteU32(frame, Protocol.OffStatus, unchecked((uint)status));
            }
            catch (Exception)
            {
                // The native frame is the only output channel; a fault here cannot be reported.
            }
        }

        // Caller holds registrySync. RegisterCaller is idempotent by nonce: a lost
        // response replays to the same caller id instead of allocating a new owner.
        private static Protocol.Status TryRegisterCaller(ulong nonce, out ulong callerId)
        {
            callerId = 0;
            ulong known;
            if (registrations.TryGetValue(nonce, out known))
            {
                callerId = known;
                return Protocol.Status.Ok;
            }
            if (callerIdsExhausted) return Protocol.Status.IdExhausted;
            ulong id = nextCallerId;
            if (nextCallerId == ulong.MaxValue) callerIdsExhausted = true;
            else nextCallerId = nextCallerId + 1;
            registrations.Add(nonce, id);
            registrationOrder.Enqueue(nonce);
            while (registrationOrder.Count > RegistrationCapacity)
            {
                ulong oldest = registrationOrder.Dequeue();
                registrations.Remove(oldest);
            }
            ledgers.Add(id, new RequestLedger());
            callerId = id;
            return Protocol.Status.Ok;
        }

        public static void Dispatch(IntPtr frame)
        {
            if (frame == IntPtr.Zero) return;
            Protocol.Status status = Protocol.Status.ManagedException;
            Session session = null;
            RequestLedger ledger = null;
            RequestRecord record = null;
            Action rollback = null;
            bool opened = false;
            bool admitted = false;
            bool sessionRegistered = false;
            try
            {
                uint abi = Protocol.ReadU32(frame, Protocol.OffAbiVersion);
                uint frameSize = Protocol.ReadU32(frame, Protocol.OffFrameSize);
                if (abi != Protocol.AbiVersion || frameSize != Protocol.FrameSize)
                {
                    status = Protocol.Status.ProtocolError;
                    return;
                }

                Protocol.Opcode opcode = (Protocol.Opcode)Protocol.ReadU32(frame, Protocol.OffOpcode);
                uint flags = Protocol.ReadU32(frame, Protocol.OffFlags);
                ulong callerId = Protocol.ReadU64(frame, Protocol.OffCallerId);
                ulong frameSession = Protocol.ReadU64(frame, Protocol.OffSessionId);
                ulong requestId = Protocol.ReadU64(frame, Protocol.OffRequestId);
                int inputSize = unchecked((int)Protocol.ReadU32(frame, Protocol.OffInputSize));
                IntPtr inputAddress = new IntPtr(unchecked((long)Protocol.ReadU64(frame, Protocol.OffInputAddress)));
                if (inputSize < 0 || inputSize > Protocol.MaxInputBytes)
                {
                    status = Protocol.Status.InvalidArgument;
                    return;
                }
                byte[] input = Protocol.ReadBytes(inputAddress, inputSize);

                int capacity = unchecked((int)Protocol.ReadU32(frame, Protocol.OffOutputCapacity));
                IntPtr outputAddress = new IntPtr(unchecked((long)Protocol.ReadU64(frame, Protocol.OffOutputAddress)));
                int required = RequiredOutput(opcode);
                if (capacity < 0 || capacity > Protocol.MaxOutputBytes ||
                    (required > 0 && (capacity < required || outputAddress == IntPtr.Zero)))
                {
                    status = Protocol.Status.InvalidArgument;
                    return;
                }

                byte[] output = null;
                int written = 0;

                if (opcode == Protocol.Opcode.RegisterCaller)
                {
                    lock (registrySync) status = TryRegisterCaller(requestId, out callerId);
                    if (status == Protocol.Status.Ok)
                    {
                        output = Protocol.U64(callerId);
                        if (!Protocol.WriteBytes(outputAddress, capacity, output, out written))
                        {
                            // No resource was created; a retry with the same nonce
                            // returns the same caller id from the registration map.
                            status = Protocol.Status.Overflow;
                            written = 0;
                        }
                    }
                    Protocol.WriteU32(frame, Protocol.OffOutputSize, unchecked((uint)written));
                    return;
                }

                // Resolve caller and validate session BEFORE any ledger is touched.
                // Rejecting an invalid session must not allocate ledger state.
                bool targetsRequest = (flags & Protocol.FlagTargetsRequest) != 0;
                if (IsLedgerMaintenance(opcode) && !targetsRequest)
                {
                    status = Protocol.Status.InvalidArgument;
                    return;
                }
                bool alreadyClosed = false;
                bool retiredSession = false;
                lock (registrySync)
                {
                    if (!ledgers.TryGetValue(callerId, out ledger))
                    {
                        status = Protocol.Status.WrongRuntime;
                        return;
                    }
                    if (opcode == Protocol.Opcode.CloseSession &&
                        !sessions.ContainsKey(frameSession))
                    {
                        ulong retiredOwner;
                        if (retiredSessions.TryGetValue(frameSession, out retiredOwner))
                        {
                            status = retiredOwner == callerId
                                ? Protocol.Status.Ok : Protocol.Status.WrongRuntime;
                            alreadyClosed = retiredOwner == callerId;
                            retiredSession = true;
                        }
                        else
                        {
                            status = frameSession >= 1 && frameSession <= IssuedHigh
                                ? Protocol.Status.ObjectExpired : Protocol.Status.WrongRuntime;
                            return;
                        }
                    }
                    if (retiredSession) { }
                    else if (opcode == Protocol.Opcode.OpenSession) { }
                    else if (!alreadyClosed && !IsLedgerMaintenance(opcode))
                    {
                        if (!sessions.TryGetValue(frameSession, out session))
                        {
                            status = (frameSession >= 1 && frameSession <= IssuedHigh)
                                ? Protocol.Status.ObjectExpired
                                : Protocol.Status.WrongRuntime;
                            return;
                        }
                    if (session.OwnerCallerId != callerId)
                        {
                            status = Protocol.Status.WrongRuntime;
                            return;
                        }
                    }
                }

                if (retiredSession)
                {
                    Protocol.WriteU32(frame, Protocol.OffOutputSize, 0);
                    return;
                }

                if (IsLedgerMaintenance(opcode))
                {
                    if (opcode == Protocol.Opcode.QueryRequest)
                    {
                        byte[] cached;
                        status = ledger.Query(requestId, out cached);
                        if (status == Protocol.Status.Ok && cached != null)
                        {
                            if (!Protocol.WriteBytes(outputAddress, capacity, cached, out written))
                            {
                                status = Protocol.Status.Overflow;
                                written = 0;
                            }
                        }
                        else if (status == Protocol.Status.Ok)
                        {
                            status = Protocol.Status.ResultUndetermined;
                        }
                    }
                    else if (opcode == Protocol.Opcode.Acknowledge)
                    {
                        if (Protocol.FailNextLedgerAck)
                        {
                            Protocol.FailNextLedgerAck = false;
                            status = Protocol.Status.ManagedException;
                        }
                        else status = ledger.Acknowledge(requestId);
                    }
                    else
                    {
                        status = ledger.Cancel(requestId, out rollback);
                        if (status == Protocol.Status.Ok)
                        {
                            bool cleaned = true;
                            try
                            {
                                if (Protocol.FailNextCleanup)
                                {
                                    Protocol.FailNextCleanup = false;
                                    throw new InvalidOperationException("injected cleanup failure");
                                }
                                if (rollback != null) rollback();
                            }
                            catch (Exception) { cleaned = false; }
                            ledger.CompleteCancel(requestId, cleaned);
                            if (!cleaned) status = Protocol.Status.ManagedException;
                        }
                    }
                    Protocol.WriteU32(frame, Protocol.OffOutputSize, unchecked((uint)written));
                    return;
                }

                if (opcode == Protocol.Opcode.CloseSession)
                {
                    // Close is the lifecycle commit point: seal the session gate,
                    // drain admitted requests, then retire ledger and session.
                    if (session == null) { status = Protocol.Status.WrongRuntime; return; }
                    if (!session.BeginClose())
                    {
                        status = Protocol.Status.ResultUndetermined;
                        return;
                    }
                    bool closeFinished = false;
                    try
                    {
                        session.WaitForAdmitted();
                        byte[] closeOutput = session.Dispatch(frameSession, opcode, input,
                                                              out status, out rollback);
                        if (status == Protocol.Status.Ok)
                        {
                            lock (registrySync)
                            {
                                sessions.Remove(frameSession);
                                retiredSessions[frameSession] = callerId;
                                retiredSessionOrder.Enqueue(frameSession);
                                while (retiredSessionOrder.Count > RetiredSessionCapacity)
                                {
                                    ulong expired = retiredSessionOrder.Dequeue();
                                    retiredSessions.Remove(expired);
                                }
                                if (ledger != null) ledger.RetireSession(frameSession);
                            }
                            closeFinished = true;
                        }
                        else session.CancelClose();
                        Protocol.WriteU32(frame, Protocol.OffOutputSize, 0);
                    }
                    finally
                    {
                        if (!closeFinished) session.CancelClose();
                    }
                    return;
                }

                if (!IsCreation(opcode))
                {
                    // Non-creation operations are not replayable; no ledger record.
                    admitted = session.TryAdmit();
                    if (!admitted) { status = Protocol.Status.ObjectExpired; return; }
                    output = session.Dispatch(frameSession, opcode, input, out status, out rollback);
                    if (output == null) output = new byte[0];
                    if (!Protocol.WriteBytes(outputAddress, capacity, output, out written) ||
                        (status != Protocol.Status.Ok && rollback != null))
                    {
                        if (rollback != null) rollback();
                        status = Protocol.Status.Overflow;
                        written = 0;
                    }
                    Protocol.WriteU32(frame, Protocol.OffOutputSize, unchecked((uint)written));
                    return;
                }
                // Existing sessions enter their close gate before ledger admission.
                if (opcode != Protocol.Opcode.OpenSession)
                {
                    admitted = session.TryAdmit();
                    if (!admitted) { status = Protocol.Status.ObjectExpired; return; }
                }

                // Creation path: atomic ledger admission gives exactly one executor.
                AdmissionKind admission = ledger.Admit(requestId, (uint)opcode,
                                                        frameSession, input, out output,
                                                        out record, out status);
                if (admission == AdmissionKind.Error) return;
                if (admission == AdmissionKind.Replay)
                {
                    if (output == null) output = new byte[0];
                    if (!Protocol.WriteBytes(outputAddress, capacity, output, out written))
                    {
                        status = Protocol.Status.Overflow;
                        written = 0;
                    }
                    Protocol.WriteU32(frame, Protocol.OffOutputSize, unchecked((uint)written));
                    return;
                }

                if (opcode == Protocol.Opcode.OpenSession)
                {
                    // Allocate the session id only after ledger admission, so a
                    // replay or a full ledger never burns an id.
                    ulong issued;
                    lock (registrySync)
                    {
                        if (sessionIdsExhausted)
                        {
                            Action unused;
                            ledger.Abort(record, out unused);
                            status = Protocol.Status.IdExhausted;
                            return;
                        }
                        issued = nextSessionId;
                        if (nextSessionId == ulong.MaxValue) sessionIdsExhausted = true;
                        else nextSessionId = nextSessionId + 1;
                        session = new Session(issued, callerId);
                        sessions.Add(issued, session);
                        sessionRegistered = true;
                    }
                }

                if (!admitted)
                {
                    admitted = session.TryAdmit();
                    if (!admitted)
                    {
                        Action unused;
                        ledger.Abort(record, out unused);
                        status = Protocol.Status.ObjectExpired;
                        return;
                    }
                }

                output = session.Dispatch(frameSession, opcode, input, out status, out rollback);
                if (output == null) output = new byte[0];
                if (opcode == Protocol.Opcode.OpenSession && rollback != null)

                {

                    Action discard = rollback;

                    rollback = delegate

                    {

                        lock (registrySync) { sessions.Remove(session.Id); }

                        discard();

                    };

                }

                ledger.AttachRollback(record, rollback);

                if (status == Protocol.Status.Ok)
                {
                    if (Protocol.FailNextLedgerCommit)
                    {
                        // Fault after the resource exists but before the result is
                        // published: roll the resource back and cancel the record.
                        Protocol.FailNextLedgerCommit = false;
                        Action undo;
                        ledger.Abort(record, out undo);
                        if (undo != null) undo();
                        status = Protocol.Status.ManagedException;
                        output = new byte[0];
                    }
                    else
                    {
                        ledger.Commit(record, output);
                        ulong issued = 0;
                        if (opcode == Protocol.Opcode.OpenSession && Protocol.TryReadId(output, out issued))
                            ledger.BindSession(record, issued);
                        Action undo;
                        if (ledger.BeginRequestedCancel(record, out undo))
                        {
                            bool cleaned = true;
                            try { if (undo != null) undo(); }
                            catch (Exception) { cleaned = false; }
                            ledger.CompleteCancel(record.Id, cleaned);
                            status = cleaned ? Protocol.Status.Cancelled : Protocol.Status.ManagedException;
                            output = new byte[0];
                        }
                    }
                }
                else
                {
                    Action undo;
                    ledger.Abort(record, out undo);
                    if (undo != null) undo();
                }

                if (!Protocol.WriteBytes(outputAddress, capacity, output, out written))
                {
                    // The resource is already committed in the ledger. Keep it:
                    // the caller never saw the id, but it can query the committed
                    // result by request id or cancel to reclaim it. Rolling back
                    // here would break replay determinism after a lost response.
                    status = Protocol.Status.Overflow;
                    written = 0;
                }
                Protocol.WriteU32(frame, Protocol.OffOutputSize, unchecked((uint)written));
                opened = opcode == Protocol.Opcode.OpenSession && status == Protocol.Status.Ok;
                return;
            }
            catch (Exception)
            {
                if (record != null)
                {
                    Action undo;
                    ledger.Abort(record, out undo);
                    if (undo != null) undo();
                }
                status = Protocol.Status.ManagedException;
            }
            finally
            {
                if (admitted && session != null) session.Complete();
                if (sessionRegistered && session != null && status != Protocol.Status.Ok &&
                    (record == null || ledger == null || !ledger.IsCommitted(record)))
                {
                    lock (registrySync) { sessions.Remove(session.Id); }
                    session.Discard();
                }
                WriteStatus(frame, status);
            }
        }
    }
}
