// Native Apex Neural Rendering Ray Reconstruction & Denoising Engine (ANR RR).
// Executes a D3D12 compute shader implementing SVGF-inspired guided ray reconstruction:
//   - Irradiance demodulation (diffuse + specular albedo separation preserving fine textures)
//   - Joint bilateral G-buffer edge-stopping filter (depth, normals, roughness, luminance variance)
//   - Specular virtual parallax & surface motion temporal reprojection with YCoCg anti-ghosting
//   - Ping-pong moments (1st & 2nd luminance moments) variance tracking & albedo remodulation

#include "record/anr_rr_denoiser.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "record/anr_compute.h"

using Microsoft::WRL::ComPtr;

namespace record {

namespace {

constexpr uint32_t RRF_RESET = 1u << 0;
constexpr uint32_t RRF_DEPTH_INVERTED = 1u << 1;
constexpr uint32_t RRF_MV_LOW_RES = 1u << 2;
constexpr uint32_t RRF_HAS_DEPTH = 1u << 3;
constexpr uint32_t RRF_HAS_MOTION = 1u << 4;
constexpr uint32_t RRF_HAS_DIFFUSE = 1u << 5;
constexpr uint32_t RRF_HAS_SPECULAR = 1u << 6;
constexpr uint32_t RRF_HAS_NORMALS = 1u << 7;
constexpr uint32_t RRF_NORMALS_PACKED = 1u << 8;
constexpr uint32_t RRF_HAS_ROUGHNESS = 1u << 9;
constexpr uint32_t RRF_ROUGHNESS_IN_NORMALS = 1u << 10;
constexpr uint32_t RRF_HAS_SPEC_MV = 1u << 11;
constexpr uint32_t RRF_HAS_HIT_DIST = 1u << 12;
constexpr uint32_t RRF_HAS_TRANSPARENCY = 1u << 13;
constexpr uint32_t RRF_HDR = 1u << 14;

struct RrConstants {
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
    float motion_scale_x;
    float motion_scale_y;
    float pre_exposure;
    float sharpness;
    uint32_t flags;
};
static_assert(sizeof(RrConstants) == 19 * 4);

bool IsUnormFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R8G8_UNORM:
    case DXGI_FORMAT_R16G16_UNORM:
        return true;
    default:
        return false;
    }
}

const char kRrShaderHlsl[] = R"(
cbuffer RrParams : register(b0) {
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
    float motion_scale_x;
    float motion_scale_y;
    float pre_exposure;
    float sharpness;
    uint flags;
};

Texture2D<float4> ColorTex : register(t0);
Texture2D<float4> DepthTex : register(t1);
Texture2D<float4> MotionTex : register(t2);
Texture2D<float4> DiffuseAlbedoTex : register(t3);
Texture2D<float4> SpecularAlbedoTex : register(t4);
Texture2D<float4> NormalsTex : register(t5);
Texture2D<float4> RoughnessTex : register(t6);
Texture2D<float4> SpecHitDistTex : register(t7);
Texture2D<float4> SpecMotionTex : register(t8);
Texture2D<float4> TransparencyTex : register(t9);
Texture2D<float4> PrevIrradiance : register(t10);
Texture2D<float4> PrevMoments : register(t11);

RWTexture2D<float4> OutputTex : register(u0);
RWTexture2D<float4> NextIrradiance : register(u1);
RWTexture2D<float4> NextMoments : register(u2);

SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

static const uint RRF_RESET = 1u << 0;
static const uint RRF_DEPTH_INVERTED = 1u << 1;
static const uint RRF_MV_LOW_RES = 1u << 2;
static const uint RRF_HAS_DEPTH = 1u << 3;
static const uint RRF_HAS_MOTION = 1u << 4;
static const uint RRF_HAS_DIFFUSE = 1u << 5;
static const uint RRF_HAS_SPECULAR = 1u << 6;
static const uint RRF_HAS_NORMALS = 1u << 7;
static const uint RRF_NORMALS_PACKED = 1u << 8;
static const uint RRF_HAS_ROUGHNESS = 1u << 9;
static const uint RRF_ROUGHNESS_IN_NORMALS = 1u << 10;
static const uint RRF_HAS_SPEC_MV = 1u << 11;
static const uint RRF_HAS_HIT_DIST = 1u << 12;
static const uint RRF_HAS_TRANSPARENCY = 1u << 13;

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 SafeSanitize(float3 c) {
    return clamp(isnan(c) || isinf(c) ? float3(0.0, 0.0, 0.0) : c, float3(0.0, 0.0, 0.0), float3(65000.0, 65000.0, 65000.0));
}

