using System;
using System.Reflection;

namespace MonoBridge.Hooks
{
    public delegate object HookInvocation(Delegate original, object[] arguments);

    public interface IHookProvider { IDisposable Install(MethodInfo target, MethodInfo replacement, HookInvocation invocation); }
}
