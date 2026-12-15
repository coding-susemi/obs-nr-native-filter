// SPDX-License-Identifier: GPL-3.0-only
#include "vfg_reflex.h"
#include "fg_vfg_session.h"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cstdio>
#include <filesystem>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const fs::path trtBin = argc >= 2 ? fs::path(argv[1]) : fs::path{};

        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter1> adapter;
        ComPtr<ID3D12Device> device;
        expect(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "CreateDXGIFactory1");
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> cand;
            if (factory->EnumAdapters1(i, &cand) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(cand->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                desc.VendorId == 0x10DEu) {
                adapter = cand;
                break;
            }
        }
        expect(adapter != nullptr, "NVIDIA adapter required");
        expect(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))),
            "D3D12CreateDevice");

        HMODULE cudart = !trtBin.empty()
            ? LoadLibraryExW((trtBin / L"cudart64_12.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH)
            : LoadLibraryW(L"cudart64_12.dll");
        using StreamCreatePrioFn = int(__cdecl*)(void**, unsigned int, int);
        using StreamGetPrioFn = int(__cdecl*)(void*, int*);
        using StreamDestroyFn = int(__cdecl*)(void*);
        auto createStream = cudart ? reinterpret_cast<StreamCreatePrioFn>(GetProcAddress(cudart, "cudaStreamCreateWithPriority")) : nullptr;
        auto getStreamPrio = cudart ? reinterpret_cast<StreamGetPrioFn>(GetProcAddress(cudart, "cudaStreamGetPriority")) : nullptr;
        auto destroyStream = cudart ? reinterpret_cast<StreamDestroyFn>(GetProcAddress(cudart, "cudaStreamDestroy")) : nullptr;

        for (uint32_t mode = 0; mode <= 3; ++mode) {
            auto rb = set_gpu_process_priority_mode(mode, false, stdout);
            expect(rb.d3dkmtRequested == ((mode == 2 || mode == 3) ? 3 : 2), "D3DKMT table mismatch");
            expect(rb.d3dQueueRequested == ((mode == 1 || mode == 3)
                ? D3D12_COMMAND_QUEUE_PRIORITY_HIGH : D3D12_COMMAND_QUEUE_PRIORITY_NORMAL), "D3D12 table mismatch");
            expect(rb.cudaStreamRequested == ((mode == 1 || mode == 3) ? -1 : 0), "CUDA stream table mismatch");

            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Priority = rb.d3dQueueRequested;
            ComPtr<ID3D12CommandQueue> queue;
            const HRESULT hr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
            if (SUCCEEDED(hr) && queue) {
                rb.d3dQueueActual = queue->GetDesc().Priority;
                rb.d3dState = "OK";
            } else {
                rb.d3dState = "PRIORITY_UNSUPPORTED";
            }
            expect(rb.d3dQueueRequested == D3D12_COMMAND_QUEUE_PRIORITY_NORMAL ||
                rb.d3dQueueActual == D3D12_COMMAND_QUEUE_PRIORITY_HIGH ||
                std::string_view(rb.d3dState) == "PRIORITY_UNSUPPORTED", "unexpected D3D12 priority state");

            if (createStream && getStreamPrio && destroyStream) {
                void* stream{};
                if (createStream(&stream, 1 /* cudaStreamNonBlocking */, rb.cudaStreamRequested) == 0 && stream) {
                    (void)getStreamPrio(stream, &rb.cudaStreamActual);
                    destroyStream(stream);
                    rb.cudaState = "OK";
                    if (mode == 1 || mode == 3) expect(rb.cudaStreamActual <= 0, "CUDA priority <= 0 required");
                    else expect(rb.cudaStreamActual == 0, "CUDA priority == 0 required");
                }
            }
            std::printf("mode=%u d3dkmt=%d(%s) d3d_actual=%d(%s) cuda_actual=%d(%s)\n",
                mode, rb.d3dkmtActual, rb.d3dkmtState, rb.d3dQueueActual, rb.d3dState,
                rb.cudaStreamActual, rb.cudaState);
        }
        if (cudart) FreeLibrary(cudart);
        std::printf("PASS vfg_priority_mode 0..3 expectation matrix verified\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
