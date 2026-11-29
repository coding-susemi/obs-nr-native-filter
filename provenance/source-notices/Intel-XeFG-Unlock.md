# XeFG MFG unlock: licence posture

This note covers two settings in the **Video Upscale & Frame Generation** filter:

| Setting key | Label | Default |
| --- | --- | --- |
| `vfg_xefg_mfg_unlock` | Enable XeFG MFG unlock (3x..6x) | `false` (off) |
| `vfg_xefg_pacing` | Per-generated-frame pacing (XeFG) | `false` (off) |

Both switches are off on every new filter. No default, preset or settings migration in this project turns either one on. The defaults are set in `src/fg/fg_tap.cpp` (`get_defaults`), and `vfg_filter_output_properties` checks that both read as unchecked on a fresh source.

## What the unlock does

With the unlock on and more than 2x requested, the XeFG presenter patches five instruction sites (U1..U5) in the **in-memory image** of `libxess_fg.dll` after Windows has loaded it. The patch targets file version 1.3.1.78 only. The presenter admits that runtime after the signature and SHA-256 checks listed in [README.md](README.md), and the patcher then checks the expected bytes at each site. If any check fails, the unlock is refused with a named reason and the session runs stock 2x.

The `libxess_fg.dll` and `libxell.dll` files on disk are never modified. The patcher doesn't write, re-sign, replace or redistribute them, and this project doesn't bundle either one. The installer copies Intel's unmodified files only when the user asks for it.

That doesn't make the in-memory patch harmless under Intel's terms. It changes how the Software operates while it runs.

## The vendor clause

Intel licenses the XeSS SDK under the Intel Simplified Software License (Version October 2022), reproduced in full in [Intel-XeSS-License.txt](Intel-XeSS-License.txt). Its third condition reads:

> No reverse engineering, decompilation, or disassembly of the Software is permitted, nor any modification or alteration of the Software or its operation at any time, including during execution.

Patching the loaded image is a modification of the Software's operation during execution. This project makes **no claim** that enabling the unlock complies with that licence. Enabling it is unsupported by Intel, and Intel hasn't endorsed it.

This project also makes no claim about anti-cheat compatibility. Nor does it claim any frame rate or latency figure for 3x..6x that a recorded run hasn't measured.

## Why it ships disabled

Because the licence forbids this kind of modification, the unlock ships turned off. A user has to switch on `vfg_xefg_mfg_unlock` themselves, and nothing above 2x is offered unless `vfg_xefg_pacing` is on as well. With the unlock off, the presenter never touches the image. With pacing off, the filter caps the request at 2x, and a 2x request never installs the patch.

## Release decision (Q1 = A)

The owner chose option A for question Q1:

- The unlock code ships **in source only**, with **both switches OFF**.
- Pushing this work, tagging it, or producing a public build that contains it needs a **separate approval**. This note doesn't grant one.
- A real-provider run (plan item C8) needs documented permission that covers modifying the vendor runtime's operation, meaning Intel's written permission or a legal review. An owner decision alone isn't enough. Until that permission exists, the unlock is exercised against mock providers only.
