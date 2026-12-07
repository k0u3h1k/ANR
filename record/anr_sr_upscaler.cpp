// Native Apex Neural Rendering Super Resolution (ANR SR) engine.
// Executes a D3D12 compute shader implementing temporal super resolution:
//   - 3x3 dilated closest-depth velocity lookup
//   - Sub-pixel jitter cancellation and Lanczos/Mitchell-weighted spatial reconstruction
//   - Perceptual HDR luminance weighting and 5-tap Catmull-Rom bicubic history resampling
//   - YCoCg variance clipping anti-ghosting with reactive & disocclusion adaptation
//   - Contrast-adaptive sharpening (written to output only, never compounded in history)

#include "record/anr_sr_upscaler.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "record/anr_compute.h"

using Microsoft::WRL::ComPtr;

namespace record {

namespace {

constexpr uint32_t FLAG_RESET = 1u << 0;
constexpr uint32_t FLAG_DEPTH_INVERTED = 1u << 1;
constexpr uint32_t FLAG_MV_LOW_RES = 1u << 2;
constexpr uint32_t FLAG_MV_JITTERED = 1u << 3;
constexpr uint32_t FLAG_HAS_REACTIVE = 1u << 4;
constexpr uint32_t FLAG_HAS_EXPOSURE = 1u << 5;
constexpr uint32_t FLAG_HAS_TRANSPARENCY = 1u << 6;
constexpr uint32_t FLAG_HDR = 1u << 7;
constexpr uint32_t FLAG_SHARPEN = 1u << 8;
constexpr uint32_t FLAG_HAS_DEPTH = 1u << 9;
constexpr uint32_t FLAG_HAS_MOTION = 1u << 10;

struct SrConstants {
    uint32_t render_w;
    uint32_t render_h;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t color_base_x;
    uint32_t color_base_y;
    uint32_t depth_base_x;
    uint32_t depth_base_y;
    uint32_t motion_base_x;
    uint32_t motion_base_y;
    uint32_t output_base_x;
    uint32_t output_base_y;
    float jitter_x;
    float jitter_y;
    float prev_jitter_x;
    float prev_jitter_y;
    float motion_scale_x;
    float motion_scale_y;
    float pre_exposure;
    float exposure_scale;
    float sharpness;
    uint32_t flags;
};
static_assert(sizeof(SrConstants) == 22 * 4);

const char kSrShaderHlsl[] = R"(
cbuffer SrParams : register(b0) {
    uint render_w;
    uint render_h;
    uint out_w;
    uint out_h;
    uint color_base_x;
    uint color_base_y;
    uint depth_base_x;
    uint depth_base_y;
    uint motion_base_x;
    uint motion_base_y;
    uint output_base_x;
    uint output_base_y;
    float jitter_x;
    float jitter_y;
    float prev_jitter_x;
    float prev_jitter_y;
    float motion_scale_x;
    float motion_scale_y;
    float pre_exposure;
    float exposure_scale;
    float sharpness;
    uint flags;
};

Texture2D<float4> ColorTex : register(t0);
Texture2D<float4> DepthTex : register(t1);
Texture2D<float4> MotionTex : register(t2);
Texture2D<float4> PrevHistory : register(t3);
Texture2D<float4> ExposureTex : register(t4);
Texture2D<float4> ReactiveTex : register(t5);
Texture2D<float4> TransparencyTex : register(t6);

RWTexture2D<float4> OutputTex : register(u0);
RWTexture2D<float4> NextHistory : register(u1);

SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

static const uint F_RESET = 1u << 0;
static const uint F_DEPTH_INVERTED = 1u << 1;
static const uint F_MV_LOW_RES = 1u << 2;
static const uint F_MV_JITTERED = 1u << 3;
static const uint F_HAS_REACTIVE = 1u << 4;
static const uint F_HAS_EXPOSURE = 1u << 5;
static const uint F_HAS_TRANSPARENCY = 1u << 6;
static const uint F_HDR = 1u << 7;
static const uint F_SHARPEN = 1u << 8;
static const uint F_HAS_DEPTH = 1u << 9;
static const uint F_HAS_MOTION = 1u << 10;

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 SafeSanitize(float3 c) {
    return clamp(isnan(c) || isinf(c) ? float3(0.0, 0.0, 0.0) : c, float3(0.0, 0.0, 0.0), float3(65000.0, 65000.0, 65000.0));
}

float3 Tonemap(float3 c) {
    c = SafeSanitize(c);
    float l = Luma(c);
    return c * rcp(1.0 + l);
}

float3 InvTonemap(float3 c) {
    c = max(c, 0.0);
    float l = min(Luma(c), 0.9999);
    return c * rcp(max(1.0 - l, 1e-4));
}

float3 RGBToYCoCg(float3 rgb) {
    float co = rgb.r - rgb.b;
    float tmp = rgb.b + co * 0.5;
    float cg = rgb.g - tmp;
    float y = tmp + cg * 0.5;
    return float3(y, co, cg);
}

float3 YCoCgToRGB(float3 ycocg) {
    float tmp = ycocg.x - ycocg.z * 0.5;
    float g = ycocg.z + tmp;
    float b = tmp - ycocg.y * 0.5;
    float r = b + ycocg.y;
    return max(float3(r, g, b), 0.0);
}

int2 ClampRenderCoord(int2 p, int2 base_off) {
    int2 c = clamp(p, int2(0, 0), int2(int(render_w) - 1, int(render_h) - 1));
    return c + base_off;
}

float3 LoadRenderColor(int2 p) {
    int2 c = ClampRenderCoord(p, int2(color_base_x, color_base_y));
    float3 col = ColorTex.Load(int3(c, 0)).rgb;
    return SafeSanitize(col);
}

float4 SampleHistoryCatmullRom(float2 uv, float2 tex_size) {
    float2 sample_pos = uv * tex_size;
    float2 tc = floor(sample_pos - 0.5) + 0.5;
    float2 f = sample_pos - tc;
    float2 f2 = f * f;
    float2 f3 = f2 * f;

    float2 w0 = f2 - 0.5 * (f3 + f);
    float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    float2 w3 = 0.5 * (f3 - f2);
    float2 w2 = 1.0 - w0 - w1 - w3;

    float2 w12 = w1 + w2;
    float2 tc0 = (tc - 1.0) / tex_size;
    float2 tc3 = (tc + 2.0) / tex_size;
    float2 tc12 = (tc + (w2 / max(w12, 1e-5))) / tex_size;

    float2 min_uv = 0.5 / tex_size;
    float2 max_uv = 1.0 - min_uv;

    float4 s10 = PrevHistory.SampleLevel(LinearClamp, clamp(float2(tc12.x, tc0.y), min_uv, max_uv), 0);
    float4 s01 = PrevHistory.SampleLevel(LinearClamp, clamp(float2(tc0.x, tc12.y), min_uv, max_uv), 0);
    float4 s11 = PrevHistory.SampleLevel(LinearClamp, clamp(float2(tc12.x, tc12.y), min_uv, max_uv), 0);
    float4 s21 = PrevHistory.SampleLevel(LinearClamp, clamp(float2(tc3.x, tc12.y), min_uv, max_uv), 0);
    float4 s12 = PrevHistory.SampleLevel(LinearClamp, clamp(float2(tc12.x, tc3.y), min_uv, max_uv), 0);

    float c10 = w12.x * w0.y;
    float c01 = w0.x * w12.y;
    float c11 = w12.x * w12.y;
    float c21 = w3.x * w12.y;
    float c12 = w12.x * w3.y;

    float norm = rcp(max(c10 + c01 + c11 + c21 + c12, 1e-5));
    float4 res = (s10 * c10 + s01 * c01 + s11 * c11 + s21 * c21 + s12 * c12) * norm;
    res.rgb = max(res.rgb, 0.0);
    return res;
}

float3 ClipYCoCgAABB(float3 min_box, float3 max_box, float3 center, float3 hist) {
    float3 dir = hist - center;
    float3 ext = max((max_box - min_box) * 0.5, 1e-5);
    float3 t_vec = abs(dir) / ext;
    float max_t = max(t_vec.x, max(t_vec.y, t_vec.z));
    if (max_t > 1.0)
        return center + dir / max_t;
    return hist;
}

[numthreads(8, 8, 1)]
void CSMain(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= out_w || gid.y >= out_h)
        return;

