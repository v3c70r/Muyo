#pragma once
// Embedded SPIR-V words for the MSAA resolve device tests (#144, M7).
//
// No shader toolchain is required to build or run this repository, so the words are embedded instead of
// compiled at build time. They were produced with the Vulkan SDK 1.4.363 `glslc` and `spirv-val
// --target-env vulkan1.4`:
//
//   glslc --target-env=vulkan1.4 -fshader-stage=fragment msaa_color.frag -o msaa_color.frag.spv
//   glslc --target-env=vulkan1.4 -fshader-stage=fragment msaa_alpha_zero.frag -o msaa_alpha_zero.frag.spv
//   glslc --target-env=vulkan1.4 -fshader-stage=fragment msaa_depth_only.frag -o msaa_depth_only.frag.spv
//
// The vertex shader is `DepthClearTestShaders.h`'s fullscreen triangle: it draws at clip depth 0.5 through
// the graph's GENERIC vertex layout, so the depth-resolve case writes 0.5 to every sample and the colour
// cases are covered full-screen.
//
//   msaa_color.frag:
//   #version 460
//   layout(location = 0) out vec4 outColor;
//   void main() { outColor = vec4(1.0, 0.0, 0.0, 1.0); }
//
//   msaa_alpha_zero.frag:
//   #version 460
//   layout(location = 0) out vec4 outColor;
//   void main() { outColor = vec4(1.0, 0.0, 0.0, 0.0); }
//
//   msaa_depth_only.frag:
//   #version 460
//   void main() { }
//
// `msaa_color.frag` writes opaque red so the resolved red channel distinguishes the draw from a blue clear;
// `msaa_alpha_zero.frag` writes the same red with alpha 0.0, which with alpha-to-coverage enabled produces a
// zero coverage mask (all samples stay at the blue clear value). `msaa_depth_only.frag` lets the depth-resolve
// case draw with no colour attachment.

#include <cstdint>

namespace Muyo::TestShaders
{
inline constexpr uint32_t MSAAAlphaZeroFragmentWords[] = {
    0x07230203u, 0x00010600u, 0x000D000Bu, 0x0000000Du, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu, 0x00000001u,
    0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0006000Fu, 0x00000004u,
    0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000009u, 0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u,
    0x000001CCu, 0x000A0004u, 0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu,
    0x69746365u, 0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u,
    0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00050005u, 0x00000009u, 0x4374756Fu, 0x726F6C6Fu,
    0x00000000u, 0x00040047u, 0x00000009u, 0x0000001Eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u,
    0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u,
    0x00000008u, 0x00000003u, 0x00000007u, 0x0004003Bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x0004002Bu, 0x00000006u,
    0x0000000Au, 0x3F800000u, 0x0004002Bu, 0x00000006u, 0x0000000Bu, 0x00000000u, 0x0007002Cu, 0x00000007u, 0x0000000Cu,
    0x0000000Au, 0x0000000Bu, 0x0000000Bu, 0x0000000Bu, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
    0x000200F8u, 0x00000005u, 0x0003003Eu, 0x00000009u, 0x0000000Cu, 0x000100FDu, 0x00010038u,
};

inline constexpr uint32_t MSAAColorFragmentWords[] = {
    0x07230203u, 0x00010600u, 0x000D000Bu, 0x0000000Du, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu, 0x00000001u,
    0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0006000Fu, 0x00000004u,
    0x00000004u, 0x6E69616Du, 0x00000000u, 0x00000009u, 0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u,
    0x000001CCu, 0x000A0004u, 0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu,
    0x69746365u, 0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u,
    0x00657669u, 0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00050005u, 0x00000009u, 0x4374756Fu, 0x726F6C6Fu,
    0x00000000u, 0x00040047u, 0x00000009u, 0x0000001Eu, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u,
    0x00000002u, 0x00030016u, 0x00000006u, 0x00000020u, 0x00040017u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00040020u,
    0x00000008u, 0x00000003u, 0x00000007u, 0x0004003Bu, 0x00000008u, 0x00000009u, 0x00000003u, 0x0004002Bu, 0x00000006u,
    0x0000000Au, 0x3F800000u, 0x0004002Bu, 0x00000006u, 0x0000000Bu, 0x00000000u, 0x0007002Cu, 0x00000007u, 0x0000000Cu,
    0x0000000Au, 0x0000000Bu, 0x0000000Bu, 0x0000000Au, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
    0x000200F8u, 0x00000005u, 0x0003003Eu, 0x00000009u, 0x0000000Cu, 0x000100FDu, 0x00010038u,
};

inline constexpr uint32_t MSAADepthOnlyFragmentWords[] = {
    0x07230203u, 0x00010600u, 0x000D000Bu, 0x00000006u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000Bu, 0x00000001u,
    0x4C534C47u, 0x6474732Eu, 0x3035342Eu, 0x00000000u, 0x0003000Eu, 0x00000000u, 0x00000001u, 0x0005000Fu, 0x00000004u,
    0x00000004u, 0x6E69616Du, 0x00000000u, 0x00030010u, 0x00000004u, 0x00000007u, 0x00030003u, 0x00000002u, 0x000001CCu,
    0x000A0004u, 0x475F4C47u, 0x4C474F4Fu, 0x70635F45u, 0x74735F70u, 0x5F656C79u, 0x656E696Cu, 0x7269645Fu, 0x69746365u,
    0x00006576u, 0x00080004u, 0x475F4C47u, 0x4C474F4Fu, 0x6E695F45u, 0x64756C63u, 0x69645F65u, 0x74636572u, 0x00657669u,
    0x00040005u, 0x00000004u, 0x6E69616Du, 0x00000000u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u,
    0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200F8u, 0x00000005u, 0x000100FDu, 0x00010038u,
};
}  // namespace Muyo::TestShaders
