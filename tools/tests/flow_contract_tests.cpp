// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK - one QA host owns the CPU flow contract and the opt-in
// fence-owned shared-ring lane; CMake registers a single flow_contract target.
#include "nr_guides.h"
#include "nr_flow_broker.h"
#include "nr_flow_scenario.h"
#include "nr_motion_median.h"
#include "nr_nvof_densify.h"
#include "nr_flow_refine.h"
#include "nr_flow_fill.h"
#include "nr_flow_subpixel.h"
#include "nr_flow_adapt.h"
#include "nr_hud_detect.h"
#include "nr_hud_compose.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using namespace nr;
using Microsoft::WRL::ComPtr;
static unsigned checks = 0;
static void require(bool value, const char* why) { ++checks; if (!value) throw std::runtime_error(why); }

namespace {
void gpu_checked(HRESULT result, const char* why) { require(SUCCEEDED(result), why); }
void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
    D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
    list->ResourceBarrier(1, &barrier);
}
D3D12_RESOURCE_DESC texture_description(Extent extent)
{
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = extent.width;
    description.Height = extent.height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_R16G16_FLOAT;
    description.SampleDesc.Count = 1;
    return description;
}
ComPtr<ID3D12Resource> texture(ID3D12Device* device, Extent extent)
{
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    const auto description = texture_description(extent);
    ComPtr<ID3D12Resource> result;
    gpu_checked(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&result)), "QA motion texture");
    return result;
}
ComPtr<ID3D12Resource> buffer(ID3D12Device* device, uint64_t bytes, D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = type;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = bytes;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> result;
    gpu_checked(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &description,
        type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&result)), "QA buffer");
    return result;
}
uint16_t half_of(float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof bits);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const uint32_t exponent = (bits >> 23) & 0xffu;
    uint32_t mantissa = bits & 0x7fffffu;
    if (exponent == 0xffu) return static_cast<uint16_t>(sign | 0x7c00u | (mantissa ? 0x200u : 0u));
    const auto adjusted = static_cast<int32_t>(exponent) - 112;
    if (adjusted >= 0x1f) return static_cast<uint16_t>(sign | 0x7c00u);
    if (adjusted <= 0) {
        if (adjusted < -10) return static_cast<uint16_t>(sign);
        mantissa |= 0x800000u;
        return static_cast<uint16_t>(sign | (mantissa >> static_cast<uint32_t>(14 - adjusted)));
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(adjusted) << 10) | (mantissa >> 13));
}
bool nan_half(uint16_t value) { return (value & 0x7c00u) == 0x7c00u && (value & 0x3ffu) != 0; }
int64_t qpc_now()
{
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return counter.QuadPart;
}
double qpc_ms(int64_t begin, int64_t end)
{
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    return frequency.QuadPart ? 1000.0 * static_cast<double>(end - begin) / static_cast<double>(frequency.QuadPart) : 0.0;
}
struct Gpu {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE event = nullptr;
    uint64_t serial = 0;
    Gpu() = default;
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;
    ~Gpu() { if (event) CloseHandle(event); }
    void init(IDXGIAdapter1* adapter)
    {
        gpu_checked(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "QA D3D12 device");
        D3D12_COMMAND_QUEUE_DESC description{};
        description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        gpu_checked(device->CreateCommandQueue(&description, IID_PPV_ARGS(&queue)), "QA queue");
        gpu_checked(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)),
            "QA allocator");
        gpu_checked(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(&list)), "QA list");
        gpu_checked(list->Close(), "QA initial list close");
        gpu_checked(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "QA fence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "QA completion event");
    }
    void begin(const char* where)
    {
        const auto reset = allocator->Reset();
        if (FAILED(reset)) {
            char message[192];
            std::snprintf(message, sizeof message, "QA allocator reset at %s hr=0x%08x removed=0x%08x", where,
                static_cast<unsigned>(reset), static_cast<unsigned>(device->GetDeviceRemovedReason()));
            throw std::runtime_error(message);
        }
        gpu_checked(list->Reset(allocator.Get(), nullptr), "QA list reset");
    }
    void flush()
    {
        gpu_checked(list->Close(), "QA list close");
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
    }
    void wait()
    {
        require(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0, "QA unresolved GPU completion");
        require(fence->GetCompletedValue() != UINT64_MAX && fence->GetCompletedValue() >= serial,
            "QA fence removed");
    }
    void sync()
    {
        const auto next = ++serial;
        gpu_checked(fence->SetEventOnCompletion(next, event), "QA subscribe completion");
        gpu_checked(queue->Signal(fence.Get(), next), "QA completion signal");
        wait();
    }
    void signal_shared(ID3D12Fence* shared, uint64_t value)
    {
        const auto next = ++serial;
        gpu_checked(fence->SetEventOnCompletion(next, event), "QA subscribe shared release");
        gpu_checked(queue->Signal(shared, value), "QA shared return signal");
        gpu_checked(queue->Signal(fence.Get(), next), "QA shared release order");
        wait();
    }
    void signal_many(const std::vector<ID3D12Fence*>& shared, const std::vector<uint64_t>& values)
    {
        require(shared.size() == values.size(), "QA batch release arity");
        const auto next = ++serial;
        gpu_checked(fence->SetEventOnCompletion(next, event), "QA subscribe batch release");
        for (size_t index = 0; index < shared.size(); ++index) queue->Signal(shared[index], values[index]);
        gpu_checked(queue->Signal(fence.Get(), next), "QA batch release order");
        wait();
    }
};
void fill_motion(ID3D12Resource* upload, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint,
    Extent extent, Rect active, bool nanOutside)
{
    void* mapped = nullptr;
    const D3D12_RANGE none{0, 0};
    gpu_checked(upload->Map(0, &none, &mapped), "QA source map");
    auto* pixels = static_cast<uint8_t*>(mapped);
    for (uint32_t y = 0; y < extent.height; ++y) for (uint32_t x = 0; x < extent.width; ++x) {
        const bool inside = x >= active.x && y >= active.y && x < active.x + active.width &&
            y < active.y + active.height;
        uint16_t value[2]{};
        if (!inside && nanOutside && x < active.x + active.width / 2) {
            value[0] = 0x7fc0u; // private guide marker: NaN outside the active rectangle
            value[1] = 0x7fdeu;
        } else if (!inside) {
            value[0] = half_of(3.0f); // finite leakage the export must still zero
            value[1] = half_of(-2.0f);
        } else if (inside) {
            value[0] = half_of(static_cast<float>(x - active.x) * 0.25f);
            value[1] = half_of(-static_cast<float>(y - active.y) * 0.5f);
        }
        std::memcpy(pixels + static_cast<size_t>(footprint.Offset) +
            static_cast<size_t>(y) * footprint.Footprint.RowPitch + static_cast<size_t>(x) * 4, value, 4);
    }
    upload->Unmap(0, nullptr);
}
void verify_motion(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint, Extent extent, Rect active,
    const void* mapped, bool expectSanitized)
{
    const auto* pixels = static_cast<const uint8_t*>(mapped);
    uint64_t outsideNonZero = 0, outsideNan = 0, insideMismatch = 0, insideCompared = 0;
    for (uint32_t y = 0; y < extent.height; ++y) for (uint32_t x = 0; x < extent.width; ++x) {
        uint16_t value[2]{};
        std::memcpy(value, pixels + static_cast<size_t>(footprint.Offset) +
            static_cast<size_t>(y) * footprint.Footprint.RowPitch + static_cast<size_t>(x) * 4, 4);
        const bool inside = x >= active.x && y >= active.y && x < active.x + active.width &&
            y < active.y + active.height;
        if (!inside) {
            if (nan_half(value[0]) || nan_half(value[1])) ++outsideNan;
            if (value[0] || value[1]) ++outsideNonZero;
            continue;
        }
        const auto expectedX = half_of(static_cast<float>(x - active.x) * 0.25f);
        const auto expectedY = half_of(-static_cast<float>(y - active.y) * 0.5f);
        if (value[0] != expectedX || value[1] != expectedY) {
            if (insideMismatch < 5)
                std::printf("MISMATCH x=%u y=%u got=(0x%04x,0x%04x) expected=(0x%04x,0x%04x)\n",
                    x, y, value[0], value[1], expectedX, expectedY);
            ++insideMismatch;
        }
        ++insideCompared;
    }
    require(outsideNan == 0, "exported ring kept a NaN outside activeRect");
    require(outsideNonZero == 0, "exported ring is not zero outside activeRect");
    require(insideMismatch == 0, "exported ring changed the analysed vectors");
    require(insideCompared == uint64_t{active.width} * active.height || !expectSanitized,
        "exported ring active region size");
}
JobKey job_key(uint64_t instance, uint64_t sequence, uint64_t serial)
{
    return JobKey{{instance, 1, sequence}, 1, 1, serial};
}
FramePairKey pair_key(uint64_t instance, uint64_t previousTick, uint64_t currentTick,
    uint64_t previousSerial, uint64_t currentSerial)
{
    return FramePairKey{{instance, previousTick, 1, 1, previousSerial, 1},
        {instance, currentTick, 1, 1, currentSerial, 1}};
}
void gpu_flow_broker()
{
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        std::printf("SKIP flow broker gpu: no DXGI factory\n");
        return;
    }
    ComPtr<IDXGIAdapter1> chosen;
    for (UINT index = 0; ; ++index) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(index, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 description{};
        if (FAILED(adapter->GetDesc1(&description)) || (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
        ComPtr<ID3D12Device> probe;
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&probe)))) continue;
        chosen = adapter;
        if (description.VendorId == 0x10de) break;
    }
    if (!chosen) {
        std::printf("SKIP flow broker gpu: no hardware D3D12 adapter\n");
        return;
    }
    Gpu owner, observer;
    owner.init(chosen.Get());
    observer.init(chosen.Get());
    const Extent extent{320, 192};
    const Rect active{8, 8, 304, 176};
    constexpr uint64_t instance = 0x51u;
    auto source = texture(owner.device.Get(), extent);
    const auto sourceDescription = source->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT sourceFootprint{};
    UINT64 sourceBytes = 0;
    owner.device->GetCopyableFootprints(&sourceDescription, 0, 1, 0, &sourceFootprint, nullptr, nullptr, &sourceBytes);
    auto upload = buffer(owner.device.Get(), sourceBytes, D3D12_HEAP_TYPE_UPLOAD);
    fill_motion(upload.Get(), sourceFootprint, extent, active, true);
    owner.begin("source fill");
    transition(owner.list.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION sourceLocation{};
    sourceLocation.pResource = upload.Get();
    sourceLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sourceLocation.PlacedFootprint = sourceFootprint;
    D3D12_TEXTURE_COPY_LOCATION textureLocation{};
    textureLocation.pResource = source.Get();
    textureLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    owner.list->CopyTextureRegion(&textureLocation, 0, 0, 0, &sourceLocation, nullptr);
    transition(owner.list.Get(), source.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    owner.flush();
    owner.sync();
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT checkFootprint{};
        UINT64 checkBytes = 0;
        owner.device->GetCopyableFootprints(&sourceDescription, 0, 1, 0, &checkFootprint, nullptr, nullptr, &checkBytes);
        auto check = buffer(owner.device.Get(), checkBytes, D3D12_HEAP_TYPE_READBACK);
        owner.begin("source readback");
        transition(owner.list.Get(), source.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION checkDestination{};
        checkDestination.pResource = check.Get();
        checkDestination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        checkDestination.PlacedFootprint = checkFootprint;
        D3D12_TEXTURE_COPY_LOCATION checkOrigin{};
        checkOrigin.pResource = source.Get();
        checkOrigin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        owner.list->CopyTextureRegion(&checkDestination, 0, 0, 0, &checkOrigin, nullptr);
        transition(owner.list.Get(), source.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        owner.flush();
        owner.sync();
        void* checkMapped = nullptr;
        gpu_checked(check->Map(0, nullptr, &checkMapped), "QA source readback");
        const auto* pixels = static_cast<const uint8_t*>(checkMapped);
        unsigned nonZero = 0, nan = 0;
        for (uint32_t y = 0; y < extent.height; ++y) for (uint32_t x = 0; x < extent.width; ++x) {
            uint16_t value[2]{};
            std::memcpy(value, pixels + static_cast<size_t>(checkFootprint.Offset) +
                static_cast<size_t>(y) * checkFootprint.Footprint.RowPitch + static_cast<size_t>(x) * 4, 4);
            if (value[0] || value[1]) ++nonZero;
            if (nan_half(value[0]) || nan_half(value[1])) ++nan;
        }
        check->Unmap(0, nullptr);
        std::printf("SOURCE fixture nonzero=%u nan=%u (%ux%u)\n", nonZero, nan, extent.width, extent.height);
    }
    const SharedFlowSlot guide{extent.width, extent.height, active.x, active.y, active.width, active.height,
        1.0f, 1.0f, false, false};
    std::string diagnostic;
    auto broker = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance}, &diagnostic);
    require(static_cast<bool>(broker), diagnostic.empty() ? "flow broker unavailable" : diagnostic.c_str());
    require(broker->slot_count() == flow_ring_slots, "bounded four-slot ring");
    require(find_flow_broker(instance, 1).get() == broker.get(), "broker registry lookup by source generation");
    FramePairKey lastPair{};
    for (uint32_t index = 0; index < 8; ++index) {
        const uint64_t previousTick = 21 + index, currentTick = 22 + index;
        const auto previous = job_key(instance, index + 1, 100 + index);
        const auto current = job_key(instance, index + 2, 200 + index);
        const FlowExport flow{FlowFrameRef{current, currentTick}, FlowFrameRef{previous, previousTick},
            source.Get(), guide};
        owner.begin("export");
        require(broker->record_export(owner.list.Get(), flow), "ring export admission");
        owner.flush();
        broker->commit_export(owner.queue.Get());
        owner.sync();
        lastPair = pair_key(instance, previousTick, currentTick, 100 + index, 200 + index);
        require(broker->pair_for_job(1, currentTick + 1, 200 + index) == lastPair,
            "exported pair is keyed by its displayed tick");
    }
    require(broker->stats().exported == 8 && broker->stats().droppedExport == 0, "eight sequential exports");
    const auto lease = broker->find_pair(lastPair, FlowConsumer::Sr);
    require(lease.has_value(), "exported pair lease");
    ComPtr<ID3D12Resource> remote;
    ComPtr<ID3D12Fence> readyFence, returnFence;
    gpu_checked(observer.device->OpenSharedHandle(lease->motion, IID_PPV_ARGS(&remote)),
        "NT motion handle opens on a separate device");
    gpu_checked(observer.device->OpenSharedHandle(lease->readyFence, IID_PPV_ARGS(&readyFence)),
        "ready fence opens on a separate device");
    gpu_checked(observer.device->OpenSharedHandle(lease->returnFence, IID_PPV_ARGS(&returnFence)),
        "return fence opens on a separate device");
    require(readyFence->GetCompletedValue() >= lease->readyValue, "ready fence is signalled");
    require(remote->GetDesc().Format == DXGI_FORMAT_R16G16_FLOAT, "exported format is R16G16_FLOAT");
    require(remote->GetDesc().Width == extent.width && remote->GetDesc().Height == extent.height,
        "exported extent is the analysis extent");
    const auto remoteDescription = remote->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT readFootprint{};
    UINT64 readBytes = 0;
    observer.device->GetCopyableFootprints(&remoteDescription, 0, 1, 0, &readFootprint, nullptr, nullptr, &readBytes);
    auto readback = buffer(observer.device.Get(), readBytes, D3D12_HEAP_TYPE_READBACK);
    observer.begin("observer readback");
    transition(observer.list.Get(), remote.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION destination{};
    destination.pResource = readback.Get();
    destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    destination.PlacedFootprint = readFootprint;
    D3D12_TEXTURE_COPY_LOCATION origin{};
    origin.pResource = remote.Get();
    origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    observer.list->CopyTextureRegion(&destination, 0, 0, 0, &origin, nullptr);
    transition(observer.list.Get(), remote.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    observer.flush();
    observer.sync();
    void* mapped = nullptr;
    gpu_checked(readback->Map(0, nullptr, &mapped), "QA exported readback");
    verify_motion(readFootprint, extent, active, mapped, true);
    readback->Unmap(0, nullptr);
    observer.signal_shared(returnFence.Get(), lease->returnValue);
    const auto displayed = classify_display(DisplayInput{OutputKind::DelayedNr, Status::Applied, true,
        false, false, false, lastPair});
    require(displayed.owner == FlowOwnerPolicy::NrOwned && displayed.provenance == FlowProvenance::Valid,
        "displayed DelayedNr maps to the exact analysed pair");
    require(FlowBroker::display_tick_for(lastPair, lastPair.currColorKey.canonicalTick + 1),
        "displayed tick T maps to the pair ending at T-1");
    broker->record_display(1, lastPair.currColorKey.canonicalTick + 1, displayed);
    require(broker->displayed(1, lastPair.currColorKey.canonicalTick + 1) == displayed, "display provenance record");
    // One 60 Hz transport: static menu and tile change, 30 Hz pairs,
    // 60 Hz unique pictures, then two cycles of 24 Hz 2-3 pulldown.
    const auto cadence = std::string(120, 'M') + "TUVVWWXXYY" + "0123456789" + "AABBBCCDDDEEFFFGGHHH";
    for (uint64_t i = 1; i < cadence.size(); ++i) {
        const bool repeat = cadence[i] == cadence[i - 1];
        const auto current = job_key(instance, 51 + i, 501 + i);
        const auto previous = job_key(instance, 50 + i, 500 + i);
        owner.begin("60Hz content transition");
        require(broker->record_export(owner.list.Get(), {{current, 51 + i},
            FlowFrameRef{previous, 50 + i}, source.Get(), guide}), "pulldown export");
        owner.flush();
        broker->commit_export(owner.queue.Get());
        owner.sync();
        const Selection selected{52 + i, OutputKind::DelayedNr, Status::Applied, Reason::None,
            current.frame, current, false};
        broker->record_selection(selected, {1, true, false, repeat});
        const auto frame = broker->displayed(1, selected.canonicalTick);
        require(frame && frame->pair == pair_key(instance, 50 + i, 51 + i, 500 + i, 501 + i),
            "menu, 30/60 and AA BBB CC DDD: every transition keeps its own exact guide");
        require(frame->provenance == (repeat ? FlowProvenance::DedupReused : FlowProvenance::Valid),
            "color repeat signal is independent of fresh guide");
        if (repeat) require(!broker->find_displayed(1, selected.canonicalTick, FlowConsumer::Sr),
            "SR must hold the repeated color");
        const auto fg = broker->find_displayed(1, selected.canonicalTick, FlowConsumer::Fg);
        require(fg && fg->pair == frame->pair && !fg->guide.reset, "continuous exact FG lease");
        ComPtr<ID3D12Fence> returned;
        gpu_checked(owner.device->OpenSharedHandle(fg->returnFence, IID_PPV_ARGS(&returned)), "FG return fence");
        gpu_checked(returned->Signal(fg->returnValue), "return synced FG lease");
        broker->record_selection(selected, {2, true, false, repeat});
        require(!broker->find_displayed(2, selected.canonicalTick, FlowConsumer::Fg),
            "generation switch cannot borrow a stale guide");
    }
    require(broker->close(), "ring closes after every leased consumer returned");

    std::string secondDiagnostic;
    auto second = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 1}, &secondDiagnostic);
    require(static_cast<bool>(second), secondDiagnostic.empty() ? "second broker unavailable" : secondDiagnostic.c_str());
    std::array<std::array<ExportedFlow, 2>, flow_ring_slots> pinned{};
    for (uint32_t index = 0; index < flow_ring_slots; ++index) {
        const uint64_t previousTick = 41 + index, currentTick = 42 + index;
        const auto previous = job_key(instance + 1, index + 1, 300 + index);
        const auto current = job_key(instance + 1, index + 2, 400 + index);
        const FlowExport flow{FlowFrameRef{current, currentTick}, FlowFrameRef{previous, previousTick},
            source.Get(), guide};
        owner.begin("pin");
        require(second->record_export(owner.list.Get(), flow), "pin export admission");
        owner.flush();
        second->commit_export(owner.queue.Get());
        owner.sync();
        const auto pinnedPair = pair_key(instance + 1, previousTick, currentTick, 300 + index, 400 + index);
        const auto leaseSr = second->find_pair(pinnedPair, FlowConsumer::Sr);
        require(leaseSr.has_value() && leaseSr->slot == index, "pinned slot index");
        pinned[index][0] = *leaseSr;
        const auto leaseFg = second->find_pair(pinnedPair, FlowConsumer::Fg);
        require(leaseFg.has_value() && leaseFg->slot == index, "pinned FG slot");
        pinned[index][1] = *leaseFg;
    }
    const auto blockedPrevious = job_key(instance + 1, 6, 306);
    const auto blockedCurrent = job_key(instance + 1, 7, 406);
    const FlowExport blocked{FlowFrameRef{blockedCurrent, 46}, FlowFrameRef{blockedPrevious, 45},
        source.Get(), guide};
    owner.begin("blocked");
    const auto begin = qpc_now();
    const bool admitted = second->record_export(owner.list.Get(), blocked);
    const auto end = qpc_now();
    owner.flush(); // a full ring records nothing; close the empty list before reuse
    owner.sync();
    require(!admitted, "ring-full export must not be admitted");
    require(second->stats().droppedExport == 1, "ring-full export counted once");
    require(qpc_ms(begin, end) < 100.0, "ring-full export must not block the worker");
    const auto blockedPair = pair_key(instance + 1, 45, 46, 306, 406);
    require(!second->find_pair(blockedPair, FlowConsumer::Sr), "dropped pair never exposed");
    require(!second->pair_for_job(1, 47, 406), "dropped pair has no display mapping");
    const auto held = classify_display(DisplayInput{OutputKind::DelayedRaw, Status::Bypassed, true,
        false, true, false, std::nullopt});
    require(held.owner == FlowOwnerPolicy::NrOwned && held.provenance == FlowProvenance::HeldPrevious,
        "held frame reports HeldPrevious");
    const auto bypassed = classify_display(DisplayInput{OutputKind::CurrentSource, Status::Bypassed, true,
        true, false, false, std::nullopt});
    require(bypassed.owner != FlowOwnerPolicy::NrOwned || bypassed.provenance != FlowProvenance::Valid,
        "bypassed frame never reports valid motion");
    const auto missing = classify_display(DisplayInput{OutputKind::DelayedNr, Status::Applied, true,
        false, false, false, std::nullopt});
    require(missing.provenance == FlowProvenance::Discontinuity, "DelayedNr without a pair is a discontinuity");
    std::vector<ComPtr<ID3D12Fence>> opened;
    std::vector<uint64_t> values;
    for (const auto& slot : pinned) for (const auto& entry : slot) {
        ComPtr<ID3D12Fence> fence;
        gpu_checked(observer.device->OpenSharedHandle(entry.returnFence, IID_PPV_ARGS(&fence)), "open return fence");
        opened.push_back(fence);
        values.push_back(entry.returnValue);
    }
    std::vector<ID3D12Fence*> raw;
    for (auto& fence : opened) raw.push_back(fence.Get());
    observer.signal_many(raw, values);
    const auto recoveredPrevious = job_key(instance + 1, 8, 308);
    const auto recoveredCurrent = job_key(instance + 1, 9, 408);
    const FlowExport recovered{FlowFrameRef{recoveredCurrent, 48}, FlowFrameRef{recoveredPrevious, 47},
        source.Get(), guide};
    owner.begin("recovered");
    require(second->record_export(owner.list.Get(), recovered), "returned leases release a slot");
    owner.flush();
    second->commit_export(owner.queue.Get());
    owner.sync();
    require(second->stats().reusedSlots >= 1, "slot recycled only after consumer fences completed");
    const auto recoveredPair = pair_key(instance + 1, 47, 48, 308, 408);
    const auto recoveredLease = second->find_pair(recoveredPair, FlowConsumer::Fg);
    require(recoveredLease.has_value(), "recycled pair exposed");
    ComPtr<ID3D12Fence> recoveredFence;
    gpu_checked(observer.device->OpenSharedHandle(recoveredLease->returnFence, IID_PPV_ARGS(&recoveredFence)),
        "open recycled return fence");
    observer.signal_shared(recoveredFence.Get(), recoveredLease->returnValue);
    require(second->close(), "ring closes after all recovered consumers returned");

    // Admission reserves one of the two retirement slots for the broker's whole
    // life, exactly as fg_ipc's producer reserves a physical generation: two live
    // rings fill the budget, and a third is refused instead of being pinned.
    {
        std::string admitDiagnostic, fullDiagnostic, reusableDiagnostic;
        auto liveA = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 4},
            &admitDiagnostic);
        require(static_cast<bool>(liveA), admitDiagnostic.empty() ? "first live ring unavailable" : admitDiagnostic.c_str());
        auto liveB = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 5},
            &admitDiagnostic);
        require(static_cast<bool>(liveB), admitDiagnostic.empty() ? "second live ring unavailable" : admitDiagnostic.c_str());
        require(!FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 6}, &fullDiagnostic),
            "a third live ring must not be admitted");
        require(fullDiagnostic.find("flow ring retirement budget") != std::string::npos,
            "refused admission reports the retirement budget");
        liveB.reset(); // every fence is complete: the slot is handed back at teardown
        auto reused = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 6},
            &reusableDiagnostic);
        require(static_cast<bool>(reused),
            reusableDiagnostic.empty() ? "released admission slot not reusable" : reusableDiagnostic.c_str());
        reused.reset();
        liveA.reset();
    }

    // A ring with an open consumer fence is parked, not freed: its admission slot
    // stays held until the fence completes, then collect_parked() reclaims it.
    {
        std::string parkingDiagnostic, heldDiagnostic, blockedDiagnostic, reclaimDiagnostic;
        auto parking = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 7},
            &parkingDiagnostic);
        require(static_cast<bool>(parking), parkingDiagnostic.empty() ? "parking ring unavailable" : parkingDiagnostic.c_str());
        const auto parkingPrevious = job_key(instance + 7, 1, 601);
        const auto parkingCurrent = job_key(instance + 7, 2, 602);
        const FlowExport parkingFlow{FlowFrameRef{parkingCurrent, 71}, FlowFrameRef{parkingPrevious, 70},
            source.Get(), guide};
        owner.begin("parking");
        require(parking->record_export(owner.list.Get(), parkingFlow), "parking export admission");
        owner.flush();
        parking->commit_export(owner.queue.Get());
        owner.sync();
        const auto parkingPair = pair_key(instance + 7, 70, 71, 601, 602);
        const auto parkingLease = parking->find_pair(parkingPair, FlowConsumer::Sr);
        require(parkingLease.has_value(), "parking lease");
        ComPtr<ID3D12Fence> parkingReturn;
        gpu_checked(observer.device->OpenSharedHandle(parkingLease->returnFence, IID_PPV_ARGS(&parkingReturn)),
            "open parking return fence");
        require(parkingReturn->GetCompletedValue() < parkingLease->returnValue,
            "parking consumer fence starts incomplete");
        parking.reset(); // unresolved consumer ownership parks the ring
        auto heldRing = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 8},
            &heldDiagnostic);
        require(static_cast<bool>(heldRing), heldDiagnostic.empty() ? "parked ring consumed both slots" : heldDiagnostic.c_str());
        require(!FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 9}, &blockedDiagnostic),
            "a parked ring still holds its admission slot");
        require(blockedDiagnostic.find("flow ring retirement budget") != std::string::npos,
            "parked admission reports the retirement budget");
        observer.signal_shared(parkingReturn.Get(), parkingLease->returnValue);
        require(parkingReturn->GetCompletedValue() >= parkingLease->returnValue, "parking fence completed");
        auto reclaimed = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 9},
            &reclaimDiagnostic);
        require(static_cast<bool>(reclaimed),
            reclaimDiagnostic.empty() ? "completed fence did not free the parked slot" : reclaimDiagnostic.c_str());
        reclaimed.reset();
        heldRing.reset();
    }

    // Teardown with an outstanding lease: the ring is parked, never freed, and
    // the next generation still fits the two-entry retirement budget.
    std::string parkedDiagnostic, nextDiagnostic;
    auto parked = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 2},
        &parkedDiagnostic);
    require(static_cast<bool>(parked), parkedDiagnostic.empty() ? "parked broker unavailable" : parkedDiagnostic.c_str());
    const auto parkedPrevious = job_key(instance + 2, 1, 499);
    const auto parkedCurrent = job_key(instance + 2, 2, 500);
    const FlowExport parkedFlow{FlowFrameRef{parkedCurrent, 61}, FlowFrameRef{parkedPrevious, 60},
        source.Get(), guide};
    owner.begin("parked");
    require(parked->record_export(owner.list.Get(), parkedFlow), "parked export admission");
    owner.flush();
    parked->commit_export(owner.queue.Get());
    owner.sync();
    const auto parkedPair = pair_key(instance + 2, 60, 61, 499, 500);
    require(parked->find_pair(parkedPair, FlowConsumer::Sr).has_value(), "parked lease");
    parked.reset(); // the lease is still open: unresolved ownership is parked, not freed
    auto next = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 3},
        &nextDiagnostic);
    require(static_cast<bool>(next), nextDiagnostic.empty() ? "retirement capacity" : nextDiagnostic.c_str());
    const auto nextPrevious = job_key(instance + 3, 1, 501);
    const auto nextCurrent = job_key(instance + 3, 2, 502);
    const FlowExport nextFlow{FlowFrameRef{nextCurrent, 63}, FlowFrameRef{nextPrevious, 62},
        source.Get(), guide};
    owner.begin("next generation");
    require(next->record_export(owner.list.Get(), nextFlow), "next generation export");
    owner.flush();
    next->commit_export(owner.queue.Get());
    owner.sync();
    require(next->close(), "next generation closes without leases");
    next.reset(); // hand its admission slot back; the parked ring keeps the other

