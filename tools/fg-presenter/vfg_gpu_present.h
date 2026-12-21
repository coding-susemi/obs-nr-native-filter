// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "vfg_gpu.h"
#include "post_pass.h"
#ifdef OBS_NR_SMOKE_ADAPTER
#include <bit>
#include <string_view>
#include <stdexcept>
#endif

namespace nr::fg::vfg {
#ifdef OBS_NR_SMOKE_ADAPTER
// The smoke producers must bind the actual offered LUID, not merely find an
// installed CUDA device with a matching architecture.
struct SmokeAdapter {
    ComPtr<IDXGIAdapter1> selected;
    uint32_t vendor{};
    static bool matches_sm(LUID luid, unsigned sm)
    {
        if (!sm) return true;
        const auto dll = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!dll) return false;
        std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> owner(dll, FreeLibrary);
        const auto init = std::bit_cast<int(WINAPI*)(unsigned)>(GetProcAddress(dll, "cuInit"));
        const auto count = std::bit_cast<int(WINAPI*)(int*)>(GetProcAddress(dll, "cuDeviceGetCount"));
        const auto device = std::bit_cast<int(WINAPI*)(int*, int)>(GetProcAddress(dll, "cuDeviceGet"));
        const auto id = std::bit_cast<int(WINAPI*)(char*, unsigned*, int)>(GetProcAddress(dll, "cuDeviceGetLuid"));
        const auto attr = std::bit_cast<int(WINAPI*)(int*, int, int)>(GetProcAddress(dll, "cuDeviceGetAttribute"));
        int total{};
        if (!init || !count || !device || !id || !attr || init(0) || count(&total)) return false;
        for (int i = 0; i < total; ++i) {
            LUID actual{};
            unsigned mask{};
            int dev{}, major{}, minor{};
            if (!device(&dev, i) && !id(reinterpret_cast<char*>(&actual), &mask, dev) && mask &&
                actual.LowPart == luid.LowPart && actual.HighPart == luid.HighPart &&
                !attr(&major, 75, dev) && !attr(&minor, 76, dev) && unsigned(major * 10 + minor) == sm) return true;
        }
        return false;
    }
    bool select(int& argc, wchar_t** argv)
    {
        unsigned sm{};
        int keep = 3;
        for (int i = 3; i < argc; ++i) {
            const std::wstring_view arg(argv[i]);
            if (arg == L"--adapter-vendor") {
                if (vendor || ++i == argc) throw std::invalid_argument("adapter vendor");
                if (!_wcsicmp(argv[i], L"0x1002")) vendor = 0x1002;
                else if (!_wcsicmp(argv[i], L"0x10DE")) vendor = 0x10de;
                else throw std::invalid_argument("adapter vendor");
            } else if (arg == L"--require-sm") {
                if (sm || ++i == argc) throw std::invalid_argument("SM");
                const std::wstring_view value(argv[i]);
                if (value.size() < 2 || value.size() > 3 || value.front() == L'0' ||
                    value.find_first_not_of(L"0123456789") != value.npos) throw std::invalid_argument("SM");
                sm = static_cast<unsigned>(wcstoul(argv[i], nullptr, 10));
            } else argv[keep++] = argv[i];
        }
        argc = keep;
        ComPtr<IDXGIFactory1> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "smoke DXGI factory");
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            const auto hr = factory->EnumAdapters1(i, &candidate);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            check(hr, "smoke DXGI adapter");
            DXGI_ADAPTER_DESC1 desc{};
            check(candidate->GetDesc1(&desc), "smoke adapter description");
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || (vendor && desc.VendorId != vendor) ||
                !matches_sm(desc.AdapterLuid, sm)) continue;
            selected = candidate;
            vendor = desc.VendorId;
            return true;
        }
        std::puts("NOT RUN: hardware-unavailable");
        return false;
    }
};

#endif
// One generation, one direct queue. The intermediate is copied then sampled on
// that same queue, so descriptors never have to be rewritten while in flight.
class PresentBlit {
    ComPtr<ID3D12DescriptorHeap> rtv_;
    std::unique_ptr<PostPass> pass_;
    bool directCopy_{};
    DXGI_SWAP_CHAIN_DESC1 output_{};
    UINT stride_{};
    Handle capacity_;
    bool acquired_{};
public:
    ComPtr<ID3D12Resource> source;
    explicit PresentBlit(Gpu&);
    bool acquire(uint64_t cutoff);
    bool needed(const ipc::PostScale& post) const { return source && (!directCopy_ || post.mode); }
    void record(ID3D12GraphicsCommandList*, IDXGISwapChain3*, const ipc::PostScale& = {});
    UINT flip(IDXGISwapChain3*);
};
} // namespace nr::fg::vfg
