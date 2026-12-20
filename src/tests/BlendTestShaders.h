#pragma once
// Embedded SPIR-V words for the blend, logic-op and dynamic depth-bias device tests (#405, M13a).
//
// No shader toolchain is required to build or run this repository, so the words are embedded instead of
// compiled at build time. They were produced with the Vulkan SDK 1.4.363 `glslc` and `spirv-val
// --target-env vulkan1.4`:
//
//   glslc --target-env=vulkan1.4 -fshader-stage=fragment blend_dual_red.frag -o blend_dual_red.frag.spv
//
// `blend_dual_red.frag` writes opaque red to both colour outputs, so a node with two colour attachments
// exercises the independent per-attachment blend states and the shared blend constants:
//
//   blend_dual_red.frag:
//   #version 460
//   layout(location = 0) out vec4 outColor0;
//   layout(location = 1) out vec4 outColor1;
//   void main()
//   {
//       outColor0 = vec4(1.0, 0.0, 0.0, 1.0);
//       outColor1 = vec4(1.0, 0.0, 0.0, 1.0);
//   }
//
// The single-output and depth-only cases reuse the shaders the depth-clear and MSAA device tests already
// embed: `DepthClearVertexWords` (fullscreen triangle at clip depth 0.5), `MSAAColorFragmentWords` (opaque
// red at location 0) and `MSAADepthOnlyFragmentWords` (no colour output).

#include <cstdint>

namespace Muyo::TestShaders
{
inline constexpr uint32_t BlendDualRedFragmentWords[] = {
    0x07230203u, 0x00010600u, 0x000D000Bu, 0x0000000Eu, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu, 0x00000001u,
    0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0007000Fu, 0x00000004u,
    0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000009u, 0x0000000Du, 0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u,
    0x00000002u, 0x000001CCu, 0x000A0004u, 0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu,
    0x7269645Fu, 0x69746365u, 0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u,
    0x74636572u, 0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00050005u, 0x00000009u, 0x4374756Fu,
    0x726F6C6Fu, 0x00000030u, 0x00050005u, 0x0000000Du, 0x4374756Fu, 0x726F6C6Fu, 0x00000031u, 0x00040047u, 0x00000009u,
    0x0000001Eu, 0x00000000u, 0x00040047u, 0x0000000Du, 0x0000001Eu, 0x00000001u, 0x00020013u, 0x00000002u, 0x00030021u,
    0x00000003u, 0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u,
    0x00040020u, 0x00000008u, 0x00000003u, 0x00000007u, 0x0004003Bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x0004002Bu,
    0x00000006u, 0x0000000Au, 0x3F800000u, 0x0004002Bu, 0x00000006u, 0x0000000Bu, 0x00000000u, 0x0007002Cu, 0x00000007u,
    0x0000000Cu, 0x0000000Au, 0x0000000Bu, 0x0000000Bu, 0x0000000Au, 0x0004003Bu, 0x00000008u, 0x0000000Du, 0x00000003u,
    0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x0003003Eu, 0x00000009u,
    0x0000000Cu, 0x0003003Eu, 0x0000000Du, 0x0000000Cu, 0x000100FDu, 0x00010038u,
};
}  // namespace Muyo::TestShaders
