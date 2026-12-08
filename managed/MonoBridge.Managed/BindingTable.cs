using System;
using System.Collections.Generic;
using System.Reflection;

namespace MonoBridge.Managed
{
    internal sealed class BindingEntry
    {
        internal Type TargetType;
        internal MethodInfo Method;
        internal FieldInfo Field;
    }

    internal sealed class BindingTable
    {
        private readonly object sync = new object();
        private readonly Dictionary<ulong, BindingEntry> entries = new Dictionary<ulong, BindingEntry>();
        private ulong nextId = 1;

        private ulong AllocateId()
        {
            if (nextId == 0) return 0;
            ulong id = nextId;
            if (nextId == ulong.MaxValue) nextId = 0;
            else nextId = nextId + 1;
            return id;
        }

        internal ulong Add(BindingEntry entry)
        {
            if (entry == null) throw new ArgumentNullException("entry");
            lock (sync)
            {
                ulong id = AllocateId();
                if (id == 0) return 0;
                entries.Add(id, entry);
                return id;
            }
        }

        internal bool TryGet(ulong id, out BindingEntry entry)
        {
            lock (sync) return entries.TryGetValue(id, out entry);
        }

        internal bool Remove(ulong id)
        {
            lock (sync) return entries.Remove(id);
        }
        internal void Close()
        {
            lock (sync) entries.Clear();
        }
    }
}
