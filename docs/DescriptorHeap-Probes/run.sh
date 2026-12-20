#!/usr/bin/env bash
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT

slangc="${SLANGC:-slangc}"
spirv_val="${SPIRV_VAL:-spirv-val}"
python="${PYTHON:-python3}"

for probe in heap_function_local heap_global_negative heap_texture root_pointer heap_structured; do
    "$slangc" "$here/$probe.slang" \
        -target spirv -profile glsl_450 \
        -capability spvDescriptorHeapEXT -capability spirv_1_4 \
        -entry main -o "$out/$probe.spv"
    "$spirv_val" --target-env vulkan1.4 "$out/$probe.spv"
done

# A real heap shader must not carry ordinary DescriptorSet/Binding decorations.
"$python" "$here/spirv_check.py" "$out/heap_function_local.spv" \
    --require-extension SPV_EXT_descriptor_heap \
    --require-extension SPV_KHR_untyped_pointers \
    --require-opcode 5119 \
    --require-opcode 5129 \
    --require-decoration 5124 \
    --forbid-binding
"$python" "$here/spirv_check.py" "$out/heap_texture.spv" \
    --require-extension SPV_EXT_descriptor_heap \
    --require-opcode 5129 \
    --require-decoration 5124 \
    --forbid-binding
"$python" "$here/spirv_check.py" "$out/root_pointer.spv" \
    --require-extension SPV_EXT_descriptor_heap \
    --require-extension SPV_KHR_physical_storage_buffer \
    --require-opcode 5119 \
    --require-opcode 5129 \
    --require-decoration 5124 \
    --forbid-binding

# M3 (#407): the byte-exact structured-buffer probe. Its member offsets are the layout the device
# test compares with uploaded bytes; the shell must not compile with different offsets.
"$python" "$here/spirv_check.py" "$out/heap_structured.spv" \
    --require-extension SPV_EXT_descriptor_heap \
    --require-extension SPV_KHR_untyped_pointers \
    --require-opcode 5119 \
    --require-opcode 5129 \
    --require-decoration 5124 \
    --forbid-binding \
    --require-member-offset ProbeRecord_std430:0:0 \
    --require-member-offset ProbeRecord_std430:1:16 \
    --require-member-offset ProbeRecord_std430:2:20 \
    --require-member-offset ProbeRecord_std430:3:24 \
    --require-member-offset ProbeRecord_std430:4:48 \
    --require-member-offset ProbeRecord_std430:5:60 \
    --require-member-offset ProbeRecord_std430:6:64 \
    --require-member-offset ProbeRecord_std430:7:128 \
    --require-member-offset ProbeRecord_std430:8:320 \
    --require-member-offset ProbeRecord_std430:9:416 \
    --require-member-offset ProbeRecord_std430:10:428 \
    --require-member-offset ProbeRecord_std430:11:432 \
    --require-member-offset ProbeRecord_std430:12:444

# Negative control: module-scope .Handle() is a parameter binding, not heap access.
"$python" "$here/spirv_check.py" "$out/heap_global_negative.spv" \
    --forbid-extension SPV_EXT_descriptor_heap \
    --require-binding

echo "descriptor-heap probes: OK"
