# SPDX-License-Identifier: GPL-3.0-only
"""Evaluate 1440p 4x FP8 gate and enforce 1080p-only approval on NO-GO."""

from __future__ import annotations

import argparse
import json
from pathlib import Path


def evaluate_gate(metrics: dict) -> tuple[bool, dict]:
    checks = {
        "fp8_kernels_gt_0": int(metrics.get("fp8_kernels", 0)) > 0,
        "p95_4x_3frames_le_8ms": (
            metrics.get("fp8_4x_p95_ms") is not None
            and float(metrics["fp8_4x_p95_ms"]) <= 8.0
        ),
        "speedup_ge_10pct": float(metrics.get("speedup_pct", 0.0)) >= 10.0,
        "psnr_drop_le_0_3db": float(metrics.get("psnr_drop_db", 99.0)) <= 0.3,
        "lpips_delta_le_0_005": float(metrics.get("lpips_delta", 99.0)) <= 0.005,
        "hud_no_degradation": not bool(metrics.get("hud_degraded", False)),
    }
    return all(checks.values()), checks


def apply_policy(manifest_path: Path, report_path: Path, metrics: dict) -> dict:
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    go, checks = evaluate_gate(metrics)
    manifest["fp8_go"] = go
    manifest["policy"] = "1440p-fp8-go" if go else "1080p-only-when-fp8-nogo"

    for entry in manifest.get("engines", []):
        profile = entry.get("profile", "")
        if profile == "1440p":
            if go and entry.get("precision") == "fp8":
                entry["approved"] = True
            else:
                # When NO-GO, every 1440p engine (including 1440p 2x half) is blocked.
                entry["approved"] = False
        elif profile == "1080p" and entry.get("precision") == "fp16":
            entry["approved"] = bool(entry.get("sha256"))

    manifest_path.write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    report = {
        "schema_version": 1,
        "fp8_go": go,
        "policy": manifest["policy"],
        "checks": checks,
        "metrics": metrics,
        "approved_profiles": [
            e["name"] for e in manifest.get("engines", []) if e.get("approved")
        ],
        "blocked_1440p_profiles": [
            e["name"]
            for e in manifest.get("engines", [])
            if e.get("profile") == "1440p" and not e.get("approved")
        ],
    }
    report_path.write_text(json.dumps(report, indent=2), encoding="utf-8")
    return report


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--report", required=True)
    parser.add_argument("--summary", default="")
    parser.add_argument("--fp16-p95-ms", type=float, default=10.12)
    parser.add_argument("--psnr-drop-db", type=float, default=0.0)
    parser.add_argument("--lpips-delta", type=float, default=0.0)
    parser.add_argument("--hud-degraded", action="store_true")
    args = parser.parse_args()

    summary = {}
    if args.summary and Path(args.summary).exists():
        summary = json.loads(Path(args.summary).read_text(encoding="utf-8"))
    fp8_p95 = summary.get("p95_3x_ms")
    fp8_kernels = int(summary.get("fp8_kernels", 0))
    speedup_pct = (
        ((args.fp16_p95_ms - fp8_p95) / args.fp16_p95_ms) * 100.0
        if fp8_p95 is not None and args.fp16_p95_ms > 0
        else 0.0
    )
    metrics = {
        "fp8_kernels": fp8_kernels,
        "fp16_4x_p95_ms": args.fp16_p95_ms,
        "fp8_4x_p95_ms": fp8_p95,
        "speedup_pct": round(speedup_pct, 2),
        "psnr_drop_db": args.psnr_drop_db,
        "lpips_delta": args.lpips_delta,
        "hud_degraded": args.hud_degraded,
    }
    report = apply_policy(Path(args.manifest), Path(args.report), metrics)
    print(json.dumps(report))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
