// Metal Shading Language compute kernels for ANR texture recording (FORMAT_METAL.md, Coding 3).
// Matches record_pack.slang bit-for-bit across Apple Silicon (M1/M2/M3/M4) GPUs.

#include <metal_stdlib>
#include <metal_atomic>
using namespace metal;

struct RecordParams {
    uint width;
    uint height;
    uint kinds;
    uint flags;
    uint table;
    uint channels;
    uint value;
    uint slot;
};

constant uint REC_UNORM = 0;
constant uint REC_F16 = 1;
constant uint REC_F32 = 2;

constant uint REC_DEPTH = 1;
constant uint REC_REFERENCE = 2;
constant uint REC_SRGB = 4;

constant uint REC_CHUNK = 32;
constant uint REC_ENTRIES = REC_CHUNK * 4;
constant uint REC_STAGE = REC_CHUNK * 4 * 16 * 2 + 2;
constant uint REC_ROWS = REC_ENTRIES * 8;
constant uint REC_MEM = REC_ROWS + REC_STAGE;

inline float3 linear_to_srgb(float3 l) {
    l = saturate(l);
    return select(1.055f * pow(l, 1.0f / 2.4f) - 0.055f, l * 12.92f, l <= 0.0031308f);
}

inline uint rec_code(float v, uint c, constant RecordParams& rp) {
    uint kind = (rp.kinds >> (8 * c)) & 0xFFu;
    uint bits = kind & 31u;
    uint type = kind >> 5;
    if (type == REC_F16) {
        uint h = uint(as_type<ushort>(half(v)));
        return h ^ ((h & 0x8000u) != 0u ? 0xFFFFu : 0x8000u);
    }
    if (type == REC_F32) {
        uint u = as_type<uint>(v);
        return u ^ ((u & 0x80000000u) != 0u ? 0xFFFFFFFFu : 0x80000000u);
    }
    if ((rp.flags & REC_SRGB) != 0u && c < 3u)
        v = linear_to_srgb(float3(v, 0.0f, 0.0f)).x;
    return uint(round(saturate(v) * float((1u << bits) - 1u)));
}

inline uint4 rec_codes(int2 p, bool reference, constant RecordParams& rp,
                        texture2d<float, access::read> src,
                        texture2d<float, access::read> src2) {
    uint2 up = uint2(p);
    float4 t = (rp.flags & REC_DEPTH) != 0u ? float4(src.read(up).x, 0.0f, 0.0f, 0.0f)
             : reference ? src2.read(up) : src.read(up);
    return uint4(rec_code(t.x, 0u, rp), rec_code(t.y, 1u, rp),
                 rec_code(t.z, 2u, rp), rec_code(t.w, 3u, rp));
}

inline uint rec_width(uint c, constant RecordParams& rp) {
    const uint kind = (rp.kinds >> (8 * c)) & 0xFFu;
    const uint type = kind >> 5;
    return type == REC_F32 ? 32u : (type == REC_F16 ? 16u : max(kind & 31u, 1u));
}

inline uint rec_zigzag(uint r, uint w) {
    const int shift = int(32u - w);
    const int s = w < 32u ? (int(r) << shift) >> shift : int(r);
    return (uint(s) << 1) ^ uint(s >> 31);
}

inline uint rec_bits(uint z) {
    return z == 0u ? 0u : (32u - clz(z));
}

inline void rec_put(threadgroup atomic_uint* rec_mem, uint at, uint v, uint bits) {
    const uint word = REC_ROWS + at / 32u;
    const uint shift = at % 32u;
    atomic_fetch_or_explicit(&rec_mem[word], v << shift, memory_order_relaxed);
    if (shift != 0u && shift + bits > 32u)
        atomic_fetch_or_explicit(&rec_mem[word + 1u], v >> (32u - shift), memory_order_relaxed);
}

