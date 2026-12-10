using System;
using System.Collections.Generic;
using System.Linq;
using System.Linq.Expressions;
using System.Reflection;
using System.Reflection.Emit;
using System.Threading;
using MonoMod.RuntimeDetour;

namespace MonoBridge.Hooks
{
    public sealed class RuntimeDetourProvider : IHookProvider
    {
        private sealed class HookHandle : IDisposable
        {
            private readonly int dispatchId;
            private readonly Hook hook;
            private bool disposed;

            internal HookHandle(int dispatchId, Hook hook)
            { this.dispatchId = dispatchId; this.hook = hook; }

            public void Dispose()
            {
                lock (this)
                {
                    if (disposed) return;
                    hook.Dispose();
                    lock (DispatchGate) Dispatchers.Remove(dispatchId);
                    disposed = true;
                }
            }
        }

        private static readonly object DispatchGate = new object();
        private static readonly Dictionary<int, HookInvocation> Dispatchers = new Dictionary<int, HookInvocation>();
        private static int nextDispatchId;

        public static object Dispatch(int id, Delegate original, object[] arguments)
        {
            HookInvocation invocation;
            lock (DispatchGate)
            {
                if (!Dispatchers.TryGetValue(id, out invocation))
                    throw new InvalidOperationException("Hook dispatcher is no longer registered.");
            }
            return invocation(original, arguments);
        }

        public IDisposable Install(MethodInfo target, MethodInfo replacement, HookInvocation invocation)
        {
            if (target == null || replacement == null || invocation == null)
                throw new ArgumentNullException(target == null ? "target" : replacement == null ? "replacement" : "invocation");

            ParameterInfo[] targetParameters = target.GetParameters();
            List<Type> originalParameters = new List<Type>();
            if (!target.IsStatic) originalParameters.Add(target.DeclaringType);
            originalParameters.AddRange(targetParameters.Select(parameter => parameter.ParameterType));
            ParameterInfo[] replacementParameters = replacement.GetParameters();
            int targetArgumentCount = originalParameters.Count;
            Type originalDelegateType = replacementParameters.Length == targetArgumentCount + 1
                && typeof(Delegate).IsAssignableFrom(replacementParameters[0].ParameterType)
                ? replacementParameters[0].ParameterType
                : CreateDelegateType(originalParameters, target.ReturnType);

            List<Type> hookParameters = new List<Type> { originalDelegateType };
            hookParameters.AddRange(originalParameters);
            Type hookDelegateType = CreateDelegateType(hookParameters, target.ReturnType);
            int dispatchId = Interlocked.Increment(ref nextDispatchId);
            DynamicMethod method = new DynamicMethod("MonoBridgeHookDispatch_" + dispatchId,
                target.ReturnType, hookParameters.ToArray(), typeof(RuntimeDetourProvider).Module, true);
            ILGenerator il = method.GetILGenerator();
            il.Emit(OpCodes.Ldc_I4, dispatchId);
            il.Emit(OpCodes.Ldarg_0);
            il.Emit(OpCodes.Ldc_I4, originalParameters.Count);
            il.Emit(OpCodes.Newarr, typeof(object));
            for (int i = 0; i < originalParameters.Count; i++)
            {
                Type parameterType = originalParameters[i];
                il.Emit(OpCodes.Dup);
                il.Emit(OpCodes.Ldc_I4, i);
                il.Emit(OpCodes.Ldarg, i + 1);
                if (parameterType.IsValueType) il.Emit(OpCodes.Box, parameterType);
                il.Emit(OpCodes.Stelem_Ref);
            }
            il.Emit(OpCodes.Call, typeof(RuntimeDetourProvider).GetMethod("Dispatch"));
            if (target.ReturnType == typeof(void)) il.Emit(OpCodes.Pop);
            else if (target.ReturnType.IsValueType) il.Emit(OpCodes.Unbox_Any, target.ReturnType);
            else il.Emit(OpCodes.Castclass, target.ReturnType);
            il.Emit(OpCodes.Ret);

            Delegate detour = method.CreateDelegate(hookDelegateType);
            lock (DispatchGate) Dispatchers.Add(dispatchId, invocation);
            try { return new HookHandle(dispatchId, new Hook(target, detour)); }
            catch
            {
                lock (DispatchGate) Dispatchers.Remove(dispatchId);
                throw;
            }
        }

        private static Type CreateDelegateType(IEnumerable<Type> parameters, Type returnType)
        {
            List<Type> signature = parameters.ToList();
            signature.Add(returnType);
            return Expression.GetDelegateType(signature.ToArray());
        }
    }
}