    float2 out_size = float2(out_w, out_h);
    float2 render_size = float2(render_w, render_h);
    float2 out_pos = float2(gid.xy) + 0.5;
    float2 scale_ratio = render_size / out_size;
    float2 render_pos = out_pos * scale_ratio;

    float exposure_val = pre_exposure * exposure_scale;
    if ((flags & F_HAS_EXPOSURE) != 0u) {
        float tex_exp = ExposureTex.Load(int3(0, 0, 0)).r;
        if (!isnan(tex_exp) && !isinf(tex_exp) && tex_exp > 1e-4 && tex_exp < 10000.0)
            exposure_val *= tex_exp;
    }
    exposure_val = clamp(exposure_val, 1e-4, 10000.0);
    float inv_exposure = rcp(exposure_val);

    // 1. Sub-pixel jittered sample reconstruction + 3x3 YCoCg variance envelope
    float2 jitter = float2(jitter_x, jitter_y);
    float2 sample_center = render_pos + jitter;
    int2 base_render = int2(floor(render_pos));

    float3 sum_tm = 0.0;
    float sum_w = 0.0;
    float3 m1 = 0.0;
    float3 m2 = 0.0;
    float3 box_min = float3(1e9, 1e9, 1e9);
    float3 box_max = float3(-1e9, -1e9, -1e9);

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 p = base_render + int2(dx, dy);
            float3 col = LoadRenderColor(p) * exposure_val;
            float3 tm = Tonemap(col);
            float3 ycc = RGBToYCoCg(tm);

