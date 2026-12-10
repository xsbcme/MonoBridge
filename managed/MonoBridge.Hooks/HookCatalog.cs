using System;
using System.Collections.Generic;
using System.Reflection;

namespace MonoBridge.Hooks
{
    public sealed class HookCatalog
    {
        internal sealed class Entry { internal MethodInfo Target; internal MethodInfo Replacement; internal bool HasOriginal; }
        private readonly object gate = new object();
        private readonly Dictionary<string, Entry> entries = new Dictionary<string, Entry>(StringComparer.Ordinal);
        private bool sealedCatalog;

        public void Register(string key, MethodInfo target, MethodInfo replacement)
        {
            if (String.IsNullOrEmpty(key)) throw new ArgumentException("A stable nonempty key is required.", "key");
            if (target == null || replacement == null) throw new ArgumentNullException(target == null ? "target" : "replacement");
            bool hasOriginal;
            Validate(target, replacement, out hasOriginal);
            lock (gate) { if (sealedCatalog) throw new InvalidOperationException("Catalog is sealed."); if (entries.ContainsKey(key)) throw new ArgumentException("Duplicate hook key.", "key"); entries.Add(key, new Entry { Target = target, Replacement = replacement, HasOriginal = hasOriginal }); }
        }

        public void Seal() { lock (gate) sealedCatalog = true; }
        internal Entry Resolve(string key) { lock (gate) { if (!sealedCatalog) throw new InvalidOperationException("Catalog must be sealed before use."); Entry entry; if (!entries.TryGetValue(key, out entry)) throw new KeyNotFoundException("Hook key is not registered."); return entry; } }

        private static void Validate(MethodInfo target, MethodInfo replacement, out bool hasOriginal)
        {
            hasOriginal = false;
            if (target.IsGenericMethod || target.ContainsGenericParameters || target.IsVirtual || target.IsAbstract || target.DeclaringType == null || target.DeclaringType.IsValueType)
                throw new ArgumentException("Target must be an ordinary nongeneric, nonvirtual method on a reference type.", "target");
            if (!replacement.IsStatic || replacement.IsGenericMethod || replacement.ContainsGenericParameters || replacement.ReturnType != target.ReturnType)
                throw new ArgumentException("Replacement must be a static nongeneric method with the target return type.", "replacement");
            ParameterInfo[] tp = target.GetParameters(), rp = replacement.GetParameters();
            int selfCount = target.IsStatic ? 0 : 1;
            int offset = 0;
            if (rp.Length == tp.Length + selfCount + 1 && typeof(Delegate).IsAssignableFrom(rp[0].ParameterType)) { hasOriginal = true; offset = 1; }
            else if (rp.Length != tp.Length + selfCount) throw new ArgumentException("Replacement signature must match the target, optionally preceded by an original delegate.", "replacement");
            if (selfCount == 1 && rp[offset].ParameterType != target.DeclaringType) throw new ArgumentException("Replacement instance parameter must exactly match the target type.", "replacement");
            for (int i = 0; i < tp.Length; i++) if (rp[offset + selfCount + i].ParameterType != tp[i].ParameterType) throw new ArgumentException("Replacement parameter signature must exactly match target.", "replacement");
            CheckType(target.ReturnType); CheckType(target.DeclaringType);
            foreach (ParameterInfo p in tp) CheckType(p.ParameterType);
            foreach (ParameterInfo p in rp) CheckType(p.ParameterType);
            if (hasOriginal) ValidateOriginal(rp[0].ParameterType, target);
        }

        private static void ValidateOriginal(Type type, MethodInfo target)
        {
            if (!typeof(Delegate).IsAssignableFrom(type)) throw new ArgumentException("Original parameter must be a delegate.", "replacement");
            MethodInfo invoke = type.GetMethod("Invoke");
            if (type.IsAbstract || invoke == null)
                throw new ArgumentException("Original parameter must be a concrete delegate type.", "replacement");
            ParameterInfo[] actual = invoke.GetParameters(), expected = target.GetParameters();
            int selfCount = target.IsStatic ? 0 : 1;
            if (invoke.ReturnType != target.ReturnType || actual.Length != expected.Length + selfCount || (selfCount == 1 && actual[0].ParameterType != target.DeclaringType)) throw new ArgumentException("Original delegate signature must match the target, including instance when present.", "replacement");
            for (int i = 0; i < expected.Length; i++) if (actual[i + selfCount].ParameterType != expected[i].ParameterType) throw new ArgumentException("Original delegate signature mismatch.", "replacement");
        }

        private static void CheckType(Type type)
        {
            if (type == typeof(void) || type == typeof(bool) || type == typeof(int) || type == typeof(long) || type == typeof(float) || type == typeof(double) || type == typeof(string)) return;
            if (!type.IsValueType && type != typeof(object)) return;
            throw new ArgumentException("Only void, bool, int, long, float, double, string, and reference types are supported.");
        }
    }
}
