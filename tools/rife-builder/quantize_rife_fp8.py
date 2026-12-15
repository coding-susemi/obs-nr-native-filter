# SPDX-License-Identifier: GPL-3.0-only
"""Q/DQ FP8 quantization and layer inspection helper for Practical-RIFE v4.26."""

from __future__ import annotations

import argparse
import json
import subprocess
from pathlib import Path

from build_rife_engines import (
    exclusive_gpu_slot,
    load_rife_ifnet,
    pad64,
)


def insert_ifblock_conv_qdq(net) -> int:
    import torch
    import torch.nn as nn

    class Fp8QdqConv2d(nn.Module):
        def __init__(self, conv: nn.Conv2d):
            super().__init__()
            self.conv = conv
            self.act_scale = 1.0 / 448.0
            max_w = float(conv.weight.detach().abs().max().item())
            self.w_scale = max(max_w / 448.0, 1e-6)

        def forward(self, x: torch.Tensor) -> torch.Tensor:
            qmax = 448.0
            xq = torch.clamp(torch.round(x / self.act_scale), -qmax, qmax) * self.act_scale
            wq = (
                torch.clamp(torch.round(self.conv.weight / self.w_scale), -qmax, qmax)
                * self.w_scale
            )
            return nn.functional.conv2d(
                xq,
                wq,
                self.conv.bias,
                self.conv.stride,
                self.conv.padding,
                self.conv.dilation,
                self.conv.groups,
            )

    wrapped = 0
    for block_name in ("block0", "block1", "block2", "block3", "block4"):
        block = getattr(net, block_name)
        for rc in block.convblock:
            if isinstance(rc.conv, nn.Conv2d) and rc.conv.kernel_size == (3, 3):
                rc.conv = Fp8QdqConv2d(rc.conv)
                wrapped += 1
    return wrapped


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out-dir", required=True)
    parser.add_argument("--weights-dir", required=True)
    parser.add_argument("--builder-exe", required=True)
    parser.add_argument("--trt-bin", default="")
    parser.add_argument("--width", type=int, default=2560)
    parser.add_argument("--height", type=int, default=1440)
    parser.add_argument("--half-flow", action="store_true")
    parser.add_argument("--benchmark", type=int, default=60)
    args = parser.parse_args()

    import torch

    out_dir = Path(args.out_dir).resolve()
    weights_dir = Path(args.weights_dir).resolve()
    builder_exe = Path(args.builder_exe).resolve()
    pw, ph = pad64(args.width), pad64(args.height)
    flow_tag = "half" if args.half_flow else "full"
    name = f"rife426_1440p_{flow_tag}_fp8_qdq"
    onnx_path = out_dir / "_onnx" / f"{name}.onnx"
    engine_path = out_dir / f"{name}.engine"
    inspect_path = out_dir / f"{name}.inspect.json"
    report_path = out_dir / "fp8_quant_summary.json"

    RifeWrapper, net = load_rife_ifnet(weights_dir)
    qdq_count = insert_ifblock_conv_qdq(net)
    wrapper = RifeWrapper(net, half_flow=args.half_flow).eval()

    onnx_path.parent.mkdir(parents=True, exist_ok=True)
    i0 = torch.zeros((1, 3, ph, pw), dtype=torch.float32)
    i1 = torch.zeros((1, 3, ph, pw), dtype=torch.float32)
    ts = torch.tensor([[[[0.5]]]], dtype=torch.float32)
    torch.onnx.export(
        wrapper,
        (i0, i1, ts),
        str(onnx_path),
        input_names=["img0", "img1", "timestep"],
        output_names=["output"],
        opset_version=17,
        dynamo=False,
    )

    bench_p95_3x = None
    with exclusive_gpu_slot(out_dir):
        cmd = [
            str(builder_exe),
            "--onnx",
            str(onnx_path),
            "--engine",
            str(engine_path),
            "--fp16",
            "--fp8-qdq",
            "--inspect-json",
            str(inspect_path),
            "--benchmark",
            str(args.benchmark),
        ]
        if args.trt_bin:
            cmd += ["--trt-bin", args.trt_bin]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        for line in proc.stdout.splitlines():
            if line.startswith("BENCH_RESULT "):
                for tok in line.split()[1:]:
                    k, v = tok.split("=")
                    if k == "p95_3x_ms":
                        bench_p95_3x = float(v)
        inspect = (
            json.loads(inspect_path.read_text(encoding="utf-8"))
            if inspect_path.exists()
            else {"total_layers": 0, "fp8_kernels": 0}
        )
        summary = {
            "engine": engine_path.name,
            "qdq_conv3x3_count": qdq_count,
            "builder_exit_code": proc.returncode,
            "fp8_kernels": inspect.get("fp8_kernels", 0),
            "total_layers": inspect.get("total_layers", 0),
            "p95_3x_ms": bench_p95_3x,
        }
        report_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
        print(json.dumps(summary))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
