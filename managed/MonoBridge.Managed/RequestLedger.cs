using System;
using System.Collections.Generic;
using System.Threading;

namespace MonoBridge.Managed
{
    internal enum RequestState
    {
        InFlight = 0,
        Committed = 1,
        Cancelled = 2,
        Cancelling = 3
    }

    internal sealed class RequestRecord
    {
        internal ulong Id;
        internal uint Opcode;
        internal ulong RequestSessionId;
        internal ulong SessionId;      // 0 until an OpenSession result is known
        internal byte[] RequestInput;
        internal byte[] Result;
        internal RequestState State = RequestState.InFlight;
        internal Action Rollback;
        internal bool CancelRequested;
    }

    internal enum AdmissionKind
    {
        Proceed = 0,
        Replay = 1,
        Error = 2
    }

    // Per-caller bounded request ledger. Unconfirmed records (InFlight/Committed)
    // are never evicted: losing one would let a replay create a second resource.
    // Confirmed/cancelled ids inside the reorder window move to a reclaimed set,
    // which makes their replay a definite error instead of a fresh execution.
    internal sealed class RequestLedger
    {
        internal const int Capacity = 64;
        // Request ids are allocated monotonically by the native caller, while
        // concurrent dispatch can arrive out of order. Keep a bounded reorder
        // window. Once the high-water mark moves past it, unseen older ids are
        // permanently rejected and no longer need individual tombstones.
        internal const int ReorderWindow = 256;

        internal readonly object Sync = new object();
        private readonly Dictionary<ulong, RequestRecord> entries =
            new Dictionary<ulong, RequestRecord>();
        private readonly Queue<ulong> reclaimedOrder = new Queue<ulong>();
        private readonly HashSet<ulong> reclaimed = new HashSet<ulong>();
        private ulong highestAdmitted;
        private ulong rejectedThrough;
        private bool zeroIdReclaimed;
        private bool retired;
        private bool hasOpenRequest;
        private ulong openRequestId;

        internal int UnconfirmedCount { get { lock (Sync) return entries.Count; } }
        internal int ReclaimedCount { get { lock (Sync) return reclaimed.Count; } }
        internal bool IsCommitted(RequestRecord record)
        {
            lock (Sync) { return record != null && record.State == RequestState.Committed; }
        }
        internal bool IsRetired { get { lock (Sync) return retired; } }

        // Caller holds Sync.
        private void Reclaim(ulong id)
        {
            if (id == 0)
            {
                // Keep legacy zero-id frames single-use without moving the
                // nonzero monotonic request window.
                zeroIdReclaimed = true;
                return;
            }
            if (id > rejectedThrough && reclaimed.Add(id))
                reclaimedOrder.Enqueue(id);
        }

        // Caller holds Sync. Moving the lower bound also makes any missing
        // sequence numbers below it permanently terminal. Existing live records
        // remain replayable because Admit checks entries before this bound.
        private void AdvanceWindow(ulong id)
        {
            if (id > highestAdmitted) highestAdmitted = id;
            ulong nextRejectedThrough = highestAdmitted > ReorderWindow
                ? highestAdmitted - ReorderWindow
                : 0;
            if (nextRejectedThrough <= rejectedThrough) return;

            rejectedThrough = nextRejectedThrough;
            int count = reclaimedOrder.Count;
            for (int i = 0; i < count; ++i)
            {
                ulong reclaimedId = reclaimedOrder.Dequeue();
                if (reclaimedId > rejectedThrough)
                    reclaimedOrder.Enqueue(reclaimedId);
                else
                    reclaimed.Remove(reclaimedId);
            }
        }

        private static bool SameInput(byte[] left, byte[] right)
        {
            if (left == null) left = new byte[0];
            if (right == null) right = new byte[0];
            if (left.Length != right.Length) return false;
            for (int i = 0; i < left.Length; ++i)
                if (left[i] != right[i]) return false;
            return true;
        }

