using System;
using System.Collections.Generic;

namespace MonoBridge.Managed
{
    // Distinct outcomes prevent a single "zero means failure" value from hiding
    // whether a binding must be renewed, a target was collected, or IDs ran out.
    internal enum ObjectStatus
    {
        Ok = 0,
        NotFound = 1,
        WrongKind = 2,
        WrongSession = 3,
        Collected = 4,
        IdExhausted = 5
    }

    // Owns every managed object identity exposed to native code. Native code only ever
    // sees monotonically increasing IDs; GC-visible object references stay inside this
    // table and inside short-lived managed locals. Every entry records its owning
    // session so a stale native reference cannot touch a recycled session's table.
    internal sealed class ObjectTable
    {
        private enum EntryKind
        {
            Strong = 1,
            Weak = 2
        }

        private sealed class Entry
        {
            internal ulong Session;
            internal EntryKind Kind;
            internal object Strong;
            internal WeakReference Weak;
        }

        private readonly object sync;
        private readonly ulong ownerSession;
        private readonly Dictionary<ulong, Entry> entries = new Dictionary<ulong, Entry>();
        private ulong nextId = 1;
        private int strongCount;
        private int weakCount;

        internal ObjectTable(ulong session) : this(session, new object()) { }

        // Session and ObjectTable share one monitor so close/operation interleavings
        // are serialized by a single lock.
        internal ObjectTable(ulong session, object sharedSync)
        {
            ownerSession = session;
            sync = sharedSync ?? new object();
        }

        internal ulong OwnerSession { get { return ownerSession; } }
        internal int StrongCount { get { lock (sync) return strongCount; } }
        internal int WeakCount { get { lock (sync) return weakCount; } }

        internal ulong AllocateIdForTest()
        {
            lock (sync) return AllocateId();
        }

        internal void ExhaustIdsForTest()
        {
            lock (sync) nextId = 0;
        }

        // Reserve/Publish split gives the session a commit point: the result buffer
        // is built before the object table gains a visible entry.
        internal ObjectStatus ReserveId(ulong session, out ulong id)
        {
            id = 0;
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                id = AllocateId();
                return id == 0 ? ObjectStatus.IdExhausted : ObjectStatus.Ok;
            }
        }

        internal void AbortReserve(ulong id)
        {
            lock (sync)
            {
                if (nextId != 0 && id == nextId - 1) nextId = id;
            }
        }