float3 Tonemap(float3 c) {
    c = SafeSanitize(c);
    return c * rcp(1.0 + Luma(c));
}

float3 InvTonemap(float3 c) {
    c = max(c, 0.0);
    return c * rcp(max(1.0 - min(Luma(c), 0.9999), 1e-4));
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
    return clamp(p, int2(0, 0), int2(int(render_w) - 1, int(render_h) - 1)) + base_off;
}

float3 LoadAlbedo(int2 p) {
    if ((flags & (RRF_HAS_DIFFUSE | RRF_HAS_SPECULAR)) == 0u)
        return float3(1.0, 1.0, 1.0);
    float3 alb = float3(0.0, 0.0, 0.0);
    int2 c = ClampRenderCoord(p, int2(0, 0));
    if ((flags & RRF_HAS_DIFFUSE) != 0u)
        alb += max(DiffuseAlbedoTex.Load(int3(c, 0)).rgb, 0.0);
    if ((flags & RRF_HAS_SPECULAR) != 0u)
        alb += max(SpecularAlbedoTex.Load(int3(c, 0)).rgb, 0.0);
    return max(SafeSanitize(alb), 0.03);
}

float3 SampleAlbedoUpsampled(float2 render_pos) {
    if ((flags & (RRF_HAS_DIFFUSE | RRF_HAS_SPECULAR)) == 0u)
        return float3(1.0, 1.0, 1.0);
    float3 alb = float3(0.0, 0.0, 0.0);
    float2 clamped = clamp(render_pos, float2(0.5, 0.5), float2(render_w, render_h) - 0.5);
    if ((flags & RRF_HAS_DIFFUSE) != 0u) {
        uint tw = 1, th = 1;
        DiffuseAlbedoTex.GetDimensions(tw, th);
        alb += max(DiffuseAlbedoTex.SampleLevel(LinearClamp, clamped / max(float2(tw, th), 1.0), 0).rgb, 0.0);
    }
    if ((flags & RRF_HAS_SPECULAR) != 0u) {
        uint tw = 1, th = 1;
        SpecularAlbedoTex.GetDimensions(tw, th);
        alb += max(SpecularAlbedoTex.SampleLevel(LinearClamp, clamped / max(float2(tw, th), 1.0), 0).rgb, 0.0);
    }
    return max(SafeSanitize(alb), 0.03);
}

float3 LoadNormal(int2 p, out float norm_w) {
    norm_w = 0.5;
    if ((flags & RRF_HAS_NORMALS) == 0u)
        return float3(0.0, 0.0, 1.0);
    int2 c = ClampRenderCoord(p, int2(0, 0));
    float4 n4 = NormalsTex.Load(int3(c, 0));
    norm_w = saturate(n4.w);
    float3 n = n4.xyz;
    if ((flags & RRF_NORMALS_PACKED) != 0u)
        n = n * 2.0 - 1.0;
    float len2 = dot(n, n);
    return len2 > 1e-6 ? n * rsqrt(len2) : float3(0.0, 0.0, 1.0);
}

float LoadRoughness(int2 p, float norm_w) {
    if ((flags & RRF_ROUGHNESS_IN_NORMALS) != 0u)
        return norm_w;
    if ((flags & RRF_HAS_ROUGHNESS) != 0u) {
        int2 c = ClampRenderCoord(p, int2(0, 0));
        return saturate(RoughnessTex.Load(int3(c, 0)).r);
    }
    return 0.5;
}

float LoadDepth(int2 p) {
    if ((flags & RRF_HAS_DEPTH) == 0u)
        return 0.5;
    int2 c = ClampRenderCoord(p, int2(depth_base_x, depth_base_y));
    return DepthTex.Load(int3(c, 0)).r;
}

