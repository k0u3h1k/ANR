// Native Apex Neural Rendering Frame Generation (ANR FG) built-in D3D12 compute generator.
// Performs depth-dilated bidirectional motion-compensated frame interpolation, disocclusion rejection,
// and UI overlay preservation directly on D3D12 without external DLL dependencies.

#include "record/replay/anr_fg_generator.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "record/anr_compute.h"

using Microsoft::WRL::ComPtr;

namespace replay {

namespace {

constexpr uint32_t FGF_DEPTH_INVERTED = 1u << 0;
constexpr uint32_t FGF_HAS_HUDLESS = 1u << 1;
constexpr uint32_t FGF_HAS_UI = 1u << 2;
constexpr uint32_t FGF_HAS_UI_ALPHA = 1u << 3;
constexpr uint32_t FGF_HAS_DEPTH = 1u << 4;
constexpr uint32_t FGF_HAS_MOTION = 1u << 5;
constexpr uint32_t FGF_RESET = 1u << 6;

struct FgConstants {
    uint32_t width;
    uint32_t height;
    uint32_t mv_width;
    uint32_t mv_height;
    float t;
    float mv_scale_x;
    float mv_scale_y;
    uint32_t flags;
    uint32_t bb_rect[4];
    uint32_t mv_rect[4];
};
static_assert(sizeof(FgConstants) == 16 * 4);

const char kFgShaderHlsl[] = R"(
cbuffer FgParams : register(b0) {
    uint width;
    uint height;
    uint mv_width;
    uint mv_height;
    float t;
    float mv_scale_x;
    float mv_scale_y;
    uint flags;
    uint4 bb_rect;
    uint4 mv_rect;
};

Texture2D<float4> CurrColor : register(t0);
Texture2D<float4> PrevColor : register(t1);
Texture2D<float4> MotionTex : register(t2);
Texture2D<float4> DepthTex : register(t3);
Texture2D<float4> PrevDepthTex : register(t4);
Texture2D<float4> UiTex : register(t5);
Texture2D<float4> UiAlphaTex : register(t6);

RWTexture2D<float4> OutputTex : register(u0);
RWTexture2D<float4> OutPrevColor : register(u1);
RWTexture2D<float4> OutPrevDepth : register(u2);

SamplerState LinearClamp : register(s0);
SamplerState PointClamp : register(s1);

static const uint FGF_DEPTH_INVERTED = 1u << 0;
static const uint FGF_HAS_HUDLESS = 1u << 1;
static const uint FGF_HAS_UI = 1u << 2;
static const uint FGF_HAS_UI_ALPHA = 1u << 3;
static const uint FGF_HAS_DEPTH = 1u << 4;
static const uint FGF_HAS_MOTION = 1u << 5;

float Luma(float3 c) {
    return dot(c, float3(0.2126, 0.7152, 0.0722));
}

float3 SafeCol(float3 c) {
    return clamp(isnan(c) || isinf(c) ? float3(0.0, 0.0, 0.0) : c, float3(0.0, 0.0, 0.0), float3(65000.0, 65000.0, 65000.0));
}

float2 ClampOutUV(float2 pixel_pos) {
    float2 tex_size = float2(width, height);
    float2 off = float2(bb_rect.xy);
    float2 sub_size = (bb_rect.z > 0u && bb_rect.w > 0u) ? float2(bb_rect.zw) : tex_size;
    float2 local = clamp(pixel_pos, 0.5, sub_size - 0.5);
    uint tw = 1, th = 1;
    CurrColor.GetDimensions(tw, th);
    return (off + local) / max(float2(tw, th), 1.0);
}

float2 ClampPrevUV(float2 pixel_pos) {
    float2 tex_size = float2(width, height);
    return clamp(pixel_pos, 0.5, tex_size - 0.5) / tex_size;
}

float LoadDepthAt(Texture2D<float4> tex, int2 p_out) {
    if ((flags & FGF_HAS_DEPTH) == 0u)
        return 0.5;
    float2 scale = float2(mv_width, mv_height) / float2(width, height);
    int2 pm = clamp(int2(floor(float2(p_out) * scale)), int2(0, 0), int2(int(mv_width) - 1, int(mv_height) - 1));
    return tex.Load(int3(pm, 0)).r;
}

float2 LoadMvAt(int2 p_out) {
    if ((flags & FGF_HAS_MOTION) == 0u)
        return float2(0.0, 0.0);
    float2 scale = float2(mv_width, mv_height) / float2(width, height);
    int2 off = int2(mv_rect.xy);
    int2 sub = (mv_rect.z > 0u && mv_rect.w > 0u) ? int2(mv_rect.zw) : int2(mv_width, mv_height);
    int2 pm = clamp(int2(floor(float2(p_out) * scale)), int2(0, 0), sub - 1) + off;
    float2 raw = MotionTex.Load(int3(pm, 0)).xy;
    // Scale to output pixel displacement from curr (t=1) to prev (t=0)
    return raw * float2(mv_scale_x, mv_scale_y) / max(scale, 1e-4);
}

[numthreads(8, 8, 1)]
void CSCopyHistory(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= width || gid.y >= height)
        return;
    float2 uv = ClampOutUV(float2(gid.xy) + 0.5);
    float4 c = CurrColor.SampleLevel(LinearClamp, uv, 0);
    OutPrevColor[gid.xy] = float4(SafeCol(c.rgb), c.a);

