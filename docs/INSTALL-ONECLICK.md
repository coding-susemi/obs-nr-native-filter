# OBS One-Click Install — 0.4.0

1. Verify the ZIP checksum against `SHA256SUMS.txt` and **extract the entire archive**. Close OBS completely (including the tray icon), then double-click `install.bat`. If a portable OBS installation is not listed, enter the top-level OBS folder containing `bin\64bit\obs64.exe`.
2. The installer displays one step at a time. This official ZIP bundles `nvngx_dlssnr.dll` **310.9.16.0 Model B** (`cdfa6c1e…bf3ed`) under `files\bin\64bit`, so it is SHA-256 verified and installed into OBS `bin\64bit` offline with no prompt or local Veyra lookup (**310.8.0.0** `e67dee20…c989a` also remains accepted). Lightweight packages without the bundled DLL reuse a verified local Veyra copy when present, or let you provide a file / `-Runtime <path>` / press Enter to skip. Press **Y or Enter** at the optional runtime prompts to download, SHA-256 / signature verify, and install **DLSS 4.5 SR**, **NVIDIA VFG**, **DirectML 1.15.4 + ONNX Runtime 1.24.4 VFG**, and **Intel XeSS 3.0.2**.

![Isolated one-click DLSS runtime prompt](oneclick/dlss-prompt.png)

![Isolated one-click installation completion console](oneclick/installer.png)

3. Start OBS, then right-click your source → **Filters** → **Effect Filters (`+`)** → **Video Upscale & Frame Generation**. It supports SDR and 10-bit HDR (`16F` / `scRGB` / `PQ`) upscaling (DLSS 4.5, NIS, Lanczos2, SmartSR, 1:1 Deblur, Bilinear + CAS) applied post-VFG on the final display pass, along with multi-backend frame generation (**NVIDIA VFG**, **DirectML VFG**, optional BYO **NVIDIA DLSS-G**, and **Intel XeFG**) and **HUD Lock / Subtitle Hold** across 2×–4× multipliers. Open the preview window under **Preview Window Control · Status** (for 120 fps output, set OBS Settings > Video > FPS to **`120/1`**). For denoising, add **Native NR** from the same `+` menu and select the **`Veyra Standard + Anti-flicker [Recommended]`** quick preset (toggle **Model B** when using `310.9.16.0`).

![Isolated OBS unified upscale properties: DLSS model and sharpening settings](oneclick/obs-filters.png)

4. Filters automatically discover verified runtimes from the running OBS install folder—no manual runtime path input is needed in normal setups. Valid paths saved in older scenes are preserved; missing files fall back to the active OBS folder, and unverified files are rejected.

If a filter does not appear, check the detected OBS folder in the installer log shown at completion (`%LOCALAPPDATA%\obs-nr-native-filter`) and restart OBS. If DLSS is unavailable, Bilinear + CAS, NIS, and Lanczos2 still work without NVIDIA NGX runtimes. If Native NR bypasses or VFG preview does not open, see [INSTALL.md](INSTALL.md) and check `%APPDATA%\obs-studio\logs`. Saved standalone Upscale filters from older scenes keep working. To remove everything cleanly, close OBS and run `uninstall.bat`.

Console screenshots were captured from an isolated one-click install, and the filter panel screenshot was captured from an isolated OBS session.

---

## 한국어 요약

1. `SHA256SUMS.txt`로 ZIP 체크섬을 확인한 뒤 **전체 압축을 풀고**, 트레이 아이콘까지 OBS를 완전히 종료한 다음 `install.bat`을 더블클릭합니다.
2. 정식 `0.4.0` ZIP에는 `nvngx_dlssnr.dll` **310.9.16.0 Model B** (`cdfa6c1e…bf3ed`)가 동봉되어 있어 오프라인에서도 SHA-256 검증 후 OBS `bin\64bit`에 자동 설치됩니다(**310.8.0.0**도 계속 허용). 선택 런타임(**DLSS 4.5 SR**, **NVIDIA VFG**, **DirectML 1.15.4 + ONNX Runtime 1.24.4 VFG**, **Intel XeSS 3.0.2**) 안내에서는 **Y 또는 Enter**를 누르면 공식 원본을 자동 검증·설치합니다.
3. OBS에서 **소스 우클릭 → 필터 → 효과 필터(+) → 영상 업스케일 및 프레임 생성**을 추가하면 SDR 및 10-bit HDR 업스케일(Post-VFG 적용)과 NVIDIA CUDA/DirectML VFG · 선택 BYO DLSS-G · Intel XeFG 프레임 생성(2×~4× HUD 잠금·자막 보호 포함)을 사용할 수 있습니다. 노이즈 제거는 같은 `+` 메뉴에서 **Native NR**을 추가하고 **`Veyra 추천`** 빠른 프리셋을 선택하세요.
4. 설치 문제가 있으면 `%LOCALAPPDATA%\obs-nr-native-filter` 설치기 로그와 `%APPDATA%\obs-studio\logs` OBS 로그를 확인하고([상세 안내](INSTALL.md)), 제거는 OBS 종료 후 `uninstall.bat`을 실행합니다.
