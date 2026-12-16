// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK — single hardware fixture and end-to-end quality controls.
#include "vfg_dml_backend.h"
#include "vfg_ampere_compat.h"
#include "vfg_shot_change.h"
#include "vfg_fence_wait.h"
#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using namespace nr::fg::vfg;
using Microsoft::WRL::ComPtr;
namespace {
constexpr UINT width = 1920, height = 1080, pitch = width * 4, imageBytes = pitch * height;
using Image = std::vector<uint32_t>;
using Frames = std::vector<Image>;
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void check(HRESULT hr) { require(SUCCEEDED(hr), "D3D12 fixture operation failed"); }

void retarget() {
    std::vector<std::byte> input(144), output;
    auto put = [&](size_t offset, auto v) { std::memcpy(input.data() + offset, &v, sizeof(v)); };
    put(0, 0xba55ed50u); put(4, 0x00100001u); put(8, 128u);
    put(16, 0x01010002u); put(20, 64u); put(24, 64u); put(44, 89u);
    put(80, 0x464c457fu); put(84, 0x0102u); put(98, 190u); put(128, 0x00590559u);
    VfgFatbinChanges changes;
    std::string why;
    const auto original = input;
    require(retargetVfgFatbin(input, output, changes, why), "SM89 retarget failed");
    require(input == original && changes.containers == 1 && changes.elfFlags == 1, "fatbin isolation");
    put(44, 86u); put(128, 0x00560556u);
    require(output == input, "retarget modified unexpected bytes");
    put(24, UINT64_MAX);
    require(!retargetVfgFatbin(input, output, changes, why) && output.empty() && !changes.containers,
        "bad fatbin length or stale output");
    require(vfgAmpereArchitecture(8,6) && !vfgAmpereArchitecture(8,5) && !vfgAmpereArchitecture(8,9) &&
        VfgDmlBackend::supports_vendor(0x1002) && !VfgDmlBackend::supports_vendor(0x8086), "adapter guard");
    std::puts("SM89->SM86 exact private copy, malformed length and vendor guards PASS");
}

struct Fixture {
    DXGI_FORMAT format;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12InfoQueue> info;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> cmd;
    ComPtr<ID3D12Fence> fence;
    ComPtr<ID3D12Resource> prev, curr, flags;
    Image current;
    UINT64 value{};
    explicit Fixture(DXGI_FORMAT fmt) : format(fmt), current(width * height) {
        ComPtr<IDXGIFactory4> factory;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 ad{};
        for (UINT i = 0; ; ++i) {
            check(factory->EnumAdapters1(i, &adapter));
            check(adapter->GetDesc1(&ad));
            if (VfgDmlBackend::supports_vendor(ad.VendorId)) break;
        }
        VfgDmlBackend::configure_dred(ad.VendorId);
        check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)));
        check(device.As(&info));
        std::printf("adapter=%ls format=%u 1920x1080\n", ad.Description, unsigned(format));
        D3D12_COMMAND_QUEUE_DESC desc{};
        check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(&cmd)));
        check(cmd->Close());
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));

        flags = buffer(VfgShotChange::slot_count * 256, D3D12_HEAP_TYPE_UPLOAD);
        void* ptr{};
        check(flags->Map(0, nullptr, &ptr));
        std::memset(ptr, 0, VfgShotChange::slot_count * 256);
        static_cast<uint32_t*>(ptr)[VfgShotChange::cut_word(3)] = 1;
        flags->Unmap(0, nullptr);
        prev = texture(); curr = texture();
        auto upload = buffer(2 * imageBytes, D3D12_HEAP_TYPE_UPLOAD);
        check(upload->Map(0, nullptr, &ptr));
        const unsigned bits = fmt == DXGI_FORMAT_R8G8B8A8_UNORM ? 8 : 10;
        for (UINT frame = 0; frame < 2; ++frame) {
            for (UINT y = 0; y < height; ++y) for (UINT x = 0; x < width; ++x) {
                const auto pos = y * width + x;
                const unsigned u = x + 36 - frame * 36;
                const auto gray = (u >= 700 && u < 1050 && y > 340 && y < 740) ? 225u : 32u;
                const unsigned c = (x < 3 || x >= width - 3 || y < 3 || y >= height - 3) ? 255u : gray;
                const auto pixel = (c << (bits - 8)) * (1u + (1u << bits) + (1u << (2 * bits)));
                static_cast<uint32_t*>(ptr)[frame * width * height + pos] = pixel;
                if (frame) current[pos] = pixel | (UINT32_MAX << (3 * bits));
            }
        }
        upload->Unmap(0, nullptr);
        begin();
        for (UINT i = 0; i < 2; ++i) {
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = upload.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = UINT64{i} * imageBytes;
            src.PlacedFootprint.Footprint = {format, width, height, 1, pitch};
            dst.pResource = i ? curr.Get() : prev.Get();
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Transition = {dst.pResource, 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON};
            cmd->ResourceBarrier(1, &b);
        }
        execute();
    }
    ComPtr<ID3D12Resource> buffer(UINT64 size, D3D12_HEAP_TYPE type)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = type;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = size;
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> result;
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&result)));
        return result;
    }
    ComPtr<ID3D12Resource> texture(D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST)
    {
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width; desc.Height = height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        ComPtr<ID3D12Resource> result;
        check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
            nullptr, IID_PPV_ARGS(&result)));
        return result;
    }

    void begin() {
        check(allocator->Reset());
        check(cmd->Reset(allocator.Get(), nullptr));
    }
    void execute() {
        check(cmd->Close());
        ID3D12CommandList* lists[]{cmd.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(fence.Get(), ++value));
        std::unique_ptr<void, decltype(&CloseHandle)> event(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
        check(fence->SetEventOnCompletion(value, event.get()));
        require(wait_for_fence_event({device.Get(), fence.Get(), event.get(), value, 10000}) == WAIT_OBJECT_0,
            "GPU fixture timeout");
    }
    void diagnostics() {
        unsigned errors = 0;
        for (UINT64 i = 0; i < info->GetNumStoredMessages(); ++i) {
            SIZE_T size{};
            check(info->GetMessage(i, nullptr, &size));
            std::vector<std::byte> storage(size);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            check(info->GetMessage(i, msg, &size));
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                if (++errors <= 5) std::fprintf(stderr, "%s\n", msg->pDescription);
            }
        }
        std::printf("D3D12 debug layer errors=%u\n", errors);
        require(!errors, "D3D12 validation errors");
    }
    Frames render(VfgDmlBackend& backend, FgPairDesc pair) {
        pair.reservedBank = backend.try_reserve_bank();
        const auto t = backend.try_submit_pair(pair, 0, 1);
        require(t && pair.reservedBank == t->slotParity, "reservation not consumed");
        backend.synchronize();
        Frames frames;
        for (UINT i = 1; i <= t->lastSubmittedSub; ++i) {
            require(backend.subframe_ready(*t, i), "subframe unavailable after drain");
            auto out = texture(D3D12_RESOURCE_STATE_COMMON);
            auto rb = buffer(imageBytes, D3D12_HEAP_TYPE_READBACK);
            begin();
            backend.resolve_subframe(cmd.Get(), *t, out.Get(), i);
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = out.Get();
            dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint.Footprint = {format, width, height, 1, pitch};
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            execute();
            void* mapped{};
            check(rb->Map(0, nullptr, &mapped));
            auto& image = frames.emplace_back(width * height);
            std::memcpy(image.data(), mapped, imageBytes);
            rb->Unmap(0, nullptr);
            const auto mask = format == DXGI_FORMAT_R8G8B8A8_UNORM ? 0xff000000u : 0xc0000000u;
            for (auto pixel : image) require((pixel & mask) == mask, "non-opaque output");
        }
        backend.retire_pair(*t, fence.Get(), value);
        require(!backend.subframe_ready(*t, 1) && backend.retired_work_complete(*t), "stale ticket");
        return frames;
    }
};

