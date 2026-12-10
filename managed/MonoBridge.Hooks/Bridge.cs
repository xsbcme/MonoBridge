using System;
using System.Collections.Generic;
using System.Threading;

namespace MonoBridge.Hooks
{
    public static class Bridge
    {
        private static readonly object Gate = new object();
        private static HookCatalog catalog;
        private static IHookProvider provider;
        private static long nextSession;
        private static readonly Dictionary<long, HookSession> Sessions = new Dictionary<long, HookSession>();
        [Obsolete("Pass an explicit IHookProvider. The core does not select a hook engine.")]
        public static void Configure(HookCatalog approvedCatalog)
        {
            throw new NotSupportedException("An explicit IHookProvider is required; no engine is selected implicitly.");
        }
        public static void Configure(HookCatalog approvedCatalog, IHookProvider hookProvider)
        {
            if (approvedCatalog == null || hookProvider == null) throw new ArgumentNullException(approvedCatalog == null ? "catalog" : "provider");
            lock (Gate)
            {
                if (catalog != null) throw new InvalidOperationException("Bridge is already configured.");
                approvedCatalog.Seal();
                catalog = approvedCatalog;
                provider = hookProvider;
            }
        }
        public static int Capabilities() { lock (Gate) { if (catalog == null) throw new InvalidOperationException("Bridge is not configured."); return 1; } }
        public static long CreateSession() { lock (Gate) { EnsureConfigured(); long id = Interlocked.Increment(ref nextSession); Sessions.Add(id, new HookSession(catalog, provider)); return id; } }
        public static long Install(long session, string targetKey, string replacementKey) { return Get(session).Install(targetKey, replacementKey); }
        public static bool Remove(long session, long hook) { return Get(session).Remove(hook); }
        public static bool CloseSession(long session)
        {
            HookSession value;
            lock (Gate)
            {
                EnsureConfigured();
                if (!Sessions.TryGetValue(session, out value)) return true;
            }
            // Provider cleanup may call host code; never hold the global registry
            // lock across it. HookSession serializes cleanup of its own records.
            bool closed = value.Close();
            if (closed)
            {
                lock (Gate) Sessions.Remove(session);
            }
            return closed;
        }
        private static HookSession Get(long id) { lock (Gate) { EnsureConfigured(); HookSession value; if (!Sessions.TryGetValue(id, out value)) throw new KeyNotFoundException("Unknown session."); return value; } }
        private static void EnsureConfigured() { if (catalog == null) throw new InvalidOperationException("Bridge is not configured."); }
    }
}