#ifdef NR_FLOW_BROKER_TEST_PROBE
    // The pin must be decided from post-collection state, not from close(). A
    // consumer fence still incomplete at close() can complete inside the window
    // before collect_parked(); the collector then releases this ring itself. The
    // probe parks teardown exactly there so the QA host finishes the exact lease.
    {
        std::string windowDiagnostic;
        auto windowed = FlowBroker::create({owner.device.Get(), owner.queue.Get(), extent, instance + 10},
            &windowDiagnostic);
        require(static_cast<bool>(windowed),
            windowDiagnostic.empty() ? "teardown-window broker unavailable" : windowDiagnostic.c_str());
        const auto windowPrevious = job_key(instance + 10, 1, 701);
        const auto windowCurrent = job_key(instance + 10, 2, 702);
        const FlowExport windowFlow{FlowFrameRef{windowCurrent, 91}, FlowFrameRef{windowPrevious, 90},
            source.Get(), guide};
        owner.begin("teardown window");
        require(windowed->record_export(owner.list.Get(), windowFlow), "teardown-window export admission");
        owner.flush();
        windowed->commit_export(owner.queue.Get());
        owner.sync();
        const auto windowPair = pair_key(instance + 10, 90, 91, 701, 702);
        const auto windowLease = windowed->find_pair(windowPair, FlowConsumer::Sr);
        require(windowLease.has_value(), "teardown-window lease");
        ComPtr<ID3D12Fence> windowReturn;
        gpu_checked(observer.device->OpenSharedHandle(windowLease->returnFence, IID_PPV_ARGS(&windowReturn)),
            "open teardown-window return fence");
        require(windowReturn->GetCompletedValue() < windowLease->returnValue,
            "teardown-window fence starts incomplete");
        const auto reached = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        const auto resume = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(reached != nullptr && resume != nullptr, "teardown probe events");
        FlowBroker::test_reset_pin_count();
        windowed->test_teardown_probe(reached, resume);
        std::thread teardown([&windowed] { windowed.reset(); });
        const auto parkedInWindow = WaitForSingleObject(reached, 30000);
        std::exception_ptr windowFailure;
        try {
            observer.signal_shared(windowReturn.Get(), windowLease->returnValue);
        } catch (...) {
            windowFailure = std::current_exception();
        }
        const auto resumed = SetEvent(resume) != FALSE;
        teardown.join();
        CloseHandle(reached);
        CloseHandle(resume);
        require(resumed, "resume broker teardown");
        require(parkedInWindow == WAIT_OBJECT_0, "broker teardown reached the collection window");
        if (windowFailure) std::rethrow_exception(windowFailure);
        require(windowReturn->GetCompletedValue() >= windowLease->returnValue,
            "teardown-window fence completed");
        const auto windowPins = FlowBroker::test_pin_count();
        if (windowPins)
            std::printf("TEARDOWN PIN observed count=%llu\n", static_cast<unsigned long long>(windowPins));
        require(windowPins == 0,
            "a fence completed inside teardown must not pin an already-released ring");
    }