void rejection(Fixture& f, VfgDmlBackend& backend) {
    const auto a = backend.try_reserve_bank(), b = backend.try_reserve_bank();
    std::array<uint32_t, batch_capacity - 2> held{};
    for (auto& bank : held) bank = backend.try_reserve_bank().value();
    require(a && b && a != b && !backend.try_reserve_bank(), "full ring admitted");
    FgPairDesc pair{f.prev.Get(), f.curr.Get(), 1, 2, 0, false};
    pair.reservedBank = b;
    for (float t : {0.f, -1.f, 1.f, 2.f, std::numeric_limits<float>::quiet_NaN()}) {
        pair.plan = {1, {t}};
        require(!backend.try_submit_pair(pair, 0, 1), "invalid t accepted");
    }
    pair.plan = {8, {}};
    require(!backend.try_submit_pair(pair, 0, 1), "malformed plan count");
    pair.plan = {1, {.5f}};
    const auto ticket = backend.try_submit_pair(pair, 0, 1);
    require(ticket && ticket->slotParity == *b, "pre-reserved second bank not used");
    backend.synchronize();
    ComPtr<ID3D12Fence> gate;
    check(f.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
    backend.retire_pair(*ticket, gate.Get(), 1);
    const auto early = backend.try_reserve_bank();
    check(gate->Signal(1));
    require(!early && backend.try_reserve_bank() == b, "consumer fence violated");
    require(!backend.subframe_ready(*ticket, 1), "stale bank reused");
    backend.release_reserved_bank(*a);
    backend.release_reserved_bank(*b);
    for (auto bank : held) backend.release_reserved_bank(bank);
    std::puts("busy ring, malformed plans, stale ticket and consumer fence PASS");
}

void gpu(Fixture& f, VfgDmlBackend::Config c) {
    FgPairDesc pair{f.prev.Get(), f.curr.Get(), 1, 2, 3, false};
    Frames high, medium, budget;
    c.allowBudgetMix = true;
    {
        VfgDmlBackend backend(f.queue.Get(), c, f.flags.Get());
        rejection(f, backend);
        high = f.render(backend, pair);
        require(high.size() == 2 && backend.last_pair_stats().highBackboneRuns == 1, "High cache");
        pair.mixedForBudget = true;
        budget = f.render(backend, pair);
        pair.effectiveMultiplier = 4;
        const auto dynamic = f.render(backend, pair);
        const auto stats = backend.last_pair_stats();
        require(dynamic.size() == 3 && stats.highBackboneRuns == 1 && stats.medBackboneRuns == 1,
            "4x dynamic cache");
        pair.mixedForBudget = false;
        pair.effectiveMultiplier = 0;
        pair.plan = {3, {.06f, .20f, .70f}};
        const auto fractional = f.render(backend, pair);
        require(fractional.size() == 3, "fractional count");
        double last = 0;
        for (const auto& image : fractional) {
            double sum = 0, weight = 0;
            for (UINT y = 340; y < 740; ++y) for (UINT x = 500; x < 1200; ++x) {
                const auto intensity = image[y * width + x] & 255;
                sum += x * intensity; weight += intensity;
            }
            const auto center = sum / weight;
            std::printf("center=%.4f ", center);
            require(center > last, "non-monotonic interpolation");
            last = center;
        }
        std::puts("fractional .06/.20/.70 PASS");
        pair.plan = {};
        pair.effectiveMultiplier = 2;
        pair.cutSlot = 3;
        require(f.render(backend, pair).at(0) == f.current, "High cut mismatch");
        require(backend.close(), "High drain");
    }
    c.quality = 1;
    {
        VfgDmlBackend backend(f.queue.Get(), c, f.flags.Get());
        require(f.render(backend, pair).at(0) == f.current, "Medium cut mismatch");
        pair.cutSlot = 2;
        pair.effectiveMultiplier = 3;
        medium = f.render(backend, pair);
        require(medium.size() == 2 && backend.last_pair_stats().medBackboneRuns == 1, "Medium cache");
        require(backend.close(), "Medium drain");
    }
    c.quality = 3;
    VfgDmlBackend mixed(f.queue.Get(), c, f.flags.Get());
    const auto result = f.render(mixed, pair);
    const auto stats = mixed.last_pair_stats();
    require(stats.highBackboneRuns == 1 && stats.medBackboneRuns == 1, "mixed cache");
    require(result == budget, "dynamic 3x disagrees with static mixed");
    require(high[0] != medium[0] && high[1] != medium[1], "controls indistinguishable");
    require(result.size() == 2 && result[0] == medium[0] && result[1] == high[1], "mixed output assignment");
    for (const auto& image : result) for (UINT y = 5; y < height - 5; ++y) {
        for (UINT x : {3u, width - 4}) require((image[y * width + x] & 255) == 32, "rim leaked inward");
    }
    require(mixed.close(), "mixed drain");
    std::puts("3x High/Medium exact controls; mixed runs=1/1, 4x budget, rim, alpha, cutMAD=0 PASS");
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        retarget();
        if (argc != 3 || !*argv[1] || !*argv[2]) {
            std::puts("SKIP: OBS_VFG_TEST_MODEL and OBS_VFG_TEST_RUNTIME required for GPU tests");
            return 77;
        }
        ComPtr<ID3D12Debug> debug;
        check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
        debug->EnableDebugLayer();
        for (auto format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM}) {
            Fixture f(format);
            VfgDmlBackend::Config c{argv[2], argv[1], width, height, format};
            try {
                if (format == DXGI_FORMAT_R8G8B8A8_UNORM) {
                    namespace fs = std::filesystem;
                    auto absent = c;
                    absent.runtimeDirectory = fs::current_path() / ("missing-vfg-" + std::to_string(GetCurrentProcessId()));
                    require(fs::create_directory(absent.runtimeDirectory), "missing-runtime fixture");
                    struct Cleanup {
                        fs::path path;
                        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
                    } cleanup{absent.runtimeDirectory};
                    std::string why;
                    require(!VfgDmlBackend::try_create(f.queue.Get(), absent, nullptr, why) &&
                        why.find("DirectML.dll") != std::string::npos, "missing DirectML not reported");
                    for (auto file : {L"DirectML.dll", L"onnxruntime_providers_shared.dll"})
                        fs::copy_file(c.runtimeDirectory / file, absent.runtimeDirectory / file);
                    require(!VfgDmlBackend::try_create(f.queue.Get(), absent, nullptr, why) &&
                        why.find("onnxruntime.dll") != std::string::npos, "missing ORT not reported");
                    std::puts("missing DirectML and missing ORT separately rejected");
                }
                if (format == DXGI_FORMAT_R8G8B8A8_UNORM) gpu(f, c);
                else {
                    c.quality = 3;
                    VfgDmlBackend backend(f.queue.Get(), c, f.flags.Get());
                    FgPairDesc pair{f.prev.Get(), f.curr.Get(), 1, 2, 3, false};
                    const auto hdr = f.render(backend, pair);
                    require(hdr.size() == 2 && hdr[0] != hdr[1], "10-bit interpolation");
                    pair.cutSlot = 3;
                    const auto cut = f.render(backend, pair);
                    require(cut[0] == f.current && cut[1] == f.current, "10-bit cut");
                    require(backend.close(), "10-bit drain");
                    std::puts("10-bit mixed, opaque, cutMAD=0 PASS");
                }
            } catch (...) { f.diagnostics(); throw; }
            f.diagnostics();
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL: %s\n", error.what());
        return 1;
    }
}