        // Atomically admit a request. A duplicate waits until the first execution
        // leaves InFlight, then replays the same result; no second resource is made.
        internal AdmissionKind Admit(ulong id, uint opcode, ulong sessionId,
                                     byte[] input, out byte[] cached,
                                     out RequestRecord record, out Protocol.Status status)
        {
            cached = null;
            record = null;
            status = Protocol.Status.Ok;
            lock (Sync)
            {
                if (retired)
                {
                    status = Protocol.Status.CallerExpired;
                    return AdmissionKind.Error;
                }
                RequestRecord existing;
                if (entries.TryGetValue(id, out existing))
                {
                    // Same id with different operation or payload is a caller bug,
                    // never a reason to overwrite the first result.
                    if (existing.Opcode != opcode ||
                        existing.RequestSessionId != sessionId ||
                        !SameInput(existing.RequestInput, input))
                    {
                        status = Protocol.Status.RequestMismatch;
                        return AdmissionKind.Error;
                    }
                    while (existing.State == RequestState.InFlight)
                        Monitor.Wait(Sync);
                    if (existing.State == RequestState.Committed)
                    {
                        cached = existing.Result;
                        return AdmissionKind.Replay;
                    }
                    status = Protocol.Status.RequestNotFound;
                    return AdmissionKind.Error;
                }

                if ((id == 0 && zeroIdReclaimed) ||
                    (id != 0 && (id <= rejectedThrough || reclaimed.Contains(id))))
                {
                    status = Protocol.Status.RequestNotFound;
                    return AdmissionKind.Error;
                }

                if (opcode == (uint)Protocol.Opcode.OpenSession && hasOpenRequest)
                {
                    status = Protocol.Status.RequestMismatch;
                    return AdmissionKind.Error;
                }

                // Unconfirmed records cannot be evicted. Full ledger means backpressure.
                if (entries.Count >= Capacity)
                {
                    status = Protocol.Status.LedgerFull;
                    return AdmissionKind.Error;
                }

                record = new RequestRecord();
                record.Id = id;
                record.Opcode = opcode;
                record.RequestSessionId = sessionId;
                record.SessionId = sessionId;
                record.RequestInput = input == null ? new byte[0] : (byte[])input.Clone();
                entries.Add(id, record);
                if (id != 0) AdvanceWindow(id);
                if (opcode == (uint)Protocol.Opcode.OpenSession)
                {
                    hasOpenRequest = true;
                    openRequestId = id;
                }
                return AdmissionKind.Proceed;
            }
        }

        internal void AttachRollback(RequestRecord record, Action rollback)
        {
            lock (Sync)
            {
                if (record.State == RequestState.InFlight) record.Rollback = rollback;
            }
        }

        internal void BindSession(RequestRecord record, ulong sessionId)
        {
            lock (Sync) { record.SessionId = sessionId; }
        }

        // Commit only fills a pre-allocated record: no dictionary insert, no queue
        // update, no allocation. This closes the fault window between creating a
        // resource and making its result observable for replay.
        internal void Commit(RequestRecord record, byte[] result)
        {
            lock (Sync)
            {
                if (record.State != RequestState.InFlight) return;
                record.Result = result;
                record.State = RequestState.Committed;
                Monitor.PulseAll(Sync);
            }
        }

        // Returns true when the caller must apply the rollback outside the lock.
        internal bool Abort(RequestRecord record, out Action rollback)
        {
            rollback = null;
            lock (Sync)
            {
                if (record.State != RequestState.InFlight) return false;
                rollback = record.Rollback;
                record.Rollback = null;
                record.State = RequestState.Cancelled;
                entries.Remove(record.Id);
                if (hasOpenRequest && openRequestId == record.Id)
                {
                    hasOpenRequest = false;
                    openRequestId = 0;
                }
                Reclaim(record.Id);
                Monitor.PulseAll(Sync);
                return true;
            }
        }

