// Adaptive area downscaler (the "lossless shrink" core) plus its
// pure-CPU reference implementation.
//
// GPU path:
//   * final draws go directly to the canvas swapchain back buffer. No
//     per-tile intermediate textures, mip chain or separate composite pass.
//     Deep reductions can use the shared prefilter targets described below.
//   * AREA-EXACT sampling: each destination pixel covers the source interval
//     [s0, s0+f); every overlapping source texel is weighted by its exact
//     overlap length (per axis), then averaged in linear light. Enumerating
//     centre-point taps instead was measured at up to 135 LSB error at
//     f=1.333; exact overlap is 0-1 LSB and cheaper.
//   * texels per axis: N = ceil(f)+1 (max 5) because a fractional start can
//     split both edge texels. A 1:1 mapping with an integer source crop origin
//     uses a single centre tap per pixel.
//   * f > 4: successive 2x area prefilters reduce each axis of the source
//     until the main pass fits the tap budget. Two R16G16B16A16_FLOAT scratch
//     textures alternate between passes and are reused across frames.
//   * sRGB: decode per texel -> area average in linear light -> encode once.
//     Canvas format stays B8G8R8A8_UNORM (flip model rejects _SRGB).
//     Premultiplied alpha in encoded space (DComp swapchain is PREMULTIPLIED).
//   * both scale axes < 1 (tile bigger than native): Catmull-Rom bicubic.
//
// CPU reference: identical math, used by unit tests and by the headless
// GPU-vs-CPU equivalence check. No D3D device is touched by the CPU functions.
#pragma once

#include "pipeline/common.h"
#include "pipeline/d3d11_context.h"

#include <array>
#include <cstdint>
#include <limits>
#include <string>

namespace wp {

enum class FitMode {
    // Preserve aspect ratio, letterbox inside dst_rect (content never cropped).
    Fit,
    // Preserve aspect ratio, fill dst_rect (content cropped on the long axis).
    Fill,
    // Map the whole content to the whole dst_rect (aspect may change).
    Stretch,
};

struct TileDesc {
    // Target rectangle on the canvas, in integer physical pixels. Layout code
    // is responsible for snapping this to pixel boundaries
    // (wp::AlignRectToPixels). The rect is also used as the scissor rect.
    RectU dst_rect{};

    // Native content size inside the captured texture (frame.ContentSize()).
    // WGC places content at the texture origin; sampling stays inside this rect.
    SizeU src_content{};

    FitMode fit = FitMode::Stretch;

    // Tile-wide opacity, applied as premultiplied alpha in encoded space.
    float opacity = 1.0f;

    // Describes the values read through the primary view. WGC BGRA8
    // arrives encoded, while an FP16 intermediate is already linear.
    bool src_srgb_encoded = true;

    // Interpret source RGB as premultiplied by per-pixel alpha. For WGC BGRA8,
    // premultiplication is in encoded sRGB. Filter color and alpha together in
    // linear light so transparent texels leave the tiles below visible.
    bool source_premultiplied = false;
};

// Result of the tile->source mapping math (pure, device independent).
struct TileGeometry {
    RectU dst_rect{};           // actual drawn/scissored rect (empty => skip)
    RectF content_in_input{};   // crop rect in the (post-prefilter) input texels
    float scale_x = 1.0f;       // input/dst, after any prefilter
    float scale_y = 1.0f;
    uint32_t taps_x = 0;        // texels scanned per axis (0 when upscale)
    uint32_t taps_y = 0;
    uint32_t prefilter_passes = 0;
    SizeU input_content_size{}; // content size after prefiltering (main-pass input)
    bool upscale = false;       // bicubic fallback branch
    bool fast_path = false;     // single centre tap at a texel-aligned 1:1 scale

    bool empty() const noexcept { return dst_rect.empty() || Empty(input_content_size); }
};

inline constexpr size_t kAdaptivePrefilterPasses = std::numeric_limits<size_t>::max();

// Pure math shared by the GPU and CPU paths. A finite pass limit may leave
// the last pass with a scale above its supported tap budget.
TileGeometry ComputeTileGeometry(const TileDesc& tile,
                                 size_t max_prefilter_passes = kAdaptivePrefilterPasses);

// Maximum number of source texels touched by one destination pixel on one axis
// for the area-exact kernel (f <= 1 -> 2 sub-texel phases, else ceil(f)+1, max
// 5). This is the shader loop bound; individual pixels may use fewer texels.
uint32_t ComputeAreaTapCount(float scale);

// Enumerates the source texels overlapping destination pixel `local_index` on
// one axis, with exact overlap weights. `origin` is the content crop origin in
// texels (phase matters at fractional offsets). Writes up to 5 (texel, weight)
// pairs; the weights sum to `scale`. Returns the number of texels written.
// This is exactly what the HLSL area kernel does, and what the unit tests use
// to verify exactness for fractional scales such as f=1.333.
uint32_t ComputeAreaAxisWeights(float scale, float origin, uint32_t local_index,
                                int32_t* out_texel, float* out_weight);

// Exact piecewise sRGB transfer functions used by both paths.
float SrgbToLinear(float encoded);
float LinearToSrgb(float linear);

// CPU reference: decode -> [2x box prefilter passes] -> area/bicubic ->
// encode -> premultiply, writing into `canvas_bgra` (B8G8R8A8_UNORM,
// premultiplied). With source_premultiplied, source-over blends into the
// existing canvas. Otherwise the output replaces pixels in the tile.
// `src_texture_size` is the full texture size; content is assumed at (0,0).
void CpuResampleTile(const uint8_t* src_bgra, SizeU src_texture_size, const TileDesc& tile,
                     uint8_t* canvas_bgra, SizeU canvas_size,
                     size_t max_prefilter_passes = kAdaptivePrefilterPasses);

// ---------------------------------------------------------------------------
// GPU implementation
// ---------------------------------------------------------------------------
class AreaDownscale {
public:
    struct Options {
        // Compile HLSL with D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION.
        bool debug_shaders = false;

