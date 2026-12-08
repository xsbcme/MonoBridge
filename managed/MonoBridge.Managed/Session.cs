using System;
using System.Collections.Generic;
using System.Threading;

namespace MonoBridge.Managed
{
    internal sealed partial class Session
    {
        private readonly ulong sessionId;
        private readonly ulong ownerCallerId;
        private readonly object sync;
        private readonly ObjectTable objects;
        private readonly BindingTable bindings = new BindingTable();
        private bool closed;
        private bool closing;
        private int admitted;

        internal Session(ulong id) : this(id, 0, new object()) { }

        internal Session(ulong id, ulong callerId) : this(id, callerId, new object()) { }

        internal Session(ulong id, object sharedSync) : this(id, 0, sharedSync) { }

        internal Session(ulong id, ulong callerId, object sharedSync)
        {
            sessionId = id;
            ownerCallerId = callerId;
            sync = sharedSync ?? new object();
            objects = new ObjectTable(id, sync);
        }

        internal ulong Id { get { return sessionId; } }
        internal ulong OwnerCallerId { get { return ownerCallerId; } }
        internal ObjectTable Objects { get { return objects; } }
        internal bool Closed { get { lock (sync) return closed; } }
        internal bool Closing { get { lock (sync) return closing; } }
        internal int Admitted { get { lock (sync) return admitted; } }
        // Deterministic concurrency check: distinct sessions must own distinct locks.
        internal object SyncForTest { get { return sync; } }

        // Session-level gate used by EntryPoint to coordinate close with admitted
        // requests. The caller ledger gate and this gate share one lock (sync), so
        // closing cannot slip between ledger admission and session dispatch.
        internal bool TryAdmit()
        {
            lock (sync)
            {
                if (closed || closing) return false;
                ++admitted;
                return true;
            }
        }

        internal void Complete()
        {
            lock (sync)
            {
                if (admitted > 0) --admitted;
                Monitor.PulseAll(sync);
            }
        }

        internal bool BeginClose()
        {
            lock (sync)
            {
                if (closed || closing) return false;
                closing = true;
                return true;
            }
        }

        internal void WaitForAdmitted()
        {
            lock (sync)
            {
                while (admitted > 0) Monitor.Wait(sync);
            }
        }

        internal void CancelClose()
        {
            lock (sync)
            {
                if (!closed) closing = false;
                Monitor.PulseAll(sync);
            }
        }

        private static byte[] U32(uint value)
        {
            List<byte> output = new List<byte>(4);
            Protocol.AppendU32(output, value);
            return output.ToArray();
        }

        private static Protocol.Status Map(ObjectStatus status)
        {
            switch (status)
            {
            case ObjectStatus.Ok: return Protocol.Status.Ok;
            case ObjectStatus.NotFound: return Protocol.Status.ObjectNotFound;
            case ObjectStatus.WrongKind: return Protocol.Status.ObjectTypeMismatch;
            case ObjectStatus.WrongSession: return Protocol.Status.WrongRuntime;
            case ObjectStatus.Collected: return Protocol.Status.ObjectCollected;
            case ObjectStatus.IdExhausted: return Protocol.Status.IdExhausted;
            default: return Protocol.Status.ManagedException;
            }
        }

        // Used by EntryPoint when an OpenSession result cannot be written back:
        // the session was never observed by the caller, so it is discarded.
        internal void Discard()
        {
            lock (sync)
            {
                objects.Close(sessionId);
                bindings.Close();
                closed = true;
            }
        }