    float d = 0.5;
    if ((flags & FGF_HAS_DEPTH) != 0u)
        d = LoadDepthAt(DepthTex, int2(gid.xy));
    OutPrevDepth[gid.xy] = float4(d, d, d, 1.0);
}

[numthreads(8, 8, 1)]
void CSInterpolate(uint3 gid : SV_DispatchThreadID) {
    if (gid.x >= width || gid.y >= height)
        return;

    float2 p = float2(gid.xy) + 0.5;
    bool inverted = (flags & FGF_DEPTH_INVERTED) != 0u;

    // 1. Find closest foreground motion vector around output pixel p (3x3 step dilation)
    float2 best_mv = LoadMvAt(int2(gid.xy));
    float best_z = LoadDepthAt(DepthTex, int2(gid.xy));
    [unroll]
    for (int ky = -1; ky <= 1; ++ky) {
        [unroll]
        for (int kx = -1; kx <= 1; ++kx) {
            if (kx == 0 && ky == 0)
                continue;
            int2 q = int2(gid.xy) + int2(kx * 2, ky * 2);
            float zq = LoadDepthAt(DepthTex, q);
            if (inverted ? (zq > best_z) : (zq < best_z)) {
                best_z = zq;
                best_mv = LoadMvAt(q);
            }
        }
    }

    // Refine candidate velocity at midpoint forward projection p - (1-t)*mv
    float2 probe_p = p - (1.0 - t) * best_mv;
    float2 probe_mv = LoadMvAt(int2(floor(probe_p)));
    if (length(probe_mv) > length(best_mv) * 0.5) {
        float2 mv_avg = (best_mv + probe_mv) * 0.5;
        if (abs(length(probe_mv) - length(best_mv)) < 8.0)
            best_mv = mv_avg;
    }

    // Limit extreme invalid velocities
    float mv_mag = length(best_mv);
    if (isnan(mv_mag) || isinf(mv_mag) || mv_mag > float(width))
        best_mv = float2(0.0, 0.0);

    // 2. Bidirectional motion-compensated frame lookup
    // Curr pixel position: p - (1 - t) * mv ; Prev pixel position: p + t * mv
    float2 pos_curr = p - (1.0 - t) * best_mv;
    float2 pos_prev = p + t * best_mv;

    float3 col_curr = SafeCol(CurrColor.SampleLevel(LinearClamp, ClampOutUV(pos_curr), 0).rgb);
    float3 col_prev = SafeCol(PrevColor.SampleLevel(LinearClamp, ClampPrevUV(pos_prev), 0).rgb);

    // 3. Disocclusion & depth-consistency weighting
    float z_curr = LoadDepthAt(DepthTex, int2(floor(pos_curr)));
    float z_prev = PrevDepthTex.SampleLevel(PointClamp, ClampPrevUV(pos_prev), 0).r;

    float z_diff = abs(z_curr - z_prev) / max(max(abs(z_curr), abs(z_prev)), 1e-4);
    float luma_diff = abs(Luma(col_curr) - Luma(col_prev)) / max(1.0 + max(Luma(col_curr), Luma(col_prev)), 1.0);

    // Smooth blend when consistent; bias toward closest-to-t frame when disoccluded
    float w_prev = 1.0 - t;
    float w_curr = t;

    if ((flags & FGF_HAS_DEPTH) != 0u && z_diff > 0.15) {
        // Choose background side at disocclusion boundary to avoid dragging foreground silhouette streaks
        bool curr_is_bg = inverted ? (z_curr < z_prev) : (z_curr > z_prev);
        w_curr = curr_is_bg ? 0.9 : 0.1;
        w_prev = 1.0 - w_curr;
    } else if (luma_diff > 0.35) {
        float edge_bias = t;
        w_curr = lerp(t, edge_bias > 0.5 ? 0.85 : 0.15, saturate((luma_diff - 0.35) * 2.0));
        w_prev = 1.0 - w_curr;
    }

    float3 scene = SafeCol(col_prev * w_prev + col_curr * w_curr);

    // 4. Preserve non-warped sharp HUD / UI layer over interpolated scene
    if ((flags & FGF_HAS_UI) != 0u) {
        uint uw = 1, uh = 1;
        UiTex.GetDimensions(uw, uh);
        float2 ui_uv = clamp(p, 0.5, float2(width, height) - 0.5) / max(float2(width, height), 1.0);
        float4 ui = UiTex.SampleLevel(PointClamp, ui_uv, 0);
        float alpha = ui.a;
        if ((flags & FGF_HAS_UI_ALPHA) != 0u) {
            alpha = UiAlphaTex.SampleLevel(PointClamp, ui_uv, 0).r;
        }
        alpha = saturate(alpha);
        if (alpha > 0.001)
            scene = lerp(scene, SafeCol(ui.rgb), alpha);
    }

    OutputTex[gid.xy] = float4(scene, 1.0);
}
)";

