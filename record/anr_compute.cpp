#include "record/anr_compute.h"

#include <cstdio>
#include <mutex>

namespace record::compute {

namespace {

using PFN_D3DCompileFn = HRESULT(WINAPI*)(LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
                                          const D3D_SHADER_MACRO* pDefines, ID3DInclude* pInclude,
                                          LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
                                          ID3DBlob** ppCode, ID3DBlob** ppErrorMsgs);

PFN_D3DCompileFn LoadD3DCompile() {
    static std::once_flag once;
    static PFN_D3DCompileFn fn = nullptr;
    std::call_once(once, [] {
        HMODULE mod = LoadLibraryW(L"d3dcompiler_47.dll");
        if (!mod)
            mod = LoadLibraryW(L"d3dcompiler_46.dll");
        if (mod)
            fn = reinterpret_cast<PFN_D3DCompileFn>(GetProcAddress(mod, "D3DCompile"));
    });
    return fn;
}

std::string HexHr(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return buf;
}

}  // namespace

DXGI_FORMAT SrvFormatFor(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8_TYPELESS:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8_TYPELESS:
        return DXGI_FORMAT_R8_UNORM;
    default:
        return fmt;
    }
}

DXGI_FORMAT UavFormatFor(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    default:
        return fmt;
    }
}

bool CreateComputeRootSignature(ID3D12Device* device, UINT num_constants, UINT num_srvs, UINT num_uavs,
                                Microsoft::WRL::ComPtr<ID3D12RootSignature>& root_sig, std::string& error) {
    D3D12_DESCRIPTOR_RANGE srv_range = {};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = num_srvs;
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE uav_range = {};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = num_uavs;
    uav_range.BaseShaderRegister = 0;
    uav_range.RegisterSpace = 0;
    uav_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = num_constants;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uav_range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
    for (int i = 0; i < 2; ++i) {
        samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        samplers[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samplers[i].MaxAnisotropy = 1;
        samplers[i].ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
        samplers[i].ShaderRegister = static_cast<UINT>(i);
        samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }

    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 3;
    desc.pParameters = params;
    desc.NumStaticSamplers = 2;
    desc.pStaticSamplers = samplers;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3DBlob> blob, err_blob;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err_blob);
    if (FAILED(hr)) {
        error = "D3D12SerializeRootSignature failed (" + HexHr(hr) + ")";
        if (err_blob && err_blob->GetBufferPointer())
            error += ": " + std::string(static_cast<const char*>(err_blob->GetBufferPointer()),
                                        err_blob->GetBufferSize());
        return false;
    }
    hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_sig));
    if (FAILED(hr)) {
        error = "CreateRootSignature failed (" + HexHr(hr) + ")";
        return false;
    }
    return true;
}

bool CompileComputePipeline(ID3D12Device* device, ID3D12RootSignature* root_sig, const char* source,
                            size_t source_size, const char* entry, const char* debug_name,
                            Microsoft::WRL::ComPtr<ID3D12PipelineState>& pso, std::string& error) {
    PFN_D3DCompileFn compile = LoadD3DCompile();
    if (!compile) {
        error = "d3dcompiler_47.dll not available to compile " + std::string(debug_name ? debug_name : entry);
        return false;
    }

    constexpr UINT kCompileOptimizationLevel3 = (1u << 15);
    Microsoft::WRL::ComPtr<ID3DBlob> code, messages;
    HRESULT hr = compile(source, source_size, debug_name ? debug_name : "anr_shader.hlsl", nullptr, nullptr, entry,
                         "cs_5_0", kCompileOptimizationLevel3, 0, &code, &messages);
    if (FAILED(hr) || !code) {
        error = std::string(entry) + " HLSL compile failed (" + HexHr(hr) + ")";
        if (messages && messages->GetBufferPointer())
            error += ": " + std::string(static_cast<const char*>(messages->GetBufferPointer()),
                                        messages->GetBufferSize());
        return false;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = root_sig;
    pd.CS.pShaderBytecode = code->GetBufferPointer();
    pd.CS.BytecodeLength = code->GetBufferSize();

    hr = device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        error = std::string(entry) + " CreateComputePipelineState failed (" + HexHr(hr) + ")";
        return false;
    }
    return true;
}

bool CreateTexture2D(ID3D12Device* device, uint32_t width, uint32_t height, DXGI_FORMAT format,
                     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initial_state,
                     Microsoft::WRL::ComPtr<ID3D12Resource>& out, std::string& error) {
    D3D12_HEAP_PROPERTIES heap = {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = 1;
    heap.VisibleNodeMask = 1;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;

    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initial_state, nullptr,
                                                 IID_PPV_ARGS(&out));
    if (FAILED(hr)) {
        error = "CreateCommittedResource (" + std::to_string(width) + "x" + std::to_string(height) + ", fmt " +
                std::to_string(static_cast<int>(format)) + ") failed (" + HexHr(hr) + ")";
        return false;
    }
    return true;
}

bool DescriptorRing::Init(ID3D12Device* device, uint32_t descriptors_per_frame, uint32_t ring_frames,
                          std::string& error) {
    stride_ = descriptors_per_frame;
    capacity_ = ring_frames;
    cursor_ = 0;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = stride_ * capacity_;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    hd.NodeMask = 0;

    HRESULT hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_));
    if (FAILED(hr)) {
        error = "CreateDescriptorHeap failed (" + HexHr(hr) + ")";
        return false;
    }
    cpu_start_ = heap_->GetCPUDescriptorHandleForHeapStart();
    gpu_start_ = heap_->GetGPUDescriptorHandleForHeapStart();
    increment_ = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    return true;
}

void DescriptorRing::Reset() {
    heap_.Reset();
    cpu_start_ = {};
    gpu_start_ = {};
    increment_ = 0;
    stride_ = 0;
    capacity_ = 0;
    cursor_ = 0;
}

DescriptorRing::Allocation DescriptorRing::NextFrame() {
    const uint32_t slot = cursor_;
    cursor_ = (cursor_ + 1) % capacity_;
    Allocation a;
    a.cpu.ptr = cpu_start_.ptr + static_cast<SIZE_T>(slot) * stride_ * increment_;
    a.gpu.ptr = gpu_start_.ptr + static_cast<UINT64>(slot) * stride_ * increment_;
    a.increment = increment_;
    return a;
}

void DescriptorRing::SetSrv2D(ID3D12Device* device, const Allocation& alloc, uint32_t index, ID3D12Resource* res) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    if (res) {
        sd.Format = SrvFormatFor(res->GetDesc().Format);
    } else {
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {alloc.cpu.ptr + static_cast<SIZE_T>(index) * alloc.increment};
    device->CreateShaderResourceView(res, &sd, dst);
}

void DescriptorRing::SetUav2D(ID3D12Device* device, const Allocation& alloc, uint32_t uav_index, uint32_t srv_count,
                              ID3D12Resource* res) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    ud.Texture2D.MipSlice = 0;
    ud.Format = res ? UavFormatFor(res->GetDesc().Format) : DXGI_FORMAT_R16G16B16A16_FLOAT;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = {alloc.cpu.ptr + static_cast<SIZE_T>(srv_count + uav_index) * alloc.increment};
    device->CreateUnorderedAccessView(res, nullptr, &ud, dst);
}

}  // namespace record::compute
