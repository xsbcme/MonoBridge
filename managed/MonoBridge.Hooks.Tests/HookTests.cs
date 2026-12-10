using System;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Threading;
using MonoBridge.Hooks;

namespace MonoBridge.Hooks.Tests
{
    public class Fixture
    {
        public int Value;
        [MethodImpl(MethodImplOptions.NoInlining)]
        public int Add(int amount) { return Value + amount; }
        public static int StaticAdd(int amount) { return amount + 1; }
        public int Generic<T>(T value) { return 1; }
        public virtual int Virtual(int value) { return value; }
    }

    public delegate int FixtureOriginal(Fixture self, int amount);

    internal sealed class FakeHandle : IDisposable
    {
        private readonly Action dispose;
        internal FakeHandle(Action dispose) { this.dispose = dispose; }
        public void Dispose() { dispose(); }
    }
    internal sealed class FakeProvider : IHookProvider
    {
        internal int Installs;
        internal int DisposeFailures;
        internal bool FailInstall;
        internal int DisposeCalls;
        internal bool BlockDispose;
        internal readonly ManualResetEventSlim DisposeEntered = new ManualResetEventSlim(false);
        internal readonly ManualResetEventSlim AllowDispose = new ManualResetEventSlim(false);
        public IDisposable Install(MethodInfo target, MethodInfo replacement, HookInvocation invocation)
        {
            if (FailInstall) throw new InvalidOperationException("install failure");
            Installs++;
            return new FakeHandle(delegate
            {
                Interlocked.Increment(ref DisposeCalls);
                if (BlockDispose)
                {
                    DisposeEntered.Set();
                    AllowDispose.Wait();
                }
                if (DisposeFailures > 0) { DisposeFailures--; throw new InvalidOperationException("cleanup failure"); }
            });
        }
    }

    internal static class HookTests
    {
        private static int count;
        private static readonly ManualResetEventSlim ReplacementEntered = new ManualResetEventSlim(false);
        private static readonly ManualResetEventSlim AllowReplacementExit = new ManualResetEventSlim(false);
        private static void Check(bool ok, string text) { count++; if (!ok) throw new Exception(text); }
        private static MethodInfo Method(string name) { return typeof(Fixture).GetMethod(name); }
        private static HookCatalog Catalog()
        {
            HookCatalog c = new HookCatalog();
            c.Register("add", Method("Add"), typeof(HookTests).GetMethod("Replace", BindingFlags.Static | BindingFlags.NonPublic));
            c.Register("add-original", Method("Add"), typeof(HookTests).GetMethod("ReplaceWithOriginal", BindingFlags.Static | BindingFlags.NonPublic));
            c.Register("add-blocking", Method("Add"), typeof(HookTests).GetMethod("BlockingReplace", BindingFlags.Static | BindingFlags.NonPublic));
            return c;
        }
        private static int Replace(Fixture self, int amount) { return self.Value + amount + 100; }
        private static int ReplaceWithOriginal(FixtureOriginal original, Fixture self, int amount)
        { return original(self, amount) + 10; }
        private static int BlockingReplace(FixtureOriginal original, Fixture self, int amount)
        {
            ReplacementEntered.Set();
            AllowReplacementExit.Wait();
            return original(self, amount) + 100;
        }

        private static void Validation()
        {
            bool failed = false;
            try { new HookCatalog().Register("g", Method("Generic"), typeof(HookTests).GetMethod("Replace", BindingFlags.Static | BindingFlags.NonPublic)); } catch (ArgumentException) { failed = true; }
            Check(failed, "generic target rejected");
            failed = false;
            try { new HookCatalog().Register("v", Method("Virtual"), typeof(HookTests).GetMethod("Replace", BindingFlags.Static | BindingFlags.NonPublic)); } catch (ArgumentException) { failed = true; }
            Check(failed, "virtual target rejected");
            failed = false;
            try { new HookCatalog().Register("s", Method("Add"), typeof(HookTests).GetMethod("BadSignature", BindingFlags.Static | BindingFlags.NonPublic)); } catch (ArgumentException) { failed = true; }
            Check(failed, "signature mismatch rejected");
        }
        private static int BadSignature(Fixture self, string value) { return 0; }
        private static void SessionCleanup()
        {
            HookCatalog c = Catalog(); c.Seal(); FakeProvider p = new FakeProvider(); HookSession session = new HookSession(c, p);
            p.FailInstall = true; bool failed = false;
            try { session.Install("add", "add"); } catch (InvalidOperationException) { failed = true; }
            Check(failed, "provider install failure propagated");
            p.FailInstall = false; long id = session.Install("add", "add");
            p.DisposeFailures = 1;
            Check(!session.Remove(id), "cleanup failure retained");
            Check(session.Remove(id), "cleanup retry succeeds");
            Check(session.Close(), "close completes");
            failed = false; try { session.Install("add", "add"); } catch (InvalidOperationException) { failed = true; }
            Check(failed, "install rejected after close");
            Check(session.Close(), "close idempotent");
        }

