# Veyra 2.2.5 notice and additional permissions

OBS Native NR ports selected algorithm and header material from **Veyra 2.2.5**
(Copyright (c) 2026 Likely7 and Veyra contributors). Veyra is licensed under the
GNU General Public License, version 3 only (`GPL-3.0-only`). The full GPL-3.0
text in this repository is `LICENSE` (SHA-256
`230184f60bae2feaf244f10a8bac053c8ff33a183bcc365b4d8b876d2b7f4809`, identical to `V/LICENSE`).

Source snapshot used for this port (read-only reference):

- Veyra 2.2.5 source tree: `C:/Users/USER/tools/veyra-2.2.5-src/Veyra-2.2.5-source`
- `V/NOTICE.md`: 2584 bytes, SHA-256 `73e7722b89a760163a3c51db40fbef0162cb9c6e46eab5437044db09a2ccc42d`
- `V/THIRD_PARTY_NOTICES.md`: 125588 bytes, SHA-256 `4a6b3b43f853c7a58f4994ee244d7bd1e0ae02705caa2a86c4c358352df2be65`
- `V/LICENSE`: 35823 bytes, SHA-256 `230184f60bae2feaf244f10a8bac053c8ff33a183bcc365b4d8b876d2b7f4809`

The plan reference to archive SHA-256
`9d60fdc14f28adb37bae6adc0e792016f775f2aa2923030f283cb5992a1f1732` was not
matched to any file in the supplied source tree or to a local archive; the
verified per-file hashes above and the hashes in `provenance/source-lock.json`
are the record used here.

## OBS Native NR modifications (GPL-3.0 section 5(a))

The OBS Native NR port adapts selected Veyra 2.2.5 pacing, telemetry,
DirectML+HLSL frame generation, pre/post-FG guard, NR fine-tune/temporal, HDR,
and upscale algorithms and declarations into the OBS filter and presenter. It
is a selected port, not a redistribution of the Veyra application, its Qt UI,
capture-card backends, FFmpeg demuxer, GameSub, or remote-play modules. No
third-party SDK binary, model, or proprietary runtime is committed to this
repository; the release package does not bundle them.

## Verbatim Veyra NOTICE.md

# Notice and Additional Permissions

Copyright (c) 2026 Likely7 and Veyra contributors

Veyra is free software licensed under the GNU General Public License, version 3 only (`GPL-3.0-only`). See [LICENSE](LICENSE) for the full text of the GNU General Public License version 3, and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for third-party component attributions, upstream licenses, and runtime provenance.

## Additional Permission under GNU GPL Version 3 Section 7

Additional permission under GNU GPL version 3 section 7: If you modify this Program, or any covered work, by linking or combining it with the NVIDIA RTX SDKs (DLSS SDK, NGX SDK), the NVIDIA Video Effects, Video Frame Generation and Optical Flow SDKs, the NVIDIA CUDA driver API headers, the Intel XeSS SDK or the AMD FidelityFX SDK, or with the unmodified runtime libraries and models these SDKs provide, containing parts covered by the terms of their own licenses, the licensors of this Program grant you additional permission to convey the resulting work. Corresponding Source for a non-source form of such a combination does not need to include the source code of the parts of those SDKs used, but shall include the source code of this Program.

## Additional Official-Build Runtimes (GPL-3.0 Section 7)

The same additional permission under GNU GPL version 3 section 7 to link, combine, and convey also applies to the AMD Advanced Media Framework (AMF) SDK, the Microsoft DirectML and ONNX Runtime libraries, and the Microsoft Edge WebView2 SDK / WebView2 Loader and Evergreen runtime libraries used by official Veyra builds, together with the unmodified runtime libraries those SDKs provide, containing parts covered by the terms of their own licenses. Corresponding Source for a non-source form of such a combination does not need to include the source code of the parts of those SDKs or runtimes used, but shall include the source code of this Program.

## Scope Notes

