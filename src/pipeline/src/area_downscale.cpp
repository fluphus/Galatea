#include "pipeline/area_downscale.h"

#include "area_downscale_shaders.h"

#include <d3d11.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

namespace wp {
namespace {

// ---------------------------------------------------------------------------
// Constant buffer layout. Packed as float4/uint4 blocks so the C++ struct and
// the HLSL cbuffer are byte-for-byte identical with no packing surprises.
// ---------------------------------------------------------------------------
struct alignas(16) TileConstants {
    float src_origin_size[4];  // [0,1]=crop origin texels  [2,3]=crop size texels
    float dst_origin_size[4];  // [0,1]=canvas px          [2,3]=size px
    float tex_size_inv[4];     // [0,1]=texture size       [2,3]=1/size
    float canvas_opacity[4];   // [0,1]=canvas size        [2]=opacity
    uint32_t taps_flags[4];    // [0]=taps_x [1]=taps_y [2]=src_linear [3]=upscale
};
static_assert(sizeof(TileConstants) == 80, "TileConstants must match the HLSL cbuffer");
static_assert((sizeof(TileConstants) % 16) == 0, "constant buffers are 16-byte aligned");

// Area-exact kernel: a fractional start texel can split both edge texels, so a
// destination pixel touches at most ceil(f)+1 source texels per axis.
constexpr uint32_t kMaxTapsPerAxis = 5;

float Clamp01(float value) { return std::min(1.0f, std::max(0.0f, value)); }

uint32_t HalfRoundedUp(uint32_t extent) { return extent / 2 + extent % 2; }

SizeU PrefilterTargetSize(SizeU input, SizeU final_size) {
    return {std::max(HalfRoundedUp(input.width), final_size.width),
            std::max(HalfRoundedUp(input.height), final_size.height)};
}

uint32_t MaxTexelsForScale(float scale) {
    if (!(scale > 1.0f)) {
        return 2;  // interval shorter than one texel never spans more than 2
    }
    return std::min<uint32_t>(kMaxTapsPerAxis,
                              static_cast<uint32_t>(std::ceil(scale)) + 1u);
}

struct AxisTap {
    int32_t texel = 0;
    float weight = 0.0f;
};

// Enumerates the texels of one axis overlapping destination pixel
// `local_index` with exact overlap weights. Mirrors the HLSL OverlapWeight loop.
uint32_t EnumerateAxisTaps(float scale, float origin, uint32_t local_index,
                           AxisTap* out_taps) {
    const float s0 = origin + static_cast<float>(local_index) * scale;
    const float s1 = s0 + scale;
    const int32_t first_texel = static_cast<int32_t>(std::floor(s0));
    const uint32_t max_texels = MaxTexelsForScale(scale);

    uint32_t count = 0;
    for (uint32_t k = 0; k < max_texels; ++k) {
        const int32_t texel = first_texel + static_cast<int32_t>(k);
        const float lo = std::max(s0, static_cast<float>(texel));
        const float hi = std::min(s1, static_cast<float>(texel) + 1.0f);
        const float weight = hi - lo;
        if (weight > 0.0f) {
            out_taps[count].texel = texel;
            out_taps[count].weight = weight;
            ++count;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// CPU float image (linear light), used only by the reference.
// ---------------------------------------------------------------------------
struct FloatImage {
    SizeU size{};
    std::vector<float> rgba;  // size.width * size.height * 4

    float* At(uint32_t x, uint32_t y) {
        return &rgba[(static_cast<size_t>(y) * size.width + x) * 4];
    }
    const float* At(uint32_t x, uint32_t y) const {
        return &rgba[(static_cast<size_t>(y) * size.width + x) * 4];
    }
    void AtClamped(int32_t x, int32_t y, float* out_rgba) const {
        x = std::min<int32_t>(std::max<int32_t>(x, 0), static_cast<int32_t>(size.width) - 1);
        y = std::min<int32_t>(std::max<int32_t>(y, 0), static_cast<int32_t>(size.height) - 1);
        std::memcpy(out_rgba, At(static_cast<uint32_t>(x), static_cast<uint32_t>(y)),
                    sizeof(float) * 4);
    }
};

template <bool SourcePremultiplied>
FloatImage LoadContentImage(const uint8_t* src_bgra, SizeU src_texture_size, SizeU content_size,
                            bool srgb_encoded) {
    FloatImage image;
    image.size = content_size;
    image.rgba.resize(static_cast<size_t>(content_size.width) * content_size.height * 4, 0.0f);
    const uint32_t max_x = std::min(content_size.width, src_texture_size.width);
    const uint32_t max_y = std::min(content_size.height, src_texture_size.height);
    for (uint32_t y = 0; y < max_y; ++y) {
        for (uint32_t x = 0; x < max_x; ++x) {
            const uint8_t* p = src_bgra + (static_cast<size_t>(y) * src_texture_size.width + x) * 4;
            float* out = image.At(x, y);
            const float b = static_cast<float>(p[0]) / 255.0f;
            const float g = static_cast<float>(p[1]) / 255.0f;
            const float r = static_cast<float>(p[2]) / 255.0f;
            out[3] = static_cast<float>(p[3]) / 255.0f;
            if constexpr (SourcePremultiplied) {
                const float alpha = out[3];
                if (alpha == 0.0f) {
                    continue;
                }
                if (srgb_encoded) {
                    out[0] = SrgbToLinear(r / alpha) * alpha;
                    out[1] = SrgbToLinear(g / alpha) * alpha;
                    out[2] = SrgbToLinear(b / alpha) * alpha;
                    continue;
                }
            }
            if (srgb_encoded) {
                out[0] = SrgbToLinear(r);
                out[1] = SrgbToLinear(g);
                out[2] = SrgbToLinear(b);
            } else {
                out[0] = r;
                out[1] = g;
                out[2] = b;
            }
        }
    }
    return image;
}

// Mirrors ps_prefilter: area-exact box down to half size on each affected axis.
FloatImage PrefilterAreaExact(const FloatImage& input, SizeU size) {
    FloatImage output;
    output.size = size;
    output.rgba.resize(static_cast<size_t>(output.size.width) * output.size.height * 4, 0.0f);

    const float scale_x = static_cast<float>(input.size.width) / output.size.width;
    const float scale_y = static_cast<float>(input.size.height) / output.size.height;
    const float inv_area = 1.0f / (scale_x * scale_y);

    for (uint32_t j = 0; j < output.size.height; ++j) {
        AxisTap taps_y[kMaxTapsPerAxis];
        const uint32_t count_y = EnumerateAxisTaps(scale_y, 0.0f, j, taps_y);
        for (uint32_t i = 0; i < output.size.width; ++i) {
            AxisTap taps_x[kMaxTapsPerAxis];
            const uint32_t count_x = EnumerateAxisTaps(scale_x, 0.0f, i, taps_x);

            float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (uint32_t ty = 0; ty < count_y; ++ty) {
                for (uint32_t tx = 0; tx < count_x; ++tx) {
                    float sample[4];
                    input.AtClamped(taps_x[tx].texel, taps_y[ty].texel, sample);
                    const float weight = taps_x[tx].weight * taps_y[ty].weight;
                    for (int c = 0; c < 4; ++c) {
                        sum[c] += sample[c] * weight;
                    }
                }
            }
            float* out = output.At(i, j);
            for (int c = 0; c < 4; ++c) {
                out[c] = sum[c] * inv_area;
            }
        }
    }
    return output;
}

float CatmullRomWeight(int tap, float frac) {
    const float t = frac;
    const float t2 = t * t;
    const float t3 = t2 * t;
    switch (tap) {
        case -1: return -0.5f * t3 + t2 - 0.5f * t;
        case 0: return 1.5f * t3 - 2.5f * t2 + 1.0f;
        case 1: return -1.5f * t3 + 2.0f * t2 + 0.5f * t;
        default: return 0.5f * t3 - 0.5f * t2;
    }
}

template <bool SourcePremultiplied>
void WriteOutputPixel(uint8_t* canvas_bgra, SizeU canvas_size, uint32_t x, uint32_t y,
                      const float linear_rgb[3], float alpha_average, float opacity) {
    if (x >= canvas_size.width || y >= canvas_size.height) {
        return;
    }
    const float alpha =
        Clamp01(alpha_average) * (SourcePremultiplied ? Clamp01(opacity) : opacity);
    const float unpremultiply =
        SourcePremultiplied ? 1.0f / std::max(alpha_average, 1e-6f) : 1.0f;
    const float encoded[3] = {LinearToSrgb(linear_rgb[0] * unpremultiply),
                              LinearToSrgb(linear_rgb[1] * unpremultiply),
                              LinearToSrgb(linear_rgb[2] * unpremultiply)};
    uint8_t* out = canvas_bgra + (static_cast<size_t>(y) * canvas_size.width + x) * 4;
    // Premultiplied alpha in encoded space (composition swapchain convention).
    float bgra[4] = {encoded[2] * alpha, encoded[1] * alpha, encoded[0] * alpha, alpha};
    if constexpr (SourcePremultiplied) {
        const float remaining = (1.0f - alpha) / 255.0f;
        for (int c = 0; c < 4; ++c) {
            bgra[c] += static_cast<float>(out[c]) * remaining;
        }
    }
    out[0] = static_cast<uint8_t>(std::lround(Clamp01(bgra[0]) * 255.0f));
    out[1] = static_cast<uint8_t>(std::lround(Clamp01(bgra[1]) * 255.0f));
    out[2] = static_cast<uint8_t>(std::lround(Clamp01(bgra[2]) * 255.0f));
    out[3] = static_cast<uint8_t>(std::lround(bgra[3] * 255.0f));
}

ComPtr<ID3DBlob> CompileShaderBlob(const char* entry_point, const char* target, bool debug,
                                  bool source_premultiplied = false) {
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
    flags |= debug ? (D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION)
                   : D3DCOMPILE_OPTIMIZATION_LEVEL3;

    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errors;
    const D3D_SHADER_MACRO defines[] = {{"SOURCE_PREMULTIPLIED", "1"}, {nullptr, nullptr}};
    HRESULT hr = D3DCompile(shaders::kAreaDownscaleHlsl, sizeof(shaders::kAreaDownscaleHlsl) - 1,
                            "area_downscale.hlsl", source_premultiplied ? defines : nullptr,
                            nullptr, entry_point, target, flags, 0, code.GetAddressOf(),
                            errors.GetAddressOf());
    if (FAILED(hr)) {
        std::string message = "wp: HLSL compile failed for ";
        message += entry_point;
        if (errors && errors->GetBufferSize() > 0) {
            message += ": ";
            message.append(static_cast<const char*>(errors->GetBufferPointer()),
                           errors->GetBufferSize());
        } else {
            message += ": " + HresultToString(hr);
        }
        throw HrError(hr, message);
    }
    return code;
}

}  // namespace

// ---------------------------------------------------------------------------
// Pure math: sRGB transfer
// ---------------------------------------------------------------------------
float SrgbToLinear(float encoded) {
    const float c = std::min(1.0f, std::max(0.0f, encoded));
    if (c <= 0.04045f) {
        return c / 12.92f;
    }
    return std::pow((c + 0.055f) / 1.055f, 2.4f);
}

float LinearToSrgb(float linear) {
    const float c = std::min(1.0f, std::max(0.0f, linear));
    if (c <= 0.0031308f) {
        return c * 12.92f;
    }
    return 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

// ---------------------------------------------------------------------------
// Pure math: area-exact kernel
// ---------------------------------------------------------------------------
uint32_t ComputeAreaTapCount(float scale) { return MaxTexelsForScale(scale); }

uint32_t ComputeAreaAxisWeights(float scale, float origin, uint32_t local_index,
                                int32_t* out_texel, float* out_weight) {
    AxisTap taps[kMaxTapsPerAxis];
    const uint32_t count = EnumerateAxisTaps(scale, origin, local_index, taps);
    if (out_texel && out_weight) {
        for (uint32_t k = 0; k < count; ++k) {
            out_texel[k] = taps[k].texel;
            out_weight[k] = taps[k].weight;
        }
    }
    return count;
}

// ---------------------------------------------------------------------------
// Pure math: tile geometry
// ---------------------------------------------------------------------------
TileGeometry ComputeTileGeometry(const TileDesc& tile, size_t max_prefilter_passes) {
    TileGeometry geometry;
    if (tile.dst_rect.empty() || Empty(tile.src_content)) {
        return geometry;
    }

    const float dst_w = static_cast<float>(tile.dst_rect.width());
    const float dst_h = static_cast<float>(tile.dst_rect.height());
    const float src_w = static_cast<float>(tile.src_content.width);
    const float src_h = static_cast<float>(tile.src_content.height);

    RectU draw = tile.dst_rect;
    RectF crop{0.0f, 0.0f, src_w, src_h};

    switch (tile.fit) {
        case FitMode::Fit: {
            const float uniform = std::min(dst_w / src_w, dst_h / src_h);
            const float used_w = std::min(dst_w, std::max(1.0f, std::round(src_w * uniform)));
            const float used_h = std::min(dst_h, std::max(1.0f, std::round(src_h * uniform)));
            const float left =
                static_cast<float>(tile.dst_rect.left) + std::round((dst_w - used_w) * 0.5f);
            const float top =
                static_cast<float>(tile.dst_rect.top) + std::round((dst_h - used_h) * 0.5f);
            draw = AlignRectToPixels(left, top, used_w, used_h);
            crop = RectF{0.0f, 0.0f, src_w, src_h};
            break;
        }
        case FitMode::Fill: {
            const float uniform = std::max(dst_w / src_w, dst_h / src_h);
            const float used_w = std::min(src_w, dst_w / uniform);
            const float used_h = std::min(src_h, dst_h / uniform);
            const float left = (src_w - used_w) * 0.5f;
            const float top = (src_h - used_h) * 0.5f;
            crop = RectF{left, top, left + used_w, top + used_h};
            draw = tile.dst_rect;
            break;
        }
        case FitMode::Stretch:
        default:
            draw = tile.dst_rect;
            crop = RectF{0.0f, 0.0f, src_w, src_h};
            break;
    }

    if (draw.empty()) {
        return geometry;
    }

    const float draw_w = static_cast<float>(draw.width());
    const float draw_h = static_cast<float>(draw.height());

    // Reduce only the axes whose remaining scale exceeds the main tap budget.
    // RectF matches the bounds used to compute the actual shader scales.
    SizeU input_size = tile.src_content;
    RectF content_in_input = crop;
    uint32_t passes = 0;
    for (; passes < max_prefilter_passes; ++passes) {
        const bool shrink_x = content_in_input.width() > 4.0f * draw_w;
        const bool shrink_y = content_in_input.height() > 4.0f * draw_h;
        if (!shrink_x && !shrink_y) {
            break;
        }
        if (shrink_x) {
            input_size.width = HalfRoundedUp(input_size.width);
        }
        if (shrink_y) {
            input_size.height = HalfRoundedUp(input_size.height);
        }
        const float content_to_input_x = static_cast<float>(input_size.width) / src_w;
        const float content_to_input_y = static_cast<float>(input_size.height) / src_h;
        content_in_input = {crop.left * content_to_input_x, crop.top * content_to_input_y,
                            crop.right * content_to_input_x, crop.bottom * content_to_input_y};
    }

    const float input_w = content_in_input.width();
    const float input_h = content_in_input.height();
    const float scale_x = input_w / draw_w;
    const float scale_y = input_h / draw_h;

    geometry.dst_rect = draw;
    geometry.content_in_input = content_in_input;
    geometry.scale_x = scale_x;
    geometry.scale_y = scale_y;
    geometry.prefilter_passes = passes;
    geometry.input_content_size = input_size;

    // A center tap covers the whole footprint only when it matches one texel.
    const bool aligned_one_to_one =
        input_w == draw_w && input_h == draw_h &&
        std::floor(content_in_input.left) == content_in_input.left &&
        std::floor(content_in_input.top) == content_in_input.top;
    const bool both_upscale = input_w < draw_w && input_h < draw_h;
    if (aligned_one_to_one) {
        geometry.upscale = false;
        geometry.fast_path = true;
        geometry.taps_x = 1;
        geometry.taps_y = 1;
    } else if (both_upscale) {
        geometry.upscale = true;
        geometry.fast_path = false;
        geometry.taps_x = 0;
        geometry.taps_y = 0;
    } else {
        geometry.upscale = false;
        geometry.fast_path = false;
        geometry.taps_x = ComputeAreaTapCount(scale_x);
        geometry.taps_y = ComputeAreaTapCount(scale_y);
    }
    return geometry;
}

// ---------------------------------------------------------------------------
// CPU reference implementation
// ---------------------------------------------------------------------------
namespace {

template <bool SourcePremultiplied>
void ResampleTile(const uint8_t* src_bgra, SizeU src_texture_size, const TileDesc& tile,
                  const TileGeometry& geometry, uint8_t* canvas_bgra, SizeU canvas_size) {
    FloatImage input = LoadContentImage<SourcePremultiplied>(
        src_bgra, src_texture_size, tile.src_content, tile.src_srgb_encoded);
    for (uint32_t pass = 0; pass < geometry.prefilter_passes; ++pass) {
        input = PrefilterAreaExact(input, PrefilterTargetSize(input.size, geometry.input_content_size));
    }
    if (Empty(input.size)) {
        return;
    }

    const RectU dst = geometry.dst_rect;
    const RectF crop = geometry.content_in_input;
    const float crop_w = crop.width();
    const float crop_h = crop.height();
    const float draw_w = static_cast<float>(dst.width());
    const float draw_h = static_cast<float>(dst.height());
    const float scale_x = crop_w / draw_w;
    const float scale_y = crop_h / draw_h;
    const float inv_area = 1.0f / std::max(scale_x * scale_y, 1e-6f);

    const uint32_t min_texel_x = static_cast<uint32_t>(std::max(0.0f, std::floor(crop.left)));
    const uint32_t min_texel_y = static_cast<uint32_t>(std::max(0.0f, std::floor(crop.top)));
    const uint32_t max_texel_x =
        std::min(input.size.width, static_cast<uint32_t>(std::ceil(crop.right)));
    const uint32_t max_texel_y =
        std::min(input.size.height, static_cast<uint32_t>(std::ceil(crop.bottom)));
    if (max_texel_x <= min_texel_x || max_texel_y <= min_texel_y) {
        return;
    }

    for (uint32_t j = 0; j < dst.height(); ++j) {
        for (uint32_t i = 0; i < dst.width(); ++i) {
            float linear_rgb[3] = {0.0f, 0.0f, 0.0f};
            float alpha = 0.0f;

            if (geometry.upscale) {
                // Catmull-Rom bicubic, mirroring ps_upscale.
                const float texel_x = crop.left + (static_cast<float>(i) + 0.5f) * scale_x;
                const float texel_y = crop.top + (static_cast<float>(j) + 0.5f) * scale_y;
                const float base_x = std::floor(texel_x - 0.5f);
                const float base_y = std::floor(texel_y - 0.5f);
                const float frac_x = texel_x - 0.5f - base_x;
                const float frac_y = texel_y - 0.5f - base_y;
                float weight_sum = 0.0f;
                for (int iy = 0; iy < 4; ++iy) {
                    const float wy = CatmullRomWeight(iy - 1, frac_y);
                    for (int ix = 0; ix < 4; ++ix) {
                        const float wx = CatmullRomWeight(ix - 1, frac_x);
                        const float weight = wx * wy;
                        const int32_t tx = std::min(
                            std::max(static_cast<int32_t>(base_x) + ix - 1,
                                     static_cast<int32_t>(min_texel_x)),
                            static_cast<int32_t>(max_texel_x) - 1);
                        const int32_t ty = std::min(
                            std::max(static_cast<int32_t>(base_y) + iy - 1,
                                     static_cast<int32_t>(min_texel_y)),
                            static_cast<int32_t>(max_texel_y) - 1);
                        float sample[4];
                        input.AtClamped(tx, ty, sample);
                        linear_rgb[0] += sample[0] * weight;
                        linear_rgb[1] += sample[1] * weight;
                        linear_rgb[2] += sample[2] * weight;
                        alpha += sample[3] * weight;
                        weight_sum += weight;
                    }
                }
                const float inv_weight = 1.0f / std::max(weight_sum, 1e-6f);
                linear_rgb[0] *= inv_weight;
                linear_rgb[1] *= inv_weight;
                linear_rgb[2] *= inv_weight;
                alpha *= inv_weight;
            } else if (geometry.fast_path) {
                const float center_x = crop.left + (static_cast<float>(i) + 0.5f) * scale_x;
                const float center_y = crop.top + (static_cast<float>(j) + 0.5f) * scale_y;
                float sample[4];
                input.AtClamped(static_cast<int32_t>(std::floor(center_x)),
                                static_cast<int32_t>(std::floor(center_y)), sample);
                linear_rgb[0] = sample[0];
                linear_rgb[1] = sample[1];
                linear_rgb[2] = sample[2];
                alpha = sample[3];
            } else {
                // Area-exact: every overlapped texel weighted by exact overlap.
                AxisTap taps_x[kMaxTapsPerAxis];
                AxisTap taps_y[kMaxTapsPerAxis];
                const uint32_t count_x =
                    EnumerateAxisTaps(scale_x, crop.left, i, taps_x);
                const uint32_t count_y =
                    EnumerateAxisTaps(scale_y, crop.top, j, taps_y);

                float sum[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                for (uint32_t ty = 0; ty < count_y; ++ty) {
                    for (uint32_t tx = 0; tx < count_x; ++tx) {
                        float sample[4];
                        input.AtClamped(taps_x[tx].texel, taps_y[ty].texel, sample);
                        const float weight = taps_x[tx].weight * taps_y[ty].weight;
                        for (int c = 0; c < 4; ++c) {
                            sum[c] += sample[c] * weight;
                        }
                    }
                }
                linear_rgb[0] = sum[0] * inv_area;
                linear_rgb[1] = sum[1] * inv_area;
                linear_rgb[2] = sum[2] * inv_area;
                alpha = sum[3] * inv_area;
            }

            WriteOutputPixel<SourcePremultiplied>(canvas_bgra, canvas_size, dst.left + i,
                                                  dst.top + j, linear_rgb, alpha, tile.opacity);
        }
    }
}

}  // namespace

void CpuResampleTile(const uint8_t* src_bgra, SizeU src_texture_size, const TileDesc& tile,
                      uint8_t* canvas_bgra, SizeU canvas_size, size_t max_prefilter_passes) {
    if (!src_bgra || !canvas_bgra || Empty(src_texture_size) || Empty(canvas_size) ||
        tile.dst_rect.empty() || Empty(tile.src_content)) {
        return;
    }

    const TileGeometry geometry = ComputeTileGeometry(tile, max_prefilter_passes);
    if (geometry.empty()) {
        return;
    }

    if (tile.source_premultiplied) {
        ResampleTile<true>(src_bgra, src_texture_size, tile, geometry, canvas_bgra, canvas_size);
    } else {
        ResampleTile<false>(src_bgra, src_texture_size, tile, geometry, canvas_bgra, canvas_size);
    }
}

// ---------------------------------------------------------------------------
// AreaDownscale - GPU path
// ---------------------------------------------------------------------------
void AreaDownscale::Initialize(D3D11Context& context, const Options& options) {
    Release();
    context_ = &context;
    options_ = options;
    CompileShaders();

    premultiplied_blend_ = context.CreatePremultipliedBlendState();
    scissor_rasterizer_ = context.CreateScissorRasterizerState();
    depth_disabled_ = context.CreateDepthDisabledState();

    D3D11_BUFFER_DESC buffer_desc{};
    buffer_desc.ByteWidth = sizeof(TileConstants);
    buffer_desc.Usage = D3D11_USAGE_DYNAMIC;
    buffer_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    buffer_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    buffer_desc.MiscFlags = 0;
    buffer_desc.StructureByteStride = 0;
    constant_buffer_ = context.CreateBuffer(buffer_desc);

    Log(LogLevel::Info, "wp: AreaDownscale initialized (area shaders " +
                            std::to_string(shader_info_.ps_area_bytes) + "B, prefilter " +
                            std::to_string(shader_info_.ps_prefilter_bytes) + "B, upscale " +
                            std::to_string(shader_info_.ps_upscale_bytes) + "B)");
}

void AreaDownscale::CompileShaders() {
    const bool debug = options_.debug_shaders;
    auto vs_blob = CompileShaderBlob("vs_quad", "vs_5_0", debug);
    auto ps_area_blob = CompileShaderBlob("ps_area", "ps_5_0", debug);
    auto ps_prefilter_blob = CompileShaderBlob("ps_prefilter", "ps_5_0", debug);
    auto ps_upscale_blob = CompileShaderBlob("ps_upscale", "ps_5_0", debug);

    CheckHr(context_->device()->CreateVertexShader(vs_blob->GetBufferPointer(),
                                                   vs_blob->GetBufferSize(), nullptr,
                                                   vs_quad_.GetAddressOf()),
            "CreateVertexShader(vs_quad)");
    CheckHr(context_->device()->CreatePixelShader(ps_area_blob->GetBufferPointer(),
                                                  ps_area_blob->GetBufferSize(), nullptr,
                                                  ps_area_.GetAddressOf()),
            "CreatePixelShader(ps_area)");
    CheckHr(context_->device()->CreatePixelShader(ps_prefilter_blob->GetBufferPointer(),
                                                  ps_prefilter_blob->GetBufferSize(), nullptr,
                                                  ps_prefilter_.GetAddressOf()),
            "CreatePixelShader(ps_prefilter)");
    CheckHr(context_->device()->CreatePixelShader(ps_upscale_blob->GetBufferPointer(),
                                                  ps_upscale_blob->GetBufferSize(), nullptr,
                                                  ps_upscale_.GetAddressOf()),
            "CreatePixelShader(ps_upscale)");

    shader_info_.vs_bytes = vs_blob->GetBufferSize();
    shader_info_.ps_area_bytes = ps_area_blob->GetBufferSize();
    shader_info_.ps_prefilter_bytes = ps_prefilter_blob->GetBufferSize();
    shader_info_.ps_upscale_bytes = ps_upscale_blob->GetBufferSize();
}

ID3D11PixelShader* AreaDownscale::GetPremultipliedShader(ComPtr<ID3D11PixelShader>& shader,
                                                        const char* entry_point) {
    if (!shader) {
        auto blob = CompileShaderBlob(entry_point, "ps_5_0", options_.debug_shaders, true);
        CheckHr(context_->device()->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(),
                                                      nullptr, shader.GetAddressOf()),
                "CreatePixelShader (premultiplied source)");
    }
    return shader.Get();
}

void AreaDownscale::Release() {
    if (context_ && canvas_rtv_) {
        EndFrame();
    }
    canvas_rtv_ = nullptr;
    canvas_size_ = SizeU{};
    scratch_targets_ = {};
    constant_buffer_.Reset();
    depth_disabled_.Reset();
    scissor_rasterizer_.Reset();
    premultiplied_blend_.Reset();
    ps_upscale_premultiplied_.Reset();
    ps_prefilter_premultiplied_.Reset();
    ps_area_premultiplied_.Reset();
    ps_upscale_.Reset();
    ps_prefilter_.Reset();
    ps_area_.Reset();
    vs_quad_.Reset();
    shader_info_ = ShaderInfo{};
    frame_stats_ = FrameStats{};
    options_ = Options{};
    context_ = nullptr;
}

void AreaDownscale::BindCanvasTarget() {
    if (!context_ || !canvas_rtv_) {
        return;
    }
    ID3D11DeviceContext* context = context_->immediate_context();
    ID3D11RenderTargetView* rtv = canvas_rtv_;
    context->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT viewport{};
    viewport.TopLeftX = 0.0f;
    viewport.TopLeftY = 0.0f;
    viewport.Width = static_cast<float>(canvas_size_.width);
    viewport.Height = static_cast<float>(canvas_size_.height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);

    D3D11_RECT full_rect{0, 0, static_cast<LONG>(canvas_size_.width),
                         static_cast<LONG>(canvas_size_.height)};
    context->RSSetScissorRects(1, &full_rect);
}

void AreaDownscale::BindMainPipeline() {
    ID3D11DeviceContext* context = context_->immediate_context();
    ID3D11Buffer* cb = constant_buffer_.Get();
    ID3D11ShaderResourceView* no_srv = nullptr;

    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vs_quad_.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &cb);
    context->PSSetShader(ps_area_.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &cb);
    context->PSSetShaderResources(0, 1, &no_srv);
    context->OMSetBlendState(premultiplied_blend_.Get(), nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(depth_disabled_.Get(), 0);
    context->RSSetState(scissor_rasterizer_.Get());
}

void AreaDownscale::BeginFrame(ID3D11RenderTargetView* canvas_rtv, SizeU canvas_size,
                               const float clear_color[4]) {
    if (!context_ || !canvas_rtv) {
        throw HrError(E_INVALIDARG, "wp: AreaDownscale::BeginFrame needs a canvas RTV");
    }
    if (Empty(canvas_size)) {
        throw HrError(E_INVALIDARG, "wp: AreaDownscale::BeginFrame got an empty canvas");
    }
    canvas_rtv_ = canvas_rtv;
    canvas_size_ = canvas_size;
    SetCanvasOrigin(0, 0);
    frame_stats_ = FrameStats{};

    BindCanvasTarget();
    if (clear_color) {
        context_->immediate_context()->ClearRenderTargetView(canvas_rtv, clear_color);
    }
    BindMainPipeline();
}

AreaDownscale::ScratchTarget& AreaDownscale::GetScratchTarget(size_t index, SizeU size) {
    ScratchTarget& target = scratch_targets_[index];
    if (target.capacity.width >= size.width && target.capacity.height >= size.height) {
        return target;
    }

    SizeU capacity{std::max(target.capacity.width, size.width),
                   std::max(target.capacity.height, size.height)};
    const auto area = [](SizeU extent) { return static_cast<uint64_t>(extent.width) * extent.height; };
    if (area(capacity) > 2 * std::max(area(size), area(target.capacity))) {
        // A wide surface followed by a tall one should not leave a very large
        // texture cached just to accommodate both shapes.
        capacity = size;
    }

    ScratchTarget replacement;
    replacement.capacity = capacity;
    replacement.texture = context_->CreateFp16Texture(capacity);
    replacement.srv = context_->CreateShaderResourceView(replacement.texture.Get());
    replacement.rtv = context_->CreateRenderTargetView(replacement.texture.Get());
    target = std::move(replacement);
    ++frame_stats_.scratch_allocations;
    return target;
}

void AreaDownscale::UpdateConstants(const void* data) {
    ID3D11DeviceContext* context = context_->immediate_context();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    CheckHr(context->Map(constant_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped),
            "Map(TileConstants)");
    std::memcpy(mapped.pData, data, sizeof(TileConstants));
    context->Unmap(constant_buffer_.Get(), 0);

    ID3D11Buffer* cb = constant_buffer_.Get();
    context->VSSetConstantBuffers(0, 1, &cb);
    context->PSSetConstantBuffers(0, 1, &cb);
}

void AreaDownscale::DrawPrefilterPass(ID3D11ShaderResourceView* source_srv,
                                      SizeU source_texture_size, const RectF& source_rect,
                                      const ScratchTarget& target, SizeU target_size,
                                      bool source_linear, bool source_premultiplied) {
    ID3D11PixelShader* shader = source_premultiplied
                                   ? GetPremultipliedShader(ps_prefilter_premultiplied_, "ps_prefilter")
                                   : ps_prefilter_.Get();
    ID3D11DeviceContext* context = context_->immediate_context();
    // A scratch output may still be bound for reads by the preceding pass.
    ID3D11ShaderResourceView* no_srv = nullptr;
    context->PSSetShaderResources(0, 1, &no_srv);
    ID3D11RenderTargetView* rtv = target.rtv.Get();
    context->OMSetRenderTargets(1, &rtv, nullptr);

    D3D11_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(target_size.width);
    viewport.Height = static_cast<float>(target_size.height);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    context->RSSetViewports(1, &viewport);
    D3D11_RECT full_rect{0, 0, static_cast<LONG>(target_size.width),
                         static_cast<LONG>(target_size.height)};
    context->RSSetScissorRects(1, &full_rect);

    context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    context->OMSetDepthStencilState(depth_disabled_.Get(), 0);
    context->RSSetState(scissor_rasterizer_.Get());
    context->IASetInputLayout(nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    context->VSSetShader(vs_quad_.Get(), nullptr, 0);
    context->PSSetShader(shader, nullptr, 0);

    const float scale_x = source_rect.width() / static_cast<float>(target_size.width);
    const float scale_y = source_rect.height() / static_cast<float>(target_size.height);

    TileConstants constants{};
    constants.src_origin_size[0] = source_rect.left;
    constants.src_origin_size[1] = source_rect.top;
    constants.src_origin_size[2] = source_rect.width();
    constants.src_origin_size[3] = source_rect.height();
    constants.dst_origin_size[0] = 0.0f;
    constants.dst_origin_size[1] = 0.0f;
    constants.dst_origin_size[2] = viewport.Width;
    constants.dst_origin_size[3] = viewport.Height;
    constants.tex_size_inv[0] = static_cast<float>(source_texture_size.width);
    constants.tex_size_inv[1] = static_cast<float>(source_texture_size.height);
    constants.tex_size_inv[2] = 1.0f / static_cast<float>(source_texture_size.width);
    constants.tex_size_inv[3] = 1.0f / static_cast<float>(source_texture_size.height);
    constants.canvas_opacity[0] = viewport.Width;
    constants.canvas_opacity[1] = viewport.Height;
    constants.canvas_opacity[2] = 1.0f;
    constants.taps_flags[0] = ComputeAreaTapCount(scale_x);
    constants.taps_flags[1] = ComputeAreaTapCount(scale_y);
    constants.taps_flags[2] = source_linear ? 1u : 0u;
    constants.taps_flags[3] = 0;
    UpdateConstants(&constants);

    context->PSSetShaderResources(0, 1, &source_srv);
    context->Draw(4, 0);
    frame_stats_.prefilter_passes++;
}

void AreaDownscale::DrawMainPass(ID3D11ShaderResourceView* input_srv, SizeU input_texture_size,
                                 bool input_linear, const TileGeometry& geometry,
                                 const TileDesc& tile) {
    ID3D11PixelShader* shader = geometry.upscale ? ps_upscale_.Get() : ps_area_.Get();
    if (tile.source_premultiplied) {
        shader = geometry.upscale ? GetPremultipliedShader(ps_upscale_premultiplied_, "ps_upscale")
                                  : GetPremultipliedShader(ps_area_premultiplied_, "ps_area");
    }
    ID3D11DeviceContext* context = context_->immediate_context();

    // Scissor to the tile rect: guarantees no pixel outside the tile is touched
    // and lets the rasterizer skip the rest (single RT, single render pass).
    const auto left = static_cast<int64_t>(origin_x_) + geometry.dst_rect.left;
    const auto top = static_cast<int64_t>(origin_y_) + geometry.dst_rect.top;
    const auto clip = [](int64_t value, uint32_t extent) {
        return static_cast<LONG>(std::clamp<int64_t>(value, 0, extent));
    };
    const D3D11_RECT scissor{clip(left, canvas_size_.width), clip(top, canvas_size_.height),
                             clip(left + geometry.dst_rect.width(), canvas_size_.width),
                             clip(top + geometry.dst_rect.height(), canvas_size_.height)};
    if (scissor.left >= scissor.right || scissor.top >= scissor.bottom) return;
    context->RSSetScissorRects(1, &scissor);

    TileConstants constants{};
    constants.src_origin_size[0] = geometry.content_in_input.left;
    constants.src_origin_size[1] = geometry.content_in_input.top;
    constants.src_origin_size[2] = geometry.content_in_input.width();
    constants.src_origin_size[3] = geometry.content_in_input.height();
    constants.dst_origin_size[0] = static_cast<float>(left);
    constants.dst_origin_size[1] = static_cast<float>(top);
    constants.dst_origin_size[2] = static_cast<float>(geometry.dst_rect.width());
    constants.dst_origin_size[3] = static_cast<float>(geometry.dst_rect.height());
    constants.tex_size_inv[0] = static_cast<float>(input_texture_size.width);
    constants.tex_size_inv[1] = static_cast<float>(input_texture_size.height);
    constants.tex_size_inv[2] = 1.0f / static_cast<float>(input_texture_size.width);
    constants.tex_size_inv[3] = 1.0f / static_cast<float>(input_texture_size.height);
    constants.canvas_opacity[0] = static_cast<float>(canvas_size_.width);
    constants.canvas_opacity[1] = static_cast<float>(canvas_size_.height);
    constants.canvas_opacity[2] = tile.opacity;
    constants.taps_flags[0] = geometry.taps_x;
    constants.taps_flags[1] = geometry.taps_y;
    // sRGB decode only for the raw WGC frame; the FP16 prefilter scratch is
    // already linear and must not be decoded twice.
    constants.taps_flags[2] = input_linear ? 1u : 0u;
    constants.taps_flags[3] = geometry.upscale ? 1u : 0u;
    UpdateConstants(&constants);

    context->PSSetShader(shader, nullptr, 0);
    context->PSSetShaderResources(0, 1, &input_srv);
    context->Draw(4, 0);

    frame_stats_.tiles++;
    frame_stats_.taps +=
        geometry.upscale ? 16u : static_cast<uint64_t>(geometry.taps_x) * geometry.taps_y;
}

void AreaDownscale::DrawTile(ID3D11ShaderResourceView* source_srv, SizeU source_texture_size,
                             const TileDesc& tile, ID3D11ShaderResourceView* srgb_view) {
    if (!context_ || !canvas_rtv_) {
        throw HrError(E_INVALIDARG, "wp: AreaDownscale::DrawTile outside BeginFrame/EndFrame");
    }
    if (!source_srv || Empty(source_texture_size)) {
        return;
    }

    TileGeometry geometry = ComputeTileGeometry(tile, options_.max_prefilter_passes);
    if (geometry.empty()) {
        return;
    }

    ID3D11ShaderResourceView* input_srv = source_srv;
    SizeU input_texture_size = source_texture_size;
    bool input_linear = !tile.src_srgb_encoded;

    // Keep raw bytes for exact copies, bicubic magnification, fractional
    // crops and overlays that must be unpremultiplied before sRGB decoding.
    if (srgb_view && tile.src_srgb_encoded && !tile.source_premultiplied &&
        tile.fit != FitMode::Fill && !geometry.fast_path &&
        geometry.scale_x >= 1.0f && geometry.scale_y >= 1.0f &&
        geometry.scale_x <= 4.0f && geometry.scale_y <= 4.0f) {
        input_srv = srgb_view;
        input_linear = true;
        ++frame_stats_.srgb_view_tiles;
    }

    if (geometry.prefilter_passes > 0) {
        SizeU stage_source_size = tile.src_content;
        for (uint32_t pass = 0; pass < geometry.prefilter_passes; ++pass) {
            const SizeU stage_target_size =
                PrefilterTargetSize(stage_source_size, geometry.input_content_size);
            const auto& target = GetScratchTarget(pass % scratch_targets_.size(), stage_target_size);
            const RectF source_rect{0.0f, 0.0f, static_cast<float>(stage_source_size.width),
                                    static_cast<float>(stage_source_size.height)};
            DrawPrefilterPass(input_srv, input_texture_size, source_rect, target, stage_target_size,
                              input_linear, tile.source_premultiplied);
            input_srv = target.srv.Get();
            // Load and clamp within this pass's written rectangle in the shared texture.
            input_texture_size = stage_target_size;
            stage_source_size = stage_target_size;
            input_linear = true;  // FP16 scratch is linear
        }
        // Offscreen passes changed RT/viewport/PS; restore the canvas pass.
        BindCanvasTarget();
        BindMainPipeline();
    }

    DrawMainPass(input_srv, input_texture_size, input_linear, geometry, tile);
}

void AreaDownscale::EndFrame() {
    if (!context_) {
        return;
    }
    ID3D11DeviceContext* context = context_->immediate_context();
    ID3D11ShaderResourceView* no_srv = nullptr;
    context->PSSetShaderResources(0, 1, &no_srv);
    ID3D11RenderTargetView* no_rtv = nullptr;
    context->OMSetRenderTargets(1, &no_rtv, nullptr);
    canvas_rtv_ = nullptr;
}

}  // namespace wp
