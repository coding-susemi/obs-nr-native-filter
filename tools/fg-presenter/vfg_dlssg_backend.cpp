// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK — self-contained D3D12 offscreen DLSS-G IFgBackend with command ring and guide coordination.
#include "vfg_dlssg_backend.h"
#include "vfg_dlssg_runtime.h"
#include "anr_d3d.h"
#include "vfg_gpu.h"
#include "vfg_live_timing.h"
#include <algorithm>
#include <array>
#include <optional>
#include <span>

namespace nr::fg::vfg {
namespace {
using Microsoft::WRL::ComPtr;

constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
constexpr auto kCopyDest = D3D12_RESOURCE_STATE_COPY_DEST;
constexpr auto kCopySrc = D3D12_RESOURCE_STATE_COPY_SOURCE;
constexpr auto kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto kShaderRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

ComPtr<ID3D12Resource> make_status_buffer(ID3D12Device* device, D3D12_HEAP_TYPE type)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = sizeof(uint32_t);
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (type == D3D12_HEAP_TYPE_DEFAULT) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto initial = type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
        type == D3D12_HEAP_TYPE_READBACK ? kCopyDest : kCommon;
    ComPtr<ID3D12Resource> res;
    check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, initial,
        nullptr, IID_PPV_ARGS(&res)), "DLSS-G status buffer");
    return res;
}

class DlssgCommands final {
    static constexpr size_t list_count = 16;
    ID3D12CommandQueue* queue_{};
    ComPtr<ID3D12CommandAllocator> alloc_;
    std::array<ComPtr<ID3D12GraphicsCommandList>, list_count> lists_;
    ComPtr<ID3D12Fence> fence_;
    Handle event_;
    size_t cursor_{};
    UINT64 last_{};
    bool untracked_{};
public:
    DlssgCommands(ID3D12Device* device, ID3D12CommandQueue* queue) : queue_(queue)
    {
        constexpr auto direct = D3D12_COMMAND_LIST_TYPE_DIRECT;
        check(device->CreateCommandAllocator(direct, IID_PPV_ARGS(&alloc_)), "DLSS-G allocator");
        for (auto& list : lists_) {
            check(device->CreateCommandList(0, direct, alloc_.Get(), nullptr, IID_PPV_ARGS(&list)), "DLSS-G list");
            check(list->Close(), "DLSS-G initial close");
        }
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "DLSS-G fence");
        event_.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_.h) check(HRESULT_FROM_WIN32(GetLastError()), "DLSS-G fence event");
    }
    ID3D12GraphicsCommandList* begin()
    {
        auto* list = lists_.at(cursor_++).Get();
        check(list->Reset(alloc_.Get(), nullptr), "DLSS-G list reset");
        return list;
    }
    void discard(ID3D12GraphicsCommandList* list) { check(list->Close(), "DLSS-G list close"); }
    void execute(ID3D12GraphicsCommandList* list)
    {
        discard(list);
        ID3D12CommandList* arr[]{list};
        untracked_ = true;
        queue_->ExecuteCommandLists(1, arr);
    }
    void enqueue_wait(NV_OF_FENCE_POINT point)
    {
        if (!point.fence) return;
        check(queue_->Wait(point.fence, point.value), "DLSS-G guide wait");
        untracked_ = true;
    }
    NV_OF_FENCE_POINT seal()
    {
        const auto value = last_ + 1;
        check(queue_->Signal(fence_.Get(), value), "DLSS-G fence signal");
        last_ = value;
        untracked_ = false;
        return {fence_.Get(), last_};
    }
    NV_OF_FENCE_POINT submit(ID3D12GraphicsCommandList* list)
    {
        execute(list);
        return seal();
    }
    void wait_for(NV_OF_FENCE_POINT point)
    {
        if (!point.fence) return;
        auto done = point.fence->GetCompletedValue();
        if (done == UINT64_MAX) check(DXGI_ERROR_DEVICE_REMOVED, "DLSS-G device removed");
        if (done >= point.value) return;
        check(point.fence->SetEventOnCompletion(point.value, event_.h), "DLSS-G fence arm");
        if (WaitForSingleObject(event_.h, 2000) != WAIT_OBJECT_0) check(E_FAIL, "DLSS-G fence wait timeout");
        done = point.fence->GetCompletedValue();
        if (done == UINT64_MAX || done < point.value) check(E_FAIL, "DLSS-G fence incomplete");
    }
    void wait()
    {
        if (untracked_) (void)seal();
        if (last_) wait_for({fence_.Get(), last_});
    }
    bool complete(UINT64 value) const
    {
        const auto done = fence_->GetCompletedValue();
        return done != UINT64_MAX && done >= value;
    }
    NV_OF_FENCE_POINT last_point() const noexcept { return {fence_.Get(), last_}; }
    void recycle()
    {
        check(alloc_->Reset(), "DLSS-G allocator reset");
        cursor_ = 0;
    }
};