- These additional permissions apply to Veyra's own GPL-3.0-only code and do not modify or supersede the separate licenses of third-party components, nor do they grant independent redistribution rights for proprietary vendor SDKs, runtimes, or models. Each third-party component remains governed by its own upstream license (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `licenses/`).
- Builds enabling the combined Chiaki Remote Play streaming module remain additionally subject to the GNU Affero General Public License version 3 (`AGPL-3.0-only`) and its OpenSSL exception (see `licenses/remoteplay`).

## Verbatim sections from Veyra THIRD_PARTY_NOTICES.md

### RIFE frame generation through ONNX Runtime DirectML

RIFE frame generation through ONNX Runtime DirectML (2026-11-22)

`src/gfx/RifeDmlBackend.cpp` runs RIFE video frame interpolation (Practical-RIFE,
hzwer, MIT) with ONNX Runtime and its DirectML execution provider on the graph's
D3D12 queue. Nothing below is committed or bundled; the user places it in
`runtime/rife` (docs/RIFE_DIRECTML.md) and the backend loads it by absolute path:

- ONNX Runtime 1.24.4 (`onnxruntime.dll`, `onnxruntime_providers_shared.dll`), MIT,
  from the NuGet package Microsoft.ML.OnnxRuntime.DirectML. The build uses its
  C API headers (`onnxruntime_c_api.h`, `dml_provider_factory.h`) only.
- DirectML 1.15.4 (`DirectML.dll`), Microsoft DirectML license (redistributable),
  from the NuGet package Microsoft.AI.DirectML; header `DirectML.h` at build time.
- Models `rife_v4.26_fp16.onnx` and `rife_v4.22_lite_fp16.onnx`: Practical-RIFE
  weights (MIT) as exported to ONNX by vs-mlrt (AmusementClub, external-models
  release), converted by `tools/rife_models/make_rife_models.py` (separate inputs,
  fp16). The script reproduces the files byte for byte.

`shaders/RifePack.hlsl`, `RifeUnpack.hlsl` and `RifeShotChange.hlsl` are original.
The shot-change test reuses the sampling idea of `VfgShotChange.hlsl` with a
motion-compensated block match instead of the histogram/SAD thresholds.

### NVIDIA Image Scaling (NIS)

NVIDIA Image Scaling (NIS)

