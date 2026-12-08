using System;
using System.Collections.Generic;
using System.Reflection;
using System.Text;

namespace MonoBridge.Managed
{
    internal sealed partial class Session
    {
        private static bool TryString(Protocol.ByteReader reader, out string value)
        {
            value = null;
            uint length;
            byte[] bytes;
            if (!reader.TryU32(out length) || length > Protocol.MaxStringBytes ||
                !reader.TryBytes((int)length, out bytes)) return false;
            try { value = new UTF8Encoding(false, true).GetString(bytes); }
            catch (DecoderFallbackException) { return false; }
            return true;
        }

        private static bool TryMemberName(Protocol.ByteReader reader, out string assembly,
                                          out string nameSpace, out string typeName, out string member)
        {
            assembly = null;
            nameSpace = null;
            typeName = null;
            member = null;
            return TryString(reader, out assembly) && TryString(reader, out nameSpace) &&
                   TryString(reader, out typeName) && TryString(reader, out member);
        }

        private static Type FindOwnerType(string assemblyName, string nameSpace, string typeName)
        {
            string fullName = String.IsNullOrEmpty(nameSpace) ? typeName : nameSpace + "." + typeName;
            Assembly[] loaded = AppDomain.CurrentDomain.GetAssemblies();
            for (int i = 0; i < loaded.Length; ++i)
            {
                Assembly candidate = loaded[i];
                AssemblyName identity = candidate.GetName();
                if (!String.Equals(identity.Name, assemblyName, StringComparison.OrdinalIgnoreCase)) continue;
                Type type = candidate.GetType(fullName, false, false);
                if (type != null) return type;
            }
            return null;
        }

        private static bool IsReferenceType(Type type)
        {
            return type != null && !type.IsValueType && type != typeof(void);
        }

        private static bool MatchesValueType(Type type, Protocol.ValueKind kind, bool allowVoid)
        {
            switch (kind)
            {
            case Protocol.ValueKind.Null: return allowVoid && type == typeof(void);
            case Protocol.ValueKind.Boolean: return type == typeof(bool);
            case Protocol.ValueKind.Int32: return type == typeof(int);
            case Protocol.ValueKind.Int64: return type == typeof(long);
            case Protocol.ValueKind.Float32: return type == typeof(float);
            case Protocol.ValueKind.Float64: return type == typeof(double);
            case Protocol.ValueKind.String: return type == typeof(string);
            case Protocol.ValueKind.ObjectId: return IsReferenceType(type) && type != typeof(string);
            default: return false;
            }
        }

        private bool TryValue(Protocol.ByteReader reader, ulong frameSession, out Protocol.ValueKind kind, out object value)
        {
            kind = Protocol.ValueKind.Null;
            value = null;
            uint rawKind;
            uint length;
            byte[] bytes;
            if (!Protocol.TryReadKindAndLength(reader, out kind, out length)) return false;
            rawKind = (uint)kind;
            if (kind == Protocol.ValueKind.Null) return length == 0;
            int expected = kind == Protocol.ValueKind.Boolean ? 1 :
                kind == Protocol.ValueKind.Int32 || kind == Protocol.ValueKind.Float32 ? 4 :
                kind == Protocol.ValueKind.Int64 || kind == Protocol.ValueKind.Float64 ||
                kind == Protocol.ValueKind.ObjectId ? 8 : -1;
            if (kind == Protocol.ValueKind.String)
            {
                if (length > Protocol.MaxStringBytes || !reader.TryBytes((int)length, out bytes)) return false;
                try { value = new UTF8Encoding(false, true).GetString(bytes); }
                catch (DecoderFallbackException) { return false; }
                return true;
            }
            if (expected < 0 || length != expected || !reader.TryBytes(expected, out bytes)) return false;
            switch (kind)
            {
            case Protocol.ValueKind.Boolean:
                if (bytes[0] > 1) return false;
                value = bytes[0] != 0;
                return true;
            case Protocol.ValueKind.Int32: value = BitConverter.ToInt32(bytes, 0); return true;
            case Protocol.ValueKind.Int64: value = BitConverter.ToInt64(bytes, 0); return true;
            case Protocol.ValueKind.Float32: value = BitConverter.ToSingle(bytes, 0); return true;
            case Protocol.ValueKind.Float64: value = BitConverter.ToDouble(bytes, 0); return true;
            case Protocol.ValueKind.ObjectId:
                ulong id = BitConverter.ToUInt64(bytes, 0);
                if (id == 0) return true;
                object target;
                ObjectStatus state = objects.TryGetStrong(id, frameSession, out target);
                if (state != ObjectStatus.Ok) return false;
                value = target;
                return true;
            default: return false;
            }
        }
        private static byte[] Record(Protocol.ValueKind kind, byte[] payload)
        {
            List<byte> output = new List<byte>(8 + (payload == null ? 0 : payload.Length));
            Protocol.AppendU32(output, (uint)kind);
            Protocol.AppendU32(output, (uint)(payload == null ? 0 : payload.Length));
            if (payload != null) output.AddRange(payload);
            return output.ToArray();
        }

