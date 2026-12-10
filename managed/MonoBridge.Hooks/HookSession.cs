using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.ExceptionServices;

namespace MonoBridge.Hooks
{
    public sealed class HookSession
    {
        private sealed class Record
        {
            internal long Id;
            internal IDisposable Handle;
            internal HookCatalog.Entry Entry;
            internal int InFlight;
            internal bool Installing;
            internal bool Removing;
            internal bool Disposing;
            internal bool Disposed;
        }

        private readonly object gate = new object();
        private readonly Dictionary<long, Record> records = new Dictionary<long, Record>();
        private readonly HookCatalog catalog;
        private readonly IHookProvider provider;
        private long nextId;
        private bool stopping;

        public HookSession(HookCatalog catalog, IHookProvider provider)
        {
            if (catalog == null || provider == null)
                throw new ArgumentNullException(catalog == null ? "catalog" : "provider");
            this.catalog = catalog;
            this.provider = provider;
        }

        public long Install(string targetKey, string replacementKey)
        {
            HookCatalog.Entry target = catalog.Resolve(targetKey);
            HookCatalog.Entry replacement = catalog.Resolve(replacementKey);
            if (target.Target != replacement.Target)
                throw new ArgumentException("Target and replacement keys must refer to the same registered target.");

            Record record;
            lock (gate)
            {
                if (stopping) throw new InvalidOperationException("Session is stopping.");
                record = new Record
                {
                    Id = checked(++nextId),
                    Entry = replacement,
                    Installing = true
                };
                records.Add(record.Id, record);
            }

            IDisposable handle;
            try
            {
                handle = provider.Install(target.Target, replacement.Replacement,
                    delegate(Delegate original, object[] arguments)
                    {
                        return Invoke(record, original, arguments);
                    });
                if (handle == null) throw new InvalidOperationException("Hook provider returned no handle.");
            }
            catch
            {
                lock (gate)
                {
                    record.Installing = false;
                    records.Remove(record.Id);
                }
                throw;
            }

            lock (gate)
            {
                record.Handle = handle;
                record.Installing = false;
                if (stopping) record.Removing = true;
            }
            return record.Id;
        }

        public bool Remove(long id)
        {
            Record record;
            IDisposable handle;
            lock (gate)
            {
                if (!records.TryGetValue(id, out record)) return true;
                record.Removing = true;
                if (record.Installing || record.InFlight != 0 || record.Disposing) return false;
                if (record.Disposed)
                {
                    records.Remove(id);
                    return true;
                }
                record.Disposing = true;
                handle = record.Handle;
            }

            try
            {
                handle.Dispose();
            }
            catch
            {
                lock (gate) record.Disposing = false;
                return false;
            }

            lock (gate)
            {
                record.Disposing = false;
                record.Disposed = true;
                record.Handle = null;
                if (record.InFlight != 0) return false;
                records.Remove(id);
                return true;
            }
        }

        public bool Close()
        {
            long[] pending;
            lock (gate)
            {
                stopping = true;
                pending = new long[records.Count];
                records.Keys.CopyTo(pending, 0);
            }

            bool complete = true;
            foreach (long id in pending)
                if (!Remove(id)) complete = false;

            lock (gate) return complete && records.Count == 0;
        }

        private object Invoke(Record record, Delegate original, object[] arguments)
        {
            MethodInfo replacement;
            bool hasOriginal;
            bool callReplacement;
            lock (gate)
            {
                record.InFlight++;
                callReplacement = !record.Removing && !record.Disposed;
                replacement = record.Entry.Replacement;
                hasOriginal = record.Entry.HasOriginal;
            }

            try
            {
                if (!callReplacement) return InvokeDelegate(original, arguments);

                object[] replacementArguments;
                if (hasOriginal)
                {
                    replacementArguments = new object[arguments.Length + 1];
                    replacementArguments[0] = original;
                    Array.Copy(arguments, 0, replacementArguments, 1, arguments.Length);
                }
                else
                {
                    replacementArguments = arguments;
                }

                try
                {
                    return replacement.Invoke(null, replacementArguments);
                }
                catch (TargetInvocationException error)
                {
                    RethrowInner(error);
                    throw;
                }
            }
            finally
            {
                lock (gate) record.InFlight--;
            }
        }

        private static object InvokeDelegate(Delegate original, object[] arguments)
        {
            try
            {
                return original.DynamicInvoke(arguments);
            }
            catch (TargetInvocationException error)
            {
                RethrowInner(error);
                throw;
            }
        }

        private static void RethrowInner(TargetInvocationException error)
        {
            if (error.InnerException != null)
                ExceptionDispatchInfo.Capture(error.InnerException).Throw();
        }
    }
}
