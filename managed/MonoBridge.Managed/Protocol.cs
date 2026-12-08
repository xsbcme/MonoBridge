using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

namespace MonoBridge.Managed
{
    // Mirrors backends/mono/bridge_protocol.hpp. Offsets are explicit because the
    // target runtime may not support Marshal.OffsetOf on a blittable custom struct.
    internal static class Protocol
    {
        internal const uint AbiVersion = 2;
        internal const uint MaxInputBytes = 1u << 20;
        internal const uint MaxOutputBytes = 1u << 20;
        internal const uint MaxStringBytes = 1u << 16;

        internal const int OffAbiVersion = 0;
        internal const int OffFrameSize = 4;
        internal const int OffOpcode = 8;
        internal const int OffFlags = 12;
        internal const int OffCallerId = 16;
        internal const int OffSessionId = 24;
        internal const int OffRequestId = 32;
        internal const int OffInputAddress = 40;
        internal const int OffInputSize = 48;
        internal const int OffOutputCapacity = 52;
        internal const int OffOutputAddress = 56;
        internal const int OffOutputSize = 64;
        internal const int OffStatus = 68;
        internal const int FrameSize = 72;

        internal const uint FlagTargetsRequest = 1u << 0;

        // Test-only fault injection. Production code never sets these flags.
        internal static bool FailNextWrite;
        internal static bool FailNextU64;
        internal static bool FailNextPublish;
        internal static bool FailNextLedgerCommit;   // throws after resource is created
        internal static bool FailNextLedgerAck;      // throws while confirming a record
        internal static bool FailNextCleanup;        // simulates a failed resource rollback

        internal enum Opcode : uint
        {
            OpenSession = 1,
            CloseSession = 2,
            MakeWeak = 3,
            PromoteWeak = 4,
            Release = 5,
            BindMethod = 6,
            BindField = 7,
            Invoke = 8,
            ReadField = 9,
            WriteField = 10,
            GetCapabilities = 11,
            RegisterCaller = 12,
            Acknowledge = 13,
            QueryRequest = 14,
            CancelRequest = 15
        }

        internal enum Status : int
        {
            Ok = 0,
            InvalidArgument = -1,
            ProtocolError = -2,
            NotSupported = -3,
            ObjectCollected = -4,
            ObjectExpired = -5,
            WrongRuntime = -6,
            BackendFailure = -7,
            ManagedException = -8,
            Overflow = -9,
            OutOfMemory = -10,
            ObjectNotFound = -11,
            ObjectTypeMismatch = -12,
            IdExhausted = -13,
            ResultUndetermined = -14,
            LedgerFull = -15,
            RequestMismatch = -16,
            RequestNotFound = -17,
            CallerExpired = -18,
            Cancelled = -19
        }

        // Member payloads mirror bridge_protocol.hpp. Strings are u32 byte length
        // plus UTF-8 bytes, with the bind/invoke layouts documented there.
        internal enum ValueKind : uint
        {
            Null = 0,
            Boolean = 1,
            Int32 = 2,
            Int64 = 3,
            Float32 = 4,
            Float64 = 5,
            String = 6,
            ObjectId = 7
        }

        internal static uint ReadU32(IntPtr address, int offset)
        {
            return unchecked((uint)Marshal.ReadInt32(address, offset));
        }

        internal static ulong ReadU64(IntPtr address, int offset)
        {
            return unchecked((ulong)Marshal.ReadInt64(address, offset));
        }

        internal static void WriteU32(IntPtr address, int offset, uint value)
        {
            Marshal.WriteInt32(address, offset, unchecked((int)value));
        }

        internal static void WriteU64(IntPtr address, int offset, ulong value)
        {
            Marshal.WriteInt64(address, offset, unchecked((long)value));
        }

        internal static byte[] ReadBytes(IntPtr address, int size)
        {
            if (size < 0 || size > MaxInputBytes) throw new ArgumentOutOfRangeException("size");
            byte[] bytes = new byte[size];
            if (size > 0) Marshal.Copy(address, bytes, 0, size);
            return bytes;
        }