        private byte[] EncodeValue(object value, out Action undo)
        {
            undo = null;
            if (value == null) return Record(Protocol.ValueKind.Null, null);
            if (value is bool) return Record(Protocol.ValueKind.Boolean, new byte[] { (bool)value ? (byte)1 : (byte)0 });
            if (value is int) return Record(Protocol.ValueKind.Int32, BitConverter.GetBytes((int)value));
            if (value is long) return Record(Protocol.ValueKind.Int64, BitConverter.GetBytes((long)value));
            if (value is float) return Record(Protocol.ValueKind.Float32, BitConverter.GetBytes((float)value));
            if (value is double) return Record(Protocol.ValueKind.Float64, BitConverter.GetBytes((double)value));
            if (value is string) return Record(Protocol.ValueKind.String, Protocol.StringBytes((string)value));
            ulong id;
            ObjectStatus added = objects.AddStrong(value, out id);
            if (added != ObjectStatus.Ok) throw new InvalidOperationException("could not retain returned object");
            undo = delegate { objects.Release(id, sessionId); };
            return Record(Protocol.ValueKind.ObjectId, BitConverter.GetBytes(id));
        }

        private byte[] DispatchMember(ulong frameSession, Protocol.Opcode opcode, byte[] input,
                                      out Protocol.Status status, out Action rollback)
        {
            status = Protocol.Status.InvalidArgument;
            rollback = null;
            Protocol.ByteReader reader = new Protocol.ByteReader(input);
            if (opcode == Protocol.Opcode.BindMethod || opcode == Protocol.Opcode.BindField)
            {
                string assemblyName, nameSpace, typeName, memberName;
                uint rawKind;
                if (!TryMemberName(reader, out assemblyName, out nameSpace, out typeName, out memberName) ||
                    !reader.TryU32(out rawKind)) return null;
                Type owner = FindOwnerType(assemblyName, nameSpace, typeName);
                if (owner == null || owner.ContainsGenericParameters) { status = Protocol.Status.ObjectNotFound; return null; }
                const BindingFlags all = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Instance | BindingFlags.Static;
                BindingEntry entry = new BindingEntry();
                entry.TargetType = owner;
                if (opcode == Protocol.Opcode.BindMethod)
                {
                    uint rawStatic, count;
                    if (!reader.TryU32(out rawStatic) || rawStatic > 1 || !reader.TryU32(out count) || count > 64)
                        return null;
                    Protocol.ValueKind resultKind = (Protocol.ValueKind)rawKind;
                    Protocol.ValueKind[] parameters = new Protocol.ValueKind[count];
                    for (int i = 0; i < parameters.Length; ++i)
                    {
                        uint parameterKind;
                        if (!reader.TryU32(out parameterKind)) return null;
                        parameters[i] = (Protocol.ValueKind)parameterKind;
                    }
                    if (reader.Remaining != 0) return null;
                    MethodInfo selected = null;
                    MethodInfo[] methods = owner.GetMethods(all);
                    for (int i = 0; i < methods.Length; ++i)
                    {
                        MethodInfo method = methods[i];
                        if (method.Name != memberName || method.ContainsGenericParameters || method.IsStatic != (rawStatic != 0) ||
                            !MatchesValueType(method.ReturnType, resultKind, true)) continue;
                        ParameterInfo[] actual = method.GetParameters();
                        if (actual.Length != parameters.Length) continue;
                        bool matches = true;
                        for (int p = 0; p < actual.Length; ++p)
                            if (!MatchesValueType(actual[p].ParameterType, parameters[p], false)) { matches = false; break; }
                        if (!matches) continue;
                        if (selected != null) { status = Protocol.Status.InvalidArgument; return null; }
                        selected = method;
                    }
                    if (selected == null) { status = Protocol.Status.ObjectNotFound; return null; }
                    entry.Method = selected;
                }
                else
                {
                    if (rawKind > (uint)Protocol.ValueKind.ObjectId || reader.Remaining != 4) return null;
                    uint rawStatic;
                    if (!reader.TryU32(out rawStatic) || rawStatic > 1) return null;
                    FieldInfo field = owner.GetField(memberName, all);
                    if (field == null || field.IsStatic != (rawStatic != 0) ||
                        !MatchesValueType(field.FieldType, (Protocol.ValueKind)rawKind, false))
                    { status = Protocol.Status.ObjectNotFound; return null; }
                    entry.Field = field;
                }
                ulong bindingId = bindings.Add(entry);
                if (bindingId == 0) { status = Protocol.Status.IdExhausted; return null; }
                rollback = delegate { bindings.Remove(bindingId); };
                status = Protocol.Status.Ok;
                return Protocol.U64(bindingId);
            }

            ulong binding;
            ulong targetId;
            if (!reader.TryU64(out binding) || !reader.TryU64(out targetId)) return null;
            BindingEntry bound;
            if (!bindings.TryGet(binding, out bound)) { status = Protocol.Status.ObjectNotFound; return null; }
            object target = null;
            bool isStatic = bound.Method != null ? bound.Method.IsStatic : bound.Field.IsStatic;
            if (isStatic != (targetId == 0)) { status = Protocol.Status.ObjectTypeMismatch; return null; }
            if (targetId != 0)
            {
                ObjectStatus state = objects.TryGetStrong(targetId, frameSession, out target);
                if (state != ObjectStatus.Ok) { status = Map(state); return null; }
                if (!Dispatcher.IsAssignable(bound.TargetType, target))
                { status = Protocol.Status.ObjectTypeMismatch; return null; }
            }
            if (opcode == Protocol.Opcode.Invoke)
            {
                uint count;
                if (bound.Method == null || !reader.TryU32(out count) || count > 64 ||
                    count != bound.Method.GetParameters().Length) return null;
                object[] arguments = new object[count];
                Protocol.ValueKind kind;
                for (int i = 0; i < arguments.Length; ++i)
                {
                    if (!TryValue(reader, frameSession, out kind, out arguments[i]) ||
                        (kind == Protocol.ValueKind.Null
                            ? !IsReferenceType(bound.Method.GetParameters()[i].ParameterType)
                            : !MatchesValueType(bound.Method.GetParameters()[i].ParameterType, kind, false))) return null;
                }
                if (reader.Remaining != 0) return null;
                object result = Dispatcher.Invoke(bound.Method, target, arguments);
                if (bound.Method.ReturnType == typeof(void))
                {
                    status = Protocol.Status.Ok;
                    return new byte[0];
                }
                Action undo;
                byte[] encoded = EncodeValue(result, out undo);
                rollback = undo;
                status = Protocol.Status.Ok;
                return encoded;
            }
            if (bound.Field == null) { status = Protocol.Status.ObjectTypeMismatch; return null; }
            if (opcode == Protocol.Opcode.ReadField)
            {
                if (reader.Remaining != 0) return null;
                Action undo;
                byte[] encoded = EncodeValue(Dispatcher.ReadField(bound.Field, target), out undo);
                rollback = undo;
                status = Protocol.Status.Ok;
                return encoded;
            }
            if (opcode == Protocol.Opcode.WriteField)
            {
                Protocol.ValueKind kind;
                object value;
                if (!TryValue(reader, frameSession, out kind, out value) || reader.Remaining != 0 ||
                    (kind == Protocol.ValueKind.Null
                        ? !IsReferenceType(bound.Field.FieldType)
                        : !MatchesValueType(bound.Field.FieldType, kind, false))) return null;
                Dispatcher.WriteField(bound.Field, target, value);
                status = Protocol.Status.Ok;
                return new byte[0];
            }
            status = Protocol.Status.ProtocolError;
            return null;
        }
    }
}