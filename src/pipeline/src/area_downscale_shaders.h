// HLSL for the single-pass adaptive area downscaler, compiled at runtime with
// D3DCompile (no FXC/DXC build step, no shader file deployment).
//
// Design:
//   * One render target = the canvas swapchain back buffer. No per-tile
//     intermediate textures. Multiple tiles = multiple small draws in one pass.
//   * AREA-EXACT downscale: for each destination pixel, enumerate the source
//     texels overlapping its source interval [s0, s0+f) and weight each by the
//     exact overlap length. Point sampling of the interval centre was measured
//     at up to 135 LSB error for f=1.333 (mean 0.64, 3% of pixels >2 LSB);
//     exact overlap weighting is 0-1 LSB and also cheaper. So this shader uses
//     equal-texel enumeration with area weights, NOT centre-point taps.
//   * Tap budget: N = ceil(f)+1 texels per axis cover every phase (f<=4 -> 5),
//     because a fractional start texel can be split. At 1:1 with an integer
//     source crop origin, a single centre tap fetches the entire footprint.
//   * f > 4: 2x area prefilters alternate between two shared FP16 scratch
//     textures until the residual scale fits the main pass (f <= 4).
//   * sRGB: WGC BGRA8 frames hold sRGB-encoded values and the canvas swapchain
//     must be B8G8R8A8_UNORM (flip model rejects _SRGB). Decode to linear light
//     per texel, area-weight in linear light, encode once on write.
//     Premultiplied alpha in encoded space: out.rgb = encoded(avg) * alpha,
//     out.a = alpha (alpha already includes the tile opacity).
//     SOURCE_PREMULTIPLIED converts encoded premultiplied source texels to
//     linear premultiplied RGB so alpha weights color during filtering.
//   * Upscale fallback (tile larger than native, both axes < 1) uses
//     Catmull-Rom bicubic via direct texel Load (weights sum to 1).
//
// Entry points:
//   vs_quad       - 4-vertex quad generated from constants (SV_VertexID)
//   ps_area       - area-exact downscale, linear-light average, sRGB output
//   ps_prefilter  - 2x area prefilter, linear-light average, LINEAR FP16 output
//   ps_upscale    - Catmull-Rom bicubic upscale (rare fallback)
#pragma once