struct OutputSlot {
    ComPtr<ID3D12Resource> image;
    ComPtr<ID3D12Resource> readback;
    UINT64 fence{};
};

} // namespace

struct VfgDlssgBackend::Impl {
    const Extent size;
    const DXGI_FORMAT format;
    const uint64_t generation;
    Gpu* const gpu;
    FILE* const log;
    std::unique_ptr<VfgDlssgRuntime> runtime;
    std::unique_ptr<IAnrGuideProvider> guides;
    std::unique_ptr<AnrBgra> bgra;
    std::unique_ptr<DlssgCommands> commands;
    ComPtr<ID3D12Resource> disableBuf;
    ComPtr<ID3D12Resource> initialDisableBuf;
    std::array<OutputSlot, max_multiplier - 1> slots;
    std::array<std::optional<bool>, max_multiplier - 1> suppressed;
    std::optional<FlowImage> previous;
    std::optional<JobKey> pending;
    std::optional<FgPairTicket> ticket;
    ID3D12Resource* lastCurrTex{};
    ComPtr<ID3D12Fence> consumeFence;
    uint64_t consumeValue{};
    bool retired{true};
    bool bankReserved{};
    uint32_t maxGenerated{};
    unsigned bgraSlot{};
    uint64_t lastSerial{}, sequence{}, epoch{}, pairId{};
    bool guidesUncertain{};
    bool teardownStarted{};
    bool restorePending{};

    explicit Impl(const Config& cfg)
        : size(cfg.size), format(cfg.format), generation(cfg.generation),
          gpu(cfg.gpu), log(cfg.log), runtime(std::make_unique<VfgDlssgRuntime>(cfg.log)) {}