kernel void record_init(constant RecordParams& rp [[buffer(0)]],
                        device uint* record_slot  [[buffer(1)]],
                        uint3 id                  [[thread_position_in_grid]]) {
    if (id.x == 0 && id.y == 0 && id.z == 0) {
        record_slot[0] = rp.value;
    }
}

kernel void record_done(constant RecordParams& rp   [[buffer(0)]],
                        device uint* record_slot    [[buffer(1)]],
                        device uint* record_status  [[buffer(2)]],
                        uint3 id                    [[thread_position_in_grid]]) {
    if (id.x == 0 && id.y == 0 && id.z == 0) {
        record_status[2 * rp.slot] = record_slot[0];
        record_status[2 * rp.slot + 1] = rp.value;
    }
}

// Compute kernel for 8x8 tile Coding 3 compression (one 256-thread group per 32-tile chunk row).
kernel void record_pack(constant RecordParams& rp           [[buffer(0)]],
                        texture2d<float, access::read> src  [[texture(0)]],
                        texture2d<float, access::read> src2 [[texture(1)]],
                        device atomic_uint* record_slot     [[buffer(1)]],
                        uint3 group                         [[threadgroup_position_in_grid]],
                        uint gi                             [[thread_index_in_threadgroup]],
                        uint simd_lane                      [[thread_index_in_simdgroup]],
                        uint simd_size                      [[threads_per_simdgroup]]) {
    threadgroup atomic_uint rec_mem[REC_MEM];
    threadgroup atomic_uint rec_info[REC_ENTRIES];
    threadgroup uint rec_fixed[REC_ENTRIES];
    threadgroup uint rec_extra[REC_ENTRIES];
    threadgroup uint rec_flag[REC_ENTRIES];
    threadgroup uint rec_base;

    const uint cx = group.x, ty = group.y, C = rp.channels;
    const uint tiles = (rp.width + 7u) / 8u, chunks = (tiles + REC_CHUNK - 1u) / REC_CHUNK;
    const uint j = gi / 8u, row = gi % 8u, t = cx * REC_CHUNK + j;
    const uint n = min(REC_CHUNK, tiles - cx * REC_CHUNK);
    const uint entries = n * C;
    const bool reference = (rp.flags & REC_REFERENCE) != 0u;

    const int x0 = int(t * 8u), y = int(ty * 8u + row);
    const bool inside = t < tiles && y < int(rp.height);

    uint4 z[8];
    for (int dx = 0; dx < 8; dx++)
        z[dx] = uint4(0);

    if (inside) {
        uint4 left = !reference && x0 > 0 ? rec_codes(int2(x0 - 1, y), false, rp, src, src2) : uint4(0);
        for (int dx = 0; dx < 8; dx++) {
            if (x0 + dx < int(rp.width)) {
                const int2 p = int2(x0 + dx, y);
                const uint4 v = rec_codes(p, false, rp, src, src2);
                z[dx] = v - (reference ? rec_codes(p, true, rp, src, src2) : left);
                left = v;
            }
        }
    }

    if (!reference) {
        if (simd_size >= 8u) {
            for (uint c = 0; c < 4; c++) {
                if (c < C) {
                    for (int dx = 0; dx < 8; dx++) {
                        uint val = z[dx][c];
                        uint above = simd_shuffle_up(val, 1);
                        if (row != 0u && simd_lane >= 1u)
                            z[dx][c] = val - above;
                    }
                }
            }
        } else {
            for (uint c = 0; c < 4; c++) {
                if (c < C) {
                    for (int dx = 0; dx < 8; dx++)
                        atomic_store_explicit(&rec_mem[uint(dx) * 256u + gi], z[dx][c], memory_order_relaxed);
                    threadgroup_barrier(mem_flags::mem_threadgroup);
                    if (row != 0u) {
                        for (int dx = 0; dx < 8; dx++) {
                            uint prev = atomic_load_explicit(&rec_mem[uint(dx) * 256u + gi - 1u], memory_order_relaxed);
                            z[dx][c] -= prev;
                        }
                    }
                    threadgroup_barrier(mem_flags::mem_threadgroup);
                }
            }
        }
    }

    uint4 m = uint4(0);
    for (int dx = 0; dx < 8; dx++) {
        for (uint c = 0; c < 4; c++)
            if (c < C)
                z[dx][c] = rec_zigzag(z[dx][c], rec_width(c, rp));
        m |= z[dx];
    }

    for (uint w = gi; w < entries * 33u; w += 256u)
        atomic_store_explicit(&rec_mem[w], 0u, memory_order_relaxed);
    if (gi < REC_ENTRIES)
        atomic_store_explicit(&rec_info[gi], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint c = 0; c < 4; c++) {
        if (j < n && c < C) {
            const uint k = j * C + c;
            if (m[c] != 0u)
                atomic_fetch_or_explicit(&rec_info[k], m[c], memory_order_relaxed);
            for (int dx = 0; dx < 8; dx++) {
                const uint bits = rec_bits(z[dx][c]);
                if (bits != 0u)
                    atomic_fetch_add_explicit(&rec_mem[k * 33u + bits], 1u, memory_order_relaxed);
            }
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (gi < entries) {
        const uint B = rec_bits(atomic_load_explicit(&rec_info[gi], memory_order_relaxed));
        uint best = 64u * B, b = B, above = 0u;
        for (int k = int(B) - 1; k >= 0; k--) {
            above += atomic_load_explicit(&rec_mem[gi * 33u + uint(k) + 1u], memory_order_relaxed);
            const uint cost = 64u * (uint(k) + 1u) + above * (B - uint(k)) + 8u;
            if (cost < best) {
                best = cost;
                b = uint(k);
            }
        }
        atomic_store_explicit(&rec_info[gi], b | (b < B ? (1u << 8) : 0u) | ((B - b) << 16), memory_order_relaxed);
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint c = 0; c < 4; c++) {
        if (j < n && c < C) {
            const uint k = j * C + c;
            const uint info = atomic_load_explicit(&rec_info[k], memory_order_relaxed);
            const uint b = info & 0xFFu;
            uint count = 0u;
            if ((info & 0x100u) != 0u) {
                for (int dx = 0; dx < 8; dx++)
                    count += rec_bits(z[dx][c]) > b ? 1u : 0u;
            }
            atomic_store_explicit(&rec_mem[k * 8u + row], count, memory_order_relaxed);
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (gi < REC_ENTRIES) {
        uint fixed = 0u, extra = 0u, flag = 0u;
        if (gi < entries) {
            const uint info = atomic_load_explicit(&rec_info[gi], memory_order_relaxed);
            flag = (info >> 8) & 1u;
            fixed = 2u * ((info & 0xFFu) + flag);
            if (flag != 0u) {
                for (uint r = 0; r < 8u; r++)
                    extra += atomic_load_explicit(&rec_mem[gi * 8u + r], memory_order_relaxed) * (info >> 16);
            }
        }
        rec_fixed[gi] = fixed;
        rec_extra[gi] = extra;
        rec_flag[gi] = flag;
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    for (uint step = 1u; step < REC_ENTRIES; step <<= 1u) {
        uint3 add = uint3(0);
        if (gi < REC_ENTRIES && gi >= step)
            add = uint3(rec_fixed[gi - step], rec_extra[gi - step], rec_flag[gi - step]);
        threadgroup_barrier(mem_flags::mem_threadgroup);
        if (gi < REC_ENTRIES) {
            rec_fixed[gi] += add.x;
            rec_extra[gi] += add.y;
            rec_flag[gi] += add.z;
        }
        threadgroup_barrier(mem_flags::mem_threadgroup);
    }

    const uint header = (entries + 3u) / 4u;
    const uint fixed_words = rec_fixed[REC_ENTRIES - 1u];
    const uint list_words = (rec_flag[REC_ENTRIES - 1u] + 3u) / 4u;
    const uint extra_bits = rec_extra[REC_ENTRIES - 1u];
    const uint total = header + fixed_words + list_words + (extra_bits + 31u) / 32u;

    for (uint w = REC_ROWS + gi; w < REC_ROWS + total - header; w += 256u)
        atomic_store_explicit(&rec_mem[w], 0u, memory_order_relaxed);
    threadgroup_barrier(mem_flags::mem_threadgroup);

    if (gi == 0u) {
        uint base = atomic_fetch_add_explicit(&record_slot[0], total, memory_order_relaxed);
        rec_base = base;
        const uint entry = rp.table + 2u * (ty * chunks + cx);
        atomic_store_explicit(&record_slot[entry], base, memory_order_relaxed);
        atomic_store_explicit(&record_slot[entry + 1u], total, memory_order_relaxed);
    }
    if (gi < entries) {
        const uint info = atomic_load_explicit(&rec_info[gi], memory_order_relaxed);
        if ((info & 0x100u) != 0u) {
            const uint i = rec_flag[gi] - 1u;
            atomic_fetch_or_explicit(&rec_mem[REC_ROWS + fixed_words + i / 4u],
                                     (info >> 16) << (8u * (i % 4u)), memory_order_relaxed);
        }
    }

    for (uint c = 0; c < 4; c++) {
        if (j < n && c < C) {
            const uint k = j * C + c;
            const uint info = atomic_load_explicit(&rec_info[k], memory_order_relaxed);
            if ((info & 0x1FFu) == 0u)
                continue;
            const uint b = info & 0xFFu, flag = (info >> 8) & 1u, e = info >> 16;
            const uint w = b + flag;
            const uint at = k == 0u ? 0u : rec_fixed[k - 1u];
            uint extra_at = 32u * (fixed_words + list_words) + (k == 0u ? 0u : rec_extra[k - 1u]);
            for (uint r = 0; r < row; r++)
                extra_at += atomic_load_explicit(&rec_mem[k * 8u + r], memory_order_relaxed) * e;
            const uint low = b == 32u ? 0xFFFFFFFFu : (1u << b) - 1u;
            uint word = at + (8u * w * row) / 32u, shift = (8u * w * row) % 32u, acc = 0u;
            for (int dx = 0; dx < 8; dx++) {
                uint v = z[dx][c] & low;
                if (flag != 0u && rec_bits(z[dx][c]) > b) {
                    v |= 1u << b;
                    rec_put(rec_mem, extra_at, z[dx][c] >> b, e);
                    extra_at += e;
                }
                acc |= v << shift;
                if (shift + w >= 32u) {
                    atomic_fetch_or_explicit(&rec_mem[REC_ROWS + word], acc, memory_order_relaxed);
                    word++;
                    const uint placed = 32u - shift;
                    acc = placed < 32u ? (v >> placed) : 0u;
                    shift = shift + w - 32u;
                } else {
                    shift += w;
                }
            }
            if (shift > 0u)
                atomic_fetch_or_explicit(&rec_mem[REC_ROWS + word], acc, memory_order_relaxed);
        }
    }
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const uint base = rec_base;
    for (uint w = gi; w < total; w += 256u) {
        uint word = 0u;
        if (w < header) {
            for (uint k = 0; k < 4u; k++) {
                const uint i = 4u * w + k;
                if (i < entries) {
                    const uint info = atomic_load_explicit(&rec_info[i], memory_order_relaxed);
                    word |= ((info & 0xFFu) | ((info >> 1) & 0x80u)) << (8u * k);
                }
            }
        } else {
            word = atomic_load_explicit(&rec_mem[REC_ROWS + w - header], memory_order_relaxed);
        }
        atomic_store_explicit(&record_slot[base + w], word, memory_order_relaxed);
    }
}