            m1 += ycc;
            m2 += ycc * ycc;
            box_min = min(box_min, ycc);
            box_max = max(box_max, ycc);

            // Sub-pixel distance from unjittered pixel coordinate to texel center
            float2 texel_pos = float2(p) + 0.5;
            float2 d = texel_pos - sample_center;
            float dist2 = dot(d, d);
            // Sharp Blackman-Harris / Gaussian kernel scaled for upsampling
            float w = exp(-2.25 * dist2);
            // Karis anti-flicker weight
            w *= rcp(1.0 + Luma(tm));
            sum_tm += tm * w;
            sum_w += w;
        }
    }

    float3 curr_tm = sum_tm * rcp(max(sum_w, 1e-6));
    float3 mean_ycc = m1 * (1.0 / 9.0);
    float3 var_ycc = max(m2 * (1.0 / 9.0) - mean_ycc * mean_ycc, 0.0);
    float3 sigma_ycc = sqrt(var_ycc);

    // 2. Dilated Closest-Depth Motion Vector Lookup
    int2 mv_offset = int2(0, 0);
    if ((flags & F_HAS_DEPTH) != 0u) {
        bool inverted = (flags & F_DEPTH_INVERTED) != 0u;
        float best_depth = inverted ? -1e9 : 1e9;
        [unroll]
        for (int ky = -1; ky <= 1; ++ky) {
            [unroll]
            for (int kx = -1; kx <= 1; ++kx) {
                int2 dp = ClampRenderCoord(base_render + int2(kx, ky), int2(depth_base_x, depth_base_y));
                float d = DepthTex.Load(int3(dp, 0)).r;
                if (inverted ? (d > best_depth) : (d < best_depth)) {
                    best_depth = d;
                    mv_offset = int2(kx, ky);
                }
            }
        }
    }

    float2 mv_out = float2(0.0, 0.0);
    if ((flags & F_HAS_MOTION) != 0u) {
        float2 mv_raw;
        if ((flags & F_MV_LOW_RES) != 0u) {
            int2 mp = ClampRenderCoord(base_render + mv_offset, int2(motion_base_x, motion_base_y));
            mv_raw = MotionTex.Load(int3(mp, 0)).xy;
            mv_out = mv_raw * float2(motion_scale_x, motion_scale_y) / scale_ratio;
        } else {
            int2 mp_out = clamp(int2(gid.xy) + mv_offset, int2(0, 0), int2(int(out_w) - 1, int(out_h) - 1))
                          + int2(motion_base_x, motion_base_y);
            mv_raw = MotionTex.Load(int3(mp_out, 0)).xy;
            mv_out = mv_raw * float2(motion_scale_x, motion_scale_y);
        }
        if ((flags & F_MV_JITTERED) != 0u) {
            float2 jitter_delta = (float2(jitter_x, jitter_y) - float2(prev_jitter_x, prev_jitter_y)) / scale_ratio;
            mv_out -= jitter_delta;
        }
    }

    // 3. History reprojection & YCoCg variance clipping
    float2 prev_pos = out_pos + mv_out;
    float2 prev_uv = prev_pos / out_size;
    bool in_bounds = all(prev_uv >= 0.0) && all(prev_uv <= 1.0);

    float3 result_tm = curr_tm;
    float history_confidence = 0.0;

    if ((flags & F_RESET) == 0u && in_bounds) {
        float4 hist_sample = SampleHistoryCatmullRom(prev_uv, out_size);
        float3 hist_tm = Tonemap(hist_sample.rgb * exposure_val);
        float3 hist_ycc = RGBToYCoCg(hist_tm);

        float reactive = 0.0;
        if ((flags & F_HAS_REACTIVE) != 0u) {
            int2 rp = ClampRenderCoord(base_render, int2(0, 0));
            reactive = saturate(ReactiveTex.Load(int3(rp, 0)).r);
        }
        if ((flags & F_HAS_TRANSPARENCY) != 0u) {
            int2 tp = ClampRenderCoord(base_render, int2(0, 0));
            reactive = max(reactive, saturate(TransparencyTex.Load(int3(tp, 0)).a));
        }

        // Tighten clipping envelope with velocity & reactivity to prevent ghosting
        float vel_len = length(mv_out);
        float gamma = lerp(1.35, 0.75, saturate(vel_len * 0.05 + reactive));
        float3 clip_min = max(box_min, mean_ycc - sigma_ycc * gamma);
        float3 clip_max = min(box_max, mean_ycc + sigma_ycc * gamma);

        float3 clipped_ycc = ClipYCoCgAABB(clip_min, clip_max, mean_ycc, hist_ycc);
        float3 clipped_tm = YCoCgToRGB(clipped_ycc);

        // Adaptive temporal convergence factor
        float blend_curr = lerp(0.08, 0.65, reactive);
        // Slightly faster convergence during fast sub-pixel disocclusion
        float luma_diff = abs(Luma(curr_tm) - Luma(clipped_tm));
        blend_curr = saturate(blend_curr + saturate(luma_diff * 2.0) * 0.15);

        result_tm = lerp(clipped_tm, curr_tm, blend_curr);
        history_confidence = saturate(hist_sample.a * 0.9 + (1.0 - blend_curr));
    }

    float3 final_linear = SafeSanitize(InvTonemap(result_tm) * inv_exposure);

    // Store unsharpened temporal color into next history ping-pong buffer
    NextHistory[gid.xy] = float4(final_linear, max(history_confidence, 0.1));

    // 4. Optional contrast-adaptive sharpening (output only, never fed back into history)
    float3 out_col = final_linear;
    if ((flags & F_SHARPEN) != 0u && sharpness > 0.0) {
        float3 n_up = Tonemap(LoadRenderColor(base_render + int2(0, -1)) * exposure_val);
        float3 n_dn = Tonemap(LoadRenderColor(base_render + int2(0, 1)) * exposure_val);
        float3 n_lt = Tonemap(LoadRenderColor(base_render + int2(-1, 0)) * exposure_val);
        float3 n_rt = Tonemap(LoadRenderColor(base_render + int2(1, 0)) * exposure_val);
        float3 avg_n = 0.25 * (n_up + n_dn + n_lt + n_rt);
        float3 edge = result_tm - avg_n;
        float max_edge = max(abs(edge.r), max(abs(edge.g), abs(edge.b)));
        float damp = saturate(1.0 - max_edge * 3.0);
        float3 sharp_tm = saturate(result_tm + edge * (sharpness * 0.85 * damp));
        out_col = SafeSanitize(InvTonemap(sharp_tm) * inv_exposure);
    }

    uint2 out_coord = gid.xy + uint2(output_base_x, output_base_y);
    OutputTex[out_coord] = float4(out_col, 1.0);
}
)";

}  // namespace