        // By default, prefilter until the main pass fits its tap budget.
        // Finite values impose an explicit limit (0 disables prefiltering).
        size_t max_prefilter_passes = kAdaptivePrefilterPasses;

        // Bicubic upscale fallback for tiles larger than native content.
        bool enable_bicubic_upscale = true;
    };

    struct FrameStats {
        uint32_t tiles = 0;
        uint32_t prefilter_passes = 0;
        uint64_t taps = 0;  // total taps sampled this frame (diagnostics)
        uint32_t scratch_allocations = 0;
        uint32_t srgb_view_tiles = 0;
    };

    AreaDownscale() = default;
    AreaDownscale(const AreaDownscale&) = delete;
    AreaDownscale& operator=(const AreaDownscale&) = delete;
    ~AreaDownscale() { Release(); }

    // Compiles shaders and creates cached states/sampler/constant buffer.
    // Throws wp::HrError on failure (shader compile errors carry the compiler
    // message).
    void Initialize(D3D11Context& context, const Options& options = {});
    void Release();

    bool initialized() const noexcept { return context_ != nullptr; }
    const Options& options() const noexcept { return options_; }
    const FrameStats& frame_stats() const noexcept { return frame_stats_; }

    // Binds the canvas back buffer as the single render target and clears it
    // when `clear_color` is non-null (normally {0,0,0,0} for the transparent
    // canvas). All tiles of the frame are drawn between BeginFrame/EndFrame.
    void BeginFrame(ID3D11RenderTargetView* canvas_rtv, SizeU canvas_size,
                    const float clear_color[4] = nullptr);

    // Position subsequent tiles in a signed canvas coordinate system. A
    // cropped tile uses exactly the same source samples as an uncropped one.
    // BeginFrame resets this origin. Scratch passes are always local.
    void SetCanvasOrigin(int32_t x, int32_t y) { origin_x_ = x; origin_y_ = y; }

    // The optional sRGB view must alias the same bytes as the raw view.
    // Select it only for the ordinary, straight-alpha reduction kernel.
    void DrawTile(ID3D11ShaderResourceView* source_srv, SizeU source_texture_size,
                  const TileDesc& tile, ID3D11ShaderResourceView* srgb_view = nullptr);

    // Unbinds the PS resource (releases the WGC frame reference from the
    // pipeline) and the render target.
    void EndFrame();

    // Diagnostics for integration tests: last compiled shader sizes (bytes).
    struct ShaderInfo {
        size_t vs_bytes = 0;
        size_t ps_area_bytes = 0;
        size_t ps_prefilter_bytes = 0;
        size_t ps_upscale_bytes = 0;
    };
    const ShaderInfo& shader_info() const noexcept { return shader_info_; }

private:
    struct ScratchTarget {
        SizeU capacity{};
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> srv;
        ComPtr<ID3D11RenderTargetView> rtv;
    };

    void CompileShaders();
    ID3D11PixelShader* GetPremultipliedShader(ComPtr<ID3D11PixelShader>& shader,
                                             const char* entry_point);
    void BindCanvasTarget();
    void BindMainPipeline();
    void UpdateConstants(const void* data);
    ScratchTarget& GetScratchTarget(size_t index, SizeU size);
    void DrawPrefilterPass(ID3D11ShaderResourceView* source_srv, SizeU source_texture_size,
                           const RectF& source_rect, const ScratchTarget& target, SizeU target_size,
                           bool source_linear, bool source_premultiplied);
    void DrawMainPass(ID3D11ShaderResourceView* input_srv, SizeU input_texture_size,
                      bool input_linear, const TileGeometry& geometry, const TileDesc& tile);

    D3D11Context* context_ = nullptr;
    Options options_{};
    FrameStats frame_stats_{};
    ShaderInfo shader_info_{};

    ComPtr<ID3D11VertexShader> vs_quad_;
    ComPtr<ID3D11PixelShader> ps_area_;
    ComPtr<ID3D11PixelShader> ps_prefilter_;
    ComPtr<ID3D11PixelShader> ps_upscale_;
    ComPtr<ID3D11PixelShader> ps_area_premultiplied_;
    ComPtr<ID3D11PixelShader> ps_prefilter_premultiplied_;
    ComPtr<ID3D11PixelShader> ps_upscale_premultiplied_;
    ComPtr<ID3D11Buffer> constant_buffer_;
    ComPtr<ID3D11BlendState> premultiplied_blend_;
    ComPtr<ID3D11RasterizerState> scissor_rasterizer_;
    ComPtr<ID3D11DepthStencilState> depth_disabled_;

    std::array<ScratchTarget, 2> scratch_targets_{};

    ID3D11RenderTargetView* canvas_rtv_ = nullptr;
    SizeU canvas_size_{};
    int32_t origin_x_ = 0, origin_y_ = 0;
};

}  // namespace wp