#endif
}
float float_of_half(uint16_t h)
{
    const uint32_t sign = (h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x3ffu;
    if (exp == 0) {
        if (!mant) { float z = 0.0f; std::memcpy(&z, &sign, 4); return z; }
        float val = std::ldexp(static_cast<float>(mant), -24);
        return sign ? -val : val;
    }
    if (exp == 0x1fu) return NAN;
    const uint32_t bits = sign | ((exp + 112u) << 23) | (mant << 13);
    float out = 0.0f;
    std::memcpy(&out, &bits, 4);
    return out;
}
void gpu_guides_hybrid_bilinear()
{
    wchar_t exePath[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    require(len > 0 && len < MAX_PATH, "exe path");
    const auto exeDir = std::filesystem::path(exePath).parent_path();
    std::filesystem::path csoPath;
    for (const auto& candidate : {exeDir / L"nr_guides.cso", exeDir.parent_path() / L"nr_guides.cso"}) {
        if (std::filesystem::is_regular_file(candidate)) { csoPath = candidate; break; }
    }
    require(!csoPath.empty(), "nr_guides.cso located for hybrid bilinear GPU check");
    std::ifstream csoStream(csoPath, std::ios::binary | std::ios::ate);
    const auto size = static_cast<size_t>(csoStream.tellg());
    csoStream.seekg(0);
    std::vector<uint8_t> bytecode(size);
    require(static_cast<bool>(csoStream.read(reinterpret_cast<char*>(bytecode.data()), static_cast<std::streamsize>(size))),
        "read nr_guides.cso");

    ComPtr<IDXGIFactory4> factory;
    gpu_checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "guides DXGI");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc{}; adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adapter.Reset();
    }
    require(adapter != nullptr, "hardware adapter for guides check");
    Gpu gpu; gpu.init(adapter.Get());

    std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
    ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
    std::array<D3D12_ROOT_PARAMETER, 3> params{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 8};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &ranges[0]};
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable = {1, &ranges[1]};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    D3D12_ROOT_SIGNATURE_DESC rsDesc{static_cast<UINT>(params.size()), params.data(), 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> sig, err;
    gpu_checked(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err), "guides root sig");
    ComPtr<ID3D12RootSignature> root;
    gpu_checked(gpu.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&root)), "guides root");
    D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = root.Get();
    psoDesc.CS = {bytecode.data(), bytecode.size()};
    ComPtr<ID3D12PipelineState> pso;
    gpu_checked(gpu.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "guides PSO");

    constexpr uint32_t W = 32, H = 16, G = 4, GW = W / G, GH = H / G;
    const auto tex = [&](DXGI_FORMAT fmt, uint32_t w, uint32_t h, D3D12_RESOURCE_FLAGS flags) {
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = fmt; rd.SampleDesc.Count = 1; rd.Flags = flags;
        ComPtr<ID3D12Resource> res;
        gpu_checked(gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&res)), "guides tex");
        return res;
    };
    auto hw = tex(DXGI_FORMAT_R16G16_SINT, GW, GH, D3D12_RESOURCE_FLAG_NONE);
    auto cost = tex(DXGI_FORMAT_R8_UINT, GW, GH, D3D12_RESOURCE_FLAG_NONE);
    auto curTex = tex(DXGI_FORMAT_B8G8R8A8_UNORM, W, H, D3D12_RESOURCE_FLAG_NONE);
    auto prevTex = tex(DXGI_FORMAT_B8G8R8A8_UNORM, W, H, D3D12_RESOURCE_FLAG_NONE);
    auto mvTex = tex(DXGI_FORMAT_R16G16_FLOAT, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto depthTex = tex(DXGI_FORMAT_R32_FLOAT, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    auto hintsTex = tex(DXGI_FORMAT_R16G16_SINT, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

    const auto uploadTex = [&](ID3D12Resource* dst, uint32_t h, const void* srcData, UINT rowBytes,
                               D3D12_RESOURCE_STATES beforeState, D3D12_RESOURCE_STATES afterState) {
        D3D12_RESOURCE_DESC rd = dst->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT64 totalBytes = 0;
        gpu.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &totalBytes);
        auto up = buffer(gpu.device.Get(), totalBytes, D3D12_HEAP_TYPE_UPLOAD);
        void* mapped = nullptr;
        gpu_checked(up->Map(0, nullptr, &mapped), "map upload");
        for (uint32_t y = 0; y < h; ++y)
            std::memcpy(static_cast<uint8_t*>(mapped) + fp.Offset + y * fp.Footprint.RowPitch,
                static_cast<const uint8_t*>(srcData) + y * rowBytes, rowBytes);
        up->Unmap(0, nullptr);
        gpu.begin("upload guides input");
        if (beforeState != D3D12_RESOURCE_STATE_COPY_DEST)
            transition(gpu.list.Get(), dst, beforeState, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dloc{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, 0};
        D3D12_TEXTURE_COPY_LOCATION sloc{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
        gpu.list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
        if (afterState != D3D12_RESOURCE_STATE_COPY_DEST)
            transition(gpu.list.Get(), dst, D3D12_RESOURCE_STATE_COPY_DEST, afterState);
        gpu.flush(); gpu.sync();
    };

    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 7, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    gpu_checked(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "guides heap");
    const UINT stride = gpu.device->GetDescriptorHandleIncrementSize(hd.Type);
    auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    srv.Format = DXGI_FORMAT_R16G16_SINT; gpu.device->CreateShaderResourceView(hw.Get(), &srv, cpu); cpu.ptr += stride;
    srv.Format = DXGI_FORMAT_R8_UINT; gpu.device->CreateShaderResourceView(cost.Get(), &srv, cpu); cpu.ptr += stride;
    srv.Format = DXGI_FORMAT_B8G8R8A8_UNORM; gpu.device->CreateShaderResourceView(curTex.Get(), &srv, cpu); cpu.ptr += stride;
    gpu.device->CreateShaderResourceView(prevTex.Get(), &srv, cpu); cpu.ptr += stride;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{}; uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uav.Format = DXGI_FORMAT_R16G16_FLOAT; gpu.device->CreateUnorderedAccessView(mvTex.Get(), nullptr, &uav, cpu); cpu.ptr += stride;
    uav.Format = DXGI_FORMAT_R32_FLOAT; gpu.device->CreateUnorderedAccessView(depthTex.Get(), nullptr, &uav, cpu); cpu.ptr += stride;
    uav.Format = DXGI_FORMAT_R16G16_SINT; gpu.device->CreateUnorderedAccessView(hintsTex.Get(), nullptr, &uav, cpu);

    D3D12_RESOURCE_DESC mvDesc = mvTex->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT mvFp{}; UINT64 mvBytes = 0;
    gpu.device->GetCopyableFootprints(&mvDesc, 0, 1, 0, &mvFp, nullptr, nullptr, &mvBytes);
    auto rb = buffer(gpu.device.Get(), mvBytes, D3D12_HEAP_TYPE_READBACK);

    const auto runGuides = [&](uint32_t shaderMode,
                               const std::vector<int16_t>& hwData,
                               const std::vector<uint8_t>& costData,
                               const std::vector<uint8_t>& curData,
                               const std::vector<uint8_t>& prevData) {
        uploadTex(hw.Get(), GH, hwData.data(), GW * 4, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        uploadTex(cost.Get(), GH, costData.data(), GW, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        uploadTex(curTex.Get(), H, curData.data(), W * 4, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);
        uploadTex(prevTex.Get(), H, prevData.data(), W * 4, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON);

        gpu.begin("dispatch nr_guides");
        for (auto* s : {hw.Get(), cost.Get(), curTex.Get(), prevTex.Get()})
            transition(gpu.list.Get(), s, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        for (auto* u : {mvTex.Get(), depthTex.Get(), hintsTex.Get()})
            transition(gpu.list.Get(), u, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* heaps[]{heap.Get()};
        gpu.list->SetDescriptorHeaps(1, heaps);
        gpu.list->SetComputeRootSignature(root.Get());
        gpu.list->SetPipelineState(pso.Get());
        const std::array<uint32_t, 8> cbuf{W, H, G, shaderMode, 0u, 0u, W, H};
        gpu.list->SetComputeRoot32BitConstants(0, 8, cbuf.data(), 0);
        auto gpuHandle = heap->GetGPUDescriptorHandleForHeapStart();
        gpu.list->SetComputeRootDescriptorTable(1, gpuHandle);
        gpuHandle.ptr += 4ull * stride;
        gpu.list->SetComputeRootDescriptorTable(2, gpuHandle);
        gpu.list->Dispatch((W + 7) / 8, (H + 7) / 8, 1);
        transition(gpu.list.Get(), mvTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION srcLoc{mvTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, 0};
        D3D12_TEXTURE_COPY_LOCATION dstLoc{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, mvFp};
        gpu.list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        transition(gpu.list.Get(), mvTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        for (auto* u : {depthTex.Get(), hintsTex.Get()})
            transition(gpu.list.Get(), u, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        for (auto* s : {hw.Get(), cost.Get(), curTex.Get(), prevTex.Get()})
            transition(gpu.list.Get(), s, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        gpu.flush(); gpu.sync();

        void* rbPtr = nullptr;
        gpu_checked(rb->Map(0, nullptr, &rbPtr), "map readback");
        std::vector<std::pair<float, float>> out(W * H);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            uint16_t raw[2]{};
            std::memcpy(raw, static_cast<const uint8_t*>(rbPtr) + mvFp.Offset + y * mvFp.Footprint.RowPitch + x * 4, 4);
            out[y * W + x] = {float_of_half(raw[0]), float_of_half(raw[1])};
        }
        rb->Unmap(0, nullptr);
        return out;
    };

    // Scenario 1: Static HUD interior/1px-edge lock + moving stripes + fractional bilinear coordinates
    // (26,8) -> (3.75, 0) and (27,8) -> (3.25, 0), verified in both Mode 3 and Mode 0.
    {
        std::vector<int16_t> hwData(GW * GH * 2, 0);
        for (uint32_t y = 0; y < GH; ++y) for (uint32_t x = 0; x < GW; ++x) {
            int16_t vx = (x >= 2) ? static_cast<int16_t>(x == 7 ? 2 * 32 : 4 * 32) : 0;
            hwData[(y * GW + x) * 2] = vx;
        }
        std::vector<uint8_t> costData(GW * GH, 0);
        std::vector<uint8_t> curData(W * H * 4), prevData(W * H * 4);
        const auto stripe = [](int x) -> uint8_t { return static_cast<uint8_t>(((x & 4) ? 200 : 40)); };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const size_t idx = (y * W + x) * 4;
            const uint8_t c = (x < 16) ? 240 : stripe(static_cast<int>(x));
            const uint8_t p = (x < 16) ? 240 : stripe(static_cast<int>(x) - 4);
            curData[idx] = curData[idx + 1] = curData[idx + 2] = c; curData[idx + 3] = 255;
            prevData[idx] = prevData[idx + 1] = prevData[idx + 2] = p; prevData[idx + 3] = 255;
        }
        for (uint32_t shaderMode : {3u, 0u}) {
            const auto mvs = runGuides(shaderMode, hwData, costData, curData, prevData);
            const auto at = [&](uint32_t x, uint32_t y) { return mvs[y * W + x]; };
            const auto uiInterior = at(10, 8);
            const auto uiEdge = at(15, 8);
            const auto movingBilinear = at(22, 8);
            const auto frac26 = at(26, 8);
            const auto frac27 = at(27, 8);
            require(uiInterior.first == 0.0f && uiInterior.second == 0.0f,
                "static UI interior must lock to (0,0) against leaked flow");
            require(uiEdge.first == 0.0f && uiEdge.second == 0.0f,
                "1px static UI edge must lock to (0,0) against leaked background flow");
            require(movingBilinear.first > 3.5f && movingBilinear.first <= 4.1f && std::fabs(movingBilinear.second) < 0.01f,
                "moving region preserves smooth motion");
            if (shaderMode == 3u) {
                require(std::fabs(frac26.first - 3.75f) < 0.03f && std::fabs(frac26.second) < 0.01f,
                    "Mode 3 fractional bilinear coordinate (26,8) must interpolate to (3.75, 0)");
                require(std::fabs(frac27.first - 3.25f) < 0.03f && std::fabs(frac27.second) < 0.01f,
                    "Mode 3 fractional bilinear coordinate (27,8) must interpolate to (3.25, 0)");
            } else {
                // At (26,8), stripe ground-truth moved +4px so v=(2,0) incurs strong photometric error;
                // Mode 0 joint-bilateral weighting rejects the inconsistent +2px neighbor and keeps ~+4px.
                require(frac26.first > 3.85f && frac26.first <= 4.05f && std::fabs(frac26.second) < 0.01f,
                    "Mode 0 rejects photometrically refuted neighbor at (26,8) and preserves true +4px motion");
            }
            std::printf("PASS nr_guides mode=%u ui/fractional: ui_interior=(%.2f,%.2f) ui_edge=(%.2f,%.2f) moving=(%.2f,%.2f) frac26=(%.3f,%.2f) frac27=(%.3f,%.2f)\n",
                shaderMode, uiInterior.first, uiInterior.second, uiEdge.first, uiEdge.second,
                movingBilinear.first, movingBilinear.second, frac26.first, frac26.second, frac27.first, frac27.second);
        }
    }

    // Scenario 2: Smooth low-speed skin gradient moving by 0.34375 px (11/32 px ~= 0.35 px).
    // Both Mode 0 and Mode 3 must preserve smooth subpixel motion without snapping to (0,0).
    {
        constexpr int16_t kSubpixelRaw = 11; // 11 / 32 = 0.34375 px
        constexpr float kSubpixelPx = static_cast<float>(kSubpixelRaw) / 32.0f;
        std::vector<int16_t> hwData(GW * GH * 2, 0);
        for (uint32_t i = 0; i < GW * GH; ++i) hwData[i * 2] = kSubpixelRaw;
        std::vector<uint8_t> costData(GW * GH, 0);
        std::vector<uint8_t> curData(W * H * 4), prevData(W * H * 4);
        const auto clampU8 = [](double v) -> uint8_t {
            const double c = std::clamp(std::round(v), 0.0, 255.0);
            return static_cast<uint8_t>(c);
        };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const size_t idx = (y * W + x) * 4;
            const double fx = static_cast<double>(x), fy = static_cast<double>(y);
            const double pfx = fx - static_cast<double>(kSubpixelPx);
            curData[idx + 0] = clampU8(110.0 + 2.0 * fx + 0.4 * fy); // B
            curData[idx + 1] = clampU8(135.0 + 2.2 * fx + 0.5 * fy); // G
            curData[idx + 2] = clampU8(175.0 + 2.4 * fx + 0.6 * fy); // R
            curData[idx + 3] = 255;
            prevData[idx + 0] = clampU8(110.0 + 2.0 * pfx + 0.4 * fy);
            prevData[idx + 1] = clampU8(135.0 + 2.2 * pfx + 0.5 * fy);
            prevData[idx + 2] = clampU8(175.0 + 2.4 * pfx + 0.6 * fy);
            prevData[idx + 3] = 255;
        }
        for (uint32_t shaderMode : {0u, 3u}) {
            const auto mvs = runGuides(shaderMode, hwData, costData, curData, prevData);
            float minVx = 1e9f, maxVx = -1e9f, maxDelta = 0.0f;
            for (uint32_t y = 4; y <= 11; ++y) for (uint32_t x = 4; x <= 26; ++x) {
                const auto mv = mvs[y * W + x];
                minVx = std::min(minVx, mv.first);
                maxVx = std::max(maxVx, mv.first);
                if (x > 4) maxDelta = std::max(maxDelta, std::fabs(mv.first - mvs[y * W + (x - 1)].first));
                require(mv.first > 0.28f && mv.first < 0.40f && std::fabs(mv.second) < 0.02f,
                    "smooth 0.35px skin gradient must not snap to (0,0) under subpixel soft static lock");
            }
            require(maxDelta < 0.06f, "smooth skin subpixel motion must stay spatially continuous");
            std::printf("PASS nr_guides mode=%u skin_subpixel: target=%.4f range=[%.4f,%.4f] max_dx=%.4f\n",
                shaderMode, kSubpixelPx, minVx, maxVx, maxDelta);
        }
    }

    // Scenario 3: Moving foreground (-3px, 0) vs differently-moving background (+4px, 0) at 1px boundary x=15|16.
    // Mode 0 must separate the two vectors at 1px precision without halo mixing.
    {
        std::vector<int16_t> hwData(GW * GH * 2, 0);
        for (uint32_t y = 0; y < GH; ++y) for (uint32_t x = 0; x < GW; ++x) {
            hwData[(y * GW + x) * 2] = static_cast<int16_t>(x < 4 ? -3 * 32 : 4 * 32);
        }
        std::vector<uint8_t> costData(GW * GH, 0);
        std::vector<uint8_t> curData(W * H * 4), prevData(W * H * 4);
        const auto putFg = [](std::vector<uint8_t>& buf, size_t idx, uint32_t x, uint32_t y) {
            buf[idx + 0] = static_cast<uint8_t>(115 + (y & 3) * 8);
            buf[idx + 1] = static_cast<uint8_t>(165 + ((x + y) & 3) * 8);
            buf[idx + 2] = static_cast<uint8_t>(220 + (x & 1) * 10);
            buf[idx + 3] = 255;
        };
        const auto putBg = [](std::vector<uint8_t>& buf, size_t idx, uint32_t x, uint32_t y) {
            buf[idx + 0] = static_cast<uint8_t>(75 + (y & 3) * 6);
            buf[idx + 1] = static_cast<uint8_t>(45 + ((x + y) & 3) * 5);
            buf[idx + 2] = static_cast<uint8_t>(25 + (x & 1) * 8);
            buf[idx + 3] = 255;
        };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const size_t idx = (y * W + x) * 4;
            if (x < 16) putFg(curData, idx, x, y);
            else putBg(curData, idx, x, y);

            // prev[x-3] matches cur_fg[x] for x in [3..15] -> prev indices [0..12]
            // prev[x+4] matches cur_bg[x] for x in [16..27] -> prev indices [20..31]
            // Disoccluded middle [13..19] holds distinct neutral gray so wrong vectors incur strong photometric error.
            if (x <= 12) putFg(prevData, idx, x + 3, y);
            else if (x >= 20) putBg(prevData, idx, x - 4, y);
            else {
                prevData[idx + 0] = prevData[idx + 1] = prevData[idx + 2] = 120;
                prevData[idx + 3] = 255;
            }
        }
        const auto mvs = runGuides(0u, hwData, costData, curData, prevData);
        const auto fgEdge = mvs[8 * W + 15];
        const auto bgEdge = mvs[8 * W + 16];
        require(std::fabs(fgEdge.first - (-3.0f)) < 0.20f && std::fabs(fgEdge.second) < 0.05f,
            "Mode 0 must preserve foreground vector (-3,0) at 1px boundary x=15 without background halo");
        require(std::fabs(bgEdge.first - 4.0f) < 0.20f && std::fabs(bgEdge.second) < 0.05f,
            "Mode 0 must preserve background vector (+4,0) at 1px boundary x=16 without foreground halo");
        std::printf("PASS nr_guides mode=0 fg_bg_boundary: fg_edge(15,8)=(%.2f,%.2f) bg_edge(16,8)=(%.2f,%.2f)\n",
            fgEdge.first, fgEdge.second, bgEdge.first, bgEdge.second);
    }

    // Scenario 4: NrMotionMedian 3x3 outlier suppression, 1px vertical step preservation,
    // and Feature 18 NaN sentinel outside activeRect.
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC medDesc{};
        medDesc.pRootSignature = root.Get();
        medDesc.CS = {nr_motion_median_shader, sizeof nr_motion_median_shader};
        ComPtr<ID3D12PipelineState> medPso;
        gpu_checked(gpu.device->CreateComputePipelineState(&medDesc, IID_PPV_ARGS(&medPso)), "median PSO");

        auto rawMvTex = tex(DXGI_FORMAT_R16G16_FLOAT, W, H, D3D12_RESOURCE_FLAG_NONE);
        auto outMvTex = tex(DXGI_FORMAT_R16G16_FLOAT, W, H, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

        // Simple fp32 -> fp16 encoder for exact small integer / NaN test vectors.
        const auto f32ToF16 = [](float v) -> uint16_t {
            uint32_t bits = 0; std::memcpy(&bits, &v, 4);
            const uint16_t sign = static_cast<uint16_t>((bits >> 16) & 0x8000u);
            const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127;
            const uint32_t mant = bits & 0x7FFFFFu;
            if (exp == 128) return static_cast<uint16_t>(sign | 0x7E00u); // NaN/Inf
            if (v == 0.0f) return sign;
            const int hExp = exp + 15;
            return static_cast<uint16_t>(sign | (static_cast<uint16_t>(hExp) << 10) | static_cast<uint16_t>(mant >> 13));
        };
        std::vector<uint16_t> rawData(W * H * 2, 0);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            float vx = (x < 16) ? -3.0f : 4.0f;
            float vy = 0.0f;
            if (x == 22 && y == 8) { vx = 25.0f; vy = -18.0f; } // isolated 1px outlier spike
            rawData[(y * W + x) * 2 + 0] = f32ToF16(vx);
            rawData[(y * W + x) * 2 + 1] = f32ToF16(vy);
        }
        uploadTex(rawMvTex.Get(), H, rawData.data(), W * 4,
            D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        D3D12_DESCRIPTOR_HEAP_DESC mhd{};
        mhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        mhd.NumDescriptors = 2;
        mhd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> medHeap;
        gpu_checked(gpu.device->CreateDescriptorHeap(&mhd, IID_PPV_ARGS(&medHeap)), "median heap");
        const UINT mStride = gpu.device->GetDescriptorHandleIncrementSize(mhd.Type);
        auto mCpu = medHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC mSrv{};
        mSrv.Format = DXGI_FORMAT_R16G16_FLOAT;
        mSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        mSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        mSrv.Texture2D.MipLevels = 1;
        gpu.device->CreateShaderResourceView(rawMvTex.Get(), &mSrv, mCpu);
        mCpu.ptr += mStride;
        D3D12_UNORDERED_ACCESS_VIEW_DESC mUav{};
        mUav.Format = DXGI_FORMAT_R16G16_FLOAT;
        mUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        gpu.device->CreateUnorderedAccessView(outMvTex.Get(), nullptr, &mUav, mCpu);

        gpu.begin("median pass");
        gpu.list->SetPipelineState(medPso.Get());
        transition(gpu.list.Get(), outMvTex.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* mHeaps[]{medHeap.Get()};
        gpu.list->SetDescriptorHeaps(1, mHeaps);
        gpu.list->SetComputeRootSignature(root.Get());
        // Inset activeRect [2..29] x [2..13] so outer border tests Feature 18 NaN sentinel.
        const std::array<uint32_t, 8> medParams{W, H, 2u, 2u, W - 4u, H - 4u, G, 0u};
        gpu.list->SetComputeRoot32BitConstants(0, 8, medParams.data(), 0);
        auto mGpu = medHeap->GetGPUDescriptorHandleForHeapStart();
        gpu.list->SetComputeRootDescriptorTable(1, mGpu);
        mGpu.ptr += mStride;
        gpu.list->SetComputeRootDescriptorTable(2, mGpu);
        gpu.list->Dispatch((W + 15) / 16, (H + 15) / 16, 1);
        transition(gpu.list.Get(), outMvTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_RESOURCE_DESC mrd = outMvTex->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT mfp{}; UINT64 mTotal = 0;
        gpu.device->GetCopyableFootprints(&mrd, 0, 1, 0, &mfp, nullptr, nullptr, &mTotal);
        auto mRb = buffer(gpu.device.Get(), mTotal, D3D12_HEAP_TYPE_READBACK);
        D3D12_TEXTURE_COPY_LOCATION mDst{}; mDst.pResource = mRb.Get(); mDst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; mDst.PlacedFootprint = mfp;
        D3D12_TEXTURE_COPY_LOCATION mSrc{}; mSrc.pResource = outMvTex.Get(); mSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        gpu.list->CopyTextureRegion(&mDst, 0, 0, 0, &mSrc, nullptr);
        gpu.flush();
        gpu.sync();

        const uint8_t* mMapped = nullptr;
        gpu_checked(mRb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<uint8_t**>(&mMapped))), "med map");
        const auto readF16Pair = [&](uint32_t x, uint32_t y) -> std::pair<float, float> {
            const uint16_t* row = reinterpret_cast<const uint16_t*>(mMapped + mfp.Offset + y * mfp.Footprint.RowPitch);
            const auto dec = [](uint16_t h) -> float {
                const uint32_t s = (h & 0x8000u) << 16;
                const uint32_t e = (h >> 10) & 0x1Fu;
                const uint32_t m = h & 0x3FFu;
                uint32_t bits = 0;
                if (e == 0) bits = s;
                else if (e == 31) bits = s | 0x7F800000u | (m << 13);
                else bits = s | ((e + 112u) << 23) | (m << 13);
                float out = 0.0f; std::memcpy(&out, &bits, 4); return out;
            };
            return {dec(row[x * 2]), dec(row[x * 2 + 1])};
        };
        const auto spikeOut = readF16Pair(22, 8);
        const auto leftEdge = readF16Pair(15, 8);
        const auto rightEdge = readF16Pair(16, 8);
        const auto outside = readF16Pair(0, 0);
        mRb->Unmap(0, nullptr);
        require(std::fabs(spikeOut.first - 4.0f) < 0.01f && std::fabs(spikeOut.second) < 0.01f,
            "NrMotionMedian must suppress isolated 1px outlier spike (25,-18) to neighbor median (4,0)");
        require(std::fabs(leftEdge.first + 3.0f) < 0.01f && std::fabs(rightEdge.first - 4.0f) < 0.01f,
            "NrMotionMedian must preserve 1px vertical fg/bg step boundary");
        require(std::isnan(outside.first) && std::isnan(outside.second),
            "NrMotionMedian must preserve Feature 18 NaN sentinel outside activeRect");
        std::printf("PASS nr_motion_median: spike(22,8)=(%.2f,%.2f) edge(15|16)=(%.2f|%.2f) outside=NaN\n",
            spikeOut.first, spikeOut.second, leftEdge.first, rightEdge.first);
    }
}

// ---------------------------------------------------------------------------
// Veyra 2.2.5 guide-chain parity GPU checks (NvofDensify, FlowRefine, FlowFill,
// FlowSubpixel, FlowAdapt, pre-FG HudProtect detect/compose).
// ---------------------------------------------------------------------------
struct VeyraTex {
    ComPtr<ID3D12Resource> res;
    DXGI_FORMAT fmt{};
    uint32_t w{}, h{};
    bool uav{};
};
struct VeyraHarness {
    Gpu gpu;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> densify, refine, fill, subpixel, adapt, hudDetect, hudCompose;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT stride{}, nextSlot{};
    void init(IDXGIAdapter1* adapter)
    {
        gpu.init(adapter);
        std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
        ranges[0] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
        ranges[1] = {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND};
        std::array<D3D12_ROOT_PARAMETER, 3> params{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 32};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &ranges[0]};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &ranges[1]};
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        D3D12_ROOT_SIGNATURE_DESC rsDesc{static_cast<UINT>(params.size()), params.data(), 1, &sampler,
            D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sig, err;
        gpu_checked(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err), "veyra root sig");
        gpu_checked(gpu.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
            IID_PPV_ARGS(&root)), "veyra root");
        auto makePso = [&](const void* code, size_t bytes, ComPtr<ID3D12PipelineState>& out, const char* what) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
            desc.pRootSignature = root.Get();
            desc.CS = {code, bytes};
            gpu_checked(gpu.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&out)), what);
        };
        makePso(nr_nvof_densify_shader, sizeof nr_nvof_densify_shader, densify, "veyra densify PSO");
        makePso(nr_flow_refine_shader, sizeof nr_flow_refine_shader, refine, "veyra refine PSO");
        makePso(nr_flow_fill_shader, sizeof nr_flow_fill_shader, fill, "veyra fill PSO");
        makePso(nr_flow_subpixel_shader, sizeof nr_flow_subpixel_shader, subpixel, "veyra subpixel PSO");
        makePso(nr_flow_adapt_shader, sizeof nr_flow_adapt_shader, adapt, "veyra adapt PSO");
        makePso(nr_hud_detect_shader, sizeof nr_hud_detect_shader, hudDetect, "veyra hud detect PSO");
        makePso(nr_hud_compose_shader, sizeof nr_hud_compose_shader, hudCompose, "veyra hud compose PSO");
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4096,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        gpu_checked(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "veyra heap");
        stride = gpu.device->GetDescriptorHandleIncrementSize(hd.Type);
    }
    VeyraTex makeTex(DXGI_FORMAT fmt, uint32_t w, uint32_t h, bool uav)
    {
        VeyraTex t;
        t.fmt = fmt; t.w = w; t.h = h; t.uav = uav;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w; rd.Height = h; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.Format = fmt; rd.SampleDesc.Count = 1;
        rd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
        gpu_checked(gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&t.res)), "veyra tex");
        return t;
    }
    void upload(VeyraTex& t, const void* data, UINT rowBytes, const char* where)
    {
        D3D12_RESOURCE_DESC rd = t.res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        gpu.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        auto up = buffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_UPLOAD);
        void* mapped = nullptr;
        gpu_checked(up->Map(0, nullptr, &mapped), "veyra upload map");
        for (uint32_t y = 0; y < t.h; ++y)
            std::memcpy(static_cast<uint8_t*>(mapped) + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch,
                static_cast<const uint8_t*>(data) + static_cast<size_t>(y) * rowBytes, rowBytes);
        up->Unmap(0, nullptr);
        gpu.begin(where);
        transition(gpu.list.Get(), t.res.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dloc{t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, 0};
        D3D12_TEXTURE_COPY_LOCATION sloc{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
        gpu.list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
        transition(gpu.list.Get(), t.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        gpu.flush();
        gpu.sync();
    }
    std::vector<uint8_t> download(VeyraTex& t, uint32_t bytesPerPixel, const char* where)
    {
        D3D12_RESOURCE_DESC rd = t.res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        gpu.device->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        auto rb = buffer(gpu.device.Get(), total, D3D12_HEAP_TYPE_READBACK);
        gpu.begin(where);
        transition(gpu.list.Get(), t.res.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
        D3D12_TEXTURE_COPY_LOCATION src{t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, 0};
        gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        transition(gpu.list.Get(), t.res.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        gpu.flush();
        gpu.sync();
        std::vector<uint8_t> out(static_cast<size_t>(t.w) * t.h * bytesPerPixel);
        void* mapped = nullptr;
        gpu_checked(rb->Map(0, nullptr, &mapped), "veyra readback map");
        for (uint32_t y = 0; y < t.h; ++y)
            std::memcpy(out.data() + static_cast<size_t>(y) * t.w * bytesPerPixel,
                static_cast<const uint8_t*>(mapped) + fp.Offset + static_cast<size_t>(y) * fp.Footprint.RowPitch,
                static_cast<size_t>(t.w) * bytesPerPixel);
        rb->Unmap(0, nullptr);
        return out;
    }
    void dispatchVeyra(ID3D12PipelineState* pso, const std::array<VeyraTex*, 5>& srv,
        const std::array<VeyraTex*, 3>& uav, const std::array<uint32_t, 32>& cb,
        uint32_t groupsX, uint32_t groupsY, const char* where)
    {
        const UINT srvSlot = nextSlot;
        nextSlot += 5;
        const UINT uavSlot = nextSlot;
        nextSlot += 3;
        require(nextSlot <= 4096, "veyra descriptor heap capacity");
        auto cpu = [&](UINT slot) {
            auto h = heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += static_cast<UINT64>(slot) * stride;
            return h;
        };
        for (UINT i = 0; i < 5; ++i) {
            VeyraTex* t = srv[i] ? srv[i] : srv[0];
            require(t != nullptr, "veyra SRV binding");
            D3D12_SHADER_RESOURCE_VIEW_DESC s{};
            s.Format = t->fmt; s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            s.Texture2D.MipLevels = 1;
            gpu.device->CreateShaderResourceView(t->res.Get(), &s, cpu(srvSlot + i));
        }
        for (UINT i = 0; i < 3; ++i) {
            VeyraTex* t = uav[i] ? uav[i] : uav[0];
            require(t != nullptr && t->uav, "veyra UAV binding");
            D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
            u.Format = t->fmt; u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            gpu.device->CreateUnorderedAccessView(t->res.Get(), nullptr, &u, cpu(uavSlot + i));
        }
        gpu.begin(where);
        for (UINT i = 0; i < 5; ++i)
            if (srv[i]) transition(gpu.list.Get(), srv[i]->res.Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        for (UINT i = 0; i < 3; ++i)
            if (uav[i]) transition(gpu.list.Get(), uav[i]->res.Get(), D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ID3D12DescriptorHeap* heaps[]{heap.Get()};
        gpu.list->SetDescriptorHeaps(1, heaps);
        gpu.list->SetComputeRootSignature(root.Get());
        gpu.list->SetPipelineState(pso);
        gpu.list->SetComputeRoot32BitConstants(0, 32, cb.data(), 0);
        auto gSrv = heap->GetGPUDescriptorHandleForHeapStart();
        gSrv.ptr += static_cast<UINT64>(srvSlot) * stride;
        auto gUav = heap->GetGPUDescriptorHandleForHeapStart();
        gUav.ptr += static_cast<UINT64>(uavSlot) * stride;
        gpu.list->SetComputeRootDescriptorTable(1, gSrv);
        gpu.list->SetComputeRootDescriptorTable(2, gUav);
        gpu.list->Dispatch(groupsX, groupsY, 1);
        for (UINT i = 0; i < 3; ++i)
            if (uav[i]) transition(gpu.list.Get(), uav[i]->res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
        for (UINT i = 0; i < 5; ++i) if (srv[i]) {
            bool aliased = false;
            for (UINT j = 0; j < 3; ++j) if (uav[j] == srv[i]) aliased = true;
            if (!aliased) transition(gpu.list.Get(), srv[i]->res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        }
        gpu.flush();
        gpu.sync();
    }
};
static uint32_t fbits(float v) { uint32_t u = 0; std::memcpy(&u, &v, 4); return u; }
static std::pair<float, float> readPair(const std::vector<uint8_t>& raw, uint32_t w, uint32_t x, uint32_t y)
{
    float f[2]{};
    std::memcpy(f, raw.data() + (static_cast<size_t>(y) * w + x) * 8, 8);
    return {f[0], f[1]};
}
static float readSingle(const std::vector<uint8_t>& raw, uint32_t w, uint32_t x, uint32_t y)
{
    float f = 0.0f;
    std::memcpy(&f, raw.data() + (static_cast<size_t>(y) * w + x) * 4, 4);
    return f;
}
void gpu_guides_veyra_chain()
{
    ComPtr<IDXGIFactory4> factory;
    gpu_checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "veyra DXGI");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) break;
        adapter.Reset();
    }
    require(adapter != nullptr, "hardware adapter for veyra guide checks");
    VeyraHarness h;
    h.init(adapter.Get());
    constexpr uint32_t W = 32, H = 16, G = 4, GW = W / G, GH = H / G;
    constexpr DXGI_FORMAT kF32 = DXGI_FORMAT_R32_FLOAT, kF32x2 = DXGI_FORMAT_R32G32_FLOAT,
        kF32x4 = DXGI_FORMAT_R32G32B32A32_FLOAT, kSint = DXGI_FORMAT_R16G16_SINT,
        kBgra = DXGI_FORMAT_B8G8R8A8_UNORM, kR8u = DXGI_FORMAT_R8_UINT;
    auto grayCur = h.makeTex(kBgra, W, H, false);
    auto grayPrev = h.makeTex(kBgra, W, H, false);
    auto putGray = [&](std::vector<uint8_t>& buf, uint32_t x, uint32_t y, uint8_t v) {
        const size_t i = (static_cast<size_t>(y) * W + x) * 4;
        buf[i] = v; buf[i + 1] = v; buf[i + 2] = v; buf[i + 3] = 255;
    };

    // --- 1. NvofDensify: raw S10.5 densify, cost gate, warp-luma consistency, normalized gate.
    {
        auto raw = h.makeTex(kSint, GW, GH, false);
        auto cost = h.makeTex(kR8u, GW, GH, false);
        auto flowOut = h.makeTex(kF32x2, W, H, true);
        auto confOut = h.makeTex(kF32, W, H, true);
        std::vector<int16_t> rawData(static_cast<size_t>(GW) * GH * 2, 0);
        auto rawAt = [&](uint32_t gx, uint32_t gy) -> int16_t& { return rawData[(static_cast<size_t>(gy) * GW + gx) * 2]; };
        std::vector<uint8_t> costData(static_cast<size_t>(GW) * GH, 0);
        for (uint32_t gy = 0; gy < GH; ++gy) for (uint32_t gx = 0; gx < GW; ++gx) {
            if (gx >= 2 && gx <= 4) rawAt(gx, gy) = 128;      // moving +4 px
            if (gx == 6) rawAt(gx, gy) = 128;                 // leaked +4 over static bright object
            if (gx == 7 && gy == 0) { rawAt(gx, gy) = 64; costData[gy * GW + gx] = 240; }
        }
        std::vector<uint8_t> cur(W * H * 4), prev(W * H * 4);
        const auto tex = [](int x, int y) -> uint8_t {
            return static_cast<uint8_t>(40 + ((x * 37 + y * 17 + (x * y) * 13) % 150));
        };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            uint8_t c = 0, p = 0;
            if (x < 8) { c = p = static_cast<uint8_t>(60 + ((x * 11 + y * 7) % 80)); }
            else if (x < 20) { c = tex(static_cast<int>(x), static_cast<int>(y)); p = tex(static_cast<int>(x) - 4, static_cast<int>(y)); }
            else if (x < 24) { c = p = 30; }
            else if (x < 28) { c = p = 240; }
            else { c = p = 30; }
            putGray(cur, x, y, c);
            putGray(prev, x, y, p);
        }
        h.upload(raw, rawData.data(), GW * 4, "veyra densify raw");
        h.upload(cost, costData.data(), GW, "veyra densify cost");
        h.upload(grayCur, cur.data(), W * 4, "veyra densify cur");
        h.upload(grayPrev, prev.data(), W * 4, "veyra densify prev");
        std::array<uint32_t, 32> cb{};
        cb[0] = GW; cb[1] = GH; cb[2] = W; cb[3] = H; cb[4] = G; cb[5] = 0; cb[6] = 128; cb[7] = 3;
        h.dispatchVeyra(h.densify.Get(), {&raw, &cost, &grayPrev, &grayCur, nullptr},
            {&flowOut, &confOut, nullptr}, cb, 2, 1, "veyra densify");
        const auto flow = h.download(flowOut, 8, "veyra densify flow read");
        const auto conf = h.download(confOut, 4, "veyra densify conf read");
        const auto fStatic = readPair(flow, W, 4, 8);
        const auto fMove = readPair(flow, W, 14, 8);
        const auto fLeak = readPair(flow, W, 25, 8);
        const auto fCost = readPair(flow, W, 29, 1);
        require(std::fabs(fStatic.first) < 0.001f && std::fabs(fStatic.second) < 0.001f &&
            readSingle(conf, W, 4, 8) > 0.99f, "NvofDensify keeps confident static zero flow");
        require(std::fabs(fMove.first - 4.0f) < 0.01f && std::fabs(fMove.second) < 0.01f &&
            readSingle(conf, W, 14, 8) > 0.99f, "NvofDensify scales raw S10.5 +4px flow and keeps full confidence");
        require(std::fabs(fLeak.first) < 0.05f && readSingle(conf, W, 25, 8) < 0.05f,
            "NvofDensify warp-luma check attenuates flow refuted by static bright object");
        require(std::fabs(fCost.first) < 0.001f && readSingle(conf, W, 29, 1) == 0.0f,
            "NvofDensify discards raw cost above threshold");
        std::printf("PASS veyra_nvof_densify: move=(%.2f,%.2f,conf=%.2f) leak=(%.3f,conf=%.3f) costGate=%.3f\n",
            fMove.first, fMove.second, readSingle(conf, W, 14, 8), fLeak.first, readSingle(conf, W, 25, 8), fCost.first);
        // Normalized path (flags bit2): scale 1.0, conf 1.0, active flag at t4(1,0)&15.
        auto active = h.makeTex(DXGI_FORMAT_R32_UINT, 2, 1, false);
        std::vector<int16_t> normRaw(static_cast<size_t>(GW) * GH * 2, 0);
        for (uint32_t gy = 0; gy < GH; ++gy) for (uint32_t gx = 0; gx < GW; ++gx) {
            normRaw[(static_cast<size_t>(gy) * GW + gx) * 2] = 3;
            normRaw[(static_cast<size_t>(gy) * GW + gx) * 2 + 1] = -2;
        }
        h.upload(raw, normRaw.data(), GW * 4, "veyra densify norm raw");
        for (uint32_t flag : {0u, 1u}) {
            std::vector<uint32_t> act{7u, flag};
            h.upload(active, act.data(), 8, "veyra densify active");
            cb[5] = 0; cb[6] = 128; cb[7] = 4;
            h.dispatchVeyra(h.densify.Get(), {&raw, &cost, &grayPrev, &grayCur, &active},
                {&flowOut, &confOut, nullptr}, cb, 2, 1, "veyra densify normalized");
            const auto nf = readPair(h.download(flowOut, 8, "veyra densify norm flow"), W, 14, 8);
            const float nc = readSingle(h.download(confOut, 4, "veyra densify norm conf"), W, 14, 8);
            if (flag == 0u) require(std::fabs(nf.first - 3.0f) < 0.001f && std::fabs(nf.second + 2.0f) < 0.001f &&
                nc > 0.99f, "NvofDensify normalized path scales 1.0 and releases gate when t4(1,0)&15==0");
            else require(std::fabs(nf.first) < 0.001f && nc == 0.0f,
                "NvofDensify normalized path zeroes when t4(1,0)&15!=0");
        }
    }

    // --- 2. FlowAdapt: nearest-cell resample and unit rescale.
    {
        auto in = h.makeTex(kF32x2, GW, GH, false);
        auto out = h.makeTex(kF32x2, W, H, true);
        std::vector<float> inData(static_cast<size_t>(GW) * GH * 2);
        for (uint32_t gy = 0; gy < GH; ++gy) for (uint32_t gx = 0; gx < GW; ++gx) {
            inData[(static_cast<size_t>(gy) * GW + gx) * 2] = static_cast<float>(gx) * 0.5f + 1.0f;
            inData[(static_cast<size_t>(gy) * GW + gx) * 2 + 1] = static_cast<float>(gy) - 1.0f;
        }
        h.upload(in, inData.data(), GW * 8, "veyra adapt in");
        std::array<uint32_t, 32> cb{};
        cb[0] = GW; cb[1] = GH; cb[2] = W; cb[3] = H;
        h.dispatchVeyra(h.adapt.Get(), {&in, nullptr, nullptr, nullptr, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra adapt");
        const auto raw = h.download(out, 8, "veyra adapt read");
        bool ok = true;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const uint32_t cx = x / G, cy = y / G;
            const float ex = (static_cast<float>(cx) * 0.5f + 1.0f) * 4.0f;
            const float ey = (static_cast<float>(cy) - 1.0f) * 4.0f;
            const auto p = readPair(raw, W, x, y);
            if (std::fabs(p.first - ex) > 1e-4f || std::fabs(p.second - ey) > 1e-4f) ok = false;
        }
        require(ok, "FlowAdapt must resample nearest cells and rescale by out/in");
        std::printf("PASS veyra_flow_adapt: %ux%u -> %ux%u nearest+scale verified on %u pixels\n", GW, GH, W, H, W * H);
    }

    // --- 3. FlowRefine: candidate correction, penalty, median hybrid, normalized gate, FB error.
    {
        auto raw = h.makeTex(kSint, GW, GH, false);
        auto opp = h.makeTex(kSint, GW, GH, false);
        auto out = h.makeTex(kF32x4, W, H, true);
        std::vector<int16_t> rawData(static_cast<size_t>(GW) * GH * 2, 0);
        std::vector<int16_t> oppData(static_cast<size_t>(GW) * GH * 2, 0);
        for (uint32_t gy = 0; gy < GH; ++gy) for (uint32_t gx = 0; gx < GW; ++gx) {
            int16_t vx = 0;
            if (gx >= 2) vx = 128;
            if (gx == 4 && gy == 0) vx = 256; // wrong cell: +8px over true +4px
            rawData[(static_cast<size_t>(gy) * GW + gx) * 2] = vx;
            oppData[(static_cast<size_t>(gy) * GW + gx) * 2] = -128;
        }
        oppData[(0 * GW + 5) * 2] = -64; // target cell for corrupt pixel (17,1): opposite -2px
        std::vector<uint8_t> cur(W * H * 4), prev(W * H * 4);
        const auto tex = [](int x, int y) -> uint8_t {
            const int xx = x < 0 ? 0 : x;
            return static_cast<uint8_t>(40 + ((xx * 53 + y * 29 + ((xx * 3 + y * 5) % 11) * 17) % 150));
        };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            uint8_t c = 0, p = 0;
            if (x < 8) { c = p = static_cast<uint8_t>(90 + ((x * 17 + y * 31) % 120)); }
            else { c = tex(static_cast<int>(x), static_cast<int>(y)); p = tex(static_cast<int>(x) - 4, static_cast<int>(y)); }
            putGray(cur, x, y, c);
            putGray(prev, x, y, p);
        }
        h.upload(raw, rawData.data(), GW * 4, "veyra refine raw");
        h.upload(opp, oppData.data(), GW * 4, "veyra refine opp");
        h.upload(grayCur, cur.data(), W * 4, "veyra refine cur");
        h.upload(grayPrev, prev.data(), W * 4, "veyra refine prev");
        std::array<uint32_t, 32> cb{};
        cb[0] = GW; cb[1] = GH; cb[2] = W; cb[3] = H; cb[4] = G; cb[5] = fbits(0.01f); cb[6] = 0; cb[7] = 0;
        h.dispatchVeyra(h.refine.Get(), {&raw, &grayPrev, &grayCur, &opp, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra refine");
        const auto res = h.download(out, 16, "veyra refine read");
        const auto at = [&](uint32_t x, uint32_t y) {
            float f[4]{};
            std::memcpy(f, res.data() + (static_cast<size_t>(y) * W + x) * 16, 16);
            return std::array<float, 4>{f[0], f[1], f[2], f[3]};
        };
        const auto clean = at(9, 5);
        const auto fixed = at(17, 1);
        const auto still = at(4, 5);
        require(std::fabs(clean[0] - 4.0f) < 0.01f && std::fabs(clean[1]) < 0.01f && clean[2] < 0.003f,
            "FlowRefine centre candidate keeps exact +4px flow at zero SAD cost");
        require(std::fabs(fixed[0] - 4.0f) < 0.01f && std::fabs(fixed[1]) < 0.01f &&
            std::fabs(fixed[2] - 0.01f) < 0.004f, "FlowRefine repairs wrong cell (+8px) from +4px neighbour with penalty");
        require(still[0] == 0.0f && still[1] == 0.0f && still[3] == 0.0f, "FlowRefine static cell stays zero with fb off");
        std::printf("PASS veyra_flow_refine: clean=(%.2f,%.2f,z=%.4f) repaired=(%.2f,%.2f,z=%.4f)\n",
            clean[0], clean[1], clean[2], fixed[0], fixed[1], fixed[2]);
        // Forward-backward error (flags bit0, median off bit3).
        cb[6] = 1u | 8u;
        h.dispatchVeyra(h.refine.Get(), {&raw, &grayPrev, &grayCur, &opp, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra refine fb");
        const auto fbRes = h.download(out, 16, "veyra refine fb read");
        float fbClean[4]{}, fbBad[4]{};
        std::memcpy(fbClean, fbRes.data() + (static_cast<size_t>(5) * W + 9) * 16, 16);
        std::memcpy(fbBad, fbRes.data() + (static_cast<size_t>(1) * W + 17) * 16, 16);
        require(std::fabs(fbClean[3]) < 0.01f && std::fabs(fbBad[3] - 2.0f) < 0.05f,
            "FlowRefine forward-backward error uses opposite raw grid at the reached cell");
        // Normalized path (flags bit1) + kill flag (bit2).
        auto active = h.makeTex(DXGI_FORMAT_R32_UINT, 2, 1, false);
        std::vector<int16_t> normRaw(static_cast<size_t>(GW) * GH * 2, 0);
        for (uint32_t gy = 0; gy < GH; ++gy) for (uint32_t gx = 0; gx < GW; ++gx) {
            normRaw[(static_cast<size_t>(gy) * GW + gx) * 2] = 2;
            normRaw[(static_cast<size_t>(gy) * GW + gx) * 2 + 1] = 1;
        }
        h.upload(raw, normRaw.data(), GW * 4, "veyra refine norm raw");
        for (uint32_t flag : {0u, 1u}) {
            std::vector<uint32_t> act{5u, flag};
            h.upload(active, act.data(), 8, "veyra refine active");
            cb[6] = 2u | 8u;
            h.dispatchVeyra(h.refine.Get(), {&raw, &grayPrev, &grayCur, &opp, &active}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra refine norm");
            const auto nr = h.download(out, 16, "veyra refine norm read");
            float f[4]{};
            std::memcpy(f, nr.data() + (static_cast<size_t>(5) * W + 9) * 16, 16);
            if (flag == 0u) require(std::fabs(f[0] - 2.0f) < 0.001f && std::fabs(f[1] - 1.0f) < 0.001f,
                "FlowRefine normalized path releases active gate at t4(1,0)&15==0");
            else require(f[0] == 0.0f && f[1] == 0.0f, "FlowRefine normalized path zeroes on active gate");
        }
        cb[6] = 4u;
        h.dispatchVeyra(h.refine.Get(), {&raw, &grayPrev, &grayCur, &opp, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra refine kill");
        const auto kr = h.download(out, 16, "veyra refine kill read");
        float kf[4]{};
        std::memcpy(kf, kr.data() + (static_cast<size_t>(5) * W + 9) * 16, 16);
        require(kf[0] == 0.0f && kf[1] == 0.0f && kf[2] == 0.0f, "FlowRefine kill flag zeroes output");
    }
    // FlowRefine median-of-9 hybrid candidate: centre/half neighbours A=(2,0), four B=(4,4), one C=(0,8)
    // -> x-median 2, y-median 4 => hybrid vector (2,4) that no cell contains, selected when SAD favours it.
    {
        auto raw = h.makeTex(kSint, GW, GH, false);
        auto out = h.makeTex(kF32x4, W, H, true);
        std::vector<int16_t> rawData(static_cast<size_t>(GW) * GH * 2, 0);
        for (uint32_t gy = 0; gy < GH; ++gy) for (uint32_t gx = 0; gx < GW; ++gx) {
            rawData[(static_cast<size_t>(gy) * GW + gx) * 2] = 64;
            rawData[(static_cast<size_t>(gy) * GW + gx) * 2 + 1] = 128;
        }
        auto setCell = [&](uint32_t gx, uint32_t gy, int16_t vx, int16_t vy) {
            rawData[(static_cast<size_t>(gy) * GW + gx) * 2] = vx;
            rawData[(static_cast<size_t>(gy) * GW + gx) * 2 + 1] = vy;
        };
        // 3x3 around test cell (3,2): A=(2,0), B=(4,4), C=(0,8).
        setCell(3, 2, 64, 0); setCell(3, 1, 64, 0); setCell(2, 2, 64, 0); setCell(3, 3, 64, 0);
        setCell(2, 1, 128, 128); setCell(4, 1, 128, 128); setCell(4, 2, 128, 128); setCell(4, 3, 128, 128);
        setCell(2, 3, 0, 256);
        std::vector<uint8_t> cur(W * H * 4), prev(W * H * 4);
        const auto T = [](int x, int y) -> uint8_t {
            return static_cast<uint8_t>(50 + ((x * 67 + y * 41 + ((x * 5 + y * 3) % 13) * 11) % 160));
        };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            putGray(cur, x, y, T(static_cast<int>(x), static_cast<int>(y)));
            const int px = static_cast<int>(x) - 2, py = static_cast<int>(y) - 4;
            putGray(prev, x, y, T(px < 0 ? 0 : px, py < 0 ? 0 : py));
        }
        h.upload(raw, rawData.data(), GW * 4, "veyra refine median raw");
        h.upload(grayCur, cur.data(), W * 4, "veyra refine median cur");
        h.upload(grayPrev, prev.data(), W * 4, "veyra refine median prev");
        std::array<uint32_t, 32> cb{};
        cb[0] = GW; cb[1] = GH; cb[2] = W; cb[3] = H; cb[4] = G; cb[5] = fbits(0.01f);
        cb[6] = 0u;
        h.dispatchVeyra(h.refine.Get(), {&raw, &grayPrev, &grayCur, nullptr, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra refine median");
        const auto withMed = h.download(out, 16, "veyra refine median read");
        cb[6] = 8u;
        h.dispatchVeyra(h.refine.Get(), {&raw, &grayPrev, &grayCur, nullptr, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra refine nomedian");
        const auto noMed = h.download(out, 16, "veyra refine nomedian read");
        const size_t idx = (static_cast<size_t>(8) * W + 12) * 16;
        float m[4]{}, n[4]{};
        std::memcpy(m, withMed.data() + idx, 16);
        std::memcpy(n, noMed.data() + idx, 16);
        require(std::fabs(m[0] - 2.0f) < 0.01f && std::fabs(m[1] - 4.0f) < 0.01f && std::fabs(m[2] - 0.01f) < 0.004f,
            "FlowRefine median-of-9 hybrid candidate (2,4) wins the SAD+penalty comparison");
        require(std::fabs(n[0] - 2.0f) > 0.5f || std::fabs(n[1] - 4.0f) > 0.5f,
            "FlowRefine bit3 flag skips the median candidate");
        std::printf("PASS veyra_flow_refine_median: median=(%.2f,%.2f,z=%.4f) skipped=(%.2f,%.2f,z=%.4f)\n",
            m[0], m[1], m[2], n[0], n[1], n[2]);
    }

    // --- 4. FlowFill: radial hole fill + forward-backward gate.
    {
        auto state = h.makeTex(kF32x4, W, H, false);
        auto out = h.makeTex(kF32x2, W, H, true);
        std::vector<float> st(static_cast<size_t>(W) * H * 4);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const size_t i = (static_cast<size_t>(y) * W + x) * 4;
            st[i] = 2.0f; st[i + 1] = 0.0f; st[i + 2] = 0.01f; st[i + 3] = 0.0f;
        }
        for (uint32_t y = 4; y <= 11; ++y) for (uint32_t x = 14; x <= 17; ++x) {
            const size_t i = (static_cast<size_t>(y) * W + x) * 4;
            st[i] = 9.0f; st[i + 1] = 9.0f; st[i + 2] = 0.20f; st[i + 3] = 0.0f;
        }
        std::vector<uint8_t> color(W * H * 4);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x)
            putGray(color, x, y, (x >= 14 && x <= 17 && y >= 4 && y <= 11) ? 26 : 76);
        h.upload(state, st.data(), W * 16, "veyra fill state");
        h.upload(grayCur, color.data(), W * 4, "veyra fill color");
        std::array<uint32_t, 32> cb{};
        cb[0] = W; cb[1] = H; cb[2] = fbits(0.05f); cb[3] = fbits(1.0f); cb[4] = 0; cb[5] = 0; cb[6] = 0; cb[7] = 0;
        h.dispatchVeyra(h.fill.Get(), {&state, &grayCur, nullptr, nullptr, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra fill");
        const auto res = h.download(out, 8, "veyra fill read");
        const auto valid = readPair(res, W, 5, 5);
        const auto holeA = readPair(res, W, 14, 4);
        const auto holeB = readPair(res, W, 17, 11);
        require(valid.first == 2.0f && valid.second == 0.0f, "FlowFill keeps valid flow untouched");
        require(std::fabs(holeA.first - 2.0f) < 0.001f && std::fabs(holeA.second) < 0.001f &&
            std::fabs(holeB.first - 2.0f) < 0.001f && std::fabs(holeB.second) < 0.001f,
            "FlowFill repairs cost-invalid holes from the nearest valid radial neighbour");
        std::printf("PASS veyra_flow_fill: valid=(%.2f,%.2f) hole(14,4)=(%.2f,%.2f) hole(17,11)=(%.2f,%.2f)\n",
            valid.first, valid.second, holeA.first, holeA.second, holeB.first, holeB.second);
        // Gate test: low cost but high fb error (w) is invalid when gateA>0.
        const size_t gi = (static_cast<size_t>(6) * W + 6) * 4;
        st[gi] = 7.0f; st[gi + 1] = 7.0f; st[gi + 2] = 0.01f; st[gi + 3] = 0.30f;
        h.upload(state, st.data(), W * 16, "veyra fill gate state");
        cb[4] = fbits(0.20f); cb[5] = fbits(0.05f);
        h.dispatchVeyra(h.fill.Get(), {&state, &grayCur, nullptr, nullptr, nullptr}, {&out, nullptr, nullptr}, cb, 2, 1, "veyra fill gate");
        const auto gated = h.download(out, 8, "veyra fill gate read");
        const auto gf = readPair(gated, W, 6, 6);
        require(std::fabs(gf.first - 2.0f) < 0.001f && std::fabs(gf.second) < 0.001f,
            "FlowFill gate replaces low-cost flow whose forward-backward error exceeds the gate");
    }

    // --- 5. FlowSubpixel: 5x5 Lucas-Kanade refinement, minEigen gate, clamp, NaN.
    {
        auto flowIn = h.makeTex(kF32x2, W, H, false);
        auto flowOut = h.makeTex(kF32x2, W, H, true);
        const auto L = [](float x, float y) {
            const float v = 0.5f + 0.18f * std::sin(0.45f * x + 0.3f * y) + 0.12f * std::sin(0.33f * y - 0.27f * x);
            return std::clamp(v, 0.0f, 1.0f);
        };
        std::vector<uint8_t> cur(W * H * 4), prev(W * H * 4);
        const auto toU8 = [](float v) -> uint8_t { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            if (y >= 8) { putGray(cur, x, y, 102); putGray(prev, x, y, 102); }
            else {
                putGray(cur, x, y, toU8(L(static_cast<float>(x), static_cast<float>(y))));
                putGray(prev, x, y, toU8(L(static_cast<float>(x) + 1.25f, static_cast<float>(y) - 0.5f)));
            }
        }
        h.upload(grayCur, cur.data(), W * 4, "veyra subpixel cur");
        h.upload(grayPrev, prev.data(), W * 4, "veyra subpixel prev");
        std::vector<float> fl(static_cast<size_t>(W) * H * 2);
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            fl[(static_cast<size_t>(y) * W + x) * 2] = -1.0f;
            fl[(static_cast<size_t>(y) * W + x) * 2 + 1] = 0.5f;
        }
        const auto runSub = [&](uint32_t iterations, float maxDelta) {
            h.upload(flowIn, fl.data(), W * 8, "veyra subpixel flow in");
            std::array<uint32_t, 32> cb{};
            cb[0] = W; cb[1] = H; cb[2] = iterations; cb[3] = fbits(maxDelta); cb[4] = fbits(1.0e-4f);
            h.dispatchVeyra(h.subpixel.Get(), {&flowIn, &grayPrev, &grayCur, nullptr, nullptr},
                {&flowOut, nullptr, nullptr}, cb, 2, 1, "veyra subpixel");
            return h.download(flowOut, 8, "veyra subpixel read");
        };
        const auto res = runSub(2, 0.75f);
        const auto refined = readPair(res, W, 20, 3);
        const auto flat = readPair(res, W, 16, 12);
        require(std::fabs(refined.first + 1.25f) < 0.05f && std::fabs(refined.second - 0.5f) < 0.05f,
            "FlowSubpixel LK converges from (-1,0.5) to the true (-1.25,0.5) sub-pixel motion");
        require(flat.first == -1.0f && flat.second == 0.5f,
            "FlowSubpixel leaves flow unchanged where the structure tensor is singular (minEigen gate)");
        std::printf("PASS veyra_flow_subpixel: in=(-1.00,0.50) refined=(%.3f,%.3f) flat=(%.2f,%.2f)\n",
            refined.first, refined.second, flat.first, flat.second);
        // NaN input -> (0,0); clamp test from zero input with maxDelta 0.5.
        fl[(static_cast<size_t>(3) * W + 3) * 2] = std::numeric_limits<float>::quiet_NaN();
        fl[(static_cast<size_t>(3) * W + 3) * 2 + 1] = std::numeric_limits<float>::quiet_NaN();
        const auto nanRes = runSub(2, 0.75f);
        const auto nanOut = readPair(nanRes, W, 3, 3);
        require(nanOut.first == 0.0f && nanOut.second == 0.0f, "FlowSubpixel zeroes non-finite input flow");
        for (size_t i = 0; i < fl.size(); ++i) fl[i] = (i & 1u) ? 0.5f : -1.0f;
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            fl[(static_cast<size_t>(y) * W + x) * 2] = 0.0f;
            fl[(static_cast<size_t>(y) * W + x) * 2 + 1] = 0.0f;
        }
        const auto clamped = runSub(2, 0.5f);
        const auto cl = readPair(clamped, W, 20, 3);
        require(cl.first <= -0.49f && cl.first >= -0.5001f && cl.second >= 0.49f && cl.second <= 0.5001f,
            "FlowSubpixel clamps refinement to the maxDelta box around the input flow");
        std::printf("PASS veyra_flow_subpixel guards: nan=(%.2f,%.2f) clamped=(%.3f,%.3f)\n", nanOut.first, nanOut.second, cl.first, cl.second);
    }

    // --- 6. HudProtect detect/compose: static HUD/subtitle refuted from leaked background flow.
    {
        auto motionIn = h.makeTex(kF32x2, W, H, false);
        auto motionOut = h.makeTex(kF32x2, W, H, true);
        auto mask = h.makeTex(kF32, W, H, true);
        auto depthDummy = h.makeTex(kF32, W, H, true);
        std::vector<uint8_t> cur(W * H * 4), prev(W * H * 4);
        const auto P = [](int x) -> uint8_t { return static_cast<uint8_t>(50 + ((x * 43 + ((x * 7) % 9) * 9) % 140)); };
        const auto hud = [](int x, int y) -> uint8_t {
            return (((x * 13 + y * 7 + (x * y) % 5) % 3) == 0) ? 245 : 15;
        };
        for (uint32_t y = 0; y < H; ++y) for (uint32_t x = 0; x < W; ++x) {
            const bool inHud = x >= 12 && x <= 19 && y >= 4 && y <= 11;
            uint8_t c = inHud ? hud(static_cast<int>(x), static_cast<int>(y)) : P(static_cast<int>(x));
            uint8_t p = inHud ? hud(static_cast<int>(x), static_cast<int>(y)) : P(static_cast<int>(x) - 4);
            putGray(cur, x, y, c);
            putGray(prev, x, y, p);
        }
        h.upload(grayCur, cur.data(), W * 4, "veyra hud cur");
        h.upload(grayPrev, prev.data(), W * 4, "veyra hud prev");
        std::vector<float> mv(static_cast<size_t>(W) * H * 2);
        for (size_t i = 0; i < static_cast<size_t>(W) * H; ++i) { mv[i * 2] = 4.0f; mv[i * 2 + 1] = 0.0f; }
        h.upload(motionIn, mv.data(), W * 8, "veyra hud motion");
        std::array<uint32_t, 32> cb{};
        cb[0] = W; cb[1] = H; cb[2] = fbits(0.012f); cb[3] = fbits(0.025f); cb[4] = fbits(0.060f);
        h.dispatchVeyra(h.hudDetect.Get(), {&grayCur, &grayPrev, &motionIn, nullptr, nullptr}, {&mask, nullptr, nullptr}, cb, 2, 1, "veyra hud detect");
        h.dispatchVeyra(h.hudCompose.Get(), {&motionIn, &mask, nullptr, nullptr, nullptr}, {&motionOut, &depthDummy, nullptr}, cb, 2, 1, "veyra hud compose");
        const auto m = h.download(mask, 4, "veyra hud mask read");
        const auto out = h.download(motionOut, 8, "veyra hud motion read");
        const auto hudPx = readPair(out, W, 13, 5);
        const auto bgPx = readPair(out, W, 4, 8);
        require(readSingle(m, W, 13, 5) == 1.0f && hudPx.first == 0.0f && hudPx.second == 0.0f,
            "HudProtect detect/compose zeroes leaked background flow on photometrically refuted static HUD pixels");
        require(readSingle(m, W, 4, 8) == 0.0f && bgPx.first == 4.0f && bgPx.second == 0.0f,
            "HudProtect leaves moving background motion untouched");
        const auto lum = [](uint8_t v) { return static_cast<float>(v) / 255.0f; };
        float before = 0.0f, after = 0.0f;
        uint32_t n = 0;
        for (uint32_t y = 4; y <= 11; ++y) for (uint32_t x = 12; x <= 19; ++x) {
            const float lc = lum(cur[(static_cast<size_t>(y) * W + x) * 4]);
            const float lpWarp = lum(prev[(static_cast<size_t>(y) * W + std::min<uint32_t>(x + 4, W - 1)) * 4]);
            const float lpZero = lum(prev[(static_cast<size_t>(y) * W + x) * 4]);
            before += std::fabs(lc - lpWarp);
            after += std::fabs(lc - lpZero);
            ++n;
        }
        before /= static_cast<float>(n);
        after /= static_cast<float>(n);
        require(before > 0.10f && after < 0.01f, "HudProtect removes HUD warp ghosting on the static overlay");
        std::printf("PASS veyra_hud_protect: hud=(%.2f,%.2f) bg=(%.2f,%.2f) warpHudErr before=%.4f after=%.4f\n",
            hudPx.first, hudPx.second, bgPx.first, bgPx.second, before, after);
    }
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const bool gpu = argc == 2 && std::string(argv[1]) == "--gpu";
        require((argc == 1 || gpu), "malformed invocation");
        std::ostringstream admission;
        require(nr::qa::run_flow_translation(nullptr, nullptr, {}, false, admission) == 2,
            "CPU-only guard must refuse before device/API access");
        require(admission.str().find("CPU_READY_HARDWARE_NOT_AUTHORIZED") != std::string::npos,
            "CPU admission marker");
        require(!smallest_flow_grid({}), "empty capability accepted");
        const std::array<uint32_t, 3> caps{4, 1, 2};
        require(smallest_flow_grid(caps) == 1u, "smallest queried grid");
        const std::array<uint32_t, 1> wrong{8};
        require(!smallest_flow_grid(wrong), "unknown SDK grid accepted");
        for (auto width : {1920u, 2560u}) {
            const Extent size{width, width == 1920 ? 1080u : 1440u};
            const Rect full{0, 0, size.width, size.height};
            for (auto amount : {1, 8, 32}) for (auto sign : {-1, 1}) for (auto axis : {0, 1}) {
                const auto value = decode_flow(static_cast<int16_t>(axis == 0 ? sign * amount * 32 : 0),
                    static_cast<int16_t>(axis == 1 ? sign * amount * 32 : 0));
                require(value.x == (axis == 0 ? static_cast<float>(sign * amount) : 0.f) &&
                    value.y == (axis == 1 ? static_cast<float>(sign * amount) : 0.f), "signed10.5 units/direction");
                require(flow_geometry_valid(size, full), "1080/1440 full geometry");
            }
            const Rect sub{16, 24, size.width - 32, size.height - 48};
            require(flow_geometry_valid(size, sub), "active subrect");
            require(decode_flow(-1, 1).x == -0.03125f && decode_flow(-1, 1).y == 0.03125f, "fractional signed units");
        }
        require(!flow_geometry_valid({1920, 1080}, {1919, 0, 2, 1}), "out of range rectangle");
        const JobKey prev{{41, 2, 10}, 3, 4, 11}, current{{41, 2, 11}, 3, 4, 12};
        require(flow_pair_problem(current, &prev, false) == FlowProblem::None, "current/reference chronology");
        require(flow_pair_problem(current, nullptr, true) == FlowProblem::None, "cold reset admission");
        require(flow_pair_problem(current, nullptr, false) == FlowProblem::MissingPrevious, "ordinary zero-flow rejected");
        require(flow_pair_problem(current, &prev, true) == FlowProblem::ResetPair, "reset cannot reuse old guides");
        const JobKey old{{41, 2, 10}, 2, 4, 11}, future{{41, 2, 12}, 3, 4, 11};
        require(flow_pair_problem(current, &old, false) == FlowProblem::KeyMismatch, "old guide epoch rejected");
        require(flow_pair_problem(current, &future, false) == FlowProblem::KeyMismatch, "future reference rejected");
        require(!flow_cost_format_valid(DXGI_FORMAT_R32_FLOAT), "cost is not probability");
        require(flow_cost_format_valid(DXGI_FORMAT_R8_UINT), "queried cost format");
        const Rect active{16, 24, 1888, 1032}, other{0, 0, 1920, 1080};
        require(flow_chronology_problem(current, &prev, &prev, active, &active, false) == FlowProblem::None, "cached chronology");
        require(flow_chronology_problem(current, &prev, &prev, other, &active, false) == FlowProblem::KeyMismatch,
            "active rectangle changed without reset");
        require(flow_chronology_problem(prev, nullptr, &prev, active, &active, true) == FlowProblem::KeyMismatch,
            "repeated reset key");
        const JobKey resetKey{{41, 3, 12}, 4, 4, 13};
        require(flow_chronology_problem(resetKey, nullptr, &current, active, &active, true) == FlowProblem::None,
            "cut reset advances epoch");
        const JobKey dropped{{41, 2, 13}, 3, 4, 14}, backwards{{41, 2, 13}, 2, 4, 14};
        require(flow_chronology_problem(dropped, nullptr, &current, active, &active, true) == FlowProblem::None,
            "model reset inside history epoch after dropped frame");
        require(flow_chronology_problem(backwards, nullptr, &current, active, &active, true) == FlowProblem::ResetPair,
            "reset cannot move history epoch backwards");
        require(flow_chronology_problem(current, &prev, nullptr, active, nullptr, false) == FlowProblem::MissingPrevious,
            "resume cannot infer temporal state");
        const auto init = flow_init_params({1920, 1080}, 1);
        require(init.width == 1920 && init.height == 1080 && init.outGridSize == NV_OF_OUTPUT_VECTOR_GRID_SIZE_1,
            "full working-size SDK init");
        require(init.predDirection == NV_OF_PRED_DIRECTION_FORWARD && init.enableOutputCost == NV_OF_TRUE &&
            init.enableExternalHints == NV_OF_FALSE && init.mode == NV_OF_MODE_OPTICALFLOW,
            "SDK direction/cost/no fallback");
        const auto c = reinterpret_cast<NvOFGPUBufferHandle>(uintptr_t(1));
        const auto p = reinterpret_cast<NvOFGPUBufferHandle>(uintptr_t(2));
        std::array<NV_OF_FENCE_POINT, 1> deps{{{nullptr, 7}}};
        const auto packet = flow_execute_input(c, p, true, deps);
        require(packet.inputFrame == c && packet.referenceFrame == p, "production packet current/reference order");
        require(packet.disableTemporalHints == NV_OF_TRUE && packet.numFencePoints == 1 && packet.fencePoint == deps.data(),
            "reset/dependency packet");
        require(packet.padding == 0 && packet.padding2 == 0 && packet.padding3 == 0 && !packet.hPrivData &&
            !packet.externalHints && !packet.numRois && !packet.roiData, "reserved API fields zero");
        require(flow_execute_input(c, p, false, deps).disableTemporalHints == NV_OF_FALSE, "ordinary temporal hints");
        const std::array<uint32_t, 4> hintCaps{8, 4, 1, 2};
        require(smallest_hint_grid(hintCaps, 1) == 1u && smallest_hint_grid(hintCaps, 4) == 4u,
            "admitted hint grid/output ordering");
        require(!smallest_hint_grid({}, 1) && !smallest_hint_grid(wrong, 16), "missing or too-small hint grid");
        const std::array<uint32_t, 1> invalidHint{3};
        require(!smallest_hint_grid(invalidHint, 1), "unknown hint grid");
        const auto bootstrap = flow_bootstrap_params({2560, 1440}, 1), refine = flow_refinement_params({2560, 1440}, 1, 1);
        require(bootstrap.enableGlobalFlow == NV_OF_TRUE && bootstrap.enableExternalHints == NV_OF_FALSE,
            "bootstrap estimates native global, no external predictor");
        require(refine.enableExternalHints == NV_OF_TRUE && refine.enableGlobalFlow == NV_OF_FALSE &&
            refine.hintGridSize == NV_OF_HINT_VECTOR_GRID_SIZE_1,
            "refinement admits exact hint grid, distinct pass");
        require(bootstrap.perfLevel == refine.perfLevel && bootstrap.outGridSize == refine.outGridSize &&
            refine.width == 2560 && refine.height == 1440, "uniform full-resolution native estimator");
        require(flow_init_params({1920, 1080}, 1).perfLevel == NV_OF_PERF_LEVEL_MEDIUM &&
            flow_bootstrap_params({1920, 1080}, 1, NV_OF_PERF_LEVEL_FAST).perfLevel == NV_OF_PERF_LEVEL_FAST &&
            flow_refinement_params({1920, 1080}, 4, 4, NV_OF_PERF_LEVEL_FAST).perfLevel == NV_OF_PERF_LEVEL_FAST,
            "explicit estimator speed level");
        require(flow_policy({2528, 1369}, 0).perf == NV_OF_PERF_LEVEL_MEDIUM && flow_policy({2528, 1369}, 0).minGrid == 1,
            "unknown frame rate keeps MEDIUM full grid");
        require(flow_policy({960, 540}, 16666667).perf == NV_OF_PERF_LEVEL_MEDIUM &&
            flow_policy({960, 540}, 16666667).minGrid == 1, "small pixel rate keeps MEDIUM");
        require(flow_policy({1478, 919}, 16666667).perf == NV_OF_PERF_LEVEL_FAST &&
            flow_policy({1478, 919}, 16666667).minGrid == 1, "measured 1478x919@60 FAST full grid");
        require(flow_policy({2528, 1369}, 33333333).perf == NV_OF_PERF_LEVEL_FAST &&
            flow_policy({2528, 1369}, 33333333).minGrid == 1, "measured 2528x1369@30 FAST full grid");
        require(flow_policy({2560, 1440}, 16666667).perf == NV_OF_PERF_LEVEL_FAST &&
            flow_policy({2560, 1440}, 16666667).minGrid == 4, "owner 1440p@60 FAST 4-pixel grid");
        const auto hint = reinterpret_cast<NvOFGPUBufferHandle>(uintptr_t(3));
        const auto refinePacket = flow_execute_input(c, p, true, deps, hint);
        require(refinePacket.externalHints == hint && refinePacket.disableTemporalHints == NV_OF_TRUE &&
            refinePacket.fencePoint == deps.data(),
            "refinement uses this-pair GPU hint, never prior-call temporal field");

        const FlowColorKey previousColor{7, 11, 3, 1, 21, 4};
        const FlowColorKey currentColor{7, 12, 3, 1, 22, 4};
        const FramePairKey pair{previousColor, currentColor};
        require(pair.valid(), "adjacent pair identity");
        require(FlowBroker::display_tick_for(pair, 13) && !FlowBroker::display_tick_for(pair, 14),
            "display tick is one after the analysed frame");
        require(!FramePairKey{previousColor, FlowColorKey{7, 12, 3, 2, 22, 4}}.valid(), "content epoch mismatch");
        require(!FramePairKey{previousColor, FlowColorKey{7, 14, 3, 1, 22, 4}}.valid(), "non-adjacent ticks");
        require(!FramePairKey{previousColor, FlowColorKey{8, 12, 3, 1, 22, 4}}.valid(), "source identity mismatch");
        const Extent analysis{320, 192};
        const SharedFlowSlot guide{320, 192, 8, 8, 304, 176, 1.0f, 1.0f, false, false};
        require(guide.valid(analysis), "analysis-pixel guide metadata");
        require(!SharedFlowSlot{320, 192, 8, 8, 304, 176, 1.0f, 0.0f, false, false}.valid(analysis),
            "zero motion scale rejected");
        require(!SharedFlowSlot{1920, 1080, 0, 0, 1920, 1080, 1.0f, 1.0f, false, false}.valid(analysis),
            "guide extent must equal the ring extent");
        require(!SharedFlowSlot{320, 192, 8, 8, 400, 176, 1.0f, 1.0f, false, false}.valid(analysis),
            "active rect must fit the ring");
        const auto validNr = classify_display(DisplayInput{OutputKind::DelayedNr, Status::Applied, true,
            false, false, false, pair});
        require(validNr.owner == FlowOwnerPolicy::NrOwned && validNr.provenance == FlowProvenance::Valid &&
            validNr.pair == pair, "DelayedNr with the exact pair is valid");
        const auto reused = classify_display(DisplayInput{OutputKind::DelayedNr, Status::Applied, true,
            false, false, true, pair});
        require(reused.provenance == FlowProvenance::DedupReused && !reused.pair,
            "dedup reuse is never promoted to valid motion");
        const auto resetRepeat = classify_display({OutputKind::DelayedNr, Status::Applied, true,
            true, false, true, pair});
        require(resetRepeat.provenance == FlowProvenance::Reset && !resetRepeat.pair,
            "explicit temporal reset dominates reuse");
        const auto unmatched = classify_display(DisplayInput{OutputKind::DelayedNr, Status::Applied, true,
            false, false, false, std::nullopt});
        require(unmatched.owner == FlowOwnerPolicy::NrOwned && unmatched.provenance == FlowProvenance::Discontinuity,
            "DelayedNr without a pair is a discontinuity");
        const auto held = classify_display(DisplayInput{OutputKind::DelayedRaw, Status::Bypassed, true,
            false, true, false, std::nullopt});
        require(held.owner == FlowOwnerPolicy::NrOwned && held.provenance == FlowProvenance::HeldPrevious,
            "held frame reports HeldPrevious");
        const auto late = classify_display(DisplayInput{OutputKind::DelayedRaw, Status::Bypassed, true,
            true, false, false, std::nullopt});
        require(late.owner != FlowOwnerPolicy::NrOwned && late.provenance == FlowProvenance::Reset,
            "late raw frame has no owner motion");
        const auto priming = classify_display(DisplayInput{OutputKind::PrimingRaw, Status::Priming, true,
            false, false, false, std::nullopt});
        require(priming.owner == FlowOwnerPolicy::Unavailable && priming.provenance == FlowProvenance::Reset,
            "priming frame resets and owns nothing");
        const auto disabled = classify_display(DisplayInput{OutputKind::CurrentSource, Status::Disabled,
            false, false, false, false, std::nullopt});
        require(disabled.owner == FlowOwnerPolicy::ConsumerFallback, "disabled NR permits consumer local OFA");
        const auto bypassed = classify_display(DisplayInput{OutputKind::CurrentSource, Status::Bypassed,
            true, true, false, false, std::nullopt});
        require(bypassed.owner == FlowOwnerPolicy::NrOwned && bypassed.provenance == FlowProvenance::Reset,
            "bypassed while NR owns the chain resets, never falls back");

        if (gpu) { gpu_flow_broker(); gpu_guides_hybrid_bilinear(); gpu_guides_veyra_chain(); }
        std::printf("PASS flow_contract %u assertions; CPU contract%s\n", checks,
            gpu ? " + shared ring GPU lane" : " only, no device/API initialization");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL flow_contract: %s\n", e.what());
        return 1;
    }
}
