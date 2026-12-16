// SPDX-License-Identifier: GPL-3.0-only
#include "native_vfg_graph.h"
#include "rife_trt_backend.h"

#include <dxgi1_4.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using namespace nr::fg::vfg;

void expect(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

LUID find_nvidia_luid()
{
    ComPtr<IDXGIFactory4> factory;
    expect(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))), "CreateDXGIFactory1");
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
            desc.VendorId == 0x10DEu) {
            return desc.AdapterLuid;
        }
    }
    throw std::runtime_error("No NVIDIA DXGI adapter found");
}

struct FailingCaptureHook final : IRifeGraphHook {
    bool allowCapture{true};
    uint64_t fallbackCalls{};
    bool supports_cuda_graph() const noexcept override { return true; }
    bool capture_pair_graph(size_t, uint32_t, float, void*) override { return allowCapture; }
    bool replay_pair_graph(size_t, uint32_t, float, void*) override { return allowCapture; }
};
} // namespace

int main(int argc, char** argv)
{
    try {
        expect(argc >= 3, "usage: cuda_graph_runner_tests <rife_dir> <trt_bin_dir>");
        const fs::path rifeDir = argv[1];
        const fs::path trtBin = argv[2];

        // 1) Synthetic capture failure fallback verification
        {
            FailingCaptureHook hook;
            CudaGraphRunner runner;
            expect(runner.execute(&hook, 0, 0, 0.5f, nullptr, [&] { return false; }), "initial graph succeeds");
            hook.allowCapture = false;
            bool fallbackRan = false;
            expect(runner.execute(&hook, 1, 0, 0.25f, nullptr, [&] {
                fallbackRan = true;
                return true;
            }), "capture unsupported must recover cleanly via non-captured fallback");
            expect(fallbackRan && runner.stats().fallbacks == 1 && !runner.stats().active,
                "fallback stats recorded cleanly");
        }

        // 2) Real RIFE 1080p half CUDA Graph 300-frame bank rotation.
        Session s{};
        s.width = 1920;
        s.height = 1080;
        s.adapter = find_nvidia_luid();
        s.backend = Backend::RifeTrt;
        s.multiplier = 4;
        s.rifeFlowMode = 1; // half
        s.cudaGraphEnabled = 1;
        s.prioritySplitMode = 1;

        Gpu gpu(s, nullptr, 4, false);
        RifeTrtBackend backend(gpu, s, rifeDir, trtBin);
        expect(!backend.faulted(), ("backend init failed: " + backend.last_error()).c_str());
        expect(backend.rife_graph_hook() != nullptr && backend.rife_graph_hook()->supports_cuda_graph(),
            "IRifeGraphHook must report supports_cuda_graph()==true");

        FgPairDesc pair{};
        pair.prevTex = gpu.input[0].Get();
        pair.currTex = gpu.input[1].Get();
        pair.effectiveMultiplier = 4;
        for (int frame = 0; frame < 100; ++frame) { // 100 pairs * 3 subframes = 300 frames
            pair.prevSerial = static_cast<uint64_t>(frame) + 1;
            pair.currSerial = pair.prevSerial + 1;
            const auto t = backend.submit_pair(pair, 0, 1);
            expect(t.has_value(), "300-frame CUDA graph submit_pair failed");
            expect(t->slotParity == static_cast<unsigned>(frame) % batch_capacity, "graph bank rotation");
            backend.retire_pair(*t); // No display consumer in this throughput test.
            if (t->slotParity + 1 == batch_capacity) backend.synchronize();
        }
        backend.synchronize();
        expect(!backend.faulted(), "RifeTrtBackend faulted during 300-frame CUDA Graph run");
        std::printf("PASS cuda_graph_runner frames=300 fallback=1 mode=half\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
