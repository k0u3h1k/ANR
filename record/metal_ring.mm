// Native Apple Silicon & Metal Ring implementation (FORMAT_METAL.md).

#include "record/metal_ring.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <vector>

#ifdef __APPLE__
#import <Metal/Metal.h>
#endif

namespace record {

namespace {

// Metal pixel formats (MTLPixelFormat)
constexpr uint32_t MTL_RGBA8_UNORM = 70;
constexpr uint32_t MTL_RGBA8_UNORM_SRGB = 71;
constexpr uint32_t MTL_BGRA8_UNORM = 80;
constexpr uint32_t MTL_BGRA8_UNORM_SRGB = 81;
constexpr uint32_t MTL_RGB10A2_UNORM = 90;
constexpr uint32_t MTL_RG16_FLOAT = 110;
constexpr uint32_t MTL_RGBA16_FLOAT = 115;
constexpr uint32_t MTL_DEPTH32_FLOAT = 252;

constexpr uint32_t REC_DEPTH = 1;
constexpr uint32_t REC_REFERENCE = 2;
constexpr uint32_t REC_SRGB = 4;

}  // namespace

bool DescribeMetal(uint32_t mtl_pixel_format, uint32_t width, uint32_t height, Channels& out, std::string& error) {
    out = {};
    out.width = width;
    out.height = height;

    switch (mtl_pixel_format) {
    case MTL_RGBA8_UNORM:
    case MTL_BGRA8_UNORM:
        out.channels = 4;
        out.kinds = 0x08080808u;
        out.vk_format = mtl_pixel_format == MTL_BGRA8_UNORM ? 44u : 37u;
        break;
    case MTL_RGBA8_UNORM_SRGB:
    case MTL_BGRA8_UNORM_SRGB:
        out.srgb = true;
        out.channels = 4;
        out.kinds = 0x08080808u;
        out.vk_format = mtl_pixel_format == MTL_BGRA8_UNORM_SRGB ? 50u : 43u;
        break;
    case MTL_RGB10A2_UNORM:
        out.channels = 4;
        out.kinds = 10u | (10u << 8) | (10u << 16) | (2u << 24);
        out.vk_format = 64u;  // VK_FORMAT_A2B10G10R10_UNORM_PACK32
        break;
    case MTL_RG16_FLOAT:
        out.channels = 2;
        out.kinds = F16 | (F16 << 8);
        out.vk_format = 83u;  // VK_FORMAT_R16G16_SFLOAT
        break;
    case MTL_RGBA16_FLOAT:
        out.channels = 4;
        out.kinds = F16 * 0x01010101u;
        out.vk_format = 97u;  // VK_FORMAT_R16G16B16A16_SFLOAT
        break;
    case MTL_DEPTH32_FLOAT:
        out.depth = true;
        out.channels = 1;
        out.kinds = F32;
        out.vk_format = 126u;  // VK_FORMAT_D32_SFLOAT
        break;
    default:
        error = "unsupported Metal pixel format " + std::to_string(mtl_pixel_format);
        return false;
    }
    return true;
}

struct MetalRing::Impl {
    struct Sync {
        std::array<std::atomic<uint32_t>, MAX_SLOTS> expected = {};
        std::array<std::atomic<int>, MAX_SLOTS> completed = {};
        std::array<std::atomic<double>, MAX_SLOTS> gpu_ms = {};
    };
#ifdef __APPLE__
    id<MTLDevice> device = nil;
    id<MTLCommandQueue> queue = nil;
    id<MTLComputePipelineState> pipeline_init = nil;
    id<MTLComputePipelineState> pipeline_pack = nil;
    id<MTLComputePipelineState> pipeline_done = nil;
    std::vector<id<MTLBuffer>> slot_buffers;
    id<MTLBuffer> status_buffer = nil;
#endif
    unsigned slots = 0;
    uint64_t slot_bytes = 0;
    uint32_t serial = 0;
    std::shared_ptr<Sync> sync = std::make_shared<Sync>();
};

MetalRing::~MetalRing() = default;

std::shared_ptr<MetalRing> MetalRing::Make(void* mtl_device, const std::string& metallib_path, std::string& error) {
#ifndef __APPLE__
    (void)mtl_device;
    (void)metallib_path;
    error = "MetalRing is only supported on macOS / Apple Silicon";
    return nullptr;
#else
    if (!mtl_device) {
        error = "no Metal device specified";
        return nullptr;
    }

    auto ring = std::make_shared<MetalRing>();
    ring->impl_ = std::make_unique<Impl>();
    ring->impl_->device = (__bridge id<MTLDevice>)mtl_device;
    ring->impl_->queue = [ring->impl_->device newCommandQueue];
    if (!ring->impl_->queue) {
        error = "failed to create Metal command queue";
        return nullptr;
    }

    NSError* ns_err = nil;
    NSString* path = [NSString stringWithUTF8String:metallib_path.c_str()];
    id<MTLLibrary> library = [ring->impl_->device newLibraryWithURL:[NSURL fileURLWithPath:path] error:&ns_err];
    if (!library) {
        error = "cannot load Metal library: " + std::string(ns_err ? ns_err.localizedDescription.UTF8String : "unknown");
        return nullptr;
    }

    id<MTLFunction> fn_init = [library newFunctionWithName:@"record_init"];
    id<MTLFunction> fn_pack = [library newFunctionWithName:@"record_pack"];
    id<MTLFunction> fn_done = [library newFunctionWithName:@"record_done"];

    if (!fn_init || !fn_pack || !fn_done) {
        error = "Metal library missing record compute functions (record_init, record_pack, record_done)";
        return nullptr;
    }

    ring->impl_->pipeline_init = [ring->impl_->device newComputePipelineStateWithFunction:fn_init error:&ns_err];
    if (!ring->impl_->pipeline_init) {
        error = "Metal PSO record_init failed: " + std::string(ns_err ? ns_err.localizedDescription.UTF8String : "");
        return nullptr;
    }
    ring->impl_->pipeline_pack = [ring->impl_->device newComputePipelineStateWithFunction:fn_pack error:&ns_err];
    if (!ring->impl_->pipeline_pack) {
        error = "Metal PSO record_pack failed: " + std::string(ns_err ? ns_err.localizedDescription.UTF8String : "");
        return nullptr;
    }
    ring->impl_->pipeline_done = [ring->impl_->device newComputePipelineStateWithFunction:fn_done error:&ns_err];
    if (!ring->impl_->pipeline_done) {
        error = "Metal PSO record_done failed: " + std::string(ns_err ? ns_err.localizedDescription.UTF8String : "");
        return nullptr;
    }

    return ring;
#endif
}

bool MetalRing::Describe(const void* texture, Channels& out, std::string& error) {
#ifndef __APPLE__
    (void)texture;
    (void)out;
    error = "Metal is only supported on Apple Silicon";
    return false;
#else
    if (!texture) {
        error = "null Metal texture";
        return false;
    }
    id<MTLTexture> tex = (__bridge id<MTLTexture>)texture;
    return DescribeMetal(static_cast<uint32_t>(tex.pixelFormat), static_cast<uint32_t>(tex.width),
                         static_cast<uint32_t>(tex.height), out, error);
#endif
}

bool MetalRing::Create(unsigned slots, uint64_t bytes, std::string& error) {
#ifndef __APPLE__
    (void)slots;
    (void)bytes;
    error = "Metal is only supported on Apple Silicon";
    return false;
#else
    if (!impl_ || slots == 0 || slots > MAX_SLOTS) {
        error = "invalid Metal slot count";
        return false;
    }
    impl_->slots = slots;
    impl_->slot_bytes = bytes;
    impl_->slot_buffers.resize(slots);
    for (unsigned i = 0; i < MAX_SLOTS; ++i) {
        impl_->sync->expected[i].store(0, std::memory_order_relaxed);
        impl_->sync->completed[i].store(0, std::memory_order_relaxed);
        impl_->sync->gpu_ms[i].store(0.0, std::memory_order_relaxed);
    }

    // Apple Silicon Unified Memory Architecture (UMA): MTLResourceStorageModeShared gives zero-copy CPU access
    for (unsigned i = 0; i < slots; ++i) {
        impl_->slot_buffers[i] = [impl_->device newBufferWithLength:bytes
                                                            options:MTLResourceStorageModeShared];
        if (!impl_->slot_buffers[i]) {
            error = "failed to allocate Metal shared buffer of size " + std::to_string(bytes);
            return false;
        }
    }

    impl_->status_buffer = [impl_->device newBufferWithLength:slots * 2 * sizeof(uint32_t)
                                                      options:MTLResourceStorageModeShared];
    if (!impl_->status_buffer) {
        error = "failed to allocate Metal status buffer";
        return false;
    }
    return true;
#endif
}

bool MetalRing::Pack(void* command_buffer, uint32_t slot, uint32_t data_start,
                     const std::vector<Packer::Texture>& textures, std::string& error) {
#ifndef __APPLE__
    (void)command_buffer;
    (void)slot;
    (void)data_start;
    (void)textures;
    error = "Metal is only supported on Apple Silicon";
    return false;
#else
    if (!impl_ || !command_buffer || slot >= impl_->slots) {
        error = "invalid command buffer or slot index out of range";
        return false;
    }

    struct RecordParams {
        uint32_t width, height, kinds, flags, table, channels, value, slot;
    };

    const uint32_t serial = ++impl_->serial ? impl_->serial : ++impl_->serial;
    impl_->sync->completed[slot].store(0, std::memory_order_relaxed);
    impl_->sync->expected[slot].store(serial, std::memory_order_release);

    id<MTLCommandBuffer> cmd = (__bridge id<MTLCommandBuffer>)command_buffer;
    id<MTLComputeCommandEncoder> encoder = [cmd computeCommandEncoder];
    if (!encoder) {
        error = "failed to create Metal compute command encoder";
        return false;
    }

    // 1. Encode record_init
    RecordParams params = {};
    params.value = data_start;
    params.slot = slot;
    [encoder setComputePipelineState:impl_->pipeline_init];
    [encoder setBytes:&params length:sizeof(params) atIndex:0];
    [encoder setBuffer:impl_->slot_buffers[slot] offset:0 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];

    // 2. Encode record_pack per texture (8x8 tile Coding 3 chunks of 32 tiles)
    [encoder setComputePipelineState:impl_->pipeline_pack];
    [encoder setBuffer:impl_->slot_buffers[slot] offset:0 atIndex:1];
    for (const auto& t : textures) {
        id<MTLTexture> tex = (__bridge id<MTLTexture>)t.texture;
        Channels c = {};
        if (!DescribeMetal(static_cast<uint32_t>(tex.pixelFormat), static_cast<uint32_t>(tex.width),
                           static_cast<uint32_t>(tex.height), c, error)) {
            [encoder endEncoding];
            return false;
        }
        params.width = c.width;
        params.height = c.height;
        params.kinds = c.kinds;
        params.flags = (c.depth ? REC_DEPTH : 0u) | (t.reference ? REC_REFERENCE : 0u) | (c.srgb ? REC_SRGB : 0u);
        params.table = t.table;
        params.channels = c.channels;
        params.value = 0;
        params.slot = slot;

        [encoder setBytes:&params length:sizeof(params) atIndex:0];
        [encoder setTexture:tex atIndex:0];
        [encoder setTexture:(t.reference ? (__bridge id<MTLTexture>)t.reference : tex) atIndex:1];

        const NSUInteger tiles_x = (c.width + 7u) / 8u;
        const NSUInteger chunks_x = (tiles_x + 31u) / 32u;
        const NSUInteger rows_y = (c.height + 7u) / 8u;
        [encoder dispatchThreadgroups:MTLSizeMake(chunks_x, rows_y, 1)
                threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
    }
    [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];

    // 3. Encode record_done
    params = {};
    params.value = serial;
    params.slot = slot;
    [encoder setComputePipelineState:impl_->pipeline_done];
    [encoder setBytes:&params length:sizeof(params) atIndex:0];
    [encoder setBuffer:impl_->slot_buffers[slot] offset:0 atIndex:1];
    [encoder setBuffer:impl_->status_buffer offset:0 atIndex:2];
    [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [encoder endEncoding];

    std::weak_ptr<Impl::Sync> weak_sync = impl_->sync;
    [cmd addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        if (auto s = weak_sync.lock()) {
            const double dt = cb.GPUEndTime - cb.GPUStartTime;
            if (dt > 0.0)
                s->gpu_ms[slot].store(dt * 1000.0, std::memory_order_relaxed);
            const int state = (cb.status == MTLCommandBufferStatusError) ? -1 : 1;
            s->completed[slot].store(state, std::memory_order_release);
        }
    }];

    return true;
#endif
}

int MetalRing::Done(uint32_t slot, uint64_t& bytes, double& gpu_ms) {
#ifndef __APPLE__
    (void)slot;
    (void)bytes;
    (void)gpu_ms;
    return -1;
#else
    if (!impl_ || slot >= impl_->slots || !impl_->status_buffer)
        return -1;

    const uint32_t exp_serial = impl_->sync->expected[slot].load(std::memory_order_acquire);
    if (!exp_serial)
        return -1;

    const int state = impl_->sync->completed[slot].load(std::memory_order_acquire);
    if (state < 0)
        return -1;
    if (state == 0)
        return 0;

    const uint32_t* status = static_cast<const uint32_t*>([impl_->status_buffer contents]);
    if (status[2 * slot + 1] != exp_serial)
        return 0;

    const uint32_t used_words = status[2 * slot];
    bytes = static_cast<uint64_t>(used_words) * sizeof(uint32_t);
    gpu_ms = impl_->sync->gpu_ms[slot].load(std::memory_order_relaxed);
    impl_->sync->expected[slot].store(0, std::memory_order_release);
    return 1;
#endif
}

const uint8_t* MetalRing::Read(uint32_t slot, uint64_t bytes, std::string& error) {
#ifndef __APPLE__
    (void)slot;
    (void)bytes;
    error = "Metal is only supported on Apple Silicon";
    return nullptr;
#else
    if (!impl_ || slot >= impl_->slots || bytes > impl_->slot_bytes) {
        error = "Metal slot read out of range";
        return nullptr;
    }
    // Direct zero-copy pointer read from Apple Silicon unified memory
    return static_cast<const uint8_t*>([impl_->slot_buffers[slot] contents]);
#endif
}

void MetalRing::Release(uint32_t slot) {
    (void)slot;
}

}  // namespace record