struct AnrSrUpscaler::Impl {
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;
    compute::DescriptorRing ring;
    ComPtr<ID3D12Resource> history[2];
    D3D12_RESOURCE_STATES history_states[2] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    uint32_t history_idx = 0;
    bool has_history = false;
    uint32_t width = 0, height = 0;
    uint32_t render_w = 0, render_h = 0;
    float jitter_prev[2] = {0.0f, 0.0f};
};

AnrSrUpscaler::AnrSrUpscaler() = default;
AnrSrUpscaler::~AnrSrUpscaler() {
    Release();
}

bool AnrSrUpscaler::Create(ID3D12Device* device, uint32_t render_width, uint32_t render_height,
                           uint32_t output_width, uint32_t output_height, const SrCall&,
                           std::string& error) {
    if (!device || !render_width || !render_height || !output_width || !output_height) {
        error = "invalid device or resolution for ANR SR";
        return false;
    }

    Release();

    device_ = device;
    render_width_ = render_width;
    render_height_ = render_height;
    output_width_ = output_width;
    output_height_ = output_height;

    impl_ = std::make_unique<Impl>();
    impl_->device = device;
    impl_->width = output_width;
    impl_->height = output_height;
    impl_->render_w = render_width;
    impl_->render_h = render_height;
    impl_->has_history = false;

    if (!compute::CreateComputeRootSignature(device, 22, 7, 2, impl_->root_sig, error))
        return false;

    if (!compute::CompileComputePipeline(device, impl_->root_sig.Get(), kSrShaderHlsl, sizeof(kSrShaderHlsl) - 1,
                                         "CSMain", "anr_sr_upscaler.hlsl", impl_->pso, error))
        return false;

    if (!impl_->ring.Init(device, 9, 128, error))
        return false;

    for (int i = 0; i < 2; ++i) {
        if (!compute::CreateTexture2D(device, output_width, output_height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                      impl_->history[i], error)) {
            error = "ANR SR history[" + std::to_string(i) + "]: " + error;
            return false;
        }
        impl_->history_states[i] = D3D12_RESOURCE_STATE_COMMON;
    }

    return true;
}