NIS uses NVIDIA's MIT-licensed Image Scaling SDK v1.0.3 at
[35e13ba316c98eeecf16f37eae70ce88019911f6](https://github.com/NVIDIAGameWorks/NVIDIAImageScaling/tree/35e13ba316c98eeecf16f37eae70ce88019911f6).
Copyright (c) 2022 NVIDIA CORPORATION & AFFILIATES. See
[third_party/nis/licence.txt](third_party/nis/licence.txt) (distributed as
licenses/NVIDIA_NIS_MIT.txt).

- third_party/nis/NIS_Config.h retains the upstream parameter and coefficient tables.
- third_party/nis/NIS_Scaler.h allows an application output-store transform and
  excludes the first pixel outside each viewport edge.
- shaders/Nis.hlsl adapts the HLSL example bindings to Veyra's D3D12 pass
  and converts the SDR result back to linear working color.
- src/pipeline/NisScaler.cpp uploads the stock coefficients and runs the shader
  with SDR or linear HDR inputs on the selected graphics adapter.

### PushFPS frame generation and recording features

PushFPS frame generation and recording features (2026-11-19)

The Spanish, French, German, Brazilian Portuguese and Russian columns of
`i18n/catalog.json` also reuse matching entries from the PushFPS catalog
at the revision below under the same license. Veyra fills additional strings
locally, preserves format arguments and adapts terminology for its player UI.

Ported from PushFPS (https://github.com/DosukaSOL/PushFPS), a modified version of
Veyra, at commit `3be641ca70f8179838cef4a8ff6cc3117664d185`. Copyright (C) 2026
DosukaSOL and the PushFPS contributors. License: `GPL-3.0-or-later`, used here
under GPL-3.0. Each ported file keeps their copyright line and says what was
changed (renamed, wired into Veyra's settings, engine and interface):

- Live HUD Lock: `include/veyra/pipeline/HudLock.h`, `src/pipeline/HudLock.cpp`,
  `shaders/HudLockUpdate.hlsl`, `shaders/HudLockCompose.hlsl` (from `PushHudLock*`, a0b76239).
  Veyra extracted the existing static-pixel weighting into `shaders/HudLockWeight.hlsli`
  so both frame generation and original-picture HUD restoration use the same detector.
- Frame pacing repair: `include/veyra/engine/FramePacingRepair.h` and its unit test
  (from `PushPacingRepair`, a0b76239 and ebbde37d).
- Adaptive multiplier: `include/veyra/engine/AdaptiveFgMultiplier.h` and its unit test
  (from `PushAdaptiveFg`, 9d4e61a2).
- Fixes and smaller pieces re-implemented in existing Veyra files: the output-cap
  multiplier uses the de-duplicated content rate (9d4e61a2); the CUDA compute cache is
  raised to 4 GiB for VFG kernels (9e9a4340); NVENC two-pass and adaptive
  quantization for recordings (e6d3e5c8).

### RTX 30 Video Frame Generation compatibility

RTX 30 Video Frame Generation compatibility (2026-11-02)

Source: [Xchen991/RTX30-Broadcast-FrameGen](https://github.com/Xchen991/RTX30-Broadcast-FrameGen), fixed commit `07536ab32a508b7daa714a4a9bda5b56f031bbc3`, MIT, Copyright (c) 2026. Full original permission notice: `licenses/RTX30-Broadcast-FrameGen-MIT.txt`.

Ported from `src/dllmain.cpp`: `Hook_cuDeviceGetAttribute`, `Hook_cuModuleLoadData` and the VFG import-redirection part of `InstallHooksOnVFG`. Adapted in `src/pipeline/VfgAmpereCompat.cpp` / `include/veyra/pipeline/VfgAmpereCompat.h` and connected to `VfgBackend.cpp`. Veyra replaces the fixed import offsets with bounded PE import parsing, rewrites the selected SM86 device's queried minor only within VFG calls, and gates private fatbin/ELF metadata copies on the current CUDA context's device. Kernel instructions are not translated. Original kernel storage and files are never modified. Reference-counted leases, retained module handles and checked IAT restoration cover model coexistence and teardown; uncertain restoration disables later VFG initialization while retaining callback storage. The Broadcast UI patch, version.dll proxy and polling thread are not ported.

Only the recognized VFG runtime receives this experimental SM86 adaptation. RTX 40/50 use their native path without installing these hooks. No SDK, model or proprietary runtime bytes are embedded in Veyra's source or executable, and the existing NVIDIA runtime/model set is reused. Source-level and RTX5070 native regression evidence is not a claim of RTX30 hardware inference, image quality or performance validation. NVIDIA's runtime remains proprietary and is governed separately by its supplied terms.

## Accompanying notice files in this directory

- `NIS-MIT.txt`: exact copy of `V/third_party/nis/licence.txt`
  (1193 bytes, SHA-256
  `c3215a1d464122f1f6a5b17c4267ae67b2b753cd9d48d7d9733ef0154b5a9615`), MIT License, Copyright (c) 2022
  NVIDIA CORPORATION & AFFILIATES.
- `RTX30-Broadcast-FrameGen-MIT.txt`: exact copy of
  `V/licenses/RTX30-Broadcast-FrameGen-MIT.txt`
  (1075 bytes, SHA-256
  `7cf63d94c3e7c003ff12536afc5fe0ba21413f9378d45db14655ff4a9940a2e7`), MIT License,
  Copyright (c) 2026.
- `DirectML-License.txt`: copy of `LICENSE.txt` from the official NuGet package
  `Microsoft.AI.DirectML` 1.15.4 (`a05138e3a085ff60a44881eedfa58dccb03ecc1d7b1f6ae888418e8c2fec4b8d`).
- ONNX Runtime 1.24.4 (NuGet `Microsoft.ML.OnnxRuntime.DirectML`) is MIT licensed;
  its license and third-party notices are obtained with the build-time header
  cache and the repository's `ONNXRuntime-MIT.txt` notice applies to the MIT text.
