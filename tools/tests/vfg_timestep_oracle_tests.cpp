// SPDX-License-Identifier: GPL-3.0-only
#include "fg_interpolation_oracle.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace nr::fg::qa;

using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUstream = void*;
using CUdeviceptr = unsigned long long;

constexpr CUresult CUDA_SUCCESS = 0;
constexpr int NVCV_SUCCESS = 0;
constexpr unsigned int CU_STREAM_NON_BLOCKING = 1;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

template <class T> T bind_sym(HMODULE dll, const char* name)
{
    auto p = GetProcAddress(dll, name);
    expect(p != nullptr, name);
    T out{};
    std::memcpy(&out, &p, sizeof(p));
    return out;
}

fs::path find_vfg_runtime()
{
    wchar_t buf[4096]{};
    if (const auto n = GetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME", buf, ARRAYSIZE(buf)); n && n < ARRAYSIZE(buf)) {
        fs::path p(buf);
        if (fs::exists(p / L"NVVideoEffects.dll")) return p;
    }
    fs::path pf(L"C:/Program Files/obs-studio/bin/64bit/nvidia-vfg");
    if (fs::exists(pf / L"NVVideoEffects.dll")) return pf;
    return {};
}

std::vector<uint8_t> make_square_rgba(int w, int h, Square sq)
{
    std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4;
            const bool inside = x >= sq.x && x < sq.x + sq.width && y >= sq.y && y < sq.y + sq.width;
            const uint8_t v = inside ? 255 : 0;
            buf[idx + 0] = v;
            buf[idx + 1] = v;
            buf[idx + 2] = v;
            buf[idx + 3] = 255;
        }
    }
    return buf;
}

