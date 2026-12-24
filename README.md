<div align="center">

<img src="docs/assets/banner.svg" alt="OBS Native NR" width="820" />

<br />

**NVIDIA DLSS Neural Rendering, Veyra 2.2.5/2.2.6 Parity Chains, 10-bit HDR Upscaling (DLSS 4.5 / NIS / Lanczos2 / SmartSR / CAS), and Multi-Backend Frame Generation (NVIDIA CUDA/DirectML VFG, DLSS-G, Intel XeFG) for OBS Studio.**<br />
Put it on a capture card, game capture, window or media source. No ReShade, no injector, nothing added to the game.

<br />

[![OBS Native NR | Windows x64 · OBS 32/33 · GPL-3.0](https://img.shields.io/github/v/release/coding-susemi/obs-nr-native-filter?style=for-the-badge&label=OBS%20Native%20NR%20%C2%B7%20OBS%2032%2F33%20%C2%B7%20GPL-3.0&logo=github&color=2ea043)](https://github.com/coding-susemi/obs-nr-native-filter/releases/latest)

[Install](#install) · [Settings](#settings) · [Troubleshooting](#troubleshooting) · [Build](#build-from-source)

</div>

> [!NOTE]
> Community project, not affiliated with NVIDIA or the OBS Project. The full Windows release ZIP bundles the hash-pinned `nvngx_dlssnr.dll` model (310.9.16.0 Model B) so a clean machine can install Native NR offline; `install.bat` verifies it before copying. The optional DLSS 4.5 SR, NVIDIA VFG, DirectML 1.15.4 + ONNX Runtime 1.24.4 VFG, and Intel XeSS 3.0.2 runtimes are **not** bundled and are downloaded & verified by `install.bat` from official NVIDIA, Microsoft/NuGet, and Intel sources.

## What's new in 0.4.0

- **Veyra 2.2.5 / 2.2.6 parity chains:** Ported the D3D12 NR and optical-flow pipelines (`NrFineTune`, Oklab color stack, `shadowSafeHdr2020`, 4-tier temporal stabilization defaulting to low-frequency, `NrReuse`, Veyra refined optical flow `Refine+Fill+Subpixel` default, `FgAntiFlicker`, `BorderGuard`, `DisplayLockedPacing`, `VFR PLL`, `CaptureHalfRate`, `ContentDedup`, and fixed-graph DirectML replay per fenced bank and subframe).
- **Post-VFG upscaling:** Keeps frame generation at native source resolution and runs scaling (`Bilinear + CAS`, `NIS`, `Lanczos2`, `SmartSR`, `1:1 Deblur`, `DLSS 4.5 SR`) on the final display pass, eliminating pre-FG 1440p/4K overhead across both local and proxy routes.
- **10-bit HDR pipeline:** End-to-end 10-bit HDR (`16F` / `scRGB` / `PQ`) support across upscaling, frame generation, and HDR HUD shader compositing.
- **HUD Lock & Subtitle Hold across 2×–4× VFG:** Pre-FG pair-bank `HudLock` and `SubtitleHold` with panel motion interpolation and closed-minimap tracking are unlocked across all 2×–4× multipliers and fractional schedules.
- **DirectML / CUDA VFG & optional DLSS-G backend:** Added a DirectML 1.15.4 + ONNX Runtime 1.24.4 VFG backend (NVIDIA RTX 20/30/40/50 and AMD DirectML GPUs), an optional BYO NVIDIA-signed `nvngx_dlssg.dll` offscreen backend (with automatic safe fallback to CUDA/DirectML VFG), and one-click installer support for DirectML/ORT packages alongside CUDA NVIDIA VFG and Intel XeFG.
- **UX presets, defaults & stability:** Added v0.4.0 quick presets (`Veyra Standard + Anti-flicker [Recommended]`, `Mixed 60 Hz 2x Auto [Recommended]`, `30 fps console 3x Adaptive`), collapsible advanced sections, `Adaptive60To30` dedup/phase-slip fixes, shared-flow `LocalFallback` guard, and an OBS shutdown video-output deadlock fix.

## What's new in 0.3.7

- **NVIDIA VFG at 30/24 Hz, 4×:** When the input cadence is confirmed and the original frame has more than 1 ms of headroom, VFG overlaps staging of the second bank. In a 30 fps 4× A/B test, median staging time fell from 6.671 to 1.359 ms. A bounded spike or a one- or two-frame wobble no longer breaks the slow-cadence lock, even with Frame Pacing Repair on. Sustained 40/60 Hz transitions still switch promptly, and queue recovery does not leave original frames persistently behind.
- **NR reuse diagnostics:** `nr_reused` is logged once per new `historyEpoch`; `reused_total` remains cumulative. The `vfg-shared` hit rate excludes `DedupReused` ticks from its denominator and reports them separately as `reused`.
- **Intel XeFG repeat and stall recovery:** A single NR repeat frame that matches the anchor no longer triggers a redundant history reset. An isolated cadence spike no longer stretches the XeFG slot interval.

## What's new in 0.3.6

- **No more 1 fps freeze on static / menu screens:** When Frame Generation (`NVIDIA VFG` or `Intel XeFG`) is active and identical frames repeat for 120 ms or longer (e.g., game menus or paused screens), the presenter now keeps outputting at 60 fps passthrough instead of dropping all duplicates, and resets cleanly (`menu_resume`) on the first new motion frame before resuming interpolation.
- **XeFG pacing stall isolation:** `PaceEngine` now excludes gaps longer than 125 ms (< 8 fps) from its median cadence sample window so returning from a menu/pause never poisons XeFG pacing into a ~2 fps sleep cadence.
- **Optimal defaults out of the box:** **NR Working Scale** defaults to **75%** (leaving GPU headroom for 4× FG at 1440p without saturation hitches) and **Frame Pacing Repair** defaults to **On**.

## What's new in 0.3.5

- **Only two frame-generation backends:** The unused PushFlow (ONNX Runtime/DirectML RIFE), experimental ANR (`nvngx_dlssg.dll`), and XeMFG (`MFGUnlocker.dll`) paths are gone. **NVIDIA VFG** and **Intel XeFG** remain; saved scenes that still name a removed backend load as NVIDIA VFG.
- **NVIDIA VFG 4x at 30/24 Hz:** The first synthetic slot now gets the same 5 ms lead as 60 Hz, and 3x/4x slots wait until just before the next original frame instead of cutting off 3 ms after the due time, so 1440p 30 fps captures stop dropping generated frames as `sub_late`.
- **Fixed 60-to-30 cadence:** A 59.94 Hz source drifting against OBS 60 Hz now resynchronizes on the next unique frame instead of decimating repeatedly.

## What's new in 0.3.4

- **No DLSS SR resets on duplicate frames (`HoldDedup`):** When **Reuse duplicate frames in the NR worker** (`nr_dedup_reuse`) emits `FlowProvenance::DedupReused`, DLSS SR no longer resets NGX history (`NVSDK_NGX_Parameter_Reset`) or re-evaluates on repeated ticks. Instead it holds the prior SR output byte-identically and preserves cadence continuity into the next unique frame's shared motion vectors, eliminating 30 Hz temporal wobble on 30 fps console captures while letting downstream VFG/XeFG auto-dedup lock onto the true source rate (verified 30.000 fps on 30/60 and 40.000 fps on 40/60).
- **Optimized default anti-flicker & source-FPS detection:** Updated default Native NR settings and quick presets 1–4 for smoother motion response and automatic duplicate-frame detection out of the box (`nr_temporal_stability = 0.15`, `nr_hold_enabled = false`, `nr_hold_strength = 0.25`, `nr_hold_tolerance = 0.015`, `nr_dedup_reuse = true`, VFG `Auto` dedup unchanged).

## What's new in 0.3.3

- **Independent Flip promotion on mismatched/high-DPI monitors:** The preview swapchain now matches the target monitor's physical resolution (`EnumDisplaySettingsW`) with `DXGI_SCALING_NONE` and Per-Monitor V2 DPI awareness on both the UI and render worker threads, adding a lightweight GPU scale pass (`vfg_flip_scale`) only when the input resolution differs from the monitor's physical mode. This bypasses DWM composition (`Composed: Flip` → `Hardware: Independent Flip`), eliminating DWM frame drops and cutting display latency on secondary/high-DPI displays. Set `OBS_NR_VFG_FLIP_LEGACY=1` to revert to the previous stretch swapchain.

## What's new in 0.3.2

- **Small, bounded presenter logs (O1):** XeFG frame detail is no longer written on every present. A default session keeps one `xefg_frame_summary` line per 5 seconds (`frames`, `resets`, `discontinuities`, `shared_mv`, observed multiplier, result), replacing per-frame lines that could grow a single capture log to roughly 170 MB. Set `OBS_NR_VFG_TRACE=1` when you need the full detail; that diagnostic trace is capped at 2 MiB.
- **Fewer needless XeFG history resets (O2):** A missed local synthetic cutoff no longer resets XeFG when its previous original was actually presented and the motion vectors are valid, so brief cadence misses stop discarding interpolation history. First frames, shot cuts, and invalid motion still reset.
- **Lower NR worker latency at 1080p/1440p (O3):** The worker admits the color format once per instance instead of re-probing the adapter on every frame, and the analysis pass binds an immutable constant buffer instead of updating one per frame. These per-frame CPU cuts keep the `0xe002` format-regression path intact.

## What's new in 0.3.1

- **XeFG 2x–6x unlock and pacing (experimental, off by default):** With the XeFG backend, the two opt-in switches now reach 3x–6x: the in-memory `libxess_fg.dll` 1.3.1.78 copy is patched so XeFG accepts the higher multiplier, and each generated frame is paced evenly. The DLL on disk stays untouched, stock 2x returns whenever either switch is off or the unlock cannot be applied, and nothing changes unless you enable both.
- **XeFG preview with Native NR:** The XeFG preview no longer stays blank when `nr_dedup_reuse` is enabled. When NR emits `DedupReused`/held/reset frames, the presenter now shows the original frame with reset history instead of dropping every frame. 30 fps and deduped 4x captures bridge the `DedupReused` shared motion vectors across skipped frames, so XeFG keeps 4x instead of falling back to 1x.
- **XeFG FPS HUD:** The FPS HUD now reports XeFG generated frames, so the overlay shows the real output rate (for example `60 > 240` or `30 > 120`) instead of the input rate.

## What's new in 0.3.0

- **Offline one-click Native NR:** the full Windows ZIP now bundles `bin\64bit\nvngx_dlssnr.dll` (310.9.16.0 Model B, SHA-256 `cdfa6c1e...bf3ed`). `install.bat` verifies the SHA-256 and installs it without a prompt, manual file pick, or local Veyra lookup, so Native NR works on a clean offline machine. Lightweight packages without the DLL keep the local-Veyra/manual path.

## What's new in 0.2.12

- **Quality & pacing controls:** Added **HUD lock**, **GPU shot change detection**, **Pacing repair**, and **Adaptive frame generation** (`2×–4×` target FPS tracking) with automatic off-thread `1×` recovery when an optional backend fails.

## What's new in 0.2.11

- **Split comparison side swap:** Added **Swap sides (Processed / Original)** to show the processed image on the left and the original source on the right in both OBS and the VFG preview window.

## What's new in 0.2.10

- **Split comparison (Before / After):** Enable it in Native NR, a saved standalone Upscale filter, or Video Upscale & Frame Generation. The OBS slider moves the green line from 0–100%. The left side shows the source before its effect filters; the right shows the processed image. If multiple filters enable comparison, the last enabled comparison sets the position. Place Video Upscale & Frame Generation last to include the other filters in its preview, then drag the green line in the preview window. This drag changes only that window's divider.
- **OBS Video reset recovery:** Changing OBS Video/Output settings (resolution, FPS, or color range) while OBS is running no longer latches Native NR into an error state when OBS spawns a new graphics thread.

## What's new in 0.2.9

- **VFG quality:** Fast/Low is Mode 0, Balanced/Medium is Mode 1 (default), and Best/High is Mode 2. Existing choices keep the meaning of their previous labels.
- **VFG canvas and pacing:** Canvas hide writes transparent source output while the preview feed continues. At 60 Hz input and 4×, late synthetic frames get more time within their slot without taking the original frame's slot.
- **Native NR:** New filters and built-in quick presets use composition strength 0.85, temporal stability 0.45, static hold 0.45, and tolerance 0.020. Explicitly saved settings are retained.

## What's new in 0.2.8

- **VFG preview capture & source canvas visibility:** VFG preview windows are now capturable by OBS Window/Game Capture by default (`WDA_NONE = 0`), with an optional **"Hide VFG window from capture"** checkbox to restore capture exclusion (`0x11`). Added **"Hide source on OBS canvas while VFG active"** (off by default) to keep feeding frames to the VFG window without showing the original source on the OBS canvas.

## What's new in 0.2.7

- **Native NR:** Eligible inactive sources can prepare both passes before activation. Changing the model configuration prevents reuse of the earlier preparation.
- **Anti-flicker:** Static-region checks reject small spurious motion vectors. Temporal filtering carries forward the NR correction, leaving the current source color in place.
- **VFG preview:** Duplicate frames are filtered, 30/40/60 Hz input cadence is tracked, and changing the output size can keep the same preview window open.

## What's new in 0.2.6

- The Windows one-click installer shows one question at a time and keeps details in its log. See the [illustrated guide](docs/INSTALL-ONECLICK.md). The OBS filters and optional runtime checks are unchanged.

## What's new in 0.2.5

- **Native NR remains denoising only.** Saved standalone upscale filters still load. Add new upscale settings in **Video Upscale & Frame Generation**.
- **Video Upscale & Frame Generation**: Scale SDR sources to 1440p or 4K, or sharpen at the original size. Bilinear scaling and CAS need no NVIDIA runtime. Compare with the original detail without reopening the VFG preview, which uses a compact FPS counter.
- **Automatic runtime discovery**: No path fields in effect settings. DLSS output is matched to its input frame, with bilinear fallback when processing misses its deadline. See the [filter guide](docs/standalone-upscale.md) for saved scenes.

## What's new in 0.2.0

- **2-Pass NR Combo & Working Scale**: Run 1 or 2 NR passes with independent styles (e.g. Pass 1 Standard + Pass 2 Cinematic) and adjustable working resolution (50–100%).
- **Veyra-style Anti-Flicker & Refined Optical Flow**: Motion-compensated temporal stabilizer, static pixel hold (zero ghosting), and cost-gated 5-cell refined NVOF (`nr_guides`) to eliminate edge wobble.
- **NVIDIA VFG Preview Window (2× / 3× / 4×)**: Right-click an OBS source/scene projector preview or open via filter/VFG controller for low-latency 120/180/240 fps frame generation (RTX 40/50) with NVIDIA Reflex markers and Pre/Post FPS HUD.
- **One-Click Official Runtime Setup**: `install.bat` optionally downloads and signature-verifies `nvngx_dlss.dll` (from NVIDIA/DLSS GitHub) and the 5 official NVIDIA VFG DLLs (from `pypi.nvidia.com`).

## Requirements

| | |
|---|---|
| OS | Windows 10 or 11, 64-bit |
| OBS Studio | 32.x / 33.x, Direct3D 11 renderer (the default). Built against 32.2.2 ABI and verified on OBS 32.2.2 and 33.0.3 |
| GPU | NVIDIA RTX 20, 30, 40 or 50 series (CUDA NVIDIA VFG requires RTX 40/50; DirectML VFG supports RTX 20/30/40/50 and AMD DirectML GPUs; Intel XeFG supports Intel Arc / compatible D3D12 GPUs) |
| NR model file | `nvngx_dlssnr.dll` 310.9.16.0 Model B — **bundled in the full ZIP** and SHA-256 verified on install; 310.8.0.0 also accepted ([details](#the-nr-model-file)) |
| Optional runtimes | `nvngx_dlss.dll` (DLSS 4.5 SR), NVIDIA VFG 1.3.0 DLLs, DirectML 1.15.4 + ONNX Runtime 1.24.4 VFG, and Intel XeSS 3.0.2 (`libxess_fg.dll` + `libxell.dll`) — **auto-installed and verified by `install.bat`**; optional BYO NVIDIA-signed `nvngx_dlssg.dll` auto-detected when present |

Tested on an RTX 4090 with driver 617.14 on Windows 11. Other RTX and DirectML-capable GPUs are supported for their respective backends.

### The NR model file

The full 0.4.0 Windows ZIP bundles `nvngx_dlssnr.dll` **310.9.16.0 Model B** (SHA-256 `cdfa6c1ec784867182164c7836f324f087b5c9f374d0c9fe46f54999feabf3ed`). `install.bat` verifies the bundled file and installs it to `bin\64bit` with no prompt, so a clean offline machine needs no separate download. The 310.8.0.0 compatibility build (165,840,496 bytes, SHA-256 `e67dee209320cdafe0e93e45675d7aa34323a53acc57a72b2e40a181581c989a`) is also accepted, and both support RTX 20, 30, 40 and 50 cards.

**Lightweight packages without the bundle**

If the ZIP does not contain `files\bin\64bit\nvngx_dlssnr.dll`, the installer reuses a verified local Veyra 310.9.16.0 copy or asks for the file. You can supply it with `-Runtime <path>` or download the 310.8.0.0 compatibility build from the RenoDX Discord:

1. Join the RenoDX Discord: https://discord.gg/F6AUTeWJHM
2. Open this channel: https://discord.com/channels/1408098019194310818/1543975158937821315
3. Download the `nvngx_dlssnr.dll` **310.8.0.0 compatibility build** (165,840,496 bytes). Unzip it if needed.

## Install

1. Download `obs-nr-native-filter-0.4.0-windows-x64.zip` and `SHA256SUMS.txt` from the [v0.4.0 release](https://github.com/coding-susemi/obs-nr-native-filter/releases/tag/v0.4.0).
2. Close OBS completely (including tray icon).
3. Extract the entire zip and double-click **`install.bat`**.
4. Pick your language (`1` Korean, `2` English) and confirm the detected OBS folder.
5. The bundled `nvngx_dlssnr.dll` (310.9.16.0 Model B) is SHA-256 verified and installed automatically; lightweight packages ask for the file instead.
6. Choose **Y** when prompted to automatically download and verify **DLSS 4.5 SR** (`nvngx_dlss.dll`, ~56 MB), **NVIDIA VFG** (5 official signed DLLs, RTX 40/50), **DirectML 1.15.4 + ONNX Runtime 1.24.4 VFG**, and **Intel XeSS 3.0.2** (`libxess_fg.dll` + `libxell.dll`), then approve the Windows Admin prompt.
7. Start OBS, right-click your source > **Filters** > **Effect Filters** > **+**. Choose **Video Upscale & Frame Generation** for SDR/10-bit HDR post-VFG scaling or frame generation, or **Native NR** for denoising.

Illustrated one-click setup: [docs/INSTALL-ONECLICK.md](docs/INSTALL-ONECLICK.md). Requirements and uninstall: [docs/INSTALL.md](docs/INSTALL.md).

## Settings

| Group | Key Settings | Default | Notes |
|---|---|---|---|
| **Basic / Preset** | Quick preset, Composition strength, NR passes (1–2), Working scale (50–100%), Reuse duplicate frames, Show advanced | 0.85, 1 pass, 75%, Dedup **On**, Advanced folded | Composition strength is a 0–1 blend; model intensity is a separate 0–2 control. Quick presets provide one-click Veyra parity; duplicate-frame reuse lets downstream FG detect true 30 fps / variable source rates. |
| **1st / 2nd Pass & Fine-Tune** | Preset (0–3), Style (Standard/Natural/Cinematic), Intensity, Local structure, Local tone, Skin structure, Auto mask, NR Fine-Tune / Oklab | Local tone **0** | Independent 2nd pass styles supported when passes = 2 and Custom 2nd pass is checked. |
| **Anti-flicker** | 4-tier temporal stability (0–1), Static hold strength, Tolerance, Motion mode | Low-frequency 0.15, Veyra refined optical flow (`Refine+Fill+Subpixel`) | Low-frequency temporal stabilization eliminates pan lag while keeping steady details clean. |
| **Upscale & Sharpen** | Scaling method (DLSS 4.5 / NIS / Lanczos2 / SmartSR / 1:1 Deblur / Bilinear + CAS), Output size, HDR support | Post-VFG display pass | Runs post-VFG at final display size for SDR and 10-bit HDR (`16F` / `scRGB` / `PQ`), keeping frame generation native. |
| **FPS HUD / Status** | Pre/Post FPS overlay (Off / Top-Left / Top-Right), Status & Reason | Off | Shows live `IN -> NR FPS` on output. |
| **Frame Generation** | Quick preset, Backend, Multiplier (2×–4×), Quality, HUD Lock & Subtitle Hold, Dedup, Low latency, GPU priority, Shared NVOF, Pacing repair | NVIDIA VFG (CUDA/DirectML), 2×, Medium, Auto, All **On** | Supports CUDA NVIDIA VFG, DirectML VFG, optional BYO NVIDIA DLSS-G, and Intel XeFG. HUD Lock & Subtitle Hold work across 2×–4× multipliers; menu screens stay at 60 fps passthrough after 120 ms. |

### XeFG MFG unlock (experimental, off by default)

With the **XeFG** backend selected, **Video Upscale & Frame Generation** shows two extra switches. Both start unchecked, and nothing turns them on for you.

- **Enable XeFG MFG unlock (3x..6x)** patches the loaded copy of `libxess_fg.dll` 1.3.1.78 in memory so XeFG can be asked for more than 2x. The DLL on disk stays untouched. Enabling this is unsupported by Intel, and Intel's licence forbids modifying the Software or its operation, so read [the licence note](provenance/source-notices/Intel-XeFG-Unlock.md) before you turn it on.
- **Per-generated-frame pacing (XeFG)** spaces each generated frame evenly. The 3x..6x choices only appear when both switches are on.

You get stock 2x whenever the unlock can't be used: either switch is off, the runtime is missing or a different version, a patch site doesn't match, or the provider declines the change. The sheet names the reason, and preview never stops because of the unlock.

The multiplier row reports three numbers: what you **requested**, what the provider **configured**, and what was **observed** in output. Treat the observed count as the result. A requested 6x stays unproven until a run actually reports 6x, and this project publishes no frame rate figures for 3x..6x that weren't measured. It also makes no anti-cheat claim. The unlock ships in source with both switches off, and pushing, tagging or publishing a build that contains it needs separate approval.

## Uninstall

Close OBS and run **`uninstall.bat`** from the extracted release folder. It removes plugin files, restores any backed-up files, and removes `nvngx_dlssnr.dll`, `dlss/nvngx_dlss.dll`, `nvidia-vfg/*.dll`, `vfg-dml/*`, and `xess-fg/*` only if the installer copied them.

## Troubleshooting

- **Installer failed or rolled back**: check the installer log under `%LOCALAPPDATA%\obs-nr-native-filter`.
- **Filter missing, black frame, or crash in OBS**: make sure OBS uses the **Direct3D 11** renderer (Settings > Advanced > Video), verify `obs-nr-filter.dll` and runtime DLLs are present (see [docs/INSTALL.md](docs/INSTALL.md)), and inspect the latest OBS log under `%APPDATA%\obs-studio\logs`.
- **Report an issue**: [open a bug report](https://github.com/coding-susemi/obs-nr-native-filter/issues/new?template=bug_report.yml) and attach your OBS log, installer log, GPU model, and NVIDIA driver version.

## Build from source

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --parallel 4
ctest --preset windows-x64-release
.\packaging\windows\make-release.ps1 -BuildDir out\build\windows-x64-release
```

See [`deps/THIRD-PARTY-NOT-INCLUDED.md`](deps/THIRD-PARTY-NOT-INCLUDED.md) for the pinned NVIDIA NGX & Optical Flow SDK headers required to compile.

## Credits & License

- NR integration ported from [OptiScaler](https://github.com/optiscaler/OptiScaler) & [Dagherbou/OptiScaler_DLSSNR](https://github.com/Dagherbou/OptiScaler_DLSSNR).
- Anti-flicker, refined NVOF, DLSS SR, and NVIDIA VFG presenter architecture adapted from [Likely7/Veyra-NRVideo](https://github.com/Likely7/Veyra-NRVideo) (GPL-3.0-only).
- Colour composition derived from [RenoDX](https://github.com/clshortfuse/renodx) by clshortfuse ([MIT notice](provenance/source-notices/RenoDX-MIT.txt)).
- Contrast Adaptive Sharpening derived from AMD FidelityFX CAS (MIT).

Source code is licensed under [GNU GPL v3](LICENSE) (GPL-3.0-only).

Related: [OptiScaler-Susemi](https://github.com/coding-susemi/OptiScaler-Susemi) · [DLSS5 NR guide](https://github.com/coding-susemi/dlss5-nr-guide) · [Install guide (EN/KO)](docs/INSTALL.md) · [One-click guide (EN/KO)](docs/INSTALL-ONECLICK.md)