        private static void ConcurrentDisposeIsSingleOwner()
        {
            HookCatalog c = Catalog(); c.Seal(); FakeProvider p = new FakeProvider();
            HookSession session = new HookSession(c, p);
            long id = session.Install("add", "add");
            p.BlockDispose = true;
            bool firstResult = false;
            Thread first = new Thread(new ThreadStart(delegate { firstResult = session.Remove(id); }));
            first.Start();
            Check(p.DisposeEntered.Wait(TimeSpan.FromSeconds(3)), "first removal enters provider dispose");
            Check(!session.Remove(id), "concurrent removal leaves dispose to its owner");
            Check(p.DisposeCalls == 1, "provider dispose is not called concurrently twice");
            p.AllowDispose.Set();
            Check(first.Join(TimeSpan.FromSeconds(3)) && firstResult, "dispose owner completes removal");
            Check(session.Remove(id) && p.DisposeCalls == 1, "completed removal is idempotent");
            Check(session.Close(), "concurrent dispose session closes");
        }
        private static void LiveDetour()
        {
            HookCatalog c = Catalog(); c.Seal(); HookSession session = new HookSession(c, new RuntimeDetourProvider());
            Fixture f = new Fixture(); f.Value = 7;
            Check(f.Add(2) == 9, "baseline direct managed call");
            long id = session.Install("add", "add");
            Check(f.Add(2) == 109, "replacement direct managed call");
            Check(session.Remove(id), "detour removal");
            Check(f.Add(2) == 9, "baseline restored");
            Check(session.Close(), "live session close");
        }

        private static void OriginalDelegate()
        {
            HookCatalog c = Catalog(); c.Seal(); HookSession session = new HookSession(c, new RuntimeDetourProvider());
            Fixture f = new Fixture(); f.Value = 7;
            long id = session.Install("add", "add-original");
            Check(f.Add(2) == 19, "replacement receives and calls Hook original delegate");
            Check(session.Remove(id), "original-delegate hook removal");
            Check(f.Add(2) == 9, "original-delegate hook restores target");
            Check(session.Close(), "original-delegate session closes");
        }

        private static void InFlightRemovalAndSuppression()
        {
            ReplacementEntered.Reset();
            AllowReplacementExit.Reset();
            HookCatalog c = Catalog(); c.Seal(); HookSession session = new HookSession(c, new RuntimeDetourProvider());
            Fixture f = new Fixture(); f.Value = 7;
            long id = session.Install("add", "add-blocking");
            int firstResult = 0;
            Thread invocation = new Thread(new ThreadStart(delegate { firstResult = f.Add(2); }));
            invocation.Start();
            Check(ReplacementEntered.Wait(TimeSpan.FromSeconds(3)), "replacement entered on worker thread");
            Check(!session.Remove(id), "remove reports an in-flight replacement");
            Check(!session.Close(), "close reports the same in-flight replacement");
            Check(f.Add(2) == 9, "removing hook suppresses replacement and calls original");
            AllowReplacementExit.Set();
            Check(invocation.Join(TimeSpan.FromSeconds(3)), "in-flight replacement exits");
            Check(firstResult == 109, "already admitted replacement completes");
            Check(session.Remove(id), "remove retry succeeds after drain");
            Check(f.Add(2) == 9, "target remains original after drained removal");
            Check(session.Close(), "drained session closes");
        }
        public static int Main()
        {
            try
            {
                Validation(); SessionCleanup(); ConcurrentDisposeIsSingleOwner(); LiveDetour();
                OriginalDelegate(); InFlightRemovalAndSuppression();
                Console.WriteLine("passed " + count + " checks"); return 0;
            }
            catch (Exception error)
            {
                Console.Error.WriteLine(error.ToString());
                return 1;
            }
        }
    }
}