    void init_outputs(ID3D12Device* device, uint32_t generated)
    {
        disableBuf = make_status_buffer(device, D3D12_HEAP_TYPE_DEFAULT);
        initialDisableBuf = make_status_buffer(device, D3D12_HEAP_TYPE_UPLOAD);
        void* mapped{};
        const D3D12_RANGE noRead{0, 0}, written{0, sizeof(uint32_t)};
        check(initialDisableBuf->Map(0, &noRead, &mapped), "DLSS-G initial disable map");
        *static_cast<uint32_t*>(mapped) = 1u;
        initialDisableBuf->Unmap(0, &written);

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = size.width;
        desc.Height = size.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        for (auto& slot : std::span(slots).first(generated)) {
            slot.readback = make_status_buffer(device, D3D12_HEAP_TYPE_READBACK);
            check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, kCommon,
                nullptr, IID_PPV_ARGS(&slot.image)), "DLSS-G output texture");
        }
    }

    void drain()
    {
        if (!commands) return;
        commands->wait();
        if (guidesUncertain) check(E_FAIL, "DLSS-G guide ownership unconfirmed");
        if (!pending) return;
        if (!guides->collect(*pending, commands->last_point())) check(E_FAIL, "DLSS-G guide collect");
        pending.reset();
    }

    bool consumer_complete() const
    {
        if (!consumeFence) return true;
        const auto done = consumeFence->GetCompletedValue();
        return done != UINT64_MAX && done >= consumeValue;
    }

    bool pair_complete(const FgPairTicket& t) const
    {
        return ticket && *ticket == t && commands->complete(slots[t.lastSubmittedSub - 1].fence);
    }

    bool dispatch_subframe(ID3D12Resource* color, ID3D12Resource* motion, ID3D12Resource* depth,
        uint64_t serial, uint32_t count, uint32_t sub, bool reset)
    {
        auto& outSlot = slots[sub - 1];
        auto* list = commands->begin();
        if (sub == 1) {
            transition(list, disableBuf.Get(), kCommon, kCopyDest);
            list->CopyBufferRegion(disableBuf.Get(), 0, initialDisableBuf.Get(), 0, sizeof(uint32_t));
            transition(list, disableBuf.Get(), kCopyDest, kUav);
        } else {
            transition(list, disableBuf.Get(), kCommon, kUav);
        }
        transition(list, color, kCommon, kShaderRead);
        transition(list, motion, kCommon, kShaderRead);
        transition(list, depth, kCommon, kShaderRead);
        transition(list, outSlot.image.Get(), kCommon, kUav);

        const DlssgEvalDesc eval{color, motion, depth, outSlot.image.Get(), disableBuf.Get(),
            serial, count, sub, reset};
        if (!runtime->evaluate(list, eval)) {
            commands->discard(list);
            return false;
        }
        commands->execute(list);
        restorePending = true;
        (void)commands->seal();

        auto* post = commands->begin();
        for (auto* res : {outSlot.image.Get(), disableBuf.Get()}) {
            D3D12_RESOURCE_BARRIER uavBarrier{};
            uavBarrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBarrier.UAV.pResource = res;
            post->ResourceBarrier(1, &uavBarrier);
        }
        transition(post, disableBuf.Get(), kCommon, kCopySrc);
        post->CopyBufferRegion(outSlot.readback.Get(), 0, disableBuf.Get(), 0, sizeof(uint32_t));
        transition(post, disableBuf.Get(), kCopySrc, kCommon);
        transition(post, outSlot.image.Get(), kUav, kCommon);
        transition(post, depth, kShaderRead, kCommon);
        transition(post, motion, kShaderRead, kCommon);
        transition(post, color, kShaderRead, kCommon);
        outSlot.fence = commands->submit(post).value;
        restorePending = false;
        return true;
    }

    bool evaluate_frame(ID3D12Resource* color, uint64_t serial, uint32_t count, bool reset)
    {
        if (reset) ++epoch;
        const auto dense = ++sequence;
        const JobKey key{{generation, epoch, dense}, epoch, generation, dense};
        auto* list = commands->begin();
        FlowProblem problem = FlowProblem::None;
        const FlowImage imported{key, nullptr, NV_OF_FENCE_POINT{}};
        if (guides->shared_path(list, imported, reset, problem)) {
            const auto* result = guides->result();
            if (problem != FlowProblem::None || !result || result->key != key) {
                commands->discard(list);
                if (log) fprintf(log, "event=dlssg_fault reason=shared_flow status=%u\n",
                    static_cast<unsigned>(problem));
                return false;
            }
            // Flush any scale/clear recorded by SharedGuides before NGX reads motion/depth.
            commands->execute(list);
            commands->enqueue_wait(result->complete);
            pending.emplace(key);
            guidesUncertain = false;
            previous.reset();
            for (uint32_t sub = 1; sub <= count; ++sub) {
                if (!dispatch_subframe(color, result->motion, result->depth, serial, count, sub, reset))
                    return false;
            }
            lastSerial = serial;
            return true;
        }
        bgra->record(list, color, bgraSlot);
        const auto converted = commands->submit(list);
        const FlowImage image{key, bgra->get(bgraSlot), converted};
        const FlowInput input{image, reset ? nullptr : &*previous, size, {0, 0, size.width, size.height}, reset};
        guidesUncertain = true;
        const auto status = guides->submit(input);
        const auto* result = guides->result();
        if (status != FlowProblem::None || !result || result->key != key) {
            if (log) fprintf(log, "event=dlssg_fault reason=local_guides status=%u\n",
                static_cast<unsigned>(status));
            return false;
        }
        pending.emplace(key);
        commands->enqueue_wait(result->complete);
        guidesUncertain = false;
        for (uint32_t sub = 1; sub <= count; ++sub) {
            if (!dispatch_subframe(color, result->motion, result->depth, serial, count, sub, reset))
                return false;
        }
        previous.emplace(image);
        bgraSlot ^= 1u;
        lastSerial = serial;
        return true;
    }
};

VfgDlssgBackend::VfgDlssgBackend() = default;

VfgDlssgBackend::~VfgDlssgBackend()
{
    try {
        if (close()) return;
    } catch (...) {
    }
    (void)impl_.release();
}

bool VfgDlssgBackend::close() noexcept
{
    try {
        return close_impl();
    } catch (...) {
        return false;
    }
}

