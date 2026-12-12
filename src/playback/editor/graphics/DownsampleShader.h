#pragma once

#include <cstdint>

namespace playback::editor::graphics {

inline constexpr char const* DownsampleShaderEntry   = "main";
inline constexpr char const* DownsampleShaderProfile = "cs_5_0";

// Root constants at b0, in the order of the shader's Params cbuffer.
struct DownsampleShaderParams {
    uint32_t width{};
    uint32_t height{};
    uint32_t factor{};
    uint32_t keyEnabled{};
    uint32_t keyColor{};
    uint32_t keyTolerance{};
    uint32_t padding[2]{};
};

// A box average matches the CPU path exactly, so switching to the GPU does not change the output. With a key, matching
// samples weigh nothing and the output keeps straight alpha, the same as AlphaKeySum on the CPU. The key is compared on
// the 8-bit stored values, and the tolerance comes from the C++ constant through the constant buffer. This string is
// HLSL only.
inline constexpr char const* DownsampleShaderSource = R"(
Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Destination : register(u0);

cbuffer Params : register(b0) {
    uint2 DestinationSize;
    uint Factor;
    uint KeyEnabled;
    uint KeyColor;
    uint KeyTolerance;
    uint2 Padding;
};

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= DestinationSize.x || id.y >= DestinationSize.y) return;
    uint2 origin = id.xy * Factor;
    float samples = (float)(Factor * Factor);
    if (KeyEnabled == 0) {
        float4 total = 0.0f;
        for (uint y = 0; y < Factor; ++y) {
            for (uint x = 0; x < Factor; ++x) {
                total += Source.Load(int3(origin + uint2(x, y), 0));
            }
        }
        Destination[id.xy] = total / samples;
        return;
    }
    int3 key = int3((KeyColor >> 16) & 0xFF, (KeyColor >> 8) & 0xFF, KeyColor & 0xFF);
    float3 color = 0.0f;
    float opaque = 0.0f;
    for (uint y = 0; y < Factor; ++y) {
        for (uint x = 0; x < Factor; ++x) {
            float3 value = Source.Load(int3(origin + uint2(x, y), 0)).rgb;
            int3 bytes = int3(round(saturate(value) * 255.0f));
            if (all(uint3(abs(bytes - key)) <= KeyTolerance)) continue;
            color += value;
            opaque += 1.0f;
        }
    }
    Destination[id.xy] = opaque > 0.0f ? float4(color / opaque, opaque / samples) : 0.0f;
}
)";

} // namespace playback::editor::graphics