namespace wp::shaders {

inline constexpr char kAreaDownscaleHlsl[] = R"hlsl(
// ---------------------------------------------------------------------------
// Constants (packed as float4/uint4 blocks so C++ and HLSL layouts match)
// ---------------------------------------------------------------------------
cbuffer TileCB : register(b0)
{
    float4 src_origin_size;  // xy = content crop top-left in input texels, zw = crop size
    float4 dst_origin_size;  // xy = target rect top-left in canvas pixels, zw = size in pixels
    float4 tex_size_inv;     // xy = full input texture size, zw = 1 / size
    float4 canvas_opacity;   // xy = canvas size in pixels, z = tile opacity
    uint4  taps_flags;       // x = taps_x, y = taps_y, z = src_linear, w = upscale
};

static const float kSrgbToLinearCut = 0.04045f;
static const float kLinearToSrgbCut = 0.0031308f;

float3 SrgbToLinear3(float3 c)
{
    c = max(c, 0.0f);
    float3 low = c / 12.92f;
    float3 high = pow((c + 0.055f) / 1.055f, 2.4f);
    const float3 cut = float3(kSrgbToLinearCut, kSrgbToLinearCut, kSrgbToLinearCut);
    return lerp(high, low, step(c, cut));
}

float3 LinearToSrgb3(float3 c)
{
    c = saturate(c);
    float3 low = c * 12.92f;
    float3 high = 1.055f * pow(c, 1.0f / 2.4f) - 0.055f;
    const float3 cut = float3(kLinearToSrgbCut, kLinearToSrgbCut, kLinearToSrgbCut);
    return lerp(high, low, step(c, cut));
}

float3 DecodeSourceRgb(float4 texel_value)
{
#if defined(SOURCE_PREMULTIPLIED)
    if (taps_flags.z != 0u)
    {
        return texel_value.a > 0.0f ? max(texel_value.rgb, 0.0f) : 0.0f;
    }

    const float alpha = texel_value.a;
    const float3 straight = saturate(texel_value.rgb / max(alpha, 1e-6f));
    return SrgbToLinear3(straight) * alpha;
#else
    return (taps_flags.z != 0u) ? max(texel_value.rgb, 0.0f) : SrgbToLinear3(texel_value.rgb);
#endif
}

float4 EncodeOutput(float3 linear_rgb, float alpha_average)
{
#if defined(SOURCE_PREMULTIPLIED)
    const float alpha = saturate(alpha_average) * saturate(canvas_opacity.z);
    const float3 straight = linear_rgb / max(alpha_average, 1e-6f);
#else
    const float alpha = saturate(alpha_average) * canvas_opacity.z;
    const float3 straight = linear_rgb;
#endif
    return float4(LinearToSrgb3(straight) * alpha, alpha);
}

float4 CubicWeights(float t)
{
    // Catmull-Rom (a = -0.5), taps at -1, 0, +1, +2 relative to floor(t).
    float t2 = t * t;
    float t3 = t2 * t;
    return float4(
        -0.5f * t3 + t2 - 0.5f * t,
         1.5f * t3 - 2.5f * t2 + 1.0f,
        -1.5f * t3 + 2.0f * t2 + 0.5f * t,
         0.5f * t3 - 0.5f * t2);
}

Texture2D<float4> src_tex : register(t0);

// Exact overlap length of texel [texel, texel+1) with the source interval
// [s0, s1). Zero when the texel is outside the interval.
float OverlapWeight(int texel, float s0, float s1)
{
    const float lo = max(s0, float(texel));
    const float hi = min(s1, float(texel) + 1.0f);
    return max(0.0f, hi - lo);
}

int2 ClampTexel(int2 texel)
{
    const int2 max_texel = int2(tex_size_inv.xy) - 1;
    return clamp(texel, int2(0, 0), max_texel);
}

// ---------------------------------------------------------------------------
// Vertex shader: one quad covering exactly the tile target rect.
// clip = 2 * pixel / canvas - 1, y inverted (D3D top-left origin).
// ---------------------------------------------------------------------------
struct VSOutput
{
    float4 pos : SV_Position;
};

VSOutput vs_quad(uint vertex_id : SV_VertexID)
{
    float2 corner = float2(vertex_id & 1u, vertex_id >> 1u);   // (0,0)(1,0)(0,1)(1,1)
    float2 pixel = dst_origin_size.xy + corner * dst_origin_size.zw;
    float2 ndc = float2(
        pixel.x / canvas_opacity.x * 2.0f - 1.0f,
        1.0f - pixel.y / canvas_opacity.y * 2.0f);

    VSOutput output;
    output.pos = float4(ndc, 0.0f, 1.0f);
    return output;
}

// ---------------------------------------------------------------------------
// Area-exact weighted average of linear RGB and coverage. RGB is
// premultiplied in the SOURCE_PREMULTIPLIED variant.
// ---------------------------------------------------------------------------
struct AreaSample
{
    float3 rgb;      // linear light
    float alpha;     // area-weighted and normalized
};

AreaSample SampleAreaExact(float2 local, float2 scale)
{
    // Destination pixel j covers dst interval [j, j+1); its source interval is
    // [s0, s0 + scale). `local` is the SV_Position (j + 0.5).
    const float2 s0 = src_origin_size.xy + (local - 0.5f) * scale;
    const float2 s1 = s0 + scale;
    const int2 first_texel = int2(floor(s0));
    const uint2 taps = max(taps_flags.xy, uint2(1u, 1u));

    float3 linear_rgb = 0.0f;
    float alpha = 0.0f;

    [loop] for (uint ky = 0u; ky < taps.y; ++ky)
    {
        const int texel_y = first_texel.y + int(ky);
        const float weight_y = OverlapWeight(texel_y, s0.y, s1.y);
        if (weight_y <= 0.0f)
        {
            continue;
        }
        [loop] for (uint kx = 0u; kx < taps.x; ++kx)
        {
            const int texel_x = first_texel.x + int(kx);
            const float weight_x = OverlapWeight(texel_x, s0.x, s1.x);
            if (weight_x <= 0.0f)
            {
                continue;
            }
            const float4 texel_value = src_tex.Load(int3(ClampTexel(int2(texel_x, texel_y)), 0));
            const float3 rgb = DecodeSourceRgb(texel_value);
            const float weight = weight_x * weight_y;
            linear_rgb += rgb * weight;
            alpha += texel_value.a * weight;
        }
    }

    // Total weight is exactly scale.x * scale.y (the interval area).
    const float inv_area = 1.0f / max(scale.x * scale.y, 1e-6f);
    AreaSample result;
    result.rgb = linear_rgb * inv_area;
    result.alpha = saturate(alpha * inv_area);
    return result;
}

#if !defined(SOURCE_PREMULTIPLIED)
// A linear view lets all four channels share the same overlap weights.
// The call sites supply fixed loop bounds so the compiler can issue the
// texture loads together, even for a nearly quarter-size wallpaper.
float4 SampleLinearArea(float2 local, float2 scale, int taps)
{
    const float2 s0 = src_origin_size.xy + (local - 0.5f) * scale;
    const float2 s1 = s0 + scale;
    const int2 first = int2(floor(s0));
    float4 sum = 0.0f;
    [unroll] for (int y = 0; y < taps; ++y)
    {
        const float wy = OverlapWeight(first.y + y, s0.y, s1.y);
        [unroll] for (int x = 0; x < taps; ++x)
        {
            const float wx = OverlapWeight(first.x + x, s0.x, s1.x);
            const int2 p = ClampTexel(first + int2(x, y));
            sum += max(src_tex.Load(int3(p, 0)), 0.0f) * (wx * wy);
        }
    }
    sum *= 1.0f / max(scale.x * scale.y, 1e-6f);
    sum.a = saturate(sum.a);
    return sum;
}
#endif

// ---------------------------------------------------------------------------
// Area-exact downscale (main path). taps_flags.xy == (1,1) selects the
// single-tap fast path for a texel-aligned 1:1 mapping where one source texel
// covers the entire destination footprint.
// ---------------------------------------------------------------------------
float4 ps_area(VSOutput input) : SV_Target
{
    const float2 local = input.pos.xy - dst_origin_size.xy;
    const float2 scale = src_origin_size.zw / dst_origin_size.zw;

    if (taps_flags.x == 1u && taps_flags.y == 1u)
    {
        const float2 center = src_origin_size.xy + local * scale;
        const int2 texel = ClampTexel(int2(floor(center)));
        const float4 texel_value = src_tex.Load(int3(texel, 0));
#if defined(SOURCE_PREMULTIPLIED)
        if (taps_flags.z == 0u)
        {
            // Both source and canvas use encoded premultiplication here.
            return float4(min(texel_value.rgb, texel_value.aaa), texel_value.a) *
                   saturate(canvas_opacity.z);
        }
#endif
        return EncodeOutput(DecodeSourceRgb(texel_value), texel_value.a);
    }

#if !defined(SOURCE_PREMULTIPLIED)
    // Up to 2:1 each axis covers at most three texels. The remaining
    // reductions through 4:1 can straddle a fifth texel.
    [branch] if (taps_flags.z != 0u)
    {
        float4 sum;
        [branch] if (all(taps_flags.xy <= uint2(3u, 3u)))
            sum = SampleLinearArea(local, scale, 3);
        else
            sum = SampleLinearArea(local, scale, 5);
        return EncodeOutput(sum.rgb, sum.a);
    }
#endif

    const AreaSample sample_value = SampleAreaExact(local, scale);
    return EncodeOutput(sample_value.rgb, sample_value.alpha);
}

// ---------------------------------------------------------------------------
// 2x area prefilter for f > 4. Output stays in LINEAR light (FP16 scratch) so
// the second stage does not quantize twice.
// ---------------------------------------------------------------------------
float4 ps_prefilter(VSOutput input) : SV_Target
{
    const float2 local = input.pos.xy - dst_origin_size.xy;
    const float2 scale = src_origin_size.zw / dst_origin_size.zw;
#if !defined(SOURCE_PREMULTIPLIED)
    // Each pass halves one or both dimensions, rounding odd sizes up.
    [branch] if (taps_flags.z != 0u)
        return SampleLinearArea(local, scale, 3);
#endif
    const AreaSample sample_value = SampleAreaExact(local, scale);
    return float4(sample_value.rgb, sample_value.alpha);
}

// ---------------------------------------------------------------------------
// Upscale fallback: Catmull-Rom bicubic, 4x4 texel gathers. Used only when a
// tile is displayed larger than its native content (not the "lossless shrink"
// path; kept so a broken layout cannot produce nearest-neighbor jaggies).
// ---------------------------------------------------------------------------
float4 ps_upscale(VSOutput input) : SV_Target
{
    const float2 local = input.pos.xy - dst_origin_size.xy;
    const float2 scale = src_origin_size.zw / dst_origin_size.zw;

    // Content-space position in "texel index" coordinates (texel centers +0.5).
    const float2 texel_pos = src_origin_size.xy + local * scale - 0.5f;
    const float2 base = floor(texel_pos);
    const float2 frac = texel_pos - base;
    const float4 wx = CubicWeights(frac.x);
    const float4 wy = CubicWeights(frac.y);

    const int2 lo = int2(floor(src_origin_size.xy));
    const int2 hi = int2(ceil(src_origin_size.xy + src_origin_size.zw)) - 1;

    float3 linear_rgb = 0.0f;
    float alpha = 0.0f;
    float weight_sum = 0.0f;

    [unroll] for (int iy = 0; iy < 4; ++iy)
    {
        [unroll] for (int ix = 0; ix < 4; ++ix)
        {
            const int2 texel = clamp(int2(base) + int2(ix - 1, iy - 1), lo, hi);
            const float weight = wx[ix] * wy[iy];
            const float4 texel_value = src_tex.Load(int3(texel, 0));
            const float3 rgb = DecodeSourceRgb(texel_value);
            linear_rgb += rgb * weight;
            alpha += texel_value.a * weight;
            weight_sum += weight;
        }
    }
    // Catmull-Rom weights sum to 1 for every frac; guard fp noise only.
    const float inv_weight = 1.0f / max(weight_sum, 1e-6f);
    linear_rgb = max(linear_rgb * inv_weight, 0.0f);
    return EncodeOutput(linear_rgb, alpha * inv_weight);
}
)hlsl";

}  // namespace wp::shaders