bool AnrSrUpscaler::Dispatch(ID3D12GraphicsCommandList* list, const UpscaleTextures& textures,
                             const SrCall& call, std::string& error) {
    if (!impl_ || !device_) {
        error = "ANR SR upscaler not initialized";
        return false;
    }
    if (!list || !textures.color || !textures.output) {
        error = "missing required command list, color, or output textures for ANR SR";
        return false;
    }

    const bool reset = call.reset || !impl_->has_history;
    const uint32_t prev_idx = impl_->history_idx;
    const uint32_t next_idx = impl_->history_idx ^ 1u;
    ID3D12Resource* prev_history = impl_->history[prev_idx].Get();
    ID3D12Resource* next_history = impl_->history[next_idx].Get();

    compute::BarrierBatch<8> barriers;
    if (impl_->history_states[prev_idx] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        barriers.Transition(prev_history, impl_->history_states[prev_idx],
                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        impl_->history_states[prev_idx] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (impl_->history_states[next_idx] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        barriers.Transition(next_history, impl_->history_states[next_idx],
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        impl_->history_states[next_idx] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    barriers.Flush(list);

    const auto alloc = impl_->ring.NextFrame();
    compute::DescriptorRing::SetSrv2D(device_, alloc, 0, textures.color);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 1, textures.depth);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 2, textures.motion);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 3, prev_history);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 4, textures.exposure);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 5, textures.reactive);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 6, textures.transparency);

    compute::DescriptorRing::SetUav2D(device_, alloc, 0, 7, textures.output);
    compute::DescriptorRing::SetUav2D(device_, alloc, 1, 7, next_history);

    const D3D12_RESOURCE_DESC src_desc = textures.color->GetDesc();
    const D3D12_RESOURCE_DESC dst_desc = textures.output->GetDesc();

    SrConstants c = {};
    c.color_base_x = (std::min)(call.color_base[0], static_cast<uint32_t>(src_desc.Width > 0 ? src_desc.Width - 1 : 0));
    c.color_base_y = (std::min)(call.color_base[1], static_cast<uint32_t>(src_desc.Height > 0 ? src_desc.Height - 1 : 0));
    c.render_w = call.render_size[0] > 0 ? call.render_size[0] : render_width_;
    c.render_h = call.render_size[1] > 0 ? call.render_size[1] : render_height_;
    c.render_w = (std::max)(1u, (std::min)(c.render_w, static_cast<uint32_t>(src_desc.Width) - c.color_base_x));
    c.render_h = (std::max)(1u, (std::min)(c.render_h, static_cast<uint32_t>(src_desc.Height) - c.color_base_y));

    c.output_base_x = (std::min)(call.output_base[0], static_cast<uint32_t>(dst_desc.Width > 0 ? dst_desc.Width - 1 : 0));
    c.output_base_y = (std::min)(call.output_base[1], static_cast<uint32_t>(dst_desc.Height > 0 ? dst_desc.Height - 1 : 0));
    c.out_w = call.output_size[0] > 0 ? call.output_size[0] : output_width_;
    c.out_h = call.output_size[1] > 0 ? call.output_size[1] : output_height_;
    c.out_w = (std::max)(1u, (std::min)({c.out_w, output_width_, static_cast<uint32_t>(dst_desc.Width) - c.output_base_x}));
    c.out_h = (std::max)(1u, (std::min)({c.out_h, output_height_, static_cast<uint32_t>(dst_desc.Height) - c.output_base_y}));

    c.depth_base_x = call.depth_base[0];
    c.depth_base_y = call.depth_base[1];
    c.motion_base_x = call.motion_base[0];
    c.motion_base_y = call.motion_base[1];
    c.jitter_x = call.jitter[0];
    c.jitter_y = call.jitter[1];
    c.prev_jitter_x = impl_->jitter_prev[0];
    c.prev_jitter_y = impl_->jitter_prev[1];
    c.motion_scale_x = call.motion_scale[0];
    c.motion_scale_y = call.motion_scale[1];
    c.pre_exposure = call.pre_exposure > 0.0f ? call.pre_exposure : 1.0f;
    c.exposure_scale = call.exposure_scale > 0.0f ? call.exposure_scale : 1.0f;
    c.sharpness = call.sharpness;
    c.flags = (reset ? FLAG_RESET : 0u) |
              (call.depth_inverted ? FLAG_DEPTH_INVERTED : 0u) |
              (call.motion_low_res ? FLAG_MV_LOW_RES : 0u) |
              (call.motion_jittered ? FLAG_MV_JITTERED : 0u) |
              (textures.reactive ? FLAG_HAS_REACTIVE : 0u) |
              (textures.exposure ? FLAG_HAS_EXPOSURE : 0u) |
              (textures.transparency ? FLAG_HAS_TRANSPARENCY : 0u) |
              (call.hdr ? FLAG_HDR : 0u) |
              (call.sharpness > 0.0f ? FLAG_SHARPEN : 0u) |
              (textures.depth ? FLAG_HAS_DEPTH : 0u) |
              (textures.motion ? FLAG_HAS_MOTION : 0u);

    ID3D12DescriptorHeap* heaps[] = {impl_->ring.heap()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(impl_->root_sig.Get());
    list->SetPipelineState(impl_->pso.Get());
    list->SetComputeRoot32BitConstants(0, 22, &c, 0);
    list->SetComputeRootDescriptorTable(1, alloc.gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = {alloc.gpu.ptr + static_cast<UINT64>(7) * alloc.increment};
    list->SetComputeRootDescriptorTable(2, uav_gpu);

    const UINT gx = (c.out_w + 7u) / 8u;
    const UINT gy = (c.out_h + 7u) / 8u;
    list->Dispatch(gx, gy, 1);

    barriers.Uav(textures.output);
    barriers.Uav(next_history);
    barriers.Flush(list);

    impl_->history_idx = next_idx;
    impl_->has_history = true;
    impl_->jitter_prev[0] = call.jitter[0];
    impl_->jitter_prev[1] = call.jitter[1];

    return true;
}

void AnrSrUpscaler::Release() {
    if (impl_) {
        impl_->history[0].Reset();
        impl_->history[1].Reset();
        impl_->ring.Reset();
        impl_->pso.Reset();
        impl_->root_sig.Reset();
        impl_.reset();
    }
    device_ = nullptr;
}

}  // namespace record
