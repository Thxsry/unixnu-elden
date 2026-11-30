// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <metal_stdlib>
using namespace metal;

struct Varying { float4 position [[position]]; float2 uv; };
vertex Varying bench_vertex(uint v [[vertex_id]]) {
    constexpr float2 points[3] = {float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0)};
    Varying out;
    out.position = float4(points[v], 0.0, 1.0);
    out.uv = points[v] * float2(0.5, -0.5) + 0.5;
    return out;
}

// A small textured animation, intentionally ordinary rather than a shader
// torture test: native full drawable, standard bilinear samples and blend.
fragment float4 bench_fragment(Varying in [[stage_in]],
    texture2d<float> tex [[texture(0)]], constant float &t [[buffer(0)]]) {
    constexpr sampler s(address::repeat, filter::linear);
    float2 uv = in.uv;
    float2 a = uv * 3.0 + float2(t * 0.08, t * 0.025);
    float3 c0 = tex.sample(s, a).rgb;
    float3 c1 = tex.sample(s, a * 0.5 + 0.125).rgb;
    float3 c2 = tex.sample(s, uv * 2.0 - t * 0.035).rgb;
    return float4(c0 * 0.5 + c1 * 0.3 + c2 * 0.2, 1.0);
}