        // Single rollback primitive covering the whole publish window. It is safe to
        // call before Publish (entry absent -> release the reservation) and after
        // Publish (entry present -> remove it). Session installs this delegate before
        // publishing so no exception can fall into a gap with no rollback attached.
        internal ObjectStatus RollbackReserve(ulong id, ulong session)
        {
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                // Never rewind nextId here. Object ids are monotonic and never
                // reused; a failed publish leaves a harmless hole. This keeps a
                // late rollback from removing a newer entry that reused the id.
                Entry entry;
                if (entries.TryGetValue(id, out entry))
                {
                    if (entry.Kind == EntryKind.Strong) strongCount--;
                    else weakCount--;
                    entries.Remove(id);
                }
                return ObjectStatus.Ok;
            }
        }

        internal void PublishWeak(ulong id, ulong session, object target)
        {
            lock (sync)
            {
                if (Protocol.FailNextPublish)
                {
                    Protocol.FailNextPublish = false;
                    throw new OutOfMemoryException("injected publish failure");
                }
                Entry entry = new Entry();
                entry.Session = session;
                entry.Kind = EntryKind.Weak;
                entry.Weak = new WeakReference(target, false);
                entries.Add(id, entry);
                weakCount++;
            }
        }

        internal void PublishStrong(ulong id, ulong session, object target)
        {
            lock (sync)
            {
                if (Protocol.FailNextPublish)
                {
                    Protocol.FailNextPublish = false;
                    throw new OutOfMemoryException("injected publish failure");
                }
                Entry entry = new Entry();
                entry.Session = session;
                entry.Kind = EntryKind.Strong;
                entry.Strong = target;
                entries.Add(id, entry);
                strongCount++;
            }
        }

        // Reads the weak target into a managed local (keeping it alive) without
        // publishing the new strong entry. The caller holds the session lock.
        internal ObjectStatus TryCollectWeak(ulong weakId, ulong session, out object target)
        {
            target = null;
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                Entry weak;
                if (!entries.TryGetValue(weakId, out weak)) return ObjectStatus.NotFound;
                if (weak.Kind != EntryKind.Weak) return ObjectStatus.WrongKind;
                target = weak.Weak.Target;
                return target == null ? ObjectStatus.Collected : ObjectStatus.Ok;
            }
        }

        private ulong AllocateId()
        {
            if (nextId == 0) return 0;
            ulong id = nextId;
            if (nextId == ulong.MaxValue) nextId = 0;
            else nextId = nextId + 1;
            return id;
        }

        private static bool IsLiveStrong(Entry entry)
        {
            return entry != null && entry.Kind == EntryKind.Strong && entry.Strong != null;
        }

        private ObjectStatus CheckSession(ulong session)
        {
            if (session == 0 || session != ownerSession) return ObjectStatus.WrongSession;
            return ObjectStatus.Ok;
        }

        internal ObjectStatus AddStrong(object target, out ulong id)
        {
            id = 0;
            if (target == null) return ObjectStatus.NotFound;
            lock (sync)
            {
                ulong allocated = AllocateId();
                if (allocated == 0) return ObjectStatus.IdExhausted;
                Entry entry = new Entry();
                entry.Session = ownerSession;
                entry.Kind = EntryKind.Strong;
                entry.Strong = target;
                entries.Add(allocated, entry);
                strongCount++;
                id = allocated;
                return ObjectStatus.Ok;
            }
        }

        internal ulong AddStrong(object target)
        {
            ulong id;
            return AddStrong(target, out id) == ObjectStatus.Ok ? id : 0;
        }

        internal ObjectStatus AddWeak(ulong strongId, ulong session, out ulong id)
        {
            id = 0;
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                Entry strong;
                if (!entries.TryGetValue(strongId, out strong)) return ObjectStatus.NotFound;
                if (strong.Kind != EntryKind.Strong) return ObjectStatus.WrongKind;
                if (strong.Strong == null) return ObjectStatus.Collected;
                ulong allocated = AllocateId();
                if (allocated == 0) return ObjectStatus.IdExhausted;
                Entry weak = new Entry();
                weak.Session = session;
                weak.Kind = EntryKind.Weak;
                weak.Weak = new WeakReference(strong.Strong, false);
                entries.Add(allocated, weak);
                weakCount++;
                id = allocated;
                return ObjectStatus.Ok;
            }
        }

        internal ulong AddWeak(ulong strongId)
        {
            ulong id;
            return AddWeak(strongId, ownerSession, out id) == ObjectStatus.Ok ? id : 0;
        }

        // WeakReference.Target is read and the strong entry is published under the same
        // table lock. A concurrent GC cannot slip between these two steps.
        internal ObjectStatus PromoteWeak(ulong weakId, ulong session, out ulong id)
        {
            id = 0;
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                Entry weak;
                if (!entries.TryGetValue(weakId, out weak)) return ObjectStatus.NotFound;
                if (weak.Kind != EntryKind.Weak) return ObjectStatus.WrongKind;
                object target = weak.Weak.Target;
                if (target == null) return ObjectStatus.Collected;
                ulong allocated = AllocateId();
                if (allocated == 0) return ObjectStatus.IdExhausted;
                Entry strong = new Entry();
                strong.Session = session;
                strong.Kind = EntryKind.Strong;
                strong.Strong = target;
                entries.Add(allocated, strong);
                strongCount++;
                id = allocated;
                return ObjectStatus.Ok;
            }
        }

        internal ulong PromoteWeak(ulong weakId)
        {
            ulong id;
            return PromoteWeak(weakId, ownerSession, out id) == ObjectStatus.Ok ? id : 0;
        }

        internal ObjectStatus TryGetStrong(ulong id, ulong session, out object target)
        {
            target = null;
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                Entry entry;
                if (!entries.TryGetValue(id, out entry)) return ObjectStatus.NotFound;
                if (entry.Kind != EntryKind.Strong) return ObjectStatus.WrongKind;
                if (entry.Strong == null) return ObjectStatus.Collected;
                target = entry.Strong;
                return ObjectStatus.Ok;
            }
        }

        internal bool TryGetStrong(ulong id, out object target)
        {
            return TryGetStrong(id, ownerSession, out target) == ObjectStatus.Ok;
        }

        internal ObjectStatus Release(ulong id, ulong session)
        {
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                Entry entry;
                if (!entries.TryGetValue(id, out entry)) return ObjectStatus.NotFound;
                if (entry.Session != session) return ObjectStatus.WrongSession;
                if (entry.Kind == EntryKind.Strong)
                {
                    entry.Strong = null;
                    strongCount--;
                }
                else
                {
                    if (entry.Weak != null) entry.Weak.Target = null;
                    weakCount--;
                }
                entries.Remove(id);
                return ObjectStatus.Ok;
            }
        }

        internal void Release(ulong id)
        {
            Release(id, ownerSession);
        }

        internal ObjectStatus Close(ulong session)
        {
            ObjectStatus sessionState = CheckSession(session);
            if (sessionState != ObjectStatus.Ok) return sessionState;
            lock (sync)
            {
                foreach (Entry entry in entries.Values)
                {
                    if (entry.Kind == EntryKind.Strong) entry.Strong = null;
                    else if (entry.Weak != null) entry.Weak.Target = null;
                }
                entries.Clear();
                strongCount = 0;
                weakCount = 0;
                return ObjectStatus.Ok;
            }
        }

        internal void Close()
        {
            Close(ownerSession);
        }
    }
}