class AnrFgGenerator final : public FgGenerator {
public:
    explicit AnrFgGenerator(std::string label) : label_(std::move(label)) {}

    ~AnrFgGenerator() override {
        Release();
    }

    bool Create(const FgSetup& setup, ID3D12GraphicsCommandList*, std::string& error) override {
        if (!setup.device || !setup.width || !setup.height) {
            error = "invalid device or output dimensions for ANR FG";
            return false;
        }
        Release();
        setup_ = setup;

        if (!record::compute::CreateComputeRootSignature(setup.device, 16, 7, 3, root_sig_, error))
            return false;

        if (!record::compute::CompileComputePipeline(setup.device, root_sig_.Get(), kFgShaderHlsl,
                                                     sizeof(kFgShaderHlsl) - 1, "CSInterpolate",
                                                     "anr_fg_interpolate.hlsl", pso_interp_, error))
            return false;

        if (!record::compute::CompileComputePipeline(setup.device, root_sig_.Get(), kFgShaderHlsl,
                                                     sizeof(kFgShaderHlsl) - 1, "CSCopyHistory",
                                                     "anr_fg_copy.hlsl", pso_copy_, error))
            return false;

        if (!ring_.Init(setup.device, 10, 256, error))
            return false;

        if (!record::compute::CreateTexture2D(setup.device, setup.width, setup.height, DXGI_FORMAT_R16G16B16A16_FLOAT,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                              prev_color_, error))
            return false;

        if (!record::compute::CreateTexture2D(setup.device, setup.width, setup.height, DXGI_FORMAT_R32_FLOAT,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                                              prev_depth_, error))
            return false;

        prev_color_state_ = D3D12_RESOURCE_STATE_COMMON;
        prev_depth_state_ = D3D12_RESOURCE_STATE_COMMON;
        has_history_ = false;
        return true;
    }