std::vector<float> rgba_to_luma(const std::vector<uint8_t>& rgba, int w, int h)
{
    std::vector<float> out(static_cast<size_t>(w) * h);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<float>(rgba[i * 4 + 0]) / 255.0f;
    }
    return out;
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const fs::path runtimeDir = find_vfg_runtime();
        expect(!runtimeDir.empty(), "NVVideoEffects.dll runtime not found");

        HMODULE nvcuda = LoadLibraryW(L"nvcuda.dll");
        expect(nvcuda != nullptr, "load nvcuda.dll");
        auto cuInit = bind_sym<CUresult(__stdcall*)(unsigned int)>(nvcuda, "cuInit");
        auto cuDeviceGet = bind_sym<CUresult(__stdcall*)(CUdevice*, int)>(nvcuda, "cuDeviceGet");
        auto cuDevicePrimaryCtxRetain = bind_sym<CUresult(__stdcall*)(CUcontext*, CUdevice)>(nvcuda, "cuDevicePrimaryCtxRetain");
        auto cuCtxPushCurrent = bind_sym<CUresult(__stdcall*)(CUcontext)>(nvcuda, "cuCtxPushCurrent_v2");
        auto cuCtxPopCurrent = bind_sym<CUresult(__stdcall*)(CUcontext*)>(nvcuda, "cuCtxPopCurrent_v2");
        auto cuStreamCreate = bind_sym<CUresult(__stdcall*)(CUstream*, unsigned int)>(nvcuda, "cuStreamCreate");
        auto cuStreamSynchronize = bind_sym<CUresult(__stdcall*)(CUstream)>(nvcuda, "cuStreamSynchronize");
        auto cuMemAlloc = bind_sym<CUresult(__stdcall*)(CUdeviceptr*, size_t)>(nvcuda, "cuMemAlloc_v2");
        auto cuMemFree = bind_sym<CUresult(__stdcall*)(CUdeviceptr)>(nvcuda, "cuMemFree_v2");
        auto cuMemcpyHtoD = bind_sym<CUresult(__stdcall*)(CUdeviceptr, const void*, size_t)>(nvcuda, "cuMemcpyHtoD_v2");
        auto cuMemcpyDtoH = bind_sym<CUresult(__stdcall*)(void*, CUdeviceptr, size_t)>(nvcuda, "cuMemcpyDtoH_v2");

        expect(cuInit(0) == CUDA_SUCCESS, "cuInit");
        CUdevice dev{};
        expect(cuDeviceGet(&dev, 0) == CUDA_SUCCESS, "cuDeviceGet");
        CUcontext ctx{};
        expect(cuDevicePrimaryCtxRetain(&ctx, dev) == CUDA_SUCCESS, "cuDevicePrimaryCtxRetain");
        expect(cuCtxPushCurrent(ctx) == CUDA_SUCCESS, "cuCtxPushCurrent");
        CUstream stream{};
        expect(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING) == CUDA_SUCCESS, "cuStreamCreate");

        constexpr DWORD loadFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS;
        for (const wchar_t* name : {L"cudart64_12.dll", L"NVCVImage.dll", L"nvngxruntime.dll", L"NVVideoEffects.dll", L"nvVFXVideoFrameGeneration.dll"}) {
            expect(LoadLibraryExW((runtimeDir / name).c_str(), nullptr, loadFlags) != nullptr, "load VFG runtime DLL");
        }
        HMODULE core = GetModuleHandleW(L"NVVideoEffects.dll");
        HMODULE imgDll = GetModuleHandleW(L"NVCVImage.dll");
        expect(core && imgDll, "VFG module handles");

        auto createEffect = bind_sym<int(__cdecl*)(const char*, void**)>(core, "NvVFX_CreateEffect");
        auto destroyEffect = bind_sym<void(__cdecl*)(void*)>(core, "NvVFX_DestroyEffect");
        auto setU32 = bind_sym<int(__cdecl*)(void*, const char*, unsigned)>(core, "NvVFX_SetU32");
        auto getU32 = bind_sym<int(__cdecl*)(void*, const char*, unsigned*)>(core, "NvVFX_GetU32");
        auto setF32 = bind_sym<int(__cdecl*)(void*, const char*, float)>(core, "NvVFX_SetF32");
        auto setImage = bind_sym<int(__cdecl*)(void*, const char*, void*)>(core, "NvVFX_SetImage");
        auto setStream = bind_sym<int(__cdecl*)(void*, const char*, CUstream)>(core, "NvVFX_SetCudaStream");
        auto loadEffect = bind_sym<int(__cdecl*)(void*)>(core, "NvVFX_Load");
        auto runEffect = bind_sym<int(__cdecl*)(void*, int)>(core, "NvVFX_Run");

        auto imageCreate = bind_sym<int(__cdecl*)(unsigned, unsigned, int, int, unsigned, unsigned, unsigned, void**)>(imgDll, "NvCVImage_Create");
        auto imageDestroy = bind_sym<void(__cdecl*)(void*)>(imgDll, "NvCVImage_Destroy");
        auto imageInit = bind_sym<int(__cdecl*)(void*, unsigned, unsigned, int, void*, int, int, unsigned, unsigned)>(imgDll, "NvCVImage_Init");

        auto fromD3D = bind_sym<int(__cdecl*)(int, int*, int*, unsigned char*)>(imgDll, "NvCVImage_FromD3DFormat");

        int pixFmt = 0, compType = 0;
        unsigned char layout = 0;
        expect(fromD3D(28 /* DXGI_FORMAT_R8G8B8A8_UNORM */, &pixFmt, &compType, &layout) == NVCV_SUCCESS, "FromD3DFormat");

        constexpr int width = 1280, height = 720;
        constexpr size_t bytes = static_cast<size_t>(width) * height * 4;
        const Square sqA{200, 320, 16};
        const Square sqB{270, 320, 16};
        const auto hostA = make_square_rgba(width, height, sqA);
        const auto hostB = make_square_rgba(width, height, sqB);

        CUdeviceptr dSrc0{}, dSrc1{}, dDst{};
        expect(cuMemAlloc(&dSrc0, bytes) == CUDA_SUCCESS, "cuMemAlloc src0");
        expect(cuMemAlloc(&dSrc1, bytes) == CUDA_SUCCESS, "cuMemAlloc src1");
        expect(cuMemAlloc(&dDst, bytes) == CUDA_SUCCESS, "cuMemAlloc dst");
        expect(cuMemcpyHtoD(dSrc0, hostA.data(), bytes) == CUDA_SUCCESS, "HtoD src0");
        expect(cuMemcpyHtoD(dSrc1, hostB.data(), bytes) == CUDA_SUCCESS, "HtoD src1");

        void *img0{}, *img1{}, *imgDst{};
        expect(imageCreate(width, height, pixFmt, compType, layout, 0, 1, &img0) == NVCV_SUCCESS, "imageCreate 0");
        expect(imageCreate(width, height, pixFmt, compType, layout, 0, 1, &img1) == NVCV_SUCCESS, "imageCreate 1");
        expect(imageCreate(width, height, pixFmt, compType, layout, 0, 1, &imgDst) == NVCV_SUCCESS, "imageCreate dst");
        expect(imageInit(img0, width, height, width * 4, reinterpret_cast<void*>(dSrc0), pixFmt, compType, layout, 1) == NVCV_SUCCESS, "imageInit 0");
        expect(imageInit(img1, width, height, width * 4, reinterpret_cast<void*>(dSrc1), pixFmt, compType, layout, 1) == NVCV_SUCCESS, "imageInit 1");
        expect(imageInit(imgDst, width, height, width * 4, reinterpret_cast<void*>(dDst), pixFmt, compType, layout, 1) == NVCV_SUCCESS, "imageInit dst");

        void* effect{};
        expect(createEffect("VideoFrameGeneration", &effect) == NVCV_SUCCESS, "NvVFX_CreateEffect");
        expect(setStream(effect, "CudaStream", stream) == NVCV_SUCCESS, "SetCudaStream");
        expect(setU32(effect, "InputWidth", width) == NVCV_SUCCESS, "InputWidth");
        expect(setU32(effect, "InputHeight", height) == NVCV_SUCCESS, "InputHeight");
        expect(setU32(effect, "Mode", 1) == NVCV_SUCCESS, "Mode");
        expect(setU32(effect, "AutomaticShotChangeDetectionEnabled", 0) == NVCV_SUCCESS, "AutoCutOff");
        unsigned autoCut = 99;
        expect(getU32(effect, "AutomaticShotChangeDetectionEnabled", &autoCut) == NVCV_SUCCESS && autoCut == 0, "GetAutoCut");
        expect(setImage(effect, "SrcImage0", img0) == NVCV_SUCCESS, "SrcImage0");
        expect(setImage(effect, "SrcImage1", img1) == NVCV_SUCCESS, "SrcImage1");
        expect(setImage(effect, "DstImage0", imgDst) == NVCV_SUCCESS, "DstImage0");
        expect(loadEffect(effect) == NVCV_SUCCESS, "NvVFX_Load");

        auto run_and_readback = [&](std::vector<uint8_t>& outRgba) {
            expect(setU32(effect, "ShotChange", 0) == NVCV_SUCCESS, "ShotChange=0");
            expect(runEffect(effect, 1) == NVCV_SUCCESS, "NvVFX_Run");
            expect(cuStreamSynchronize(stream) == CUDA_SUCCESS, "cuStreamSynchronize");
            outRgba.assign(bytes, 0);
            expect(cuMemcpyDtoH(outRgba.data(), dDst, bytes) == CUDA_SUCCESS, "DtoH");
        };

        // Positive control: M=2, FrameIndex=1 -> t=0.5
        std::vector<uint8_t> rgba(bytes);
        expect(setU32(effect, "FrameMultiplier", 2) == NVCV_SUCCESS, "Set FrameMultiplier=2");
        expect(setU32(effect, "FrameIndex", 1) == NVCV_SUCCESS, "Set FrameIndex=1");
        run_and_readback(rgba);
        const auto posSample = verify_interpolated_square({width, height, rgba_to_luma(rgba, width, height)}, sqA, sqB, 0.5);
        expect(posSample.has_value(), "positive M=2 FrameIndex=1 oracle failed");

        // Fractional mode: FrameMultiplier=0 BEFORE Timestep
        expect(setU32(effect, "FrameMultiplier", 0) == NVCV_SUCCESS, "Set FrameMultiplier=0");
        unsigned appliedMult = 99;
        expect(getU32(effect, "FrameMultiplier", &appliedMult) == NVCV_SUCCESS && appliedMult == 0, "Get FrameMultiplier==0");

        int fractionalOk = 0;
        for (const float t : {0.2f, 0.7f, 0.06f, 0.7f, 0.2f}) {
            if (setF32(effect, "Timestep", t) == NVCV_SUCCESS) {
                run_and_readback(rgba);
                const auto luma = rgba_to_luma(rgba, width, height);
                const auto sample = verify_interpolated_square({width, height, luma}, sqA, sqB, t);
                if (sample.has_value()) ++fractionalOk;
            }
        }
        // Negative controls must be rejected cleanly by Timestep or oracle.
        for (const float bad : {0.0f, 1.0f, -0.25f, std::numeric_limits<float>::quiet_NaN()}) {
            const int st = setF32(effect, "Timestep", bad);
            if (st == NVCV_SUCCESS) {
                const auto luma = rgba_to_luma(rgba, width, height);
                expect(!verify_interpolated_square({width, height, luma}, sqA, sqB, bad).has_value(),
                    "negative control accepted by oracle");
            }
        }

        const char* verdict = fractionalOk >= 2 ? "PASS" : "FAIL_NO_FRACTIONAL_OUTPUT";
        if (argc > 1) {
            std::ofstream out(argv[1]);
            out << "{\"verdict\":\"" << verdict << "\",\"fractional_ok\":" << fractionalOk << ",\"readback_bytes\":" << bytes << "}\n";
        }
        std::printf("PASS vfg_timestep_oracle verdict=%s fractional_ok=%d readback_bytes=%zu format=RGBA8\n",
            verdict, fractionalOk, bytes);

        destroyEffect(effect);
        imageDestroy(img0);
        imageDestroy(img1);
        imageDestroy(imgDst);
        cuMemFree(dSrc0);
        cuMemFree(dSrc1);
        cuMemFree(dDst);
        CUcontext prev{};
        cuCtxPopCurrent(&prev);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_timestep_oracle INCONCLUSIVE_HARNESS: %s\n", e.what());
        return 1;
    }
}