        internal static bool WriteBytes(IntPtr address, int capacity, byte[] bytes, out int written)
        {
            written = 0;
            if (FailNextWrite)
            {
                FailNextWrite = false;
                return false;
            }
            if (bytes == null) return false;
            if (bytes.Length > capacity || bytes.Length > MaxOutputBytes) return false;
            if (bytes.Length > 0) Marshal.Copy(bytes, 0, address, bytes.Length);
            written = bytes.Length;
            return true;
        }

        internal static void AppendU32(List<byte> output, uint value)
        {
            output.Add((byte)(value & 0xff));
            output.Add((byte)((value >> 8) & 0xff));
            output.Add((byte)((value >> 16) & 0xff));
            output.Add((byte)((value >> 24) & 0xff));
        }

        internal static void AppendU64(List<byte> output, ulong value)
        {
            AppendU32(output, (uint)(value & 0xffffffff));
            AppendU32(output, (uint)((value >> 32) & 0xffffffff));
        }

        internal static byte[] U64(ulong value)
        {
            if (FailNextU64)
            {
                FailNextU64 = false;
                throw new OutOfMemoryException("injected result allocation failure");
            }
            List<byte> output = new List<byte>(8);
            AppendU64(output, value);
            return output.ToArray();
        }

        // FNV-1a 64 over (opcode || input); mirrors native request_fingerprint.
        internal static ulong Fingerprint(Opcode opcode, byte[] input)
        {
            ulong hash = 14695981039346656037UL;
            uint raw = (uint)opcode;
            for (int i = 0; i < 4; i++)
            {
                hash ^= (byte)(raw >> (i * 8));
                hash *= 1099511628211UL;
            }
            if (input != null)
            {
                for (int i = 0; i < input.Length; i++)
                {
                    hash ^= input[i];
                    hash *= 1099511628211UL;
                }
            }
            return hash;
        }

        internal sealed class ByteReader
        {
            private readonly byte[] data;
            private int position;

            internal ByteReader(byte[] bytes)
            {
                data = bytes;
                position = 0;
            }

            internal int Remaining { get { return data.Length - position; } }

            internal bool TryU32(out uint value)
            {
                value = 0;
                if (Remaining < 4) return false;
                value = (uint)data[position]
                    | ((uint)data[position + 1] << 8)
                    | ((uint)data[position + 2] << 16)
                    | ((uint)data[position + 3] << 24);
                position += 4;
                return true;
            }

            internal bool TryU64(out ulong value)
            {
                value = 0;
                uint low;
                uint high;
                if (!TryU32(out low) || !TryU32(out high)) return false;
                value = (ulong)low | ((ulong)high << 32);
                return true;
            }

            internal bool TryBytes(int count, out byte[] bytes)
            {
                bytes = null;
                if (count < 0 || Remaining < count) return false;
                bytes = new byte[count];
                Array.Copy(data, position, bytes, 0, count);
                position += count;
                return true;
            }
        }

        internal static bool TryReadId(byte[] bytes, out ulong id)
        {
            id = 0;
            ByteReader reader = new ByteReader(bytes);
            return reader.TryU64(out id) && reader.Remaining == 0;
        }

        internal static bool TryReadKindAndLength(ByteReader reader, out ValueKind kind, out uint length)
        {
            kind = ValueKind.Null;
            length = 0;
            uint rawKind;
            if (!reader.TryU32(out rawKind) || !reader.TryU32(out length)) return false;
            kind = (ValueKind)rawKind;
            return true;
        }

        internal static byte[] StringBytes(string value)
        {
            if (value == null) throw new ArgumentNullException("value");
            byte[] bytes = Encoding.UTF8.GetBytes(value);
            if (bytes.Length > MaxStringBytes) throw new ArgumentOutOfRangeException("value");
            return bytes;
        }
    }
}
