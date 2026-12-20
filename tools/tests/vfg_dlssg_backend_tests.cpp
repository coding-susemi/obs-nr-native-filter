// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK — end-to-end admission + D3D12 DebugLayer + SDR/HDR16F/Shared-NVOF/Local-NVOF DLSS-G test suite.
#include "fg_dlssg_admission.h"
#include "vfg_dlssg_backend.h"
#include "anr_d3d.h"
#include "vfg_live_timing.h"
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

using namespace nr::fg::vfg;
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {

void require(bool ok, const char* msg)
{
    if (!ok) throw std::runtime_error(msg);
}

void check_hr(HRESULT hr, const char* msg)
{
    if (FAILED(hr)) {
        char buf[160]{};
        snprintf(buf, sizeof(buf), "%s (hr=0x%08lX)", msg, static_cast<unsigned long>(hr));
        throw std::runtime_error(buf);
    }
}

uint16_t float_to_half(float f) noexcept
{
    uint32_t x = 0;
    std::memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16) & 0x8000u;
    int exp = static_cast<int>((x >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = x & 0x007fffffu;
    if (exp <= 0) return static_cast<uint16_t>(sign);
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7c00u);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

float half_to_float(uint16_t h) noexcept
{
    const uint32_t sign = (static_cast<uint32_t>(h & 0x8000u)) << 16;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x03ffu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) bits = sign;
        else {
            float v = std::ldexp(static_cast<float>(mant), -24);
            return (h & 0x8000u) ? -v : v;
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

void test_admission_unit()
{
    require(!dlssg::validate_dlssg_dll(L"").accepted, "empty path rejected");
    require(dlssg::validate_dlssg_dll(L"nvngx_dlssg.dll").reason == "not_absolute", "relative path rejected");
    require(dlssg::validate_dlssg_dll(L"C:\\Windows\\System32\\kernel32.dll").reason == "invalid_filename",
        "wrong filename rejected");
    require(dlssg::validate_dlssg_dll(L"C:\\nonexistent_dir_dlssg\\nvngx_dlssg.dll").reason == "open_failed",
        "missing file rejected");

    const fs::path tmpDir = fs::temp_directory_path() / L"obs-dlssg-admission-test";
    std::error_code ec;
    fs::create_directories(tmpDir, ec);
    const fs::path fakeDll = tmpDir / L"nvngx_dlssg.dll";
    {
        std::ofstream out(fakeDll, std::ios::binary);
        std::vector<char> dummy(4096, 0);
        dummy[0] = 'M';
        dummy[1] = 'Z';
        out.write(dummy.data(), static_cast<std::streamsize>(dummy.size()));
    }
    const auto fakeRes = dlssg::validate_dlssg_dll(fakeDll.wstring());
    require(!fakeRes.accepted, "unsigned fake nvngx_dlssg.dll must be rejected");
    fs::remove(fakeDll, ec);

    if (fs::copy_file(L"C:\\Windows\\System32\\kernel32.dll", fakeDll, fs::copy_options::overwrite_existing, ec)) {
        const auto msRes = dlssg::validate_dlssg_dll(fakeDll.wstring());
        require(!msRes.accepted && (msRes.reason == "signer_not_nvidia" || msRes.reason == "signature_untrusted"),
            "non-NVIDIA signed DLL must be rejected");
        fs::remove(fakeDll, ec);
    }
    fs::remove_all(tmpDir, ec);
    std::puts("PASS dlssg_admission_unit: empty/relative/wrong-name/missing/unsigned/non-nvidia all rejected");
}

struct GpuFixture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> infoQueue;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    UINT64 fenceVal{};
    DXGI_ADAPTER_DESC1 adapterDesc{};

    explicit GpuFixture(bool enableDebug)
    {
        if (enableDebug) {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
                debug->EnableDebugLayer();
            }
        }
        ComPtr<IDXGIFactory4> factory;
        check_hr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> adapter;
        bool found = false;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            adapter->GetDesc1(&adapterDesc);
            if (adapterDesc.VendorId == 0x10deu && (adapterDesc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                found = true;
                break;
            }
            adapter.Reset();
        }
        require(found, "NVIDIA adapter not found");
        check_hr(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
        (void)device.As(&infoQueue);
        D3D12_COMMAND_QUEUE_DESC qd{};
        check_hr(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
        check_hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "CreateCommandAllocator");
        check_hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
        check_hr(list->Close(), "Close");
        check_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "CreateEventW");
    }

    ~GpuFixture()
    {
        if (event) CloseHandle(event);
    }

    void wait_idle()
    {
        const UINT64 v = ++fenceVal;
        check_hr(queue->Signal(fence.Get(), v), "Signal");
        if (fence->GetCompletedValue() < v) {
            check_hr(fence->SetEventOnCompletion(v, event), "SetEventOnCompletion");
            require(WaitForSingleObject(event, 5000) == WAIT_OBJECT_0, "wait_idle timeout");
        }
    }

    uint64_t count_debug_errors(bool printMessages = true)
    {
        if (!infoQueue) return 0;
        const UINT64 n = infoQueue->GetNumStoredMessages();
        uint64_t errors = 0;
        for (UINT64 i = 0; i < n; ++i) {
            SIZE_T bytes = 0;
            infoQueue->GetMessage(i, nullptr, &bytes);
            std::vector<uint8_t> storage(bytes);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (SUCCEEDED(infoQueue->GetMessage(i, msg, &bytes))) {
                if (msg->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                    msg->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
                    ++errors;
                    if (printMessages) {
                        std::printf("D3D12_ERROR[%u]: %s\n", static_cast<unsigned>(msg->ID), msg->pDescription);
                    }
                }
            }
        }
        infoQueue->ClearStoredMessages();
        return errors;
    }

    ComPtr<ID3D12Resource> make_tex(UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = h;
        d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Flags = flags;
        ComPtr<ID3D12Resource> res;
        check_hr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)), "make_tex");
        return res;
    }

    ComPtr<ID3D12Resource> make_buf(UINT64 bytes, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES init)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = d.DepthOrArraySize = d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> res;
        check_hr(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init,
            nullptr, IID_PPV_ARGS(&res)), "make_buf");
        return res;
    }

    void upload_bar(ID3D12Resource* tex, UINT w, UINT h, DXGI_FORMAT fmt, int barX, int barW)
    {
        const UINT bpp = fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
        const UINT pitch = (w * bpp + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
        auto up = make_buf(UINT64{pitch} * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* ptr = nullptr;
        check_hr(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)), "upload_bar map");
        for (UINT y = 0; y < h; ++y) {
            uint8_t* row = ptr + size_t(y) * pitch;
            for (UINT x = 0; x < w; ++x) {
                const bool inBar = static_cast<int>(x) >= barX && static_cast<int>(x) < barX + barW && y >= 180 && y < h - 180;
                if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    const uint16_t val = float_to_half(inBar ? 2.5f : 0.05f);
                    const uint16_t one = float_to_half(1.0f);
                    auto* px = reinterpret_cast<uint16_t*>(row + size_t(x) * 8u);
                    px[0] = val; px[1] = val; px[2] = val; px[3] = one;
                } else if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
                    const uint32_t c = inBar ? 900u : 120u;
                    reinterpret_cast<uint32_t*>(row)[x] = c | (c << 10) | (c << 20) | (3u << 30);
                } else {
                    const uint8_t c = inBar ? 235u : 24u;
                    row[x * 4 + 0] = c; row[x * 4 + 1] = c; row[x * 4 + 2] = c; row[x * 4 + 3] = 255u;
                }
            }
        }
        up->Unmap(0, nullptr);
        check_hr(alloc->Reset(), "alloc reset");
        check_hr(list->Reset(alloc.Get(), nullptr), "list reset");
        transition(list.Get(), tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Footprint = {fmt, w, h, 1, pitch};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list.Get(), tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        check_hr(list->Close(), "list close");
        ID3D12CommandList* arr[]{list.Get()};
        queue->ExecuteCommandLists(1, arr);
        wait_idle();
    }

    void upload_motion(ID3D12Resource* tex, UINT w, UINT h, float mvX, float mvY)
    {
        const UINT pitch = (w * 4u + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
        auto up = make_buf(UINT64{pitch} * h, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
        uint8_t* ptr = nullptr;
        check_hr(up->Map(0, nullptr, reinterpret_cast<void**>(&ptr)), "upload_motion map");
        const uint16_t hx = float_to_half(mvX);
        const uint16_t hy = float_to_half(mvY);
        for (UINT y = 0; y < h; ++y) {
            auto* row = reinterpret_cast<uint16_t*>(ptr + size_t(y) * pitch);
            for (UINT x = 0; x < w; ++x) {
                row[x * 2 + 0] = hx;
                row[x * 2 + 1] = hy;
            }
        }
        up->Unmap(0, nullptr);
        check_hr(alloc->Reset(), "alloc reset");
        check_hr(list->Reset(alloc.Get(), nullptr), "list reset");
        transition(list.Get(), tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src.PlacedFootprint.Footprint = {DXGI_FORMAT_R16G16_FLOAT, w, h, 1, pitch};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list.Get(), tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        check_hr(list->Close(), "list close");
        ID3D12CommandList* arr[]{list.Get()};
        queue->ExecuteCommandLists(1, arr);
        wait_idle();
    }

    double measure_bar_centroid_x(ID3D12Resource* tex, UINT w, UINT h, DXGI_FORMAT fmt)
    {
        const UINT bpp = fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u;
        const UINT pitch = (w * bpp + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
        auto rb = make_buf(UINT64{pitch} * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
        check_hr(alloc->Reset(), "alloc reset");
        check_hr(list->Reset(alloc.Get(), nullptr), "list reset");
        transition(list.Get(), tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst.PlacedFootprint.Footprint = {fmt, w, h, 1, pitch};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(list.Get(), tex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        check_hr(list->Close(), "list close");
        ID3D12CommandList* arr[]{list.Get()};
        queue->ExecuteCommandLists(1, arr);
        wait_idle();

        const uint8_t* ptr = nullptr;
        check_hr(rb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&ptr))), "rb map");
        double sumWX = 0.0, sumW = 0.0;
        const UINT y = h / 2;
        const uint8_t* row = ptr + size_t(y) * pitch;
        for (UINT x = 0; x < w; ++x) {
            double lum = 0.0;
            if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                const auto* px = reinterpret_cast<const uint16_t*>(row + size_t(x) * 8u);
                lum = std::max(0.0, static_cast<double>(half_to_float(px[0])) - 0.5);
            } else if (fmt == DXGI_FORMAT_R10G10B10A2_UNORM) {
                const uint32_t v = reinterpret_cast<const uint32_t*>(row)[x] & 0x3ffu;
                lum = v > 400u ? static_cast<double>(v - 400u) : 0.0;
            } else {
                const uint8_t v = row[x * 4];
                lum = v > 120u ? static_cast<double>(v - 120u) : 0.0;
            }
            sumWX += lum * static_cast<double>(x);
            sumW += lum;
        }
        rb->Unmap(0, nullptr);
        require(sumW > 0.0, "generated bar output is blank");
        return sumWX / sumW;
    }
};

void run_dlssg_case(GpuFixture& gpu, const std::wstring& dllPath, DXGI_FORMAT fmt,
    bool useSharedFlow, const char* label)
{
    constexpr UINT W = 1920, H = 1080;
    constexpr int barW = 120;
    constexpr int stepX = 16;

    VfgDlssgBackend::Config cfg{
        gpu.device.Get(), gpu.queue.Get(), nullptr, stdout, {W, H}, fmt, 1,
        default_frame_interval_ns, dllPath
    };
    std::string reason;
    auto backend = VfgDlssgBackend::try_create(cfg, reason);
    require(backend != nullptr, (std::string(label) + " try_create failed: " + reason).c_str());
    const uint32_t limit = backend->multiplier_limit();
    require(limit >= 2 && limit <= 4, "multiplier_limit out of range");

    auto texA = gpu.make_tex(W, H, fmt);
    auto texB = gpu.make_tex(W, H, fmt);
    auto texC = gpu.make_tex(W, H, fmt);
    auto outTex = gpu.make_tex(W, H, fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto mvTex = gpu.make_tex(W, H, DXGI_FORMAT_R16G16_FLOAT);

    gpu.upload_bar(texA.Get(), W, H, fmt, 500, barW);
    gpu.upload_bar(texB.Get(), W, H, fmt, 500 + stepX, barW);
    gpu.upload_bar(texC.Get(), W, H, fmt, 500 + 2 * stepX, barW);
    gpu.upload_motion(mvTex.Get(), W, H, static_cast<float>(-stepX), 0.0f);

    if (useSharedFlow) {
        auto bank = backend->try_reserve_bank();
        require(bank.has_value(), "reserve bank for unavailable check");
        FgPairDesc unavail{texA.Get(), texB.Get(), 1, 2, 2, false, false};
        unavail.flow.owner = nr::fg::ipc::FlowOwner::NrOwned;
        unavail.flow.provenance = nr::fg::ipc::FlowProvenance::HeldPrevious;
        unavail.reservedBank = bank;
        const auto rejected = backend->try_submit_pair(unavail, 0, 1);
        require(!rejected.has_value(), "NrUnavailable pair must be withheld");
        backend->release_reserved_bank(*bank);
        require(backend->guide_stats().ofaExecutions == 0, "NrUnavailable must not run local OFA");
    }

    auto submit_and_resolve = [&](ID3D12Resource* prev, ID3D12Resource* curr, uint64_t s0, uint64_t s1) {
        auto bank = backend->try_reserve_bank();
        require(bank.has_value(), "try_reserve_bank");
        FgPairDesc desc{prev, curr, s0, s1, 4u, false, false};
        desc.reservedBank = bank;
        if (useSharedFlow) {
            desc.flow.motion = mvTex.Get();
            desc.flow.guideWidth = W;
            desc.flow.guideHeight = H;
            desc.flow.mvScaleX = 1.0f;
            desc.flow.mvScaleY = 1.0f;
            desc.flow.owner = nr::fg::ipc::FlowOwner::NrOwned;
            desc.flow.provenance = nr::fg::ipc::FlowProvenance::Valid;
        } else {
            desc.flow.owner = nr::fg::ipc::FlowOwner::ConsumerFallback;
        }
        const uint64_t t0 = clock_ns();
        const auto ticket = backend->try_submit_pair(desc, 0, 1);
        require(ticket.has_value(), "try_submit_pair failed");
        require(ticket->activeMultiplier == limit && ticket->lastSubmittedSub == limit - 1u,
            "Ada hardware cap must clamp requested 4x to MultiFrameCountMax+1");
        while (!backend->subframe_ready(*ticket, 1)) SwitchToThread();
        const double evalMs = static_cast<double>(clock_ns() - t0) / 1e6;

        check_hr(gpu.alloc->Reset(), "resolve alloc reset");
        check_hr(gpu.list->Reset(gpu.alloc.Get(), nullptr), "resolve list reset");
        backend->resolve_subframe(gpu.list.Get(), *ticket, outTex.Get(), 1);
        check_hr(gpu.list->Close(), "resolve list close");
        ID3D12CommandList* arr[]{gpu.list.Get()};
        gpu.queue->ExecuteCommandLists(1, arr);
        gpu.wait_idle();
        backend->retire_pair(*ticket, gpu.fence.Get(), gpu.fenceVal);
        require(backend->retired_work_complete(*ticket), "retired_work_complete");
        return evalMs;
    };

    (void)submit_and_resolve(texA.Get(), texB.Get(), 10, 11);
    const double ms2 = submit_and_resolve(texB.Get(), texC.Get(), 11, 12);

    const double centroid = gpu.measure_bar_centroid_x(outTex.Get(), W, H, fmt);
    const double expectedMid = 500.0 + stepX * 1.5 + (barW - 1) * 0.5;
    const double errPx = std::abs(centroid - expectedMid);
    const auto gstats = backend->guide_stats();
    std::printf("PASS %s: limit=%ux evalMs=%.3f centroidX=%.2f expected=%.2f errPx=%.2f ofa=%llu sharedHits=%llu\n",
        label, limit, ms2, centroid, expectedMid, errPx,
        static_cast<unsigned long long>(gstats.ofaExecutions),
        static_cast<unsigned long long>(gstats.sharedHits));

    require(errPx <= 2.0, "interpolated bar midpoint error exceeded 2.0px");
    if (useSharedFlow) {
        require(gstats.ofaExecutions == 0 && gstats.sharedHits >= 2,
            "Shared NVOF mode must have 0 local OFA executions and >=2 shared hits");
    } else {
        require(gstats.ofaExecutions >= 2 && gstats.sharedHits == 0,
            "Local NVOF fallback must execute local OFA when NR is OFF");
    }

    backend->synchronize();
    require(backend->close(), "backend->close() must confirm clean drain");
}

} // namespace

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    try {
        test_admission_unit();

        const std::wstring dllPath = dlssg::find_dlssg_dll_path();
        if (dllPath.empty()) {
            std::puts("SKIP vfg_dlssg_backend_tests GPU cases: no NVIDIA-signed BYO nvngx_dlssg.dll found");
            return 0;
        }
        std::printf("INFO admitted BYO nvngx_dlssg.dll: %ls\n", dllPath.c_str());

        GpuFixture gpu(true);
        std::printf("INFO adapter=%ls\n", gpu.adapterDesc.Description);

        run_dlssg_case(gpu, dllPath, DXGI_FORMAT_R8G8B8A8_UNORM, true, "sdr_1080p_shared_nvof");
        const uint64_t err1 = gpu.count_debug_errors();
        require(err1 == 0, "D3D12 DebugLayer errors during SDR Shared NVOF");

        run_dlssg_case(gpu, dllPath, DXGI_FORMAT_R8G8B8A8_UNORM, false, "sdr_1080p_local_nvof");
        const uint64_t err2 = gpu.count_debug_errors();
        require(err2 == 0, "D3D12 DebugLayer errors during SDR Local NVOF");

        run_dlssg_case(gpu, dllPath, DXGI_FORMAT_R16G16B16A16_FLOAT, true, "hdr16f_1080p_shared_nvof");
        const uint64_t err3 = gpu.count_debug_errors();
        require(err3 == 0, "D3D12 DebugLayer errors during HDR16F Shared NVOF");

        run_dlssg_case(gpu, dllPath, DXGI_FORMAT_R16G16B16A16_FLOAT, false, "hdr16f_1080p_local_nvof");
        const uint64_t err4 = gpu.count_debug_errors();
        require(err4 == 0, "D3D12 DebugLayer errors during HDR16F Local NVOF");

        std::printf("PASS vfg_dlssg_backend_tests: all cases PASS debugErrors=0\n");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL vfg_dlssg_backend_tests: %s\n", e.what());
        return 1;
    }
}