        internal Protocol.Status Query(ulong id, out byte[] result)
        {
            result = null;
            lock (Sync)
            {
                if (retired) return Protocol.Status.CallerExpired;
                RequestRecord record;
                if (!entries.TryGetValue(id, out record))
                    return reclaimed.Contains(id)
                        ? Protocol.Status.RequestNotFound
                        : Protocol.Status.RequestNotFound;
                if (record.State == RequestState.InFlight)
                    return Protocol.Status.ResultUndetermined;
                if (record.State == RequestState.Committed)
                {
                    result = record.Result;
                    return Protocol.Status.Ok;
                }
                return Protocol.Status.RequestNotFound;
            }
        }

        // Acknowledge means the caller consumed the result; the record is reclaimed
        // but its id stays in the bounded ring so a late replay cannot re-execute.
        internal Protocol.Status Acknowledge(ulong id)
        {
            lock (Sync)
            {
                if (retired) return Protocol.Status.CallerExpired;
                RequestRecord record;
                if (!entries.TryGetValue(id, out record))
                    return reclaimed.Contains(id) ? Protocol.Status.Ok : Protocol.Status.RequestNotFound;
                if (record.State == RequestState.InFlight || record.State == RequestState.Cancelling)
                    return Protocol.Status.ResultUndetermined;
                record.Rollback = null;
                entries.Remove(id);
                Reclaim(id);
                Monitor.PulseAll(Sync);
                return Protocol.Status.Ok;
            }
        }

        internal Protocol.Status Cancel(ulong id, out Action rollback)
        {
            rollback = null;
            lock (Sync)
            {
                if (retired) return Protocol.Status.CallerExpired;
                RequestRecord record;
                if (!entries.TryGetValue(id, out record))
                    return reclaimed.Contains(id) ? Protocol.Status.Ok : Protocol.Status.RequestNotFound;
                if (record.State == RequestState.InFlight)
                {
                    record.CancelRequested = true;
                    return Protocol.Status.ResultUndetermined;
                }
                if (record.State == RequestState.Cancelling)
                    return Protocol.Status.ResultUndetermined;
                record.State = RequestState.Cancelling;
                rollback = record.Rollback;
                return Protocol.Status.Ok;
            }
        }

        internal bool BeginRequestedCancel(RequestRecord record, out Action rollback)
        {
            rollback = null;
            lock (Sync)
            {
                if (!record.CancelRequested || record.State != RequestState.Committed)
                    return false;
                record.CancelRequested = false;
                record.State = RequestState.Cancelling;
                rollback = record.Rollback;
                return true;
            }
        }

        internal void CompleteCancel(ulong id, bool cleanupSucceeded)
        {
            lock (Sync)
            {
                RequestRecord record;
                if (!entries.TryGetValue(id, out record) || record.State != RequestState.Cancelling)
                    return;
                if (cleanupSucceeded)
                {
                    record.Rollback = null;
                    record.Result = null;
                    record.State = RequestState.Cancelled;
                    entries.Remove(id);
                    if (hasOpenRequest && openRequestId == id)
                    {
                        hasOpenRequest = false;
                        openRequestId = 0;
                    }
                    Reclaim(id);
                }
                else
                {
                    record.State = RequestState.Committed;
                }
                Monitor.PulseAll(Sync);
            }
        }

        internal bool ConsumeCancelRequest(RequestRecord record)
        {
            lock (Sync) return record.CancelRequested;
        }
        // Closing a session retires its caller and drops every record bound to
        // that session. Session close already released the resources, so no
        // rollback action is needed here.
        internal void RetireSession(ulong sessionId)
        {
            lock (Sync)
            {
                List<ulong> ids = new List<ulong>();
                foreach (KeyValuePair<ulong, RequestRecord> pair in entries)
                    if (pair.Value.SessionId == sessionId) ids.Add(pair.Key);
                foreach (ulong id in ids)
                {
                    entries.Remove(id);
                    if (hasOpenRequest && openRequestId == id)
                    {
                        hasOpenRequest = false;
                        openRequestId = 0;
                    }
                    Reclaim(id);
                }
                retired = true;
                Monitor.PulseAll(Sync);
            }
        }

        internal void ReclaimForTest(ulong id)
        {
            lock (Sync) Reclaim(id);
        }
    }
}
