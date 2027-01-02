using System;
using System.Collections.Generic;
using System.Text;

namespace NetworkExample.Kernel
{
    // One line of a terminal's menu.
    public readonly struct GameServerTerminalEntry
    {
        // GameServerConstants.TerminalEntry*.
        public readonly byte Kind;
        // An item template, or the entity template of a squad's first unit.
        public readonly uint TemplateId;
        // How many enemies a squad is, mounts included; 0 for an item.
        public readonly byte Units;
        // Empty for an item, which the client names.
        public readonly string Name;

        public GameServerTerminalEntry(byte kind, uint templateId, byte units, string name)
        {
            Kind = kind;
            TemplateId = templateId;
            Units = units;
            Name = name;
        }
    }

    // One TERMINAL_MENU message: a run of one category's entries. A menu is
    // PartCount of them, in order; part 0 starts a new one.
    public sealed class GameServerTerminalMenuPart
    {
        private const int FixedBytes = 13;

        public uint TerminalNetId { get; private set; }
        public byte Part { get; private set; }
        public byte PartCount { get; private set; }
        public ushort LiveEnemies { get; private set; }
        // 0: a terminal that makes no enemies.
        public ushort MaxLiveEnemies { get; private set; }
        public byte Category { get; private set; }
        public byte CategoryCount { get; private set; }
        public string CategoryName { get; private set; }
        public byte FirstEntry { get; private set; }
        public IReadOnlyList<GameServerTerminalEntry> Entries { get; private set; }

        // False for any other message or a malformed body.
        public static bool TryDecode(in KernelGameMessage message, out GameServerTerminalMenuPart part)
        {
            part = null;
            byte[] p = message.payload;
            int size = (int)message.payload_size;
            if (message.message_type != GameServerConstants.MessageTerminalMenu ||
                p == null || size < FixedBytes || size > p.Length)
            {
                return false;
            }

            int at = FixedBytes - 1;
            if (!TryReadName(p, size, ref at, out string categoryName) || size - at < 2)
            {
                return false;
            }
            byte firstEntry = p[at];
            int count = p[at + 1];
            at += 2;
            var entries = new List<GameServerTerminalEntry>(count);
            for (int index = 0; index < count; ++index)
            {
                if (size - at < 7)
                {
                    return false;
                }
                byte kind = p[at];
                uint templateId = BitConverter.ToUInt32(p, at + 1);
                byte units = p[at + 5];
                at += 6;
                if (!TryReadName(p, size, ref at, out string name))
                {
                    return false;
                }
                entries.Add(new GameServerTerminalEntry(kind, templateId, units, name));
            }
            if (at != size || p[4] >= p[5] || p[10] >= p[11])
            {
                return false;
            }

            part = new GameServerTerminalMenuPart
            {
                TerminalNetId = BitConverter.ToUInt32(p, 0),
                Part = p[4],
                PartCount = p[5],
                LiveEnemies = BitConverter.ToUInt16(p, 6),
                MaxLiveEnemies = BitConverter.ToUInt16(p, 8),
                Category = p[10],
                CategoryCount = p[11],
                CategoryName = categoryName,
                FirstEntry = firstEntry,
                Entries = entries,
            };
            return true;
        }

        private static bool TryReadName(byte[] p, int size, ref int at, out string name)
        {
            name = null;
            if (at >= size || size - at - 1 < p[at])
            {
                return false;
            }
            name = Encoding.UTF8.GetString(p, at + 1, p[at]);
            at += 1 + p[at];
            return true;
        }
    }

    // The answer to a SendSelect or SendClear.
    public readonly struct GameServerTerminalResult
    {
        private const int BodyBytes = 11;

        public readonly uint TerminalNetId;
        // GameServerConstants.Terminal* (TerminalOk, ...).
        public readonly byte Result;
        public readonly byte Category;
        public readonly byte Entry;
        public readonly ushort LiveEnemies;
        public readonly ushort MaxLiveEnemies;

        private GameServerTerminalResult(byte[] p)
        {
            TerminalNetId = BitConverter.ToUInt32(p, 0);
            Result = p[4];
            Category = p[5];
            Entry = p[6];
            LiveEnemies = BitConverter.ToUInt16(p, 7);
            MaxLiveEnemies = BitConverter.ToUInt16(p, 9);
        }

        // False for any other message or a malformed body.
        public static bool TryDecode(in KernelGameMessage message, out GameServerTerminalResult result)
        {
            result = default;
            if (message.message_type != GameServerConstants.MessageTerminalResult ||
                message.payload == null || message.payload_size != BodyBytes)
            {
                return false;
            }
            result = new GameServerTerminalResult(message.payload);
            return true;
        }
    }

    // What a client asks of a terminal it stands beside. The server checks all
    // of it and answers with a GameServerTerminalResult.
    public static class GameServerTerminal
    {
        public static bool IsSupported =>
            (GameServerAbi.GetInfo().capability_flags & GameServerConstants.CapabilityTerminalMenus) != 0UL;

        // Indices as the menu listed them.
        public static bool SendSelect(Kernel kernel, uint terminalNetId, byte category, byte entry)
        {
            if (kernel == null)
            {
                throw new ArgumentNullException(nameof(kernel));
            }
            var body = new byte[6];
            body[0] = (byte)terminalNetId;
            body[1] = (byte)(terminalNetId >> 8);
            body[2] = (byte)(terminalNetId >> 16);
            body[3] = (byte)(terminalNetId >> 24);
            body[4] = category;
            body[5] = entry;
            return kernel.SendGameMessage(GameServerConstants.MessageTerminalSelect, body, body.Length);
        }

        // Every enemy out of the terminal's scene; only a terminal with squads.
        public static bool SendClear(Kernel kernel, uint terminalNetId) =>
            SendSelect(kernel, terminalNetId, GameServerConstants.TerminalClear, 0);
    }
}