        internal byte[] Dispatch(ulong frameSession, Protocol.Opcode opcode,
                                 byte[] input, out Protocol.Status status, out Action rollback)
        {
            status = Protocol.Status.Ok;
            rollback = null;

            // OpenSession is the only request allowed to carry session 0. Every
            // other request must match the session that was handed to the caller.
            if (opcode == Protocol.Opcode.OpenSession)
            {
                if (frameSession != 0)
                {
                    status = Protocol.Status.WrongRuntime;
                    return null;
                }
            }
            else if (frameSession != sessionId)
            {
                status = Protocol.Status.WrongRuntime;
                return null;
            }

            if (input == null) input = new byte[0];
            if (input.Length > Protocol.MaxInputBytes)
            {
                status = Protocol.Status.InvalidArgument;
                return null;
            }

            // One monitor covers session state and the object table. Result bytes
            // are created before the object entry is published, so a failure while
            // building the return buffer cannot leave an orphaned object ID.
            lock (sync)
            {
                if (closed && opcode != Protocol.Opcode.CloseSession)
                {
                    status = Protocol.Status.ObjectExpired;
                    return null;
                }

                ulong id;
                ulong newId;
                object target;
                ObjectStatus objectState;
                // Lexical reservation guard. Setting/clearing this is part of the
                // try block, so no exception can create a gap between reserving an
                // id and having a rollback path. The finally belongs to the same
                // lock scope and Monitor is reentrant, so RollbackReserve is safe.
                ulong pendingReserve = 0;
                try
                {
                    switch (opcode)
                    {
                    case Protocol.Opcode.OpenSession:
                        rollback = delegate { Discard(); };
                        return Protocol.U64(sessionId);
                    case Protocol.Opcode.GetCapabilities:
                        return U32(1u);
                    case Protocol.Opcode.MakeWeak:
                        if (!Protocol.TryReadId(input, out id))
                        {
                            status = Protocol.Status.InvalidArgument;
                            return null;
                        }
                        objectState = objects.TryGetStrong(id, frameSession, out target);
                        if (objectState != ObjectStatus.Ok)
                        {
                            status = Map(objectState);
                            return null;
                        }
                        objectState = objects.ReserveId(frameSession, out newId);
                        if (objectState != ObjectStatus.Ok)
                        {
                            status = Map(objectState);
                            return null;
                        }
                        // Both guards are installed before the result is built.
                        pendingReserve = newId;
                        rollback = delegate { objects.RollbackReserve(newId, frameSession); };
                        byte[] weakResult = Protocol.U64(newId);
                        objects.PublishWeak(newId, frameSession, target);
                        pendingReserve = 0; // ownership transferred; write-back guard remains
                        return weakResult;
                    case Protocol.Opcode.PromoteWeak:
                        if (!Protocol.TryReadId(input, out id))
                        {
                            status = Protocol.Status.InvalidArgument;
                            return null;
                        }
                        objectState = objects.TryCollectWeak(id, frameSession, out target);
                        if (objectState != ObjectStatus.Ok)
                        {
                            status = Map(objectState);
                            return null;
                        }
                        objectState = objects.ReserveId(frameSession, out newId);
                        if (objectState != ObjectStatus.Ok)
                        {
                            status = Map(objectState);
                            return null;
                        }
                        pendingReserve = newId;
                        rollback = delegate { objects.RollbackReserve(newId, frameSession); };
                        byte[] strongResult = Protocol.U64(newId);
                        objects.PublishStrong(newId, frameSession, target);
                        pendingReserve = 0;
                        return strongResult;
                    case Protocol.Opcode.Release:
                        if (!Protocol.TryReadId(input, out id))
                        {
                            status = Protocol.Status.InvalidArgument;
                            return null;
                        }
                        objectState = objects.Release(id, frameSession);
                        if (objectState != ObjectStatus.Ok && objectState != ObjectStatus.NotFound)
                        {
                            status = Map(objectState);
                            return null;
                        }
                        return new byte[0];
                    case Protocol.Opcode.CloseSession:
                        objects.Close(sessionId);
                        bindings.Close();
                        closed = true;
                        return new byte[0];
                    case Protocol.Opcode.BindMethod:
                    case Protocol.Opcode.BindField:
                    case Protocol.Opcode.Invoke:
                    case Protocol.Opcode.ReadField:
                    case Protocol.Opcode.WriteField:
                        return DispatchMember(frameSession, opcode, input, out status, out rollback);
                    default:
                        status = Protocol.Status.ProtocolError;
                        return null;
                    }
                }
                catch (OverflowException)
                {
                    status = Protocol.Status.Overflow;
                    return null;
                }
                catch (OutOfMemoryException)
                {
                    status = Protocol.Status.OutOfMemory;
                    return null;
                }
                catch (Exception)
                {
                    status = Protocol.Status.ManagedException;
                    return null;
                }
                finally
                {
                    // Covers failures after reservation but before publish, including
                    // an exception while constructing the rollback delegate itself.
                    if (pendingReserve != 0)
                    {
                        try { objects.RollbackReserve(pendingReserve, frameSession); }
                        catch (Exception) { /* primary failure takes precedence */ }
                    }
                }
            }
        }
    }
}
