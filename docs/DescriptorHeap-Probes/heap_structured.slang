// M3 (#407): byte-exact descriptor-heap StructuredBuffer probe.
//
// The record layout follows the data shapes the renderer reads through the heap, at the offsets
// where the NVIDIA reports (#233, #262) and the renderer's own structs place them:
//
//   0   float4    vBaseColor     PBRMaterial::vBaseColorFactors
//   16  float     fRoughness     PBRMaterial::fRoughness
//   20  float     fMetalness     PBRMaterial::fMetalness
//   24  uint[6]   uvIndices      array-typed struct member at a non-zero offset
//   48  float[3]  vEmissive      array-typed struct member
//   60  uint      pad0
//   64  float4x4  mTransform     matrix member at byte 64 (PerViewData::mProj is at 64); host memory is
//                                column-major like glm and the shader reads it as rows
//   128 ... 320   padding        never read; host fills it with sentinel bytes
//   320 float4[6] vPlanes        array-typed struct member at byte 320 (PerViewData::vFrustumPlanes)
//   416 float[3]  vAABBMin       array-typed struct member (PerObjData style)
//   428 uint      padAABB0
//   432 float[3]  vAABBMax
//   444 uint      padAABB1
//
// The shader reads three records (tid.x selects the record, so element stride and index > 0 are
// covered) and writes every read value's raw 32-bit word to the output buffer. The host compares
// that with the uploaded bytes exactly.
//
// Compiled offline with the pinned SDK Slang 2026.17:
//
//   slangc heap_structured.slang -target spirv -profile glsl_450 \
//       -capability spvDescriptorHeapEXT -capability spirv_1_4 -entry main \
//       -o heap_structured.spv
//   spirv-val --target-env vulkan1.4 heap_structured.spv
//
// The words are embedded in src/tests/HeapStructuredProbeShaders.h; no shader toolchain is required
// to build or run the test.

struct Push
{
    uint inputIndex;
    uint outputIndex;
};

[[vk::push_constant]]
ConstantBuffer<Push> push;

struct ProbeRecord
{
    float4 vBaseColor;        // offset 0
    float fRoughness;         // offset 16
    float fMetalness;         // offset 20
    uint uvIndices[6];        // offset 24
    float vEmissive[3];       // offset 48
    uint pad0;                // offset 60
    float4x4 mTransform;      // offset 64 (RowMajor, MatrixStride 16)
    float4 vPadToPlanes[12];  // offset 128..320
    float4 vPlanes[6];        // offset 320
    float vAABBMin[3];        // offset 416
    uint padAABB0;            // offset 428
    float vAABBMax[3];        // offset 432
    uint padAABB1;            // offset 444
};

static const uint kWordsPerRecord = 61;

void StoreWord(RWStructuredBuffer<uint> output, uint base, uint index, uint value)
{
    output[base + index] = value;
}

[shader("compute")]
[numthreads(1, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    StructuredBuffer<ProbeRecord> input = StructuredBuffer<ProbeRecord>.Handle(push.inputIndex);
    RWStructuredBuffer<uint> output = RWStructuredBuffer<uint>.Handle(push.outputIndex);

    const uint base = tid.x * kWordsPerRecord;
    ProbeRecord r = input[tid.x];

    StoreWord(output, base, 0, asuint(r.vBaseColor.x));
    StoreWord(output, base, 1, asuint(r.vBaseColor.y));
    StoreWord(output, base, 2, asuint(r.vBaseColor.z));
    StoreWord(output, base, 3, asuint(r.vBaseColor.w));
    StoreWord(output, base, 4, asuint(r.fRoughness));
    StoreWord(output, base, 5, asuint(r.fMetalness));
    StoreWord(output, base, 6, r.uvIndices[0]);
    StoreWord(output, base, 7, r.uvIndices[1]);
    StoreWord(output, base, 8, r.uvIndices[2]);
    StoreWord(output, base, 9, r.uvIndices[3]);
    StoreWord(output, base, 10, r.uvIndices[4]);
    StoreWord(output, base, 11, r.uvIndices[5]);
    StoreWord(output, base, 12, asuint(r.vEmissive[0]));
    StoreWord(output, base, 13, asuint(r.vEmissive[1]));
    StoreWord(output, base, 14, asuint(r.vEmissive[2]));

    // Host memory is column-major (glm-style): element (row, column) is at 64 + column*16 + row*4.
    // With Slang's RowMajor + MatrixStride 16 member layout, mTransform[row][column] reads that word,
    // so mTransform[0..3] are the four host rows (each component strided by 16 bytes).
    const float4 row0 = r.mTransform[0];
    const float4 row1 = r.mTransform[1];
    const float4 row2 = r.mTransform[2];
    const float4 row3 = r.mTransform[3];
    StoreWord(output, base, 15, asuint(row0.x));
    StoreWord(output, base, 16, asuint(row0.y));
    StoreWord(output, base, 17, asuint(row0.z));
    StoreWord(output, base, 18, asuint(row0.w));
    StoreWord(output, base, 19, asuint(row1.x));
    StoreWord(output, base, 20, asuint(row1.y));
    StoreWord(output, base, 21, asuint(row1.z));
    StoreWord(output, base, 22, asuint(row1.w));
    StoreWord(output, base, 23, asuint(row2.x));
    StoreWord(output, base, 24, asuint(row2.y));
    StoreWord(output, base, 25, asuint(row2.z));
    StoreWord(output, base, 26, asuint(row2.w));
    StoreWord(output, base, 27, asuint(row3.x));
    StoreWord(output, base, 28, asuint(row3.y));
    StoreWord(output, base, 29, asuint(row3.z));
    StoreWord(output, base, 30, asuint(row3.w));

    for (uint plane = 0; plane < 6; ++plane)
    {
        const float4 value = r.vPlanes[plane];
        StoreWord(output, base, 31 + plane * 4, asuint(value.x));
        StoreWord(output, base, 32 + plane * 4, asuint(value.y));
        StoreWord(output, base, 33 + plane * 4, asuint(value.z));
        StoreWord(output, base, 34 + plane * 4, asuint(value.w));
    }

    StoreWord(output, base, 55, asuint(r.vAABBMin[0]));
    StoreWord(output, base, 56, asuint(r.vAABBMin[1]));
    StoreWord(output, base, 57, asuint(r.vAABBMin[2]));
    StoreWord(output, base, 58, asuint(r.vAABBMax[0]));
    StoreWord(output, base, 59, asuint(r.vAABBMax[1]));
    StoreWord(output, base, 60, asuint(r.vAABBMax[2]));
}
