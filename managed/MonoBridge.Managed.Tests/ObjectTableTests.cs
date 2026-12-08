using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Threading;

namespace MonoBridge.Managed
{
    public sealed class BridgeMemberFixture
    {
        public int Value = 5;
        public object Reference = new object();
        public int Add(int amount) { return Value + amount; }
    }
    internal static class ObjectTableTests
    {
        private static int checks;

        private static void Check(bool condition, string message)
        {
            checks++;
            if (!condition) throw new Exception(message);
        }

        private static void ObjectTableBasics()
        {
            ObjectTable table = new ObjectTable(1);
            object target = new object();

            ulong strong = table.AddStrong(target);
            Check(strong == 1, "first strong id must be 1");
            Check(table.StrongCount == 1, "strong count after add");

            ulong weak = table.AddWeak(strong);
            Check(weak == 2, "first weak id must be 2");
            Check(table.WeakCount == 1, "weak count after add");

            object found;
            Check(table.TryGetStrong(strong, out found), "strong lookup");
            Check(object.ReferenceEquals(found, target), "strong lookup target identity");

            ulong promoted = table.PromoteWeak(weak);
            Check(promoted == 3, "promotion must allocate a new strong id");
            Check(table.StrongCount == 2, "strong count after promotion");

            table.Release(weak);
            Check(table.PromoteWeak(weak) == 0, "released weak id must not promote");
            Check(table.WeakCount == 0, "weak count after release");

            object temporary = new object();
            ulong temporaryStrong = table.AddStrong(temporary);
            ulong temporaryWeak = table.AddWeak(temporaryStrong);
            table.Release(temporaryStrong);
            temporary = null;
            GC.Collect();
            GC.WaitForPendingFinalizers();
            Check(table.PromoteWeak(temporaryWeak) == 0, "collected weak target must not promote");

            table.Close();
            Check(table.StrongCount == 0, "strong count after close");
            Check(table.WeakCount == 0, "weak count after close");
        }

        private static void StatusMapping()
        {
            ObjectTable table = new ObjectTable(7);
            ulong strong = table.AddStrong(new object());
            ulong weak = table.AddWeak(strong);
            ulong promoted;
            object target;

            Check(table.PromoteWeak(999, 7, out promoted) == ObjectStatus.NotFound, "missing weak id");
            Check(table.PromoteWeak(strong, 7, out promoted) == ObjectStatus.WrongKind, "strong id is not weak");
            Check(table.PromoteWeak(weak, 8, out promoted) == ObjectStatus.WrongSession, "wrong session");
            Check(table.AddWeak(999, 7, out promoted) == ObjectStatus.NotFound, "missing strong id");
            Check(table.TryGetStrong(weak, 7, out target) == ObjectStatus.WrongKind, "weak id is not strong");

            object temporary = new object();
            ulong temporaryStrong = table.AddStrong(temporary);
            ulong temporaryWeak = table.AddWeak(temporaryStrong);
            table.Release(temporaryStrong);
            temporary = null;
            GC.Collect();
            GC.WaitForPendingFinalizers();
            Check(table.PromoteWeak(temporaryWeak, 7, out promoted) == ObjectStatus.Collected, "collected target");

            table.ExhaustIdsForTest();
            Check(table.AddStrong(new object(), out promoted) == ObjectStatus.IdExhausted, "id exhaustion");
            Check(table.PromoteWeak(weak, 7, out promoted) == ObjectStatus.IdExhausted, "promotion id exhaustion");
        }

        private static void SessionIsolation()
        {
            Session first = new Session(11);
            Session second = new Session(12);
            Protocol.Status status;
            Action rollback;

            Check(first.Dispatch(0, Protocol.Opcode.OpenSession, new byte[0], out status, out rollback) != null,
                  "open session");
            Check(status == Protocol.Status.Ok, "open status");

            byte[] empty = new byte[0];
            Check(first.Dispatch(12, Protocol.Opcode.Release, empty, out status, out rollback) == null,
                  "foreign session must be rejected");
            Check(status == Protocol.Status.WrongRuntime, "foreign session status");
            Check(second.Dispatch(11, Protocol.Opcode.Release, empty, out status, out rollback) == null,
                  "zero-table session must be rejected");
            Check(status == Protocol.Status.WrongRuntime, "foreign session status 2");

            byte[] idBytes = Protocol.U64(1);
            Check(first.Dispatch(11, Protocol.Opcode.MakeWeak, idBytes, out status, out rollback) == null,
                  "missing strong id must not create weak");
            Check(status == Protocol.Status.ObjectNotFound, "missing strong id status");

            Check(first.Dispatch(11, Protocol.Opcode.CloseSession, empty, out status, out rollback) != null,
                  "close session");
            Check(first.Dispatch(11, Protocol.Opcode.MakeWeak, idBytes, out status, out rollback) == null,
                  "closed session rejects operations");
            Check(status == Protocol.Status.ObjectExpired, "closed session status");

            Session recycled = new Session(11);
            Check(recycled.Dispatch(11, Protocol.Opcode.MakeWeak, idBytes, out status, out rollback) == null,
                  "recycled session has a fresh table");
            Check(status == Protocol.Status.ObjectNotFound, "recycled session status");
        }