float3 LoadDemodIrradiance(int2 p, out float3 out_albedo) {
    int2 c = ClampRenderCoord(p, int2(color_base_x, color_base_y));
    float3 noisy = SafeSanitize(ColorTex.Load(int3(c, 0)).rgb);
    out_albedo = LoadAlbedo(p);
    return SafeSanitize(noisy * rcp(out_albedo));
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
    int2 center_p = int2(floor(render_pos));

    float exp_val = clamp(pre_exposure, 1e-4, 10000.0);
    float inv_exp = rcp(exp_val);

    // Center G-Buffer guides
    float3 albedo_c;
    float3 irr_c = LoadDemodIrradiance(center_p, albedo_c);
    float luma_c = Luma(Tonemap(irr_c * exp_val));
    float z_c = LoadDepth(center_p);
    float nw_c = 0.5;
    float3 n_c = LoadNormal(center_p, nw_c);
    float r_c = LoadRoughness(center_p, nw_c);

    // 1. Joint Bilateral G-buffer Guided Spatial Reconstruction (5x5 edge-stopping kernel)
    float normal_pow = lerp(64.0, 8.0, r_c);
    float sigma_z = max(abs(z_c) * 0.08, 1e-3);
    float sigma_l = lerp(0.15, 0.45, r_c);

    float3 sum_irr = 0.0;
    float sum_w = 0.0;
    float3 ycc_m1 = 0.0;
    float3 ycc_m2 = 0.0;
    float3 box_min = float3(1e9, 1e9, 1e9);
    float3 box_max = float3(-1e9, -1e9, -1e9);
    float count_3x3 = 0.0;

    [unroll]
    for (int ky = -2; ky <= 2; ++ky) {
        [unroll]
        for (int kx = -2; kx <= 2; ++kx) {
            int2 np = center_p + int2(kx, ky);
            float3 unused_alb;
            float3 irr_n = LoadDemodIrradiance(np, unused_alb);
            float3 tm_n = Tonemap(irr_n * exp_val);
            float l_n = Luma(tm_n);

            if (abs(kx) <= 1 && abs(ky) <= 1) {
                float3 ycc = RGBToYCoCg(tm_n);
                ycc_m1 += ycc;
                ycc_m2 += ycc * ycc;
                box_min = min(box_min, ycc);
                box_max = max(box_max, ycc);
                count_3x3 += 1.0;
            }

            float w_spatial = exp(-0.18 * float(kx * kx + ky * ky));
            float w_z = 1.0;
            if ((flags & RRF_HAS_DEPTH) != 0u) {
                float z_n = LoadDepth(np);
                w_z = exp(-abs(z_c - z_n) / sigma_z);
            }
            float w_n = 1.0;
            float nw_n = 0.5;
            if ((flags & RRF_HAS_NORMALS) != 0u) {
                float3 n_n = LoadNormal(np, nw_n);
                w_n = pow(max(dot(n_c, n_n), 0.0), normal_pow);
            }
            float w_r = 1.0;
            if ((flags & (RRF_HAS_ROUGHNESS | RRF_ROUGHNESS_IN_NORMALS)) != 0u) {
                float r_n = LoadRoughness(np, nw_n);
                w_r = exp(-abs(r_c - r_n) * 10.0);
            }
            float w_l = exp(-abs(luma_c - l_n) / sigma_l);
            float w = w_spatial * w_z * w_n * w_r * w_l;

            sum_irr += tm_n * w;
            sum_w += w;
        }
    }

    float3 filtered_tm = sum_w > 1e-5 ? (sum_irr / sum_w) : Tonemap(irr_c * exp_val);
    float3 mean_ycc = ycc_m1 / max(count_3x3, 1.0);
    float3 sigma_ycc = sqrt(max(ycc_m2 / max(count_3x3, 1.0) - mean_ycc * mean_ycc, 0.0));

    // 2. Specular Virtual Parallax & Surface Motion Reprojection
    int2 mv_offset = int2(0, 0);
    if ((flags & RRF_HAS_DEPTH) != 0u) {
        bool inverted = (flags & RRF_DEPTH_INVERTED) != 0u;
        float best_z = inverted ? -1e9 : 1e9;
        [unroll]
        for (int ky = -1; ky <= 1; ++ky) {
            [unroll]
            for (int kx = -1; kx <= 1; ++kx) {
                float zd = LoadDepth(center_p + int2(kx, ky));
                if (inverted ? (zd > best_z) : (zd < best_z)) {
                    best_z = zd;
                    mv_offset = int2(kx, ky);
                }
            }
        }
    }

    float2 mv_out = float2(0.0, 0.0);
    if ((flags & RRF_HAS_MOTION) != 0u) {
        int2 mp = (flags & RRF_MV_LOW_RES) != 0u
            ? ClampRenderCoord(center_p + mv_offset, int2(motion_base_x, motion_base_y))
            : clamp(int2(gid.xy) + mv_offset, int2(0, 0), int2(int(out_w) - 1, int(out_h) - 1)) + int2(motion_base_x, motion_base_y);
        float2 mv_raw = MotionTex.Load(int3(mp, 0)).xy;
        mv_out = mv_raw * float2(motion_scale_x, motion_scale_y);
        if ((flags & RRF_MV_LOW_RES) != 0u)
            mv_out /= scale_ratio;

        if ((flags & RRF_HAS_SPEC_MV) != 0u) {
            int2 smp = ClampRenderCoord(center_p, int2(0, 0));
            float2 spec_mv = SpecMotionTex.Load(int3(smp, 0)).xy * float2(motion_scale_x, motion_scale_y);
            if ((flags & RRF_MV_LOW_RES) != 0u)
                spec_mv /= scale_ratio;
            // Weight toward virtual specular reflection velocity on smooth surfaces
            float spec_weight = saturate((1.0 - r_c * 1.4) * 0.85);
            if ((flags & RRF_HAS_HIT_DIST) != 0u) {
                float hit_d = SpecHitDistTex.Load(int3(smp, 0)).r;
                if (hit_d > 0.01)
                    spec_weight = max(spec_weight, saturate(1.0 - r_c));
            }
            mv_out = lerp(mv_out, spec_mv, spec_weight);
        }
    }

    // 3. Temporal Irradiance & Variance Moments Accumulation
    float2 prev_pos = out_pos + mv_out;
    float2 prev_uv = prev_pos / out_size;
    bool in_bounds = all(prev_uv >= 0.0) && all(prev_uv <= 1.0);

    float3 final_irr_tm = filtered_tm;
    float hist_len = 1.0;
    float filtered_luma = Luma(filtered_tm);
    float m1 = filtered_luma;
    float m2 = filtered_luma * filtered_luma;

    if ((flags & RRF_RESET) == 0u && in_bounds) {
        float2 clamped_uv = clamp(prev_uv, 0.5 / out_size, 1.0 - 0.5 / out_size);
        float4 prev_irr_sample = PrevIrradiance.SampleLevel(LinearClamp, clamped_uv, 0);
        float2 prev_mom_sample = PrevMoments.SampleLevel(LinearClamp, clamped_uv, 0).xy;

        float3 prev_tm = Tonemap(prev_irr_sample.rgb * exp_val);
        float3 prev_ycc = RGBToYCoCg(prev_tm);

        // Variance bounding stops ray-traced shadow / GI ghosting cleanly
        float vel_len = length(mv_out);
        float gamma = lerp(1.5, 0.85, saturate(vel_len * 0.04));
        float3 cmin = max(box_min, mean_ycc - sigma_ycc * gamma);
        float3 cmax = min(box_max, mean_ycc + sigma_ycc * gamma);
        float3 diff = prev_ycc - mean_ycc;
        float3 ext = max((cmax - cmin) * 0.5, 1e-5);
        float3 ratio = abs(diff) / ext;
        float max_r = max(ratio.x, max(ratio.y, ratio.z));
        float3 clipped_tm = max_r > 1.0 ? YCoCgToRGB(mean_ycc + diff / max_r) : prev_tm;

        float prev_len = prev_irr_sample.a * 32.0;
        // Scale back confidence if large clamp correction was needed
        float disocc_penalty = saturate(max_r - 1.0) * 0.5;
        hist_len = clamp(prev_len * (1.0 - disocc_penalty) + 1.0, 1.0, 32.0);
        float alpha = max(1.0 / hist_len, 0.07);

        final_irr_tm = lerp(clipped_tm, filtered_tm, alpha);
        float out_luma = Luma(final_irr_tm);
        m1 = lerp(prev_mom_sample.x, out_luma, alpha);
        m2 = lerp(prev_mom_sample.y, out_luma * out_luma, alpha);
    }

    float3 clean_irr_linear = SafeSanitize(InvTonemap(final_irr_tm) * inv_exp);
    NextIrradiance[gid.xy] = float4(clean_irr_linear, saturate(hist_len / 32.0));
    NextMoments[gid.xy] = float4(m1, m2, max(0.0, m2 - m1 * m1), 1.0);

    // 4. Crisp High-Resolution Albedo Remodulation & Transparency Layer
    float3 albedo_up = SampleAlbedoUpsampled(render_pos);
    float3 final_color = clean_irr_linear * albedo_up;
    if ((flags & RRF_HAS_TRANSPARENCY) != 0u) {
        int2 tp = ClampRenderCoord(center_p, int2(0, 0));
        float4 trans = TransparencyTex.Load(int3(tp, 0));
        float ta = saturate(trans.a);
        final_color = SafeSanitize(lerp(final_color, max(trans.rgb, 0.0), ta));
    }

    uint2 out_coord = gid.xy + uint2(output_base_x, output_base_y);
    OutputTex[out_coord] = float4(SafeSanitize(final_color), 1.0);
}
)";

}  // namespace