bool VfgDlssgBackend::close_impl()
{
    if (!impl_) return true;
    auto& s = *impl_;
    if (s.teardownStarted) return false;
    s.teardownStarted = true;
    faulted_ = true;
    s.drain();
    s.bgra.reset();
    if (s.guides && !s.guides->close()) {
        if (s.log) fprintf(s.log, "event=dlssg_fault reason=guide_close_unconfirmed\n");
        return false;
    }
    if (!s.runtime->close()) return false;
    impl_.reset();
    return true;
}

std::unique_ptr<VfgDlssgBackend> VfgDlssgBackend::try_create(const Config& config, std::string& reason,
    std::unique_ptr<IAnrGuideProvider> localGuides)
{
    reason.clear();
    if (!config.device || !config.queue) {
        reason = "null_d3d12";
        return nullptr;
    }
    if (!supports_format(config.format)) {
        reason = "unsupported_format";
        return nullptr;
    }
    if (config.size.width < 320 || config.size.width > 7680 ||
        config.size.height < 180 || config.size.height > 4320) {
        reason = "unsupported_size";
        return nullptr;
    }

    auto backend = std::make_unique<VfgDlssgBackend>();
    backend->impl_ = std::make_unique<Impl>(config);
    auto& s = *backend->impl_;
    try {
        s.maxGenerated = s.runtime->open(config.device, config.dlssgDllPath, reason);
        if (!s.maxGenerated) {
            (void)backend->close();
            return nullptr;
        }
        auto local = localGuides ? std::move(localGuides)
                                 : make_anr_guides(config.device, config.size, guide_interval_ns(config.frameIntervalNs));
        s.guides = make_shared_anr_guides(config.device, config.size,
            guide_interval_ns(config.frameIntervalNs), std::move(local));
        s.bgra = std::make_unique<AnrBgra>(config.device, config.size);
        s.commands = std::make_unique<DlssgCommands>(config.device, config.queue);
        s.init_outputs(config.device, s.maxGenerated);

        auto* list = s.commands->begin();
        if (!s.runtime->create(list, config.size.width, config.size.height, config.format, reason)) {
            s.commands->discard(list);
            (void)backend->close();
            return nullptr;
        }
        s.commands->wait_for(s.commands->submit(list));
        backend->faulted_ = false;
        return backend;
    } catch (const std::exception& e) {
        reason = std::string("dlssg_init_exception_") + e.what();
        if (config.log) fprintf(config.log, "event=dlssg_init_exception message=%s\n", e.what());
        (void)backend->close();
        return nullptr;
    }
}

uint32_t VfgDlssgBackend::multiplier_limit() const noexcept
{
    return (faulted_ || !impl_) ? 1u : impl_->maxGenerated + 1u;
}

const std::wstring& VfgDlssgBackend::admitted_dll_path() const noexcept
{
    static const std::wstring empty;
    return (impl_ && impl_->runtime) ? impl_->runtime->admitted_path() : empty;
}

SharedGuideStats VfgDlssgBackend::guide_stats() const noexcept
{
    return (impl_ && impl_->guides) ? impl_->guides->stats() : SharedGuideStats{};
}

std::optional<uint32_t> VfgDlssgBackend::try_reserve_bank() noexcept
{
    if (faulted_ || !impl_) return std::nullopt;
    auto& s = *impl_;
    if (s.bankReserved) return std::nullopt;
    if (s.ticket && (!s.retired || !s.pair_complete(*s.ticket) || !s.consumer_complete()))
        return std::nullopt;
    s.bankReserved = true;
    return 0u;
}

void VfgDlssgBackend::release_reserved_bank(uint32_t bank) noexcept
{
    if (!impl_ || bank != 0u) return;
    impl_->bankReserved = false;
}