        private static void WriteFrame(IntPtr frame, IntPtr inputAddress, Protocol.Opcode opcode,
                                       ulong caller, ulong session, ulong requestId, uint flags,
                                       int inputSize, int capacity, IntPtr outputAddress)
        {
            Protocol.WriteU32(frame, Protocol.OffAbiVersion, Protocol.AbiVersion);
            Protocol.WriteU32(frame, Protocol.OffFrameSize, Protocol.FrameSize);
            Protocol.WriteU32(frame, Protocol.OffOpcode, (uint)opcode);
            Protocol.WriteU32(frame, Protocol.OffFlags, flags);
            Protocol.WriteU64(frame, Protocol.OffCallerId, caller);
            Protocol.WriteU64(frame, Protocol.OffSessionId, session);
            Protocol.WriteU64(frame, Protocol.OffRequestId, requestId);
            Protocol.WriteU64(frame, Protocol.OffInputAddress, unchecked((ulong)inputAddress.ToInt64()));
            Protocol.WriteU32(frame, Protocol.OffInputSize, (uint)inputSize);
            Protocol.WriteU32(frame, Protocol.OffOutputCapacity, (uint)capacity);
            Protocol.WriteU64(frame, Protocol.OffOutputAddress, unchecked((ulong)outputAddress.ToInt64()));
            Protocol.WriteU32(frame, Protocol.OffOutputSize, 0);
            Protocol.WriteU32(frame, Protocol.OffStatus, 0);
        }

        private static Protocol.Status Call(IntPtr frame, IntPtr inputMemory, IntPtr output,
                                            Protocol.Opcode opcode, ulong caller, ulong session,
                                            byte[] input, int capacity, ulong requestId, uint flags)
        {
            if (input != null && input.Length > 0) Marshal.Copy(input, 0, inputMemory, input.Length);
            WriteFrame(frame, input == null || input.Length == 0 ? IntPtr.Zero : inputMemory,
                       opcode, caller, session, requestId, flags,
                       input == null ? 0 : input.Length, capacity, output);
            EntryPoint.Dispatch(frame);
            return (Protocol.Status)unchecked((int)Protocol.ReadU32(frame, Protocol.OffStatus));
        }

        private static Protocol.Status Call(IntPtr frame, IntPtr inputMemory, IntPtr output,
                                            Protocol.Opcode opcode, ulong caller, ulong session,
                                            byte[] input, int capacity, ulong requestId)
        {
            return Call(frame, inputMemory, output, opcode, caller, session, input, capacity,
                        requestId, 0);
        }

        private static Protocol.Status Call(IntPtr frame, IntPtr inputMemory, IntPtr output,
                                            Protocol.Opcode opcode, ulong caller, ulong session,
                                            byte[] input, int capacity)
        {
            return Call(frame, inputMemory, output, opcode, caller, session, input, capacity, 0UL);
        }

        private static byte[] ReadOutput(IntPtr frame, IntPtr output)
        {
            int size = unchecked((int)Protocol.ReadU32(frame, Protocol.OffOutputSize));
            byte[] bytes = new byte[size];
            if (size != 0) Marshal.Copy(output, bytes, 0, size);
            return bytes;
        }

        private static ulong Register(IntPtr frame, IntPtr output, ulong nonce)
        {
            Check(Call(frame, IntPtr.Zero, output, Protocol.Opcode.RegisterCaller, 0, 0,
                       null, 8, nonce) == Protocol.Status.Ok, "register caller status");
            ulong caller = unchecked((ulong)Marshal.ReadInt64(output, 0));
            Check(caller != 0, "caller id nonzero");
            return caller;
        }

