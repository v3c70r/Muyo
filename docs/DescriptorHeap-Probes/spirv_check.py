#!/usr/bin/env python3
"""Minimal SPIR-V checks for the descriptor-heap probes.

The SDK's spirv-dis on this machine does not know capability 5128
(DescriptorHeapEXT), so this parser checks the words directly.
"""

import argparse
import struct
import sys

OP_EXTENSION = 10
OP_NAME = 5
OP_DECORATE = 71
OP_MEMBER_DECORATE = 72
OP_DECORATE_ID = 332
DECORATION_BINDING = 33
DECORATION_DESCRIPTOR_SET = 34
DECORATION_OFFSET = 35
DECORATION_ARRAY_STRIDE_ID_EXT = 5124
OP_BUFFER_POINTER_EXT = 5119
OP_CONSTANT_SIZE_OF_EXT = 5129


def decode_string(words):
    raw = b"".join(struct.pack("<I", word) for word in words)
    return raw.split(b"\0", 1)[0].decode("utf-8", "replace")


def parse(path):
    with open(path, "rb") as handle:
        data = handle.read()
    if len(data) < 20 or len(data) % 4:
        raise SystemExit(f"{path}: not a SPIR-V module")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if words[0] != 0x07230203:
        raise SystemExit(f"{path}: bad SPIR-V magic")

    extensions = []
    opcodes = set()
    decorations = set()
    binding_decorations = 0
    descriptor_set_decorations = 0
    names = {}
    member_offsets = {}

    index = 5
    while index < len(words):
        instruction = words[index]
        word_count = instruction >> 16
        opcode = instruction & 0xFFFF
        if word_count == 0 or index + word_count > len(words):
            raise SystemExit(f"{path}: malformed instruction at word {index}")
        operands = words[index + 1 : index + word_count]
        opcodes.add(opcode)
        if opcode == OP_EXTENSION and operands:
            extensions.append(decode_string(operands))
        elif opcode == OP_NAME and len(operands) >= 2:
            names[operands[0]] = decode_string(operands[1:])
        elif opcode in (OP_DECORATE, OP_DECORATE_ID) and len(operands) >= 2:
            decorations.add(operands[1])
            if opcode == OP_DECORATE and operands[1] == DECORATION_BINDING:
                binding_decorations += 1
            elif opcode == OP_DECORATE and operands[1] == DECORATION_DESCRIPTOR_SET:
                descriptor_set_decorations += 1
        elif (opcode == OP_MEMBER_DECORATE and len(operands) >= 4
              and operands[2] == DECORATION_OFFSET):
            member_offsets[(operands[0], operands[1])] = operands[3]
        index += word_count

    return extensions, opcodes, decorations, binding_decorations, descriptor_set_decorations, names, member_offsets


def member_offset(type_name, member, names, member_offsets):
    """Return the stored offset for a named struct's member, or None when it is absent."""
    for type_id, name in names.items():
        if name == type_name:
            return member_offsets.get((type_id, member))
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("module")
    parser.add_argument("--require-extension", action="append", default=[])
    parser.add_argument("--forbid-extension", action="append", default=[])
    parser.add_argument("--require-binding", action="store_true")
    parser.add_argument("--forbid-binding", action="store_true")
    parser.add_argument("--require-opcode", action="append", type=int, default=[])
    parser.add_argument("--require-decoration", action="append", type=int, default=[])
    parser.add_argument(
        "--require-member-offset",
        action="append",
        default=[],
        metavar="TYPE:MEMBER:OFFSET",
        help="require a named struct's member to have the given byte offset",
    )
    args = parser.parse_args()

    extensions, opcodes, decorations, bindings, descriptor_sets, names, member_offsets = parse(args.module)
    failures = []
    for extension in args.require_extension:
        if extension not in extensions:
            failures.append(f"missing extension {extension}")
    for extension in args.forbid_extension:
        if extension in extensions:
            failures.append(f"unexpected extension {extension}")
    if args.require_binding and bindings == 0:
        failures.append("expected a Binding decoration")
    if args.forbid_binding and bindings != 0:
        failures.append(f"unexpected {bindings} Binding decoration(s)")
    for opcode in args.require_opcode:
        if opcode not in opcodes:
            failures.append(f"missing opcode {opcode}")
    for decoration in args.require_decoration:
        if decoration not in decorations:
            failures.append(f"missing decoration {decoration}")
    for spec in args.require_member_offset:
        parts = spec.split(":")
        if len(parts) != 3 or not parts[1].isdigit() or not parts[2].isdigit():
            failures.append(f"bad --require-member-offset value {spec!r}; expected TYPE:MEMBER:OFFSET")
            continue
        type_name, member, expected = parts[0], int(parts[1]), int(parts[2])
        actual = member_offset(type_name, member, names, member_offsets)
        if actual is None:
            failures.append(f"no Offset decoration for {type_name} member {member}")
        elif actual != expected:
            failures.append(f"{type_name} member {member} has offset {actual}, expected {expected}")

    print(
        f"{args.module}: extensions={','.join(extensions) or '-'} "
        f"bindings={bindings} descriptor_sets={descriptor_sets}"
    )
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
