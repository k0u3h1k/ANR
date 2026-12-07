// Shared D3D12 runtime compute shader compiler, descriptor ring, and barrier helpers
// for ANR SR (Super Resolution), ANR RR (Ray Reconstruction), and ANR FG (Frame Generation).
#pragma once

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <string>

namespace record::compute {

// Maps typeless or depth-stencil DXGI formats to shader-readable SRV formats.
DXGI_FORMAT SrvFormatFor(DXGI_FORMAT fmt);

// Maps typeless or sRGB DXGI formats to compute-writable UAV formats.
DXGI_FORMAT UavFormatFor(DXGI_FORMAT fmt);

// Creates a standardized compute root signature:
//   slot 0: b0 root constants (num_constants DWORDs)
//   slot 1: SRV descriptor table t0..t(num_srvs-1)
//   slot 2: UAV descriptor table u0..u(num_uavs-1)
//   static samplers: s0 (linear clamp), s1 (point clamp)
bool CreateComputeRootSignature(ID3D12Device* device, UINT num_constants, UINT num_srvs, UINT num_uavs,
                                Microsoft::WRL::ComPtr<ID3D12RootSignature>& root_sig, std::string& error);

// Dynamically compiles an HLSL compute shader using system d3dcompiler_47.dll (no link-time SDK needed).
bool CompileComputePipeline(ID3D12Device* device, ID3D12RootSignature* root_sig, const char* source,
                            size_t source_size, const char* entry, const char* debug_name,
                            Microsoft::WRL::ComPtr<ID3D12PipelineState>& pso, std::string& error);

// Allocates a 2D GPU texture in default heap memory.
bool CreateTexture2D(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format,
                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial_state,
                     Microsoft::WRL::ComPtr<ID3D12Resource>& out, std::string& error);

// Pre-allocated shader-visible CBV/SRV/UAV ring heap avoiding per-frame allocations.
class DescriptorRing {
public:
    bool Init(ID3D12Device* device, uint32_t descriptors_per_frame, uint32_t ring_frames, std::string& error);
    void Reset();

    struct Allocation {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = {};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu = {};
        UINT increment = 0;
        uint32_t srvs = 0;
    };

    Allocation NextFrame();

    static void SetSrv2D(ID3D12Device* device, const Allocation& alloc, uint32_t index, ID3D12Resource* res);
    static void SetUav2D(ID3D12Device* device, const Allocation& alloc, uint32_t uav_index, uint32_t srv_count,
                         ID3D12Resource* res);

    ID3D12DescriptorHeap* heap() const { return heap_.Get(); }

private:
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_start_ = {};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_start_ = {};
    UINT increment_ = 0;
    uint32_t stride_ = 0;
    uint32_t capacity_ = 0;
    uint32_t cursor_ = 0;
};

// Fixed-capacity stack barrier collector avoiding per-frame std::vector heap allocations.
template <size_t Capacity>
struct BarrierBatch {
    std::array<D3D12_RESOURCE_BARRIER, Capacity> items = {};
    UINT count = 0;

    void Transition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (!res || before == after || count >= Capacity)
            return;
        for (UINT i = 0; i < count; ++i) {
            if (items[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && items[i].Transition.pResource == res)
                return;
        }
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        items[count++] = b;
    }

    void Uav(ID3D12Resource* res) {
        if (!res || count >= Capacity)
            return;
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = res;
        items[count++] = b;
    }

    void Flush(ID3D12GraphicsCommandList* list) {
        if (count > 0) {
            list->ResourceBarrier(count, items.data());
            count = 0;
        }
    }
};

}  // namespace record::compute