    bool Evaluate(ID3D12GraphicsCommandList* list, const FgFrame& frame, const FgInputs& inputs,
                  const FgOutputs& outputs, std::string& error) override {
        if (!list || !setup_.device || !prev_color_ || !prev_depth_) {
            error = "ANR FG not initialized";
            return false;
        }

        auto tex = [&](const char* role) -> ID3D12Resource* {
            auto it = inputs.textures.find(role);
            return it == inputs.textures.end() ? nullptr : it->second;
        };

        ID3D12Resource* backbuffer = tex("backbuffer");
        ID3D12Resource* hudless = tex("hudless");
        ID3D12Resource* ui = tex("ui");
        ID3D12Resource* ui_alpha = tex("ui_alpha");
        ID3D12Resource* depth = tex("depth");
        ID3D12Resource* motion = tex("motion");
        ID3D12Resource* curr_color = hudless ? hudless : backbuffer;

        if (!curr_color) {
            error = "missing backbuffer/hudless input for ANR FG";
            return false;
        }

        const record::FgCall& call = frame.typed.empty() ? record::FgCall{} : frame.typed[0];
        const bool reset = frame.reset || call.reset || !has_history_;

        // Transition inputs entered as COPY_DEST (hudless, depth, motion, ui, ui_alpha) into shader-readable
        record::compute::BarrierBatch<12> barriers;
        barriers.Transition(hudless, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barriers.Transition(ui, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barriers.Transition(ui_alpha, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barriers.Transition(depth, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        barriers.Transition(motion, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        if (!reset) {
            if (prev_color_state_ != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                barriers.Transition(prev_color_.Get(), prev_color_state_,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                prev_color_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
            if (prev_depth_state_ != D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) {
                barriers.Transition(prev_depth_.Get(), prev_depth_state_,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                prev_depth_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            }
        }
        barriers.Flush(list);

        ID3D12DescriptorHeap* heaps[] = {ring_.heap()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_sig_.Get());

        const UINT gx = (setup_.width + 7u) / 8u;
        const UINT gy = (setup_.height + 7u) / 8u;

        FgConstants c = {};
        c.width = setup_.width;
        c.height = setup_.height;
        c.mv_width = setup_.render_width ? setup_.render_width : setup_.width;
        c.mv_height = setup_.render_height ? setup_.render_height : setup_.height;
        c.mv_scale_x = call.motion_scale[0];
        c.mv_scale_y = call.motion_scale[1];
        c.flags = (call.depth_inverted ? FGF_DEPTH_INVERTED : 0u) |
                  (hudless ? FGF_HAS_HUDLESS : 0u) |
                  (ui ? FGF_HAS_UI : 0u) |
                  (ui_alpha ? FGF_HAS_UI_ALPHA : 0u) |
                  (depth ? FGF_HAS_DEPTH : 0u) |
                  (motion ? FGF_HAS_MOTION : 0u) |
                  (reset ? FGF_RESET : 0u);
        const uint32_t* rect = hudless ? call.hudless_rect : call.backbuffer_rect;
        std::memcpy(c.bb_rect, rect, sizeof(c.bb_rect));
        std::memcpy(c.mv_rect, call.motion_rect, sizeof(c.mv_rect));

        // 1. Interpolate each intermediate frame i in [0, frame.count)
        if (!reset) {
            list->SetPipelineState(pso_interp_.Get());
            const uint32_t n = (std::min)(frame.count, static_cast<uint32_t>(outputs.generated.size()));
            for (uint32_t i = 0; i < n; ++i) {
                if (!outputs.generated[i])
                    continue;
                c.t = static_cast<float>(i + 1) / static_cast<float>(n + 1);
                const auto alloc = ring_.NextFrame();
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 0, curr_color);
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 1, prev_color_.Get());
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 2, motion);
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 3, depth);
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 4, prev_depth_.Get());
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 5, ui);
                record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 6, ui_alpha);
                record::compute::DescriptorRing::SetUav2D(setup_.device, alloc, 0, 7, outputs.generated[i]);
                record::compute::DescriptorRing::SetUav2D(setup_.device, alloc, 1, 7, nullptr);
                record::compute::DescriptorRing::SetUav2D(setup_.device, alloc, 2, 7, nullptr);

                list->SetComputeRoot32BitConstants(0, 16, &c, 0);
                list->SetComputeRootDescriptorTable(1, alloc.gpu);
                D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = {alloc.gpu.ptr + static_cast<UINT64>(7) * alloc.increment};
                list->SetComputeRootDescriptorTable(2, uav_gpu);
                list->Dispatch(gx, gy, 1);
                barriers.Uav(outputs.generated[i]);
            }
            barriers.Flush(list);
        }

        // 2. Save current real color & depth into prev_color_ / prev_depth_ for next frame
        if (prev_color_state_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            barriers.Transition(prev_color_.Get(), prev_color_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            prev_color_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        if (prev_depth_state_ != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            barriers.Transition(prev_depth_.Get(), prev_depth_state_, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            prev_depth_state_ = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        barriers.Flush(list);

        {
            const auto alloc = ring_.NextFrame();
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 0, curr_color);
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 1, nullptr);
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 2, nullptr);
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 3, depth);
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 4, nullptr);
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 5, nullptr);
            record::compute::DescriptorRing::SetSrv2D(setup_.device, alloc, 6, nullptr);
            record::compute::DescriptorRing::SetUav2D(setup_.device, alloc, 0, 7, nullptr);
            record::compute::DescriptorRing::SetUav2D(setup_.device, alloc, 1, 7, prev_color_.Get());
            record::compute::DescriptorRing::SetUav2D(setup_.device, alloc, 2, 7, prev_depth_.Get());

            list->SetPipelineState(pso_copy_.Get());
            list->SetComputeRoot32BitConstants(0, 16, &c, 0);
            list->SetComputeRootDescriptorTable(1, alloc.gpu);
            D3D12_GPU_DESCRIPTOR_HANDLE uav_gpu = {alloc.gpu.ptr + static_cast<UINT64>(7) * alloc.increment};
            list->SetComputeRootDescriptorTable(2, uav_gpu);
            list->Dispatch(gx, gy, 1);
        }