struct AnrRrDenoiser::Impl {
    ID3D12Device* device = nullptr;
    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> pso;
    compute::DescriptorRing ring;
    ComPtr<ID3D12Resource> irradiance_history[2];
    ComPtr<ID3D12Resource> moments_history[2];
    D3D12_RESOURCE_STATES irr_states[2] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES mom_states[2] = {D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON};
    uint32_t history_idx = 0;
    bool has_history = false;
    uint32_t width = 0, height = 0;
    uint32_t render_w = 0, render_h = 0;
};

AnrRrDenoiser::AnrRrDenoiser() = default;
AnrRrDenoiser::~AnrRrDenoiser() {
    Release();
}

bool AnrRrDenoiser::Create(ID3D12Device* device, uint32_t render_width, uint32_t render_height,
                           uint32_t output_width, uint32_t output_height, const SrCall&,
                           std::string& error) {
    if (!device || !render_width || !render_height || !output_width || !output_height) {
        error = "invalid device or resolution for ANR RR";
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

    if (!compute::CreateComputeRootSignature(device, 19, 12, 3, impl_->root_sig, error))
        return false;

    if (!compute::CompileComputePipeline(device, impl_->root_sig.Get(), kRrShaderHlsl, sizeof(kRrShaderHlsl) - 1,
                                         "CSMain", "anr_rr_denoiser.hlsl", impl_->pso, error))
        return false;

    if (!impl_->ring.Init(device, 15, 128, error))
        return false;

    for (int i = 0; i < 2; ++i) {
        if (!compute::CreateTexture2D(device, output_width, output_height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                      impl_->irradiance_history[i], error)) {
            error = "ANR RR irradiance_history[" + std::to_string(i) + "]: " + error;
            return false;
        }
        impl_->irr_states[i] = D3D12_RESOURCE_STATE_COMMON;

        if (!compute::CreateTexture2D(device, output_width, output_height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                      D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                      impl_->moments_history[i], error)) {
            error = "ANR RR moments_history[" + std::to_string(i) + "]: " + error;
            return false;
        }
        impl_->mom_states[i] = D3D12_RESOURCE_STATE_COMMON;
    }

    return true;
}

bool AnrRrDenoiser::Dispatch(ID3D12GraphicsCommandList* list, const RrTextures& textures,
                             const SrCall& call, std::string& error) {
    if (!impl_ || !device_) {
        error = "ANR RR denoiser not initialized";
        return false;
    }
    if (!list || !textures.color || !textures.output) {
        error = "missing required command list, noisy color, or output textures for ANR RR";
        return false;
    }

    const bool reset = call.reset || !impl_->has_history;
    const uint32_t prev_idx = impl_->history_idx;
    const uint32_t next_idx = impl_->history_idx ^ 1u;

    ID3D12Resource* prev_irr = impl_->irradiance_history[prev_idx].Get();
    ID3D12Resource* next_irr = impl_->irradiance_history[next_idx].Get();
    ID3D12Resource* prev_mom = impl_->moments_history[prev_idx].Get();
    ID3D12Resource* next_mom = impl_->moments_history[next_idx].Get();

    compute::BarrierBatch<8> barriers;
    if (impl_->irr_states[prev_idx] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        barriers.Transition(prev_irr, impl_->irr_states[prev_idx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        impl_->irr_states[prev_idx] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (impl_->mom_states[prev_idx] != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
        barriers.Transition(prev_mom, impl_->mom_states[prev_idx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        impl_->mom_states[prev_idx] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (impl_->irr_states[next_idx] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        barriers.Transition(next_irr, impl_->irr_states[next_idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        impl_->irr_states[next_idx] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    if (impl_->mom_states[next_idx] != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
        barriers.Transition(next_mom, impl_->mom_states[next_idx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        impl_->mom_states[next_idx] = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }
    barriers.Flush(list);

    const auto alloc = impl_->ring.NextFrame();
    compute::DescriptorRing::SetSrv2D(device_, alloc, 0, textures.color);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 1, textures.depth);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 2, textures.motion);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 3, textures.diffuse_albedo);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 4, textures.specular_albedo);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 5, textures.normals);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 6, textures.roughness);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 7, textures.specular_hit_distance);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 8, textures.specular_motion);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 9, textures.transparency);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 10, prev_irr);
    compute::DescriptorRing::SetSrv2D(device_, alloc, 11, prev_mom);

    compute::DescriptorRing::SetUav2D(device_, alloc, 0, 12, textures.output);
    compute::DescriptorRing::SetUav2D(device_, alloc, 1, 12, next_irr);
    compute::DescriptorRing::SetUav2D(device_, alloc, 2, 12, next_mom);

    const D3D12_RESOURCE_DESC src_desc = textures.color->GetDesc();
    const D3D12_RESOURCE_DESC dst_desc = textures.output->GetDesc();

    RrConstants c = {};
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
    c.motion_scale_x = call.motion_scale[0];
    c.motion_scale_y = call.motion_scale[1];
    c.pre_exposure = call.pre_exposure > 0.0f ? call.pre_exposure : 1.0f;
    c.sharpness = call.sharpness;

    const bool normals_packed = textures.normals && IsUnormFormat(textures.normals->GetDesc().Format);
    const bool roughness_in_normals = (call.roughness_mode == 1u) || (!textures.roughness && textures.normals);

    c.flags = (reset ? RRF_RESET : 0u) |
              (call.depth_inverted ? RRF_DEPTH_INVERTED : 0u) |
              (call.motion_low_res ? RRF_MV_LOW_RES : 0u) |
              (textures.depth ? RRF_HAS_DEPTH : 0u) |
              (textures.motion ? RRF_HAS_MOTION : 0u) |
              (textures.diffuse_albedo ? RRF_HAS_DIFFUSE : 0u) |
              (textures.specular_albedo ? RRF_HAS_SPECULAR : 0u) |
              (textures.normals ? RRF_HAS_NORMALS : 0u) |
              (normals_packed ? RRF_NORMALS_PACKED : 0u) |
              (textures.roughness ? RRF_HAS_ROUGHNESS : 0u) |
              (roughness_in_normals ? RRF_ROUGHNESS_IN_NORMALS : 0u) |
              (textures.specular_motion ? RRF_HAS_SPEC_MV : 0u) |
              (textures.specular_hit_distance ? RRF_HAS_HIT_DIST : 0u) |
              (textures.transparency ? RRF_HAS_TRANSPARENCY : 0u) |
              (call.hdr ? RRF_HDR : 0u);

    ID3D12DescriptorHeap* heaps[] = {impl_->ring.heap()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(impl_->root_sig.Get());
    list->SetPipelineState(impl_->pso.Get());
    list->SetComputeRoot32BitConstants(0, 19, &c, 0);
    list->SetComputeRootDescriptorTable(1, alloc.gpu);
    D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = {alloc.gpu.ptr + static_cast<UINT64>(12) * alloc.increment};
    list->SetComputeRootDescriptorTable(2, uav_gpu);

    const UINT gx = (c.out_w + 7u) / 8u;
    const UINT gy = (c.out_h + 7u) / 8u;
    list->Dispatch(gx, gy, 1);

    barriers.Uav(textures.output);
    barriers.Uav(next_irr);
    barriers.Uav(next_mom);
    barriers.Flush(list);

    impl_->history_idx = next_idx;
    impl_->has_history = true;

    return true;
}

void AnrRrDenoiser::Release() {
    if (impl_) {
        impl_->irradiance_history[0].Reset();
        impl_->irradiance_history[1].Reset();
        impl_->moments_history[0].Reset();
        impl_->moments_history[1].Reset();
        impl_->ring.Reset();
        impl_->pso.Reset();
        impl_->root_sig.Reset();
        impl_.reset();
    }
    device_ = nullptr;
}

}  // namespace record
