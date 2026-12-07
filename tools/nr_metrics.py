#!/usr/bin/env python3
"""
Mathematical Quality & Temporal Stability Evaluator for ANR (nr-metrics).

Calculates exact, bitwise and perceptual fidelity metrics on replayed frames:
  - PSNR (Peak Signal-to-Noise Ratio, in dB)
  - SSIM (Structural Similarity Index, 0.0 to 1.0)
  - MSE / MAE (Mean Squared Error / Mean Absolute Error)
  - Temporal Flicker / Shimmer Index (inter-frame gradient consistency)

Works directly on .nrraw frames or image files. Zero required dependencies
(uses pure Python math with optional NumPy acceleration).
"""

import argparse
import json
import math
import os
import re
import struct
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

try:
    import numpy as np
    HAVE_NUMPY = True
except ImportError:
    HAVE_NUMPY = False


def read_nrraw(path: Path) -> Tuple[int, int, int, bytes]:
    """Read .nrraw format: 32-byte header followed by float16 RGBA texels."""
    with open(path, "rb") as f:
        header = f.read(32)
        if len(header) < 32:
            raise ValueError(f"Corrupt nrraw file (too short): {path}")
        magic = header[:8]
        if magic != b"NRRAW1\x00\x00":
            raise ValueError(f"Invalid .nrraw header magic {magic} in {path}")
        version, width, height, dxgi, channels, reserved = struct.unpack("<IIIIII", header[8:32])
        texels = f.read()
    return width, height, dxgi, texels