        private static ulong OpenThroughEntryPoint(IntPtr frame, IntPtr inputMemory, IntPtr output,
                                                   ulong caller, ulong requestId)
        {
            Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller, 0,
                       null, 8, requestId) == Protocol.Status.Ok, "entry point open status");
            ulong session = unchecked((ulong)Marshal.ReadInt64(output, 0));
            Check(session != 0, "entry point returned a session id");
            return session;
        }

        private static ulong OpenThroughEntryPoint(IntPtr frame, IntPtr inputMemory, IntPtr output,
                                                   ulong caller)
        {
            const ulong openRequestId = 1;
            ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller, openRequestId);
            Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.Acknowledge, caller,
                       session, null, 0, openRequestId, Protocol.FlagTargetsRequest)
                  == Protocol.Status.Ok, "default open result acknowledged");
            return session;
        }

        private static void OutputCapacityPrecheck()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 1);
                Marshal.WriteInt64(output, 0, 0);
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.OpenSession, caller, 0,
                           null, 0) == Protocol.Status.InvalidArgument,
                      "insufficient output capacity rejected before dispatch");
                Check(Marshal.ReadInt64(output, 0) == 0, "no session id written on rejection");

                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, caller,
                           session, null, 8) == Protocol.Status.Ok, "capabilities output");
                Check(Protocol.ReadU32(output, 0) == 1, "capabilities value");

                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession, caller,
                           session, null, 0) == Protocol.Status.Ok, "close through entry point");
            }
            finally
            {
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void MultipleNativeSessions()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong callerA = Register(frame, output, 11);
                ulong callerB = Register(frame, output, 12);
                Check(callerA != callerB, "two registrations get distinct callers");
                ulong first = OpenThroughEntryPoint(frame, inputMemory, output, callerA);
                ulong second = OpenThroughEntryPoint(frame, inputMemory, output, callerB);
                Check(first != second, "each open owns an independent managed session");

                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerA,
                           first, null, 8) == Protocol.Status.Ok, "first session still alive");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerB,
                           second, null, 8) == Protocol.Status.Ok, "second session alive");
                // Every operation that touches a session must enforce its owner.
                Session firstManaged = EntryPoint.GetSessionForTest(first);
                ulong strong = firstManaged.Objects.AddStrong(new object());
                int strongBefore = firstManaged.Objects.StrongCount;
                int weakBefore = firstManaged.Objects.WeakCount;
                byte[] strongId = Protocol.U64(strong);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerB,
                           first, null, 8) == Protocol.Status.WrongRuntime,
                      "foreign caller cannot read another caller's session");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, callerB,
                           first, strongId, 8, 7001) == Protocol.Status.WrongRuntime,
                      "foreign caller cannot create an object handle");
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.Release, callerB,
                           first, strongId, 0) == Protocol.Status.WrongRuntime,
                      "foreign caller cannot release an object");
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession, callerB,
                           first, null, 0) == Protocol.Status.WrongRuntime,
                      "foreign caller cannot close the session");
                Check(firstManaged.Objects.StrongCount == strongBefore &&
                      firstManaged.Objects.WeakCount == weakBefore,
                      "foreign operations leave session objects unchanged");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerA,
                           first, null, 8) == Protocol.Status.Ok,
                      "owner retains access after foreign operations");

                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession, callerA,
                           first, null, 0) == Protocol.Status.Ok, "close first session");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerA,
                           first, null, 8) == Protocol.Status.ObjectExpired, "closed session rejected");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerB,
                           second, null, 8) == Protocol.Status.Ok,
                      "closing one caller does not affect the other");

                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession, callerB,
                           second, null, 0) == Protocol.Status.Ok, "close second session");
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession, callerA,
                           first, null, 0) == Protocol.Status.Ok,
                      "owner can retry close after its response was lost");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, callerB,
                           999, null, 8) == Protocol.Status.WrongRuntime, "unknown session status");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void RollbackOnWriteFailure()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 21);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                Check(managed != null, "session registered");
                ulong strong = managed.Objects.AddStrong(new object());
                Check(strong != 0, "strong object added");

                int weakBefore = managed.Objects.WeakCount;
                const ulong weakRequest = 1201;
                Protocol.FailNextWrite = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           Protocol.U64(strong), 8, weakRequest) == Protocol.Status.Overflow,
                      "write failure reported");
                // The resource stays committed and is recoverable by request id;
                // a retry replays it instead of publishing a second entry.
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           Protocol.U64(strong), 8, weakRequest) == Protocol.Status.Ok,
                      "replay after lost response");
                Check(managed.Objects.WeakCount == weakBefore + 1, "one weak entry total");
                Check(managed.Objects.StrongCount == 1, "strong entry untouched");
            }
            finally
            {
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void RollbackOnResultAllocationFailure()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 22);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                Check(managed != null, "session registered");
                ulong strong = managed.Objects.AddStrong(new object());
                int weakBefore = managed.Objects.WeakCount;
                byte[] idBytes = Protocol.U64(strong);

                Protocol.FailNextU64 = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8) == Protocol.Status.OutOfMemory,
                      "result allocation failure reported");
                Check(managed.Objects.WeakCount == weakBefore, "no entry on result allocation failure");
                Check(managed.Objects.StrongCount == 1, "strong entry untouched after OOM");
            }
            finally
            {
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void RollbackOnPublishFailure()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 23);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                ulong strong = managed.Objects.AddStrong(new object());
                int weakBefore = managed.Objects.WeakCount;
                byte[] idBytes = Protocol.U64(strong);

                Protocol.FailNextPublish = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 2301) == Protocol.Status.OutOfMemory,
                      "publish failure reported");
                Check(managed.Objects.WeakCount == weakBefore, "publish failure left no weak entry");
                Check(managed.Objects.StrongCount == 1, "publish failure left strong entry intact");

                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 2302) == Protocol.Status.Ok, "publish failure is recoverable with a new request id");
                Check(managed.Objects.WeakCount == weakBefore + 1, "recovery published one entry");
            }
            finally
            {
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void SessionIdExhaustion()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 31);
                EntryPoint.SealSessionIdsForTest();
                const ulong lastRequest = 3101;
                ulong last = OpenThroughEntryPoint(frame, inputMemory, output, caller, lastRequest);
                Check(last == ulong.MaxValue, "last session id is ulong.MaxValue");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller, 0,
                           null, 8, lastRequest) == Protocol.Status.Ok,
                      "committed open replays after allocator exhaustion");
                Check(unchecked((ulong)Marshal.ReadInt64(output, 0)) == last,
                      "replay preserves the last session id");
                ulong nextCaller = Register(frame, output, 32);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, nextCaller, 0,
                           null, 8, 3102) == Protocol.Status.IdExhausted,
                      "new caller cannot allocate after max id");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, caller,
                           last, null, 8) == Protocol.Status.Ok, "last session still usable");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        // Same (caller, request id) with an identical payload replays the committed
        // result; a different payload under the same id is rejected, never executed.
        private static void RequestReplayIsIdempotent()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 41);
                const ulong openRequest = 5001;
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller, openRequest);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller, 0,
                           null, 8, openRequest) == Protocol.Status.Ok, "open replay status");
                ulong replayed = unchecked((ulong)Marshal.ReadInt64(output, 0));
                Check(replayed == session, "open replay returns the same session id");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.GetCapabilities, caller,
                           replayed, null, 8) == Protocol.Status.Ok, "replayed session is live");

                Session managed = EntryPoint.GetSessionForTest(session);
                ulong strong = managed.Objects.AddStrong(new object());
                int weakBefore = managed.Objects.WeakCount;
                byte[] idBytes = Protocol.U64(strong);
                const ulong weakRequest = 5002;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, weakRequest) == Protocol.Status.Ok, "make weak with request id");
                ulong weak = unchecked((ulong)Marshal.ReadInt64(output, 0));
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, weakRequest) == Protocol.Status.Ok, "weak replay status");
                Check(unchecked((ulong)Marshal.ReadInt64(output, 0)) == weak,
                      "weak replay returns the same object id");
                Check(managed.Objects.WeakCount == weakBefore + 1, "replay created no second weak entry");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           Protocol.U64(999), 8, weakRequest) == Protocol.Status.RequestMismatch,
                      "same request id with different payload is rejected");
                Check(managed.Objects.WeakCount == weakBefore + 1, "mismatch created no entry");

                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller, 0,
                           null, 8, 5003) == Protocol.Status.RequestMismatch,
                      "caller cannot create a second session");
                Check(managed.Objects.WeakCount == weakBefore + 1,
                      "cross-session mismatch created no entry");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        // An unconfirmed result stays in the ledger until it is explicitly
        // acknowledged or cancelled. No capacity pressure can evict it.
        private static void LedgerCapacityBackpressure()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 51);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                ulong strong = managed.Objects.AddStrong(new object());
                byte[] idBytes = Protocol.U64(strong);

                int unconfirmed = 0;
                for (int i = 1; i <= RequestLedger.Capacity; ++i)
                {
                    Protocol.FailNextWrite = true;   // commit result, lose response
                    Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller,
                               session, idBytes, 8, (ulong)(1000 + i)) == Protocol.Status.Overflow,
                          "committed but unconfirmed creation");
                    ++unconfirmed;
                }
                Check(EntryPoint.LedgerCountForTest(caller) == RequestLedger.Capacity,
                      "all unconfirmed records retained");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 9999) == Protocol.Status.LedgerFull,
                      "full ledger applies backpressure");

                // Query the first unconfirmed result, then acknowledge it to free a slot.
                byte[] cached;
                Check(EntryPoint.GetLedgerForTest(caller).Query(1001, out cached) == Protocol.Status.Ok,
                      "unconfirmed result is queryable");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.Acknowledge, caller, session,
                           null, 0, 1001, Protocol.FlagTargetsRequest) == Protocol.Status.Ok,
                      "acknowledge reclaims one record");
                Check(EntryPoint.LedgerCountForTest(caller) == RequestLedger.Capacity - 1,
                      "acknowledged record reclaimed");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 9999) == Protocol.Status.Ok,
                      "capacity available after acknowledgement");

                // A replay of an acknowledged id cannot re-execute.
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 1001) == Protocol.Status.RequestNotFound,
                      "acknowledged id cannot be replayed into a new resource");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        // The ledger accepts late arrivals within a bounded reorder window,
        // then permanently rejects unseen ids below its monotonic lower bound.
        private static void RequestWatermarkRejectsOldIds()
        {
            RequestLedger ledger = new RequestLedger();
            byte[] cached;
            RequestRecord record;
            Protocol.Status status;
            Check(ledger.Admit(257, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                               out cached, out record, out status) == AdmissionKind.Proceed,
                  "high request id admitted");
            ledger.Commit(record, new byte[0]);
            Check(ledger.Acknowledge(257) == Protocol.Status.Ok,
                  "high request id acknowledged");

            RequestLedger liveLedger = new RequestLedger();
            Check(liveLedger.Admit(1, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                                   out cached, out record, out status) == AdmissionKind.Proceed,
                  "low request admitted before the watermark advances");
            liveLedger.Commit(record, new byte[0]);
            Check(liveLedger.Admit(257, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                                   out cached, out record, out status) == AdmissionKind.Proceed,
                  "later request advances watermark around a live entry");
            RequestRecord latestRecord = record;
            liveLedger.Commit(latestRecord, new byte[0]);
            Check(liveLedger.Admit(1, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                                  out cached, out record, out status) == AdmissionKind.Replay,
                  "live request below watermark remains replayable");

            RequestLedger reclaimedLedger = new RequestLedger();
            Check(reclaimedLedger.Admit(1, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                                        out cached, out record, out status) == AdmissionKind.Proceed,
                  "terminal-record request admitted");
            reclaimedLedger.Commit(record, new byte[0]);
            Check(reclaimedLedger.Acknowledge(1) == Protocol.Status.Ok,
                  "terminal record initially acknowledged");
            Check(reclaimedLedger.Admit(257, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                                        out cached, out record, out status) == AdmissionKind.Proceed,
                  "sequence advancement moves past old tombstone");
            reclaimedLedger.Commit(record, new byte[0]);
            Check(reclaimedLedger.Acknowledge(257) == Protocol.Status.Ok,
                  "newer terminal record acknowledged");
            Check(reclaimedLedger.Admit(1, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                                        out cached, out record, out status) == AdmissionKind.Error &&
                  status == Protocol.Status.RequestNotFound,
                  "reclaimed old request stays rejected after tombstone eviction");

            Check(ledger.Admit(1, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                               out cached, out record, out status) == AdmissionKind.Error &&
                  status == Protocol.Status.RequestNotFound,
                  "old unseen request id is permanently rejected");
            Check(ledger.Admit(2, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                               out cached, out record, out status) == AdmissionKind.Proceed,
                  "out-of-order request within window remains admissible");

            ledger.Commit(record, new byte[0]);
            Check(ledger.Acknowledge(2) == Protocol.Status.Ok,
                  "late request id acknowledged");
            Check(ledger.Admit(1, (uint)Protocol.Opcode.GetCapabilities, 0, null,
                               out cached, out record, out status) == AdmissionKind.Error &&
                  status == Protocol.Status.RequestNotFound,
                  "old id stays rejected after late admission");
        }

        // Two threads submit the same (caller, request id) with a barrier inside
        // Session.Dispatch. Only one may create the object; the other waits.
        private static void ConcurrentSameRequestExecutesOnce()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 61);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                ulong strong = managed.Objects.AddStrong(new object());
                int weakBefore = managed.Objects.WeakCount;
                byte[] idBytes = Protocol.U64(strong);
                const ulong requestId = 7001UL;

                Protocol.Status statusA = Protocol.Status.Ok;
                Protocol.Status statusB = Protocol.Status.Ok;
                ulong idA = 0;
                ulong idB = 0;
                Exception error = null;
                Thread worker = new Thread(delegate()
                {
                    try
                    {
                        statusB = Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak,
                                       caller, session, idBytes, 8, requestId);
                        idB = unchecked((ulong)Marshal.ReadInt64(output, 0));
                    }
                    catch (Exception exception) { error = exception; }
                });
                worker.Start();
                statusA = Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak,
                               caller, session, idBytes, 8, requestId);
                idA = unchecked((ulong)Marshal.ReadInt64(output, 0));
                worker.Join(TimeSpan.FromSeconds(5));
                Check(error == null, "concurrent replay had no exception");
                Check(statusA == Protocol.Status.Ok && statusB == Protocol.Status.Ok,
                      "both concurrent calls succeeded");
                Check(idA == idB, "both calls observed the same object id");
                Check(managed.Objects.WeakCount == weakBefore + 1,
                      "concurrent replay created exactly one weak entry");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        // Rejecting invalid sessions must not allocate caller ledgers: a flood of
        // creations aimed at unknown sessions leaves no ledger state behind.
        private static void InvalidSessionsDoNotCreateLedgers()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 71);
                Check(EntryPoint.LedgerCountForTest(caller) == 0, "registration creates no ledger records");
                for (ulong id = 900; id < 1000; ++id)
                {
                    Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, id,
                               Protocol.U64(1), 8, id) == Protocol.Status.WrongRuntime,
                          "invalid session rejected before ledger admission");
                }
                Check(EntryPoint.LedgerCountForTest(caller) == 0,
                      "invalid sessions left no ledger records");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        // Holding a session's monitor while a creation is admitted proves the
        // close gate and ledger admission share one serialized boundary.
        private static void CloseCoordinatesAdmittedCreation()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 81);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                RequestLedger ledger = EntryPoint.GetLedgerForTest(caller);
                Protocol.Status workerStatus = Protocol.Status.ManagedException;
                Protocol.Status closeStatus = Protocol.Status.ManagedException;
                Thread worker = new Thread(delegate()
                {
                    workerStatus = Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak,
                                        caller, session, Protocol.U64(1), 8, 8001);
                });
                Thread closer = new Thread(delegate()
                {
                    closeStatus = Call(frame, inputMemory, IntPtr.Zero,
                                       Protocol.Opcode.CloseSession, caller, session, null, 0);
                });

                lock (ledger.Sync)
                {
                    worker.Start();
                    DateTime deadline = DateTime.UtcNow.AddSeconds(5);
                    while (managed.Admitted == 0 && DateTime.UtcNow < deadline)
                        Thread.Yield();
                    Check(managed.Admitted == 1,
                          "request is admitted before waiting for the ledger");
                    closer.Start();
                    Check(!closer.Join(TimeSpan.FromMilliseconds(80)),
                          "close waits for the admitted creation");
                }

                Check(worker.Join(TimeSpan.FromSeconds(5)), "worker finished");
                Check(closer.Join(TimeSpan.FromSeconds(5)), "closer finished");
                Check(workerStatus == Protocol.Status.ObjectNotFound,
                      "worker creation had no strong root");
                Check(closeStatus == Protocol.Status.Ok, "close completed after drain");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }
        // A fault injected between resource creation and ledger commit must roll
        // the resource back and leave no replayable record; a retry succeeds.
        private static void CommitStageFaultIsAtomic()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 91);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                ulong strong = managed.Objects.AddStrong(new object());
                int weakBefore = managed.Objects.WeakCount;
                byte[] idBytes = Protocol.U64(strong);

                Protocol.FailNextLedgerCommit = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 9001) == Protocol.Status.ManagedException,
                      "commit-stage fault reported");
                Check(managed.Objects.WeakCount == weakBefore,
                      "commit fault rolled the resource back");
                Check(EntryPoint.LedgerCountForTest(caller) == 0,
                      "commit fault left no replay record");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 9002) == Protocol.Status.Ok,
                      "retry with a new request id succeeds after commit fault");
                Check(managed.Objects.WeakCount == weakBefore + 1,
                      "retry published exactly one entry");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        // Query on an in-flight request reports ResultUndetermined; after commit
        // it returns the bytes, and Cancel on a committed record reclaims it.
        private static void QueryUndeterminedAndCancelCommitted()
        {
            EntryPoint.ResetForTest();
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 101);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session managed = EntryPoint.GetSessionForTest(session);
                ulong strong = managed.Objects.AddStrong(new object());
                byte[] idBytes = Protocol.U64(strong);

                Protocol.FailNextWrite = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.MakeWeak, caller, session,
                           idBytes, 8, 9501) == Protocol.Status.Overflow,
                      "creation committed but response lost");
                byte[] cached;
                Check(EntryPoint.GetLedgerForTest(caller).Query(9501, out cached) == Protocol.Status.Ok,
                      "committed result queryable");
                Check(cached != null && cached.Length == 8, "cached result has object id");

                Protocol.FailNextCleanup = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.CancelRequest, caller,
                           session, null, 0, 9501, Protocol.FlagTargetsRequest)
                      == Protocol.Status.ManagedException, "failed cleanup remains retryable");
                Check(managed.Objects.WeakCount == 1, "failed cleanup retains the weak handle");
                Check(EntryPoint.LedgerCountForTest(caller) == 1,
                      "failed cleanup retains its ledger record");

                Check(Call(frame, inputMemory, output, Protocol.Opcode.CancelRequest, caller,
                           session, null, 0, 9501, Protocol.FlagTargetsRequest)
                      == Protocol.Status.Ok, "repeated cancel completes cleanup");
                Check(managed.Objects.WeakCount == 0, "cancel reclaimed the committed weak handle");
                Check(EntryPoint.LedgerCountForTest(caller) == 0, "cancel reclaimed record");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.QueryRequest, caller,
                           session, null, 8, 9501, Protocol.FlagTargetsRequest)
                      == Protocol.Status.RequestNotFound, "cancelled id is not queryable");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void OpenSessionResponseLossIsRecoverable()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 111);
                Protocol.FailNextWrite = true;
                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller,
                           0, null, 8, 9601) == Protocol.Status.Overflow,
                      "open committed before response write failed");

                Check(Call(frame, inputMemory, output, Protocol.Opcode.QueryRequest, caller,
                           0, null, 8, 9601, Protocol.FlagTargetsRequest) == Protocol.Status.Ok,
                      "lost open result is queryable");
                ulong recovered = unchecked((ulong)Marshal.ReadInt64(output, 0));
                Check(recovered == 1, "query returned original session id");
                Session managed = EntryPoint.GetSessionForTest(recovered);
                Check(managed != null && !managed.Closed, "recovered session remains live");

                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller,
                           0, null, 8, 9601) == Protocol.Status.Ok,
                      "replaying original open succeeds");
                Check(unchecked((ulong)Marshal.ReadInt64(output, 0)) == recovered,
                      "replay returns the same session");
                Check(Call(frame, inputMemory, output, Protocol.Opcode.OpenSession, caller,
                           0, null, 8, 9602) == Protocol.Status.RequestMismatch,
                      "pending open reserves the caller lifecycle");

                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.Acknowledge, caller,
                           0, null, 0, 9601, Protocol.FlagTargetsRequest) == Protocol.Status.Ok,
                      "recovered open can be acknowledged");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void CloseResponseLossCanBeRetried()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            try
            {
                ulong caller = Register(frame, output, 121);
                ulong foreignCaller = Register(frame, output, 122);
                ulong session = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession,
                           caller, session, null, 0, 9701) == Protocol.Status.Ok,
                      "initial close succeeds");
                Check(EntryPoint.GetSessionForTest(session) == null,
                      "successful close retires the session");
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession,
                           caller, session, null, 0, 9702) == Protocol.Status.Ok,
                      "owner can retry a close whose response was lost");
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession,
                           foreignCaller, session, null, 0, 9703) == Protocol.Status.WrongRuntime,
                      "another caller cannot use the retired session tombstone");
                ulong otherSession = OpenThroughEntryPoint(frame, inputMemory, output, foreignCaller);
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession,
                           caller, otherSession, null, 0, 9704) == Protocol.Status.WrongRuntime,
                      "retry does not affect another caller's session");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void SessionsOwnIndependentLocks()
        {
            Session a = new Session(1);
            Session b = new Session(2);
            Check(!object.ReferenceEquals(a.SyncForTest, b.SyncForTest),
                  "sessions use independent locks");

            bool workerEntered = false;
            bool workerDone = false;
            Exception workerError = null;
            Thread worker = new Thread(delegate()
            {
                workerEntered = true;
                try
                {
                    Protocol.Status status;
                    Action rollback;
                    byte[] bytes = a.Dispatch(1, Protocol.Opcode.GetCapabilities,
                                              new byte[0], out status, out rollback);
                    if (bytes == null || status != Protocol.Status.Ok)
                        throw new Exception("worker session dispatch failed");
                    workerDone = true;
                }
                catch (Exception exception) { workerError = exception; }
            });
            lock (a.SyncForTest)
            {
                worker.Start();
                while (!workerEntered) Thread.Sleep(1);
                Protocol.Status mainStatus;
                Action unused;
                byte[] mainBytes = b.Dispatch(2, Protocol.Opcode.GetCapabilities,
                                              new byte[0], out mainStatus, out unused);
                Check(mainBytes != null && mainStatus == Protocol.Status.Ok,
                      "b dispatch is not blocked by a's lock");
                Check(!workerDone, "a dispatch is blocked by its own lock");
            }
            Check(worker.Join(TimeSpan.FromSeconds(2)), "worker finished after lock release");
            Check(workerError == null, "concurrent session had no error");
        }


        private static void CloseHasSingleOwner()
        {
            Session session = new Session(77, 9);
            Check(session.BeginClose(), "first close owns cleanup");
            Check(!session.BeginClose(), "second close cannot own cleanup concurrently");
            session.CancelClose();
            Check(session.BeginClose(), "close can retry after cleanup failure");
        }

        private static void CloseWaitInterruptionCanBeRetried()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr output = Marshal.AllocHGlobal(8);
            IntPtr inputMemory = Marshal.AllocHGlobal(8);
            Session managed = null;
            Thread closer = null;
            bool admitted = false;
            try
            {
                ulong caller = Register(frame, output, 123);
                ulong sessionId = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                managed = EntryPoint.GetSessionForTest(sessionId);
                admitted = managed.TryAdmit();
                Check(admitted, "test operation is admitted");

                Protocol.Status firstStatus = Protocol.Status.ProtocolError;
                closer = new Thread(delegate()
                {
                    firstStatus = Call(frame, inputMemory, IntPtr.Zero,
                                       Protocol.Opcode.CloseSession, caller, sessionId,
                                       null, 0, 9801);
                });
                closer.IsBackground = true;
                closer.Start();

                DateTime deadline = DateTime.UtcNow.AddSeconds(3);
                while (!managed.Closing && DateTime.UtcNow < deadline) Thread.Sleep(1);
                Check(managed.Closing, "close owns the gate while draining operations");
                closer.Interrupt();
                Check(closer.Join(TimeSpan.FromSeconds(3)), "interrupted close returns");
                Check(firstStatus == Protocol.Status.ManagedException,
                      "interrupted wait reports a managed exception");
                Check(!managed.Closing, "interrupted close releases its gate");

                managed.Complete();
                admitted = false;
                Check(Call(frame, inputMemory, IntPtr.Zero, Protocol.Opcode.CloseSession,
                           caller, sessionId, null, 0, 9802) == Protocol.Status.Ok,
                      "close retry succeeds after admitted work drains");
                Check(managed.Closed, "successful retry closes the session");
            }
            finally
            {
                if (admitted && managed != null) managed.Complete();
                if (closer != null && closer.IsAlive) closer.Join(TimeSpan.FromSeconds(3));
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(frame);
            }
        }

        private static void AppendString(List<byte> bytes, string value)
        {
            byte[] encoded = System.Text.Encoding.UTF8.GetBytes(value);
            Protocol.AppendU32(bytes, (uint)encoded.Length);
            bytes.AddRange(encoded);
        }

        private static byte[] MemberName(string member)
        {
            List<byte> bytes = new List<byte>();
            AppendString(bytes, typeof(ObjectTableTests).Assembly.GetName().Name);
            AppendString(bytes, "MonoBridge.Managed");
            AppendString(bytes, "BridgeMemberFixture");
            AppendString(bytes, member);
            return bytes.ToArray();
        }

        private static byte[] U32Bytes(uint value)
        {
            List<byte> bytes = new List<byte>();
            Protocol.AppendU32(bytes, value);
            return bytes.ToArray();
        }

        private static void AppendBytes(List<byte> target, byte[] value)
        {
            target.AddRange(value);
        }

        private static byte[] MemberRequest(Session session, Protocol.Opcode opcode, byte[] input,
                                            out Protocol.Status status, out Action rollback)
        {
            return session.Dispatch(session.Id, opcode, input, out status, out rollback);
        }

        private static void ManagedMemberDispatch()
        {
            IntPtr frame = Marshal.AllocHGlobal(Protocol.FrameSize);
            IntPtr inputMemory = Marshal.AllocHGlobal(4096);
            IntPtr output = Marshal.AllocHGlobal(4096);
            try
            {
                ulong caller = Register(frame, output, 301);
                ulong sessionId = OpenThroughEntryPoint(frame, inputMemory, output, caller);
                Session session = EntryPoint.GetSessionForTest(sessionId);
                BridgeMemberFixture fixture = new BridgeMemberFixture();
                ulong targetId = session.Objects.AddStrong(fixture);

                byte[] bindMethod = MemberName("Add");
                List<byte> methodRequest = new List<byte>(bindMethod);
                Protocol.AppendU32(methodRequest, (uint)Protocol.ValueKind.Int32);
                Protocol.AppendU32(methodRequest, 0);
                Protocol.AppendU32(methodRequest, 1);
                Protocol.AppendU32(methodRequest, (uint)Protocol.ValueKind.Int32);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.BindMethod, caller,
                           sessionId, methodRequest.ToArray(), 4096, 8101) == Protocol.Status.Ok,
                      "entry point method bind succeeds");
                ulong methodId = unchecked((ulong)BitConverter.ToInt64(ReadOutput(frame, output), 0));

                List<byte> invoke = new List<byte>();
                Protocol.AppendU64(invoke, methodId);
                Protocol.AppendU64(invoke, targetId);
                Protocol.AppendU32(invoke, 1);
                Protocol.AppendU32(invoke, (uint)Protocol.ValueKind.Int32);
                Protocol.AppendU32(invoke, 4);
                Protocol.AppendU32(invoke, 7);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.Invoke, caller,
                           sessionId, invoke.ToArray(), 4096, 8102) == Protocol.Status.Ok,
                      "entry point invocation succeeds");
                Protocol.ByteReader resultReader = new Protocol.ByteReader(ReadOutput(frame, output));
                Protocol.ValueKind resultKind;
                uint resultLength;
                uint resultValue;
                Check(Protocol.TryReadKindAndLength(resultReader, out resultKind, out resultLength) &&
                      resultKind == Protocol.ValueKind.Int32 && resultLength == 4 &&
                      resultReader.TryU32(out resultValue) && resultReader.Remaining == 0 && resultValue == 12,
                      "entry point invocation returns encoded int32");

                List<byte> bindField = new List<byte>(MemberName("Value"));
                Protocol.AppendU32(bindField, (uint)Protocol.ValueKind.Int32);
                Protocol.AppendU32(bindField, 0);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.BindField, caller,
                           sessionId, bindField.ToArray(), 4096, 8103) == Protocol.Status.Ok,
                      "entry point field bind succeeds");
                ulong fieldId = unchecked((ulong)BitConverter.ToInt64(ReadOutput(frame, output), 0));

                List<byte> read = new List<byte>();
                Protocol.AppendU64(read, fieldId);
                Protocol.AppendU64(read, targetId);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.ReadField, caller,
                           sessionId, read.ToArray(), 4096, 8104) == Protocol.Status.Ok,
                      "entry point field read succeeds");
                Check(fixture.Value == 5 && BitConverter.ToInt32(ReadOutput(frame, output), 8) == 5,
                      "entry point field read returns encoded value");

                List<byte> write = new List<byte>(read);
                Protocol.AppendU32(write, (uint)Protocol.ValueKind.Int32);
                Protocol.AppendU32(write, 4);
                Protocol.AppendU32(write, 19);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.WriteField, caller,
                           sessionId, write.ToArray(), 4096, 8105) == Protocol.Status.Ok &&
                      fixture.Value == 19, "entry point field write succeeds");

                List<byte> bindReference = new List<byte>(MemberName("Reference"));
                Protocol.AppendU32(bindReference, (uint)Protocol.ValueKind.ObjectId);
                Protocol.AppendU32(bindReference, 0);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.BindField, caller,
                           sessionId, bindReference.ToArray(), 4096, 8106) == Protocol.Status.Ok,
                      "entry point reference field bind succeeds");
                ulong referenceFieldId = unchecked((ulong)BitConverter.ToInt64(ReadOutput(frame, output), 0));
                List<byte> clearReference = new List<byte>();
                Protocol.AppendU64(clearReference, referenceFieldId);
                Protocol.AppendU64(clearReference, targetId);
                Protocol.AppendU32(clearReference, (uint)Protocol.ValueKind.Null);
                Protocol.AppendU32(clearReference, 0);
                Check(Call(frame, inputMemory, output, Protocol.Opcode.WriteField, caller,
                           sessionId, clearReference.ToArray(), 4096, 8107) == Protocol.Status.Ok &&
                      fixture.Reference == null, "entry point permits null reference field writes");
            }
            finally
            {
                EntryPoint.ResetForTest();
                Marshal.FreeHGlobal(output);
                Marshal.FreeHGlobal(inputMemory);
                Marshal.FreeHGlobal(frame);
            }
        }
        private static int failures;

        private static void Run(string name, Action test)
        {
            try
            {
                EntryPoint.ResetForTest();
                Protocol.FailNextWrite = false;
                Protocol.FailNextU64 = false;
                Protocol.FailNextPublish = false;
                Protocol.FailNextLedgerCommit = false;
                Protocol.FailNextLedgerAck = false;
                Protocol.FailNextCleanup = false;
                test();
                Console.WriteLine("PASS " + name);
            }
            catch (Exception exception)
            {
                ++failures;
                Console.Error.WriteLine("FAIL " + name + ": " + exception.GetType().FullName + ": " + exception.Message);
            }
        }

        internal static int Main()
        {
            Run("ObjectTableBasics", ObjectTableBasics);
            Run("ManagedMemberDispatch", ManagedMemberDispatch);
            Run("StatusMapping", StatusMapping);
            Run("SessionIsolation", SessionIsolation);
            Run("OutputCapacityPrecheck", OutputCapacityPrecheck);
            Run("MultipleNativeSessions", MultipleNativeSessions);
            Run("RollbackOnWriteFailure", RollbackOnWriteFailure);
            Run("RollbackOnResultAllocationFailure", RollbackOnResultAllocationFailure);
            Run("RollbackOnPublishFailure", RollbackOnPublishFailure);
            Run("SessionIdExhaustion", SessionIdExhaustion);
            Run("RequestReplayIsIdempotent", RequestReplayIsIdempotent);
            Run("LedgerCapacityBackpressure", LedgerCapacityBackpressure);
            Run("RequestWatermarkRejectsOldIds", RequestWatermarkRejectsOldIds);
            Run("ConcurrentSameRequestExecutesOnce", ConcurrentSameRequestExecutesOnce);
            Run("InvalidSessionsDoNotCreateLedgers", InvalidSessionsDoNotCreateLedgers);
            Run("CloseCoordinatesAdmittedCreation", CloseCoordinatesAdmittedCreation);
            Run("CommitStageFaultIsAtomic", CommitStageFaultIsAtomic);
            Run("QueryUndeterminedAndCancelCommitted", QueryUndeterminedAndCancelCommitted);
            Run("OpenSessionResponseLossIsRecoverable", OpenSessionResponseLossIsRecoverable);
            Run("CloseResponseLossCanBeRetried", CloseResponseLossCanBeRetried);
            Run("SessionsOwnIndependentLocks", SessionsOwnIndependentLocks);
            Run("CloseHasSingleOwner", CloseHasSingleOwner);
            Run("CloseWaitInterruptionCanBeRetried", CloseWaitInterruptionCanBeRetried);
            Console.WriteLine("managed_bridge=" + checks + " failures=" + failures);
            return failures == 0 ? 0 : 1;
        }
    }
}