std::optional<FgPairTicket> VfgDlssgBackend::submit_pair(const FgPairDesc& pair,
    unsigned prevIndex, unsigned currIndex)
{
    if (faulted_ || !impl_ || pair.discontinuity || pair.effectiveMultiplier < 2) return {};
    auto& s = *impl_;
    if (s.ticket && (!s.retired || !s.pair_complete(*s.ticket) || !s.consumer_complete())) return {};
    if (flow_routing(pair.flow) == FlowRouting::NrUnavailable) return {};

    const uint32_t count = std::min(s.maxGenerated, pair.effectiveMultiplier - 1u);
    if (!count) return {};
    const uint64_t t0 = clock_ns();
    s.ticket.reset();
    try {
        s.drain();
        s.commands->recycle();
        s.guides->configure(pair.flow);
        if (pair.onStageQueued) pair.onStageQueued();

        bool ok = true;
        const bool needAnchor = (!s.previous && flow_routing(pair.flow) == FlowRouting::LocalFallback) ||
                                s.lastSerial != pair.prevSerial;
        if (needAnchor) {
            ok = s.evaluate_frame(pair.prevTex, pair.prevSerial, 1u, true);
            if (ok) {
                s.drain();
                s.commands->recycle();
            }
        }
        if (ok) {
            ok = s.evaluate_frame(pair.currTex, pair.currSerial, count, pair.shotCut);
        }
        if (s.gpu) s.gpu->mark_external_inputs_read(prevIndex, currIndex);
        if (!ok) {
            faulted_ = true;
            return {};
        }
    } catch (const std::exception& e) {
        if (s.log) fprintf(s.log, "event=dlssg_fault reason=submit message=%s\n", e.what());
        faulted_ = true;
        if (s.restorePending) throw;
        if (s.gpu) s.gpu->mark_external_inputs_read(prevIndex, currIndex);
        return {};
    }

    const uint64_t t1 = clock_ns();
    if (pair.onEnqueued) pair.onEnqueued(t1 - t0, t1);

    s.suppressed = {};
    s.lastCurrTex = pair.currTex;
    s.ticket.emplace(FgPairTicket{++s.pairId, prevIndex, currIndex, count + 1u, count, 0u});
    s.retired = false;
    s.consumeFence.Reset();
    s.consumeValue = 0;
    return s.ticket;
}

bool VfgDlssgBackend::subframe_ready(const FgPairTicket& ticket, uint32_t sub)
{
    if (faulted_ || !impl_ || !impl_->ticket || *impl_->ticket != ticket ||
        !sub || sub > ticket.lastSubmittedSub)
        return false;
    return impl_->commands->complete(impl_->slots[sub - 1].fence);
}

void VfgDlssgBackend::resolve_subframe(ID3D12GraphicsCommandList* list, const FgPairTicket& ticket,
    ID3D12Resource* outTex, uint32_t sub)
{
    if (faulted_ || !impl_ || !list || !outTex || !impl_->ticket || *impl_->ticket != ticket ||
        !sub || sub > ticket.lastSubmittedSub)
        return;
    auto& s = *impl_;
    const auto& slot = s.slots[sub - 1];
    if (!s.commands->complete(slot.fence)) return;

    auto& isSuppressed = s.suppressed[sub - 1];
    if (!isSuppressed) {
        void* data{};
        const D3D12_RANGE range{0, sizeof(uint32_t)}, noWrite{0, 0};
        const HRESULT hr = slot.readback->Map(0, &range, &data);
        if (FAILED(hr)) {
            if (s.log) fprintf(s.log, "event=dlssg_fault reason=disable_readback hr=0x%lX\n",
                static_cast<unsigned long>(hr));
            faulted_ = true;
            isSuppressed = true;
        } else {
            isSuppressed = (*static_cast<const uint32_t*>(data) != 0u);
            slot.readback->Unmap(0, &noWrite);
        }
    }

    ID3D12Resource* source = (*isSuppressed && s.lastCurrTex) ? s.lastCurrTex : slot.image.Get();
    transition(list, source, kCommon, kCopySrc);
    transition(list, outTex, kCommon, kCopyDest);
    list->CopyResource(outTex, source);
    transition(list, source, kCopySrc, kCommon);
    transition(list, outTex, kCopyDest, kCommon);
}

void VfgDlssgBackend::retire_pair(const FgPairTicket& ticket, ID3D12Fence* consumeFence,
    uint64_t consumeValue) noexcept
{
    if (!impl_) return;
    auto& s = *impl_;
    if (!s.ticket || *s.ticket != ticket) return;
    s.consumeFence = consumeFence;
    s.consumeValue = consumeValue;
    s.retired = true;
    s.bankReserved = false;
}

bool VfgDlssgBackend::retired_work_complete(const FgPairTicket& ticket)
{
    if (!impl_) return true;
    return !ticket.lastSubmittedSub || (impl_->pair_complete(ticket) && impl_->consumer_complete());
}

void VfgDlssgBackend::synchronize()
{
    if (impl_) impl_->drain();
}

} // namespace nr::fg::vfg
