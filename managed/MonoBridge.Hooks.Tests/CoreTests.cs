// Contract tests use an explicitly invoked fake provider. They never patch a
// method entry and are not evidence of an independent interception engine.
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Threading;
using MonoBridge.Hooks;

namespace MonoBridge.Hooks.CoreTests
{
    public sealed class Fixture
    {
        public int Value = 7;
        public int Add(int amount) { return Value + amount; }
        public int Other(int amount) { return Value - amount; }
    }

    public delegate int Original(Fixture self, int amount);

    internal sealed class FakeHandle : IDisposable
    {
        internal HookInvocation Invocation;
        internal Action OnDispose;
        internal int Failures;
        internal int Disposals;
        public void Dispose()
        {
            Interlocked.Increment(ref Disposals);
            if (OnDispose != null) OnDispose();
            if (Failures > 0) { --Failures; throw new InvalidOperationException("dispose interrupted"); }
        }
    }

    internal sealed class FakeProvider : IHookProvider
    {
        internal readonly List<FakeHandle> Handles = new List<FakeHandle>();
        internal bool FailInstall = false;
        internal bool ReturnNull = false;
        internal Action OnInstall;
        internal int Installs;
        internal Original OriginalCall = delegate(Fixture self, int amount) { return self.Add(amount); };
        public IDisposable Install(MethodInfo target, MethodInfo replacement, HookInvocation invocation)
        {
            ++Installs;
            if (FailInstall) throw new InvalidOperationException("install rejected");
            if (ReturnNull) return null;
            FakeHandle handle = new FakeHandle { Invocation = invocation };
            Handles.Add(handle);
            if (OnInstall != null) OnInstall();
            return handle;
        }
        internal int Call(int index, Fixture fixture, int amount)
        {
            return (int)Handles[index].Invocation(OriginalCall, new object[] { fixture, amount });
        }
    }

