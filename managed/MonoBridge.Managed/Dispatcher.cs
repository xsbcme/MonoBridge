using System;
using System.Reflection;

namespace MonoBridge.Managed
{
    // Reflection calls are made outside the Session/ObjectTable locks. The caller keeps
    // every target and argument in a managed local until the call returns.
    internal static class Dispatcher
    {
        internal static object Invoke(MethodInfo method, object target, object[] arguments)
        {
            if (method == null) throw new ArgumentNullException("method");
            return method.Invoke(target, arguments);
        }

        internal static object ReadField(FieldInfo field, object target)
        {
            if (field == null) throw new ArgumentNullException("field");
            return field.GetValue(target);
        }

        internal static void WriteField(FieldInfo field, object target, object value)
        {
            if (field == null) throw new ArgumentNullException("field");
            field.SetValue(target, value);
        }

        internal static bool IsAssignable(Type declared, object target)
        {
            if (declared == null) return false;
            if (target == null) return !declared.IsValueType;
            return declared.IsInstanceOfType(target);
        }
    }
}