        // Restore inputs entered as COPY_DEST back to COPY_DEST
        barriers.Uav(prev_color_.Get());
        barriers.Uav(prev_depth_.Get());
        barriers.Transition(hudless, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        barriers.Transition(ui, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        barriers.Transition(ui_alpha, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        barriers.Transition(depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        barriers.Transition(motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        barriers.Flush(list);

        has_history_ = true;
        return true;
    }

    void Release() override {
        prev_color_.Reset();
        prev_depth_.Reset();
        ring_.Reset();
        pso_interp_.Reset();
        pso_copy_.Reset();
        root_sig_.Reset();
        setup_ = {};
        has_history_ = false;
    }

    nlohmann::json Describe() const override {
        return {
            {"kind", "anr"},
            {"label", label_.empty() ? "Apex Neural Rendering (ANR FG Native)" : label_},
            {"version", "1.2.0"},
            {"optical_flow_interpolation", true},
            {"ui_preservation", true}
        };
    }

private:
    std::string label_;
    FgSetup setup_ = {};
    ComPtr<ID3D12RootSignature> root_sig_;
    ComPtr<ID3D12PipelineState> pso_interp_;
    ComPtr<ID3D12PipelineState> pso_copy_;
    record::compute::DescriptorRing ring_;
    ComPtr<ID3D12Resource> prev_color_;
    ComPtr<ID3D12Resource> prev_depth_;
    D3D12_RESOURCE_STATES prev_color_state_ = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_STATES prev_depth_state_ = D3D12_RESOURCE_STATE_COMMON;
    bool has_history_ = false;
};

}  // namespace

std::unique_ptr<FgGenerator> MakeAnrFgGenerator(const std::string& label, std::string&) {
    return std::make_unique<AnrFgGenerator>(label);
}

}  // namespace replay
