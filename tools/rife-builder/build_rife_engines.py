# SPDX-License-Identifier: GPL-3.0-only
"""Offline TensorRT 10.8 builder for Practical-RIFE v4.26 engines.

Builds Practical-RIFE v4.26 FP16 TensorRT 10.8 engines inside an exclusive GPU
build slot (build.lock), enforcing FP32 I/O tensors and generating
rife-engines.json with SHA-256 checksums and the 1080p-only approval policy
when FP8 gate validation is NO-GO.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import msvcrt
import os
import subprocess
import sys
import types
from contextlib import contextmanager
from pathlib import Path

EXPECTED_FLOWNET_SHA256 = (
    "45c7f74156704769dc9f85cfcaf8552e1e926f9399dcfa3a553dee88fac6f53f"
)

PROFILES = [
    {
        "name": "rife426_1080p_full_fp16",
        "profile": "1080p",
        "width": 1920,
        "height": 1080,
        "padWidth": 1920,
        "padHeight": 1088,
        "flowMode": "full",
        "precision": "fp16",
        "tensorPrecision": "FP32",
        "default_approved": True,
    },
    {
        "name": "rife426_1080p_half_fp16",
        "profile": "1080p",
        "width": 1920,
        "height": 1080,
        "padWidth": 1920,
        "padHeight": 1088,
        "flowMode": "half",
        "precision": "fp16",
        "tensorPrecision": "FP32",
        "default_approved": True,
    },
    {
        "name": "rife426_1440p_full_fp16",
        "profile": "1440p",
        "width": 2560,
        "height": 1440,
        "padWidth": 2560,
        "padHeight": 1472,
        "flowMode": "full",
        "precision": "fp16",
        "tensorPrecision": "FP32",
        "default_approved": False,
    },
    {
        "name": "rife426_1440p_half_fp16",
        "profile": "1440p",
        "width": 2560,
        "height": 1440,
        "padWidth": 2560,
        "padHeight": 1472,
        "flowMode": "half",
        "precision": "fp16",
        "tensorPrecision": "FP32",
        "default_approved": False,
    },
]


def pad64(value: int) -> int:
    return ((value + 63) // 64) * 64


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest().lower()


def check_live_processes() -> None:
    res = subprocess.run(
        ["tasklist", "/FO", "CSV", "/NH"],
        capture_output=True,
        text=True,
        check=False,
    )
    running = res.stdout.lower()
    for forbidden in ("obs64.exe", "obs-nr-fg-presenter.exe", "presentmon.exe"):
        if forbidden in running:
            raise RuntimeError(
                f"Refusing RIFE GPU engine build while {forbidden} is running"
            )


@contextmanager
def exclusive_gpu_slot(out_dir: Path):
    out_dir.mkdir(parents=True, exist_ok=True)
    lock_path = out_dir / "build.lock"
    with lock_path.open("a+b") as lockf:
        lockf.seek(0)
        try:
            msvcrt.locking(lockf.fileno(), msvcrt.LK_NBLCK, 1)
        except OSError as exc:
            raise RuntimeError(f"Exclusive GPU build slot busy: {lock_path}") from exc
        try:
            yield lock_path
        finally:
            lockf.seek(0)
            msvcrt.locking(lockf.fileno(), msvcrt.LK_UNLCK, 1)


def load_rife_ifnet(weights_dir: Path):
    import torch
    import torch.nn as nn
    import torch.nn.functional as F

    train_log = (
        weights_dir / "train_log"
        if (weights_dir / "train_log" / "flownet.pkl").exists()
        else weights_dir
    )
    flownet_path = train_log / "flownet.pkl"
    if not flownet_path.exists():
        raise FileNotFoundError(f"Missing Practical-RIFE v4.26 flownet.pkl in {train_log}")
    actual_sha = sha256_file(flownet_path)
    if actual_sha != EXPECTED_FLOWNET_SHA256:
        raise RuntimeError(
            f"flownet.pkl SHA-256 mismatch: expected {EXPECTED_FLOWNET_SHA256}, got {actual_sha}"
        )

    def warp_clean(x: torch.Tensor, flow: torch.Tensor) -> torch.Tensor:
        b, _, h, w = x.shape
        hh = (
            torch.linspace(-1.0, 1.0, h, device=x.device, dtype=x.dtype)
            .view(1, 1, h, 1)
            .expand(b, 1, h, w)
        )
        ww = (
            torch.linspace(-1.0, 1.0, w, device=x.device, dtype=x.dtype)
            .view(1, 1, 1, w)
            .expand(b, 1, h, w)
        )
        grid_base = torch.cat([ww, hh], 1)
        norm_flow = torch.cat(
            [
                flow[:, 0:1] / ((w - 1.0) / 2.0),
                flow[:, 1:2] / ((h - 1.0) / 2.0),
            ],
            1,
        )
        g = (grid_base + norm_flow).permute(0, 2, 3, 1)
        return F.grid_sample(
            input=x,
            grid=g,
            mode="bilinear",
            padding_mode="border",
            align_corners=True,
        )

    model_mod = types.ModuleType("model")
    warplayer_mod = types.ModuleType("model.warplayer")
    warplayer_mod.warp = warp_clean
    sys.modules["model"] = model_mod
    sys.modules["model.warplayer"] = warplayer_mod
    sys.path.insert(0, str(train_log))

    from IFNet_HDv3 import IFNet  # type: ignore

    class RifeWrapper(nn.Module):
        def __init__(self, net: nn.Module, half_flow: bool):
            super().__init__()
            self.net = net
            self.half_flow = half_flow

        def forward(
            self, img0: torch.Tensor, img1: torch.Tensor, timestep: torch.Tensor
        ) -> torch.Tensor:
            if not self.half_flow:
                x = torch.cat((img0, img1), 1)
                _, _, merged = self.net(
                    x,
                    timestep,
                    [16, 8, 4, 2, 1],
                    training=False,
                    fastmode=True,
                    ensemble=False,
                )
                return torch.clamp(merged[-1], 0.0, 1.0)
            _, _, h, w = img0.shape
            h2, w2 = h // 2, w // 2
            img0_h = F.interpolate(img0, size=(h2, w2), mode="bilinear", align_corners=False)
            img1_h = F.interpolate(img1, size=(h2, w2), mode="bilinear", align_corners=False)
            ph = (64 - (h2 % 64)) % 64
            pw = (64 - (w2 % 64)) % 64
            if ph or pw:
                img0_h = F.pad(img0_h, (0, pw, 0, ph), mode="replicate")
                img1_h = F.pad(img1_h, (0, pw, 0, ph), mode="replicate")
            x_h = torch.cat((img0_h, img1_h), 1)
            flow_list, mask_h, _ = self.net(
                x_h,
                timestep,
                [16, 8, 4, 2, 1],
                training=False,
                fastmode=True,
                ensemble=False,
            )
            flow_h = flow_list[-1][:, :, :h2, :w2]
            flow = (
                F.interpolate(flow_h, size=(h, w), mode="bilinear", align_corners=False)
                * 2.0
            )
            mask = torch.sigmoid(
                F.interpolate(
                    mask_h[:, :, :h2, :w2], size=(h, w), mode="bilinear", align_corners=False
                )
            )
            w0 = warp_clean(img0, flow[:, :2])
            w1 = warp_clean(img1, flow[:, 2:4])
            return torch.clamp(w0 * mask + w1 * (1.0 - mask), 0.0, 1.0)

    net = IFNet()
    sd = torch.load(flownet_path, map_location="cpu")
    sd = {k.replace("module.", ""): v for k, v in sd.items()}
    net.load_state_dict(sd, strict=False)
    net.eval()
    return RifeWrapper, net


def export_onnx(wrapper, out_onnx: Path, pad_w: int, pad_h: int) -> None:
    import torch

    out_onnx.parent.mkdir(parents=True, exist_ok=True)
    i0 = torch.zeros((1, 3, pad_h, pad_w), dtype=torch.float32)
    i1 = torch.zeros((1, 3, pad_h, pad_w), dtype=torch.float32)
    ts = torch.tensor([[[[0.5]]]], dtype=torch.float32)
    torch.onnx.export(
        wrapper,
        (i0, i1, ts),
        str(out_onnx),
        input_names=["img0", "img1", "timestep"],
        output_names=["output"],
        opset_version=17,
        dynamo=False,
    )


def build_engines(args: argparse.Namespace) -> dict:
    check_live_processes()
    out_dir = Path(args.out_dir).resolve()
    weights_dir = Path(args.weights_dir).resolve()
    builder_exe = Path(args.builder_exe).resolve()
    trt_bin = Path(args.trt_bin).resolve() if args.trt_bin else None
    work_dir = Path(args.onnx_dir).resolve() if args.onnx_dir else (out_dir / "_onnx")
    work_dir.mkdir(parents=True, exist_ok=True)

    RifeWrapper, net = load_rife_ifnet(weights_dir)
    selected = PROFILES
    if args.only_approved:
        selected = [p for p in PROFILES if p["default_approved"]]

    entries = []
    with exclusive_gpu_slot(out_dir):
        for spec in selected:
            name = spec["name"]
            pw = pad64(spec["width"])
            ph = pad64(spec["height"])
            assert pw == spec["padWidth"] and ph == spec["padHeight"]
            onnx_path = work_dir / f"{name}.onnx"
            engine_path = out_dir / f"{name}.engine"
            inspect_path = out_dir / f"{name}.inspect.json"

            wrapper = RifeWrapper(net, half_flow=(spec["flowMode"] == "half")).eval()
            export_onnx(wrapper, onnx_path, pw, ph)

            cmd = [
                str(builder_exe),
                "--onnx",
                str(onnx_path),
                "--engine",
                str(engine_path),
                "--fp16",
                "--inspect-json",
                str(inspect_path),
            ]
            if trt_bin:
                cmd += ["--trt-bin", str(trt_bin)]
            if not (args.skip_existing and engine_path.exists() and engine_path.stat().st_size > 0):
                subprocess.run(cmd, check=True)

            entries.append(
                {
                    "name": name,
                    "profile": spec["profile"],
                    "file": engine_path.name,
                    "width": spec["width"],
                    "height": spec["height"],
                    "padWidth": pw,
                    "padHeight": ph,
                    "flowMode": spec["flowMode"],
                    "precision": spec["precision"],
                    "tensorPrecision": spec["tensorPrecision"],
                    "approved": bool(spec["default_approved"]),
                    "sizeBytes": engine_path.stat().st_size,
                    "sha256": sha256_file(engine_path),
                }
            )

        # Ensure non-built 1440p profiles remain explicitly unapproved unless overridden later by verify_rife_fp8.
        built_names = {e["name"] for e in entries}
        for spec in PROFILES:
            if spec["name"] not in built_names:
                entries.append(
                    {
                        "name": spec["name"],
                        "profile": spec["profile"],
                        "file": f"{spec['name']}.engine",
                        "width": spec["width"],
                        "height": spec["height"],
                        "padWidth": spec["padWidth"],
                        "padHeight": spec["padHeight"],
                        "flowMode": spec["flowMode"],
                        "precision": spec["precision"],
                        "tensorPrecision": spec["tensorPrecision"],
                        "approved": False,
                        "sizeBytes": 0,
                        "sha256": "",
                    }
                )

        manifest = {
            "schema_version": 1,
            "rife_version": "4.26",
            "flownet_sha256": EXPECTED_FLOWNET_SHA256,
            "trt_version": "10.8.0.43",
            "fp8_go": False,
            "policy": "1080p-only-when-fp8-nogo",
            "engines": entries,
        }
        (out_dir / "rife-engines.json").write_text(
            json.dumps(manifest, indent=2), encoding="utf-8"
        )
        return manifest


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--weights-dir", required=True)
    parser.add_argument("--builder-exe", required=True)
    parser.add_argument("--trt-bin", default="")
    parser.add_argument("--onnx-dir", default="")
    parser.add_argument("--only-approved", action="store_true")
    parser.add_argument("--skip-existing", action="store_true")
    args = parser.parse_args()
    manifest = build_engines(args)
    print(f"Wrote {len(manifest['engines'])} entries to rife-engines.json (fp8_go={manifest['fp8_go']})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