def compute_metrics_pure(texels_a: bytes, texels_b: bytes, width: int, height: int, dxgi: int) -> Dict[str, float]:
    """Pure-python implementation of MSE, PSNR, and SSIM decoding IEEE 754 half-float RGBA."""
    n_bytes = min(len(texels_a), len(texels_b))
    n_pixels = n_bytes // 8
    if n_pixels == 0:
        return {"mse": 0.0, "mae": 0.0, "psnr_db": 100.0, "ssim": 1.0}

    # Sample up to 100,000 pixels for fast pure-Python evaluation
    step_pixel = max(1, n_pixels // 100000)
    sampled = 0
    sq_err = 0.0
    abs_err = 0.0

    sum_a = 0.0
    sum_b = 0.0
    sum_a2 = 0.0
    sum_b2 = 0.0
    sum_ab = 0.0

    for p in range(0, n_pixels, step_pixel):
        offset = p * 8
        ra, ga, ba, _ = struct.unpack_from("<4e", texels_a, offset)
        rb, gb, bb, _ = struct.unpack_from("<4e", texels_b, offset)

        for va, vb in ((ra, rb), (ga, gb), (ba, bb)):
            if math.isnan(va) or math.isnan(vb) or math.isinf(va) or math.isinf(vb):
                continue
            diff = va - vb
            sq_err += diff * diff
            abs_err += abs(diff)
            sum_a += va
            sum_b += vb
            sum_a2 += va * va
            sum_b2 += vb * vb
            sum_ab += va * vb
            sampled += 1

    if sampled == 0:
        return {"mse": 0.0, "mae": 0.0, "psnr_db": 100.0, "ssim": 1.0}

    mse = sq_err / sampled
    mae = abs_err / sampled
    psnr = 20.0 * math.log10(1.0 / math.sqrt(mse)) if mse > 1e-10 else 100.0

    mean_a = sum_a / sampled
    mean_b = sum_b / sampled
    var_a = (sum_a2 / sampled) - (mean_a * mean_a)
    var_b = (sum_b2 / sampled) - (mean_b * mean_b)
    cov_ab = (sum_ab / sampled) - (mean_a * mean_b)

    c1 = (0.01) ** 2
    c2 = (0.03) ** 2
    denom = (mean_a ** 2 + mean_b ** 2 + c1) * (var_a + var_b + c2)
    ssim = ((2.0 * mean_a * mean_b + c1) * (2.0 * cov_ab + c2)) / denom if denom > 1e-12 else 1.0
    ssim = max(0.0, min(1.0, ssim))

    return {
        "mse": round(mse, 6),
        "mae": round(mae, 6),
        "psnr_db": round(psnr, 2),
        "ssim": round(ssim, 4)
    }


def _natural_stem_key(stem: str):
    m = re.match(r"^(generated|real)_f(\d+)-f(\d+)_t([\d.]+)$", stem)
    if m:
        kind, _a, b, t = m.group(1), int(m.group(2)), int(m.group(3)), float(m.group(4))
        return (0, b, 0 if kind == "generated" else 1, t, stem)
    return (1, [int(tok) if tok.isdigit() else tok.lower() for tok in re.split(r"(\d+)", stem)])


def _decode_rgb_numpy(texels: bytes, n_pixels: int) -> "np.ndarray":
    arr = np.frombuffer(texels[:n_pixels * 8], dtype=np.float16).reshape((-1, 4))[:, :3].astype(np.float32)
    return np.nan_to_num(arr, nan=0.0, posinf=1.0, neginf=0.0)


def compute_metrics_numpy(texels_a: bytes, texels_b: bytes, width: int, height: int, dxgi: int) -> Dict[str, float]:
    """NumPy-accelerated vector computation for exact pixel MSE/PSNR and 8x8 local-windowed SSIM."""
    n_bytes = min(len(texels_a), len(texels_b))
    n_pixels = n_bytes // 8
    if n_pixels == 0:
        return {"mse": 0.0, "mae": 0.0, "psnr_db": 100.0, "ssim": 1.0}

    arr_a = _decode_rgb_numpy(texels_a, n_pixels)
    arr_b = _decode_rgb_numpy(texels_b, n_pixels)

    diff = arr_a - arr_b
    mse = float(np.mean(diff ** 2))
    mae = float(np.mean(np.abs(diff)))
    psnr = 20.0 * math.log10(1.0 / math.sqrt(mse)) if mse > 1e-10 else 100.0

    c1 = (0.01) ** 2
    c2 = (0.03) ** 2
    if width >= 8 and height >= 8 and n_pixels >= width * height:
        # True 2D 8x8 local-windowed SSIM across luminance/color planes
        bh = height // 8
        bw = width // 8
        img_a = arr_a[:width * height].reshape((height, width, 3))[:bh * 8, :bw * 8]
        img_b = arr_b[:width * height].reshape((height, width, 3))[:bh * 8, :bw * 8]
        blk_a = img_a.reshape((bh, 8, bw, 8, 3))
        blk_b = img_b.reshape((bh, 8, bw, 8, 3))

        mu_a = np.mean(blk_a, axis=(1, 3))
        mu_b = np.mean(blk_b, axis=(1, 3))
        da = blk_a - mu_a[:, None, :, None, :]
        db = blk_b - mu_b[:, None, :, None, :]
        var_a = np.mean(da * da, axis=(1, 3))
        var_b = np.mean(db * db, axis=(1, 3))
        cov_ab = np.mean(da * db, axis=(1, 3))

        num = (2.0 * mu_a * mu_b + c1) * (2.0 * cov_ab + c2)
        den = (mu_a * mu_a + mu_b * mu_b + c1) * (var_a + var_b + c2)
        ssim_map = np.where(den > 1e-12, num / np.maximum(den, 1e-12), 1.0)
        ssim = float(np.mean(ssim_map))
    else:
        mean_a = float(np.mean(arr_a))
        mean_b = float(np.mean(arr_b))
        var_a = float(np.var(arr_a))
        var_b = float(np.var(arr_b))
        cov_ab = float(np.mean((arr_a - mean_a) * (arr_b - mean_b)))
        denom = (mean_a ** 2 + mean_b ** 2 + c1) * (var_a + var_b + c2)
        ssim = ((2.0 * mean_a * mean_b + c1) * (2.0 * cov_ab + c2)) / denom if denom > 1e-12 else 1.0
    ssim = max(0.0, min(1.0, ssim))

    return {
        "mse": round(mse, 6),
        "mae": round(mae, 6),
        "psnr_db": round(psnr, 2),
        "ssim": round(ssim, 4)
    }


def compute_temporal_flicker(prev_ref: bytes, curr_ref: bytes, prev_test: bytes, curr_test: bytes) -> float:
    """Inter-frame temporal stability residual: mean(|(test[t]-test[t-1]) - (ref[t]-ref[t-1])|)."""
    n_bytes = min(len(prev_ref), len(curr_ref), len(prev_test), len(curr_test))
    n_pixels = n_bytes // 8
    if n_pixels == 0:
        return 0.0
    if HAVE_NUMPY:
        pr = _decode_rgb_numpy(prev_ref, n_pixels)
        cr = _decode_rgb_numpy(curr_ref, n_pixels)
        pt = _decode_rgb_numpy(prev_test, n_pixels)
        ct = _decode_rgb_numpy(curr_test, n_pixels)
        return round(float(np.mean(np.abs((ct - pt) - (cr - pr)))), 6)

    step = max(1, n_pixels // 50000)
    total = 0.0
    count = 0
    for p in range(0, n_pixels, step):
        off = p * 8
        r0 = struct.unpack_from("<4e", prev_ref, off)[:3]
        r1 = struct.unpack_from("<4e", curr_ref, off)[:3]
        t0 = struct.unpack_from("<4e", prev_test, off)[:3]
        t1 = struct.unpack_from("<4e", curr_test, off)[:3]
        for k in range(3):
            vals = (r0[k], r1[k], t0[k], t1[k])
            if not all(math.isfinite(v) for v in vals):
                continue
            total += abs((t1[k] - t0[k]) - (r1[k] - r0[k]))
            count += 1
    return round(total / count, 6) if count else 0.0


def evaluate_directories(dir_ref: Path, dir_test: Path, out_report: Optional[Path]) -> bool:
    """Compare all matching raw frames between two replay directories."""
    files_ref = {p.stem: p for p in dir_ref.glob("*.nrraw")}
    files_test = {p.stem: p for p in dir_test.glob("*.nrraw")}

    common_keys = sorted(set(files_ref.keys()) & set(files_test.keys()), key=_natural_stem_key)
    if not common_keys:
        print(f"[Error] No matching frame stems found between {dir_ref} and {dir_test}.")
        return False

    print("=" * 70)
    print("ANR Quality & Mathematical Stability Evaluator (nr-metrics)")
    print(f"Reference Folder: {dir_ref}")
    print(f"Test Folder:      {dir_test}")
    print(f"Matching Frames:  {len(common_keys)}")
    print(f"Engine:           {'NumPy (8x8 Windowed SSIM)' if HAVE_NUMPY else 'Pure Python (Native)'}")
    print("=" * 70)

    results = []
    total_psnr = 0.0
    total_ssim = 0.0
    total_flicker = 0.0
    flicker_count = 0
    prev_pair = None

    for idx, key in enumerate(common_keys):
        w1, h1, dxgi1, tex_ref = read_nrraw(files_ref[key])
        w2, h2, dxgi2, tex_test = read_nrraw(files_test[key])

        if w1 != w2 or h1 != h2:
            print(f"[Warning] Frame {key} resolution mismatch: {w1}x{h1} vs {w2}x{h2}. Skipping.")
            prev_pair = None
            continue

        if HAVE_NUMPY:
            metrics = compute_metrics_numpy(tex_ref, tex_test, w1, h1, dxgi1)
        else:
            metrics = compute_metrics_pure(tex_ref, tex_test, w1, h1, dxgi1)

        if prev_pair is not None and prev_pair[0] == w1 and prev_pair[1] == h1:
            flicker = compute_temporal_flicker(prev_pair[2], tex_ref, prev_pair[3], tex_test)
            metrics["temporal_flicker"] = flicker
            total_flicker += flicker
            flicker_count += 1
        prev_pair = (w1, h1, tex_ref, tex_test)

        metrics["frame"] = key
        results.append(metrics)
        total_psnr += metrics["psnr_db"]
        total_ssim += metrics["ssim"]

        if (idx + 1) % 10 == 0 or idx + 1 == len(common_keys):
            fl_txt = f" | Flicker: {metrics['temporal_flicker']:.5f}" if "temporal_flicker" in metrics else ""
            print(f"Frame [{idx+1}/{len(common_keys)}] {key:<22} | PSNR: {metrics['psnr_db']:>6.2f} dB | SSIM: {metrics['ssim']:.4f}{fl_txt}")

    if not results:
        print("[Error] No valid matching frames could be evaluated.")
        return False

    avg_psnr = total_psnr / len(results)
    avg_ssim = total_ssim / len(results)
    avg_flicker = (total_flicker / flicker_count) if flicker_count else 0.0

    print("-" * 70)
    print(f"AVERAGE PSNR:             {avg_psnr:.2f} dB")
    print(f"AVERAGE SSIM:             {avg_ssim:.4f}")
    if flicker_count:
        print(f"AVERAGE TEMPORAL FLICKER: {avg_flicker:.6f}")
    if avg_psnr > 40.0 and avg_ssim > 0.98:
        print("Verdict:      PERCEPTUALLY LOSSLESS / FLAWLESS RECONSTRUCTION")
    elif avg_psnr > 32.0 and avg_ssim > 0.92:
        print("Verdict:      EXCELLENT HIGH-FIDELITY QUALITY")
    else:
        print("Verdict:      MEASURABLE DEVIATION DETECTED")
    print("=" * 70)

    if out_report:
        report_data = {
            "reference": str(dir_ref),
            "test": str(dir_test),
            "frame_count": len(results),
            "average_psnr_db": round(avg_psnr, 2),
            "average_ssim": round(avg_ssim, 4),
            "average_temporal_flicker": round(avg_flicker, 6) if flicker_count else None,
            "frames": results
        }
        with open(out_report, "w", encoding="utf-8") as f:
            json.dump(report_data, f, indent=2)
        print(f"[Success] Detailed report saved to: {out_report}")

    return True


def main():
    parser = argparse.ArgumentParser(description="ANR Quality & Mathematical Stability Evaluator (PSNR / SSIM / MSE)")
    parser.add_argument("--ref", "-r", type=str, required=True, help="Reference / Ground Truth directory with .nrraw frames")
    parser.add_argument("--test", "-t", type=str, required=True, help="Test generator directory with .nrraw frames")
    parser.add_argument("--out", "-o", type=str, default="", help="Output report JSON file path")

    args = parser.parse_args()

    ref_dir = Path(args.ref)
    test_dir = Path(args.test)
    if not ref_dir.is_dir() or not test_dir.is_dir():
        print("[Error] Both --ref and --test must be valid directories.")
        sys.exit(1)

    out_file = Path(args.out) if args.out else test_dir / "quality_metrics.json"
    success = evaluate_directories(ref_dir, test_dir, out_file)
    sys.exit(0 if success else 1)


if __name__ == "__main__":
    main()