    public static class CoreTests
    {
        private static int checks;
        private static int cases;
        private static readonly ManualResetEventSlim Entered = new ManualResetEventSlim(false);
        private static readonly ManualResetEventSlim Continue = new ManualResetEventSlim(false);
        private static void Check(bool value, string message)
        {
            ++checks;
            if (!value) throw new InvalidOperationException(message);
        }
        private static void Throws<T>(Action action) where T : Exception
        {
            try { action(); } catch (T) { ++checks; return; }
            throw new InvalidOperationException("Expected " + typeof(T).Name);
        }
        public static int Replace(Fixture self, int amount) { return self.Value + amount + 100; }
        public static int WithOriginal(Original original, Fixture self, int amount) { return original(self, amount) + 10; }
        public static int AbstractOriginal(Delegate original, Fixture self, int amount) { return amount; }
        public static int BadSignature(Fixture self, string value) { return value.Length; }
        public static int Throwing(Fixture self, int amount) { throw new ApplicationException("owned replacement failure"); }
        public static int Blocking(Original original, Fixture self, int amount)
        {
            Entered.Set();
            if (!Continue.Wait(TimeSpan.FromSeconds(5))) throw new TimeoutException("test callback drain");
            return original(self, amount) + 100;
        }
        private static MethodInfo Method(string name) { return typeof(CoreTests).GetMethod(name); }
        private static HookCatalog Catalog()
        {
            HookCatalog catalog = new HookCatalog();
            MethodInfo target = typeof(Fixture).GetMethod("Add");
            catalog.Register("replace", target, Method("Replace"));
            catalog.Register("original", target, Method("WithOriginal"));
            catalog.Register("blocking", target, Method("Blocking"));
            catalog.Register("throwing", target, Method("Throwing"));
            catalog.Register("other", typeof(Fixture).GetMethod("Other"), Method("Replace"));
            return catalog;
        }
        private static HookSession Session(FakeProvider provider)
        {
            HookCatalog catalog = Catalog(); catalog.Seal(); return new HookSession(catalog, provider);
        }
        private static Thread Worker(ThreadStart action)
        {
            Thread thread = new Thread(action); thread.IsBackground = true; thread.Start(); return thread;
        }
        private static void IndependentAssembly()
        {
            foreach (AssemblyName reference in typeof(HookSession).Assembly.GetReferencedAssemblies())
                Check(!reference.Name.StartsWith("MonoMod", StringComparison.Ordinal) &&
                      !reference.Name.StartsWith("Mono.Cecil", StringComparison.Ordinal) &&
                      reference.Name != "MonoBridge.Hooks.RuntimeDetour", "core has an external engine reference");
            foreach (Assembly assembly in AppDomain.CurrentDomain.GetAssemblies())
                Check(!assembly.GetName().Name.StartsWith("MonoMod", StringComparison.Ordinal), "external engine loaded during core tests");
        }
        private static void NoImplicitEngine()
        {
            MethodInfo configure = typeof(Bridge).GetMethod("Configure", new Type[] { typeof(HookCatalog) });
            try { configure.Invoke(null, new object[] { Catalog() }); }
            catch (TargetInvocationException error)
            {
                Check(error.InnerException is NotSupportedException, "implicit configuration must reject before selecting an engine");
                Throws<InvalidOperationException>(delegate { Bridge.Capabilities(); }); return;
            }
            throw new InvalidOperationException("implicit engine selected");
        }
        private static void CatalogContracts()
        {
            HookCatalog catalog = Catalog(); FakeProvider provider = new FakeProvider();
            Throws<InvalidOperationException>(delegate { new HookSession(catalog, provider).Install("replace", "replace"); });
            Throws<ArgumentException>(delegate { catalog.Register("replace", typeof(Fixture).GetMethod("Add"), Method("Replace")); });
            Throws<ArgumentException>(delegate { catalog.Register("bad", typeof(Fixture).GetMethod("Add"), Method("BadSignature")); });
            catalog.Seal(); HookSession session = new HookSession(catalog, provider);
            Throws<InvalidOperationException>(delegate { catalog.Register("new", typeof(Fixture).GetMethod("Add"), Method("Replace")); });
            Throws<KeyNotFoundException>(delegate { session.Install("missing", "replace"); });
            Throws<ArgumentException>(delegate { session.Install("replace", "other"); });
            Check(provider.Installs == 0 && session.Close(), "validation must precede provider operations");
        }
        private static void ConcreteOriginalRequired()
        {
            Throws<ArgumentException>(delegate { new HookCatalog().Register("abstract", typeof(Fixture).GetMethod("Add"), Method("AbstractOriginal")); });
        }
        private static void InstallationFailureCanRetry()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); provider.FailInstall = true;
            Throws<InvalidOperationException>(delegate { session.Install("replace", "replace"); });
            provider.FailInstall = false; long id = session.Install("replace", "replace");
            Check(session.Remove(id) && session.Close(), "failed install poisoned session");
            Check(provider.Handles.Count == 1 && provider.Handles[0].Disposals == 1, "unexpected disposal ownership");
        }
        private static void NullHandleCanRetry()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); provider.ReturnNull = true;
            Throws<InvalidOperationException>(delegate { session.Install("replace", "replace"); });
            provider.ReturnNull = false; session.Install("replace", "replace"); Check(session.Close(), "null handle poisoned session");
        }
        private static void CleanupFailureRetainsOwner()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider);
            long id = session.Install("replace", "replace"); provider.Handles[0].Failures = 2;
            Check(!session.Remove(id) && !session.Remove(id), "failed cleanup reported completion");
            Check(provider.Call(0, new Fixture(), 2) == 9, "removing callback must fall back to original");
            Check(session.Remove(id) && session.Remove(id) && session.Close() && session.Close(), "cleanup retry/idempotence");
            Check(provider.Handles[0].Disposals == 3, "completed cleanup repeated provider disposal");
        }
        private static void PartialCloseRetriesRemainingOnly()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider);
            session.Install("replace", "replace"); session.Install("replace", "original"); provider.Handles[1].Failures = 1;
            Check(!session.Close(), "partial failure lost ownership"); Check(session.Close(), "partial cleanup did not recover");
            Check(provider.Handles[0].Disposals == 1 && provider.Handles[1].Disposals == 2, "successful resource disposed again");
            Throws<InvalidOperationException>(delegate { session.Install("replace", "replace"); });
        }
        private static void OriginalDelegateIsForwarded()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); session.Install("replace", "original");
            Check(provider.Call(0, new Fixture(), 2) == 19, "original delegate mismatch"); Check(session.Close(), "original cleanup");
        }
        private static void ReplacementExceptionUnwrapsAndDrains()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); session.Install("replace", "throwing");
            Throws<ApplicationException>(delegate { provider.Call(0, new Fixture(), 2); });
            Check(session.Close(), "throwing callback leaked in-flight activity");
        }
        private static void InFlightRemoval()
        {
            Entered.Reset(); Continue.Reset(); FakeProvider provider = new FakeProvider(); HookSession session = Session(provider);
            long id = session.Install("replace", "blocking"); int result = 0; Exception failure = null;
            Thread worker = Worker(delegate { try { result = provider.Call(0, new Fixture(), 2); } catch (Exception error) { failure = error; } });
            bool joined;
            try
            {
                Check(Entered.Wait(TimeSpan.FromSeconds(3)), "callback did not enter");
                Check(!session.Remove(id) && !session.Close(), "in-flight cleanup reported complete");
                Check(provider.Call(0, new Fixture(), 2) == 9, "new replacement admitted after removal");
                Check(provider.Handles[0].Disposals == 0, "in-flight handle prematurely disposed");
            }
            finally { Continue.Set(); joined = worker.Join(TimeSpan.FromSeconds(5)); }
            Check(joined && failure == null && result == 109, "admitted callback failed to finish");
            Check(session.Close() && provider.Handles[0].Disposals == 1, "drained cleanup did not finish");
        }
        private static void ConcurrentDisposalHasOneOwner()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); long id = session.Install("replace", "replace");
            using (ManualResetEventSlim entered = new ManualResetEventSlim(false))
            using (ManualResetEventSlim release = new ManualResetEventSlim(false))
            {
                provider.Handles[0].OnDispose = delegate { entered.Set(); if (!release.Wait(TimeSpan.FromSeconds(5))) throw new TimeoutException(); };
                bool result = false; Thread worker = Worker(delegate { result = session.Remove(id); }); bool joined;
                try
                {
                    Check(entered.Wait(TimeSpan.FromSeconds(3)), "dispose did not enter");
                    Check(!session.Remove(id) && !session.Close(), "concurrent cleanup stole ownership");
                    Check(provider.Handles[0].Disposals == 1, "concurrent duplicate disposal");
                }
                finally { release.Set(); joined = worker.Join(TimeSpan.FromSeconds(5)); }
                Check(joined && result && session.Close(), "dispose owner did not finish");
            }
        }
        private static void CloseDuringInstallRetainsCleanup()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); bool pending = false;
            provider.OnInstall = delegate { pending = !session.Close(); };
            session.Install("replace", "replace");
            Check(pending && provider.Call(0, new Fixture(), 2) == 9, "installation ignored stop request");
            Check(session.Close() && provider.Handles[0].Disposals == 1, "installation lost cleanup owner");
        }
        private static void ReentrantCloseIsPending()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); long id = session.Install("replace", "replace");
            bool pending = false; provider.Handles[0].OnDispose = delegate { pending = !session.Close(); };
            Check(session.Remove(id) && pending && session.Close(), "reentrant cleanup must remain pending");
        }
        private static void FixtureDoesNotPatchMethods()
        {
            FakeProvider provider = new FakeProvider(); HookSession session = Session(provider); session.Install("replace", "replace");
            Fixture fixture = new Fixture(); Check(fixture.Add(2) == 9, "contract fixture unexpectedly intercepted a method");
            Check(provider.Call(0, fixture, 2) == 109, "explicit test callback mismatch"); Check(session.Close(), "fixture cleanup");
        }
        private static void BridgeRegistryDoesNotLockHostCleanup()
        {
            FakeProvider provider = new FakeProvider(); Bridge.Configure(Catalog(), provider);
            HookCatalog rejected = Catalog(); Throws<InvalidOperationException>(delegate { Bridge.Configure(rejected, provider); });
            rejected.Register("still-mutable", typeof(Fixture).GetMethod("Add"), Method("Replace"));
            long session = Bridge.CreateSession(); Bridge.Install(session, "replace", "replace");
            bool readCompleted = false; Exception failure = null; Thread reader = null;
            using (ManualResetEventSlim read = new ManualResetEventSlim(false))
            {
                provider.Handles[0].OnDispose = delegate
                {
                    reader = Worker(delegate { try { Check(Bridge.Capabilities() == 1, "capability mismatch"); } catch (Exception error) { failure = error; } finally { read.Set(); } });
                    readCompleted = read.Wait(TimeSpan.FromSeconds(3));
                };
                Check(Bridge.CloseSession(session), "bridge close failed");
                Check(reader != null && reader.Join(TimeSpan.FromSeconds(5)) && readCompleted && failure == null, "global registry lock held across provider cleanup");
            }
            Check(Bridge.CloseSession(session) && provider.Handles[0].Disposals == 1, "bridge close not idempotent");
        }
        private static void Run(string name, Action test)
        {
            test(); ++cases; Console.WriteLine("PASS " + name);
        }
        public static int Main()
        {
            try
            {
                Run("independent_assembly", IndependentAssembly);
                Run("no_implicit_engine", NoImplicitEngine);
                Run("catalog_contracts", CatalogContracts);
                Run("concrete_original_required", ConcreteOriginalRequired);
                Run("installation_failure_can_retry", InstallationFailureCanRetry);
                Run("null_handle_can_retry", NullHandleCanRetry);
                Run("cleanup_failure_retains_owner", CleanupFailureRetainsOwner);
                Run("partial_close_retries_remaining_only", PartialCloseRetriesRemainingOnly);
                Run("original_delegate_forwarding", OriginalDelegateIsForwarded);
                Run("replacement_exception_unwraps_and_drains", ReplacementExceptionUnwrapsAndDrains);
                Run("in_flight_removal", InFlightRemoval);
                Run("concurrent_disposal_single_owner", ConcurrentDisposalHasOneOwner);
                Run("close_during_install", CloseDuringInstallRetainsCleanup);
                Run("reentrant_close_pending", ReentrantCloseIsPending);
                Run("fixture_does_not_patch_methods", FixtureDoesNotPatchMethods);
                Run("bridge_registry_does_not_lock_host_cleanup", BridgeRegistryDoesNotLockHostCleanup);
                Console.WriteLine("managed_hook_core_cases=" + cases + " checks=" + checks + " failures=0"); return 0;
            }
            catch (Exception error) { Console.Error.WriteLine(error); return 1; }
        }
    }
}
