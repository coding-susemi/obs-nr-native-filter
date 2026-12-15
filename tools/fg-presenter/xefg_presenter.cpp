// SPDX-License-Identifier: GPL-3.0-only
#include "xefg_presenter.h"
#include "vfg_trace.h"
#include "xefg_ext_pace.h"
#include "xefg_ext_unlock.h"
#include "xefg_ext_write.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace nr::fg::vfg {
namespace {
constexpr float pi = 3.14159265358979323846f;
constexpr uint32_t max_guide_extent = 8192;

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return barrier;
}

void copy_texture(ID3D12GraphicsCommandList* cmd, ID3D12Resource* source, ID3D12Resource* destination)
{
    D3D12_RESOURCE_BARRIER barriers[]{
        transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
        transition(destination, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)};
    cmd->ResourceBarrier(2, barriers);
    cmd->CopyResource(destination, source);
    for (auto& barrier : barriers)
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    cmd->ResourceBarrier(2, barriers);
}

struct EventHandle {
    HANDLE value{};
    ~EventHandle() { if (value) CloseHandle(value); }
};

bool finite(float value) noexcept
{
    return std::isfinite(value);
}

float sanitized_scale(float value) noexcept
{
    return finite(value) && value != 0.0f ? value : 1.0f;
}

[[nodiscard]] bool succeeded(xefg_swapchain_result_t result) noexcept
{
    return result >= XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

// ---- pacing ---------------------------------------------------------------
// QPC is the monotonic clock the engine measures bursts against. The wall-clock
// fallback only runs when the provider's own scheduler is refused; the engine
// bounds its target to one real frame, so the wait cannot outlive the frame it
// is pacing.
struct QpcClock {
    static int64_t now(void*) noexcept
    {
        LARGE_INTEGER value{};
        QueryPerformanceCounter(&value);
        return value.QuadPart;
    }
    static void wait(void*, int64_t target) noexcept
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        const int64_t ticks = frequency.QuadPart ? frequency.QuadPart : 1;
        for (;;) {
            LARGE_INTEGER value{};
            QueryPerformanceCounter(&value);
            const int64_t remaining = target - value.QuadPart;
            if (remaining <= 0) return;
            const int64_t ms = remaining * 1000 / ticks;
            Sleep(ms > 1000 ? static_cast<DWORD>(std::min<int64_t>(ms / 1000, 4)) : 0);
        }
    }
    static PaceClock clock() noexcept
    {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return {nullptr, now, wait, frequency.QuadPart};
    }
};

// The engine's own five-second accounting line, never a per-present record.
void pace_report(void* user, std::string_view line)
{
    auto* log = static_cast<FILE*>(user);
    if (!log || line.empty()) return;
    std::fprintf(log, "event=xefg_pace %.*s\n", static_cast<int>(line.size()), line.data());
}

// The 16 bytes hook_thunk writes: FF 25, a zero disp32, an absolute detour
// target and int3 padding. Restoring compares these bytes before it writes the
// original E9 thunk back, so every padding byte must match hook_thunk exactly.
Bytes detour_thunk(void* detour)
{
    Bytes bytes(16, 0xcc);
    bytes[0] = 0xff;
    bytes[1] = 0x25;
    for (size_t index = 2; index != 6; ++index) bytes[index] = 0;
    std::memcpy(bytes.data() + 6, &detour, sizeof detour);
    return bytes;
}

bool restore_thunk(void* slot, void* detour, const ThunkBytes& expected)
{
    Transaction tx;
    if (!tx.stage(slot, detour_thunk(detour), Bytes(expected.begin(), expected.end()))) return false;
    return tx.commit();
}

// One session's pacing state. The engine is emplaced only after all three thunks
// are written, and destroyed after every thunk is restored.
struct PaceState {
    void* base{};
    PaceNative native{};
    std::optional<PaceEngine> engine;
    bool installed{};
    std::string_view reason{"not_attempted"};
};

// Installs the three fg78 thunks while the provider is quiescent and binds the
// engine to the image base. On any refusal every thunk written so far is
// restored and the failing reason is returned; nothing is left half-hooked.
std::string_view install_pacing(PaceState& state, HMODULE module, FILE* log, int64_t displayTickNs)
{
    void* base = module;
#ifdef NR_FG_TEST_MOCK_XESS
    // The ext fixture maps a synthetic provider image whose reference RVAs hold
    // real E9 thunks, so this install path runs unmodified against it.
    if (const auto image = reinterpret_cast<void* (*)()>(
            GetProcAddress(module, "xefgMockPaceImage"))) {
        if (void* synthetic = image()) base = synthetic;
    }
#endif
    if (!base) return "invalid_argument";
    state.base = base;
    const auto slot = [base](const PaceThunk& thunk) {
        return static_cast<uint8_t*>(base) + thunk.rva;
    };
    void* nativePresent{};
    void* nativeSchedule{};
    void* nativeTimestamp{};
    auto* presentDetour = reinterpret_cast<void*>(&PaceDetours::present);
    auto* scheduleDetour = reinterpret_cast<void*>(&PaceDetours::schedule);
    auto* timestampDetour = reinterpret_cast<void*>(&PaceDetours::timestamp);
    auto result = hook_thunk(base, pace_present.rva, pace_present.expected, presentDetour, &nativePresent);
    if (result != "ok") return result;
    result = hook_thunk(base, pace_schedule.rva, pace_schedule.expected, scheduleDetour, &nativeSchedule);
    if (result != "ok") {
        restore_thunk(slot(pace_present), presentDetour, pace_present.expected);
        return result;
    }
    result = hook_thunk(base, pace_timestamp.rva, pace_timestamp.expected, timestampDetour, &nativeTimestamp);
    if (result != "ok") {
        restore_thunk(slot(pace_schedule), scheduleDetour, pace_schedule.expected);
        restore_thunk(slot(pace_present), presentDetour, pace_present.expected);
        return result;
    }
    state.native.present = reinterpret_cast<PacePresentFn>(nativePresent);
    state.native.schedule = reinterpret_cast<PaceSchedFn>(nativeSchedule);
    state.native.timestamp = reinterpret_cast<PaceTimestampFn>(nativeTimestamp);
    state.native.snapshot = reinterpret_cast<PaceSnapshotFn>(
        static_cast<uint8_t*>(base) + pace_ring_snapshot_rva);
    state.engine.emplace(QpcClock::clock(), state.native, pace_report, log);
    state.engine->set_display_tick(displayTickNs);
    if (!PaceDetours::bind(base, *state.engine)) {
        restore_thunk(slot(pace_timestamp), timestampDetour, pace_timestamp.expected);
        restore_thunk(slot(pace_schedule), scheduleDetour, pace_schedule.expected);
        restore_thunk(slot(pace_present), presentDetour, pace_present.expected);
        state.engine.reset();
        return "bind_refused";
    }
    state.installed = true;
    return "ok";
}

// Restores every thunk, unbinds the table and destroys the engine. A non-zero
// return is the number of thunks that could not be restored; close() reports it
// because a stale detour must never disappear silently.
unsigned uninstall_pacing(PaceState& state) noexcept
{
    unsigned failed = 0;
    if (!state.base) return 0;
    const auto slot = [&state](const PaceThunk& thunk) {
        return static_cast<uint8_t*>(state.base) + thunk.rva;
    };
    if (state.installed) {
        if (!restore_thunk(slot(pace_timestamp), reinterpret_cast<void*>(&PaceDetours::timestamp),
                pace_timestamp.expected))
            ++failed;
        if (!restore_thunk(slot(pace_schedule), reinterpret_cast<void*>(&PaceDetours::schedule),
                pace_schedule.expected))
            ++failed;
        if (!restore_thunk(slot(pace_present), reinterpret_cast<void*>(&PaceDetours::present),
                pace_present.expected))
            ++failed;
        if (state.engine) PaceDetours::unbind(*state.engine);
        state.installed = false;
    }
    state.engine.reset();
    state.base = nullptr;
    return failed;
}
} // namespace

xefg_swapchain_frame_constant_data_t xefg_frame_constants(const XeFgFrameInput& input) noexcept
{
    xefg_swapchain_frame_constant_data_t constants{};
    for (unsigned i = 0; i < 16; ++i) constants.viewMatrix[i] = i % 5 == 0 ? 1.0f : 0.0f;
    const float aspect = input.height ? static_cast<float>(input.width) / static_cast<float>(input.height) : 1.0f;
    const float f = 1.0f / std::tan(60.0f * pi / 360.0f);
    constexpr float nearZ = 0.1f, farZ = 1000.0f;
    const float projection[16]{
        f / aspect, 0.0f, 0.0f, 0.0f,
        0.0f, f, 0.0f, 0.0f,
        0.0f, 0.0f, farZ / (nearZ - farZ), -1.0f,
        0.0f, 0.0f, nearZ * farZ / (nearZ - farZ), 0.0f};
    std::memcpy(constants.projectionMatrix, projection, sizeof(projection));
    constants.jitterOffsetX = 0.0f;
    constants.jitterOffsetY = 0.0f;
    constants.motionVectorScaleX = input.mvScaleX;
    constants.motionVectorScaleY = input.mvScaleY;
    constants.resetHistory = input.shotCut || input.discontinuity || input.flowReset ? 1u : 0u;
    constants.frameRenderTime = std::clamp(input.frameRenderTimeMs, 0.0f, 100.0f);
    return constants;
}

void XeFgGuides::reset() noexcept
{
    // The caller must have drained the queue (or be tearing the generation down);
    // releasing upload/graphics resources while XeFG still reads them is the one
    // lifetime rule this ring cannot enforce on its own.
    depth_.Reset();
    zeroMotion_.Reset();
    motion_[0].Reset();
    motion_[1].Reset();
    depthUpload_.Reset();
    zeroUpload_.Reset();
    width_ = height_ = 0;
    slot_ = 0;
    filled_ = false;
}

ID3D12Resource* XeFgGuides::take_motion_slot() noexcept
{
    auto* result = motion_[slot_].Get();
    slot_ = (slot_ + 1) % 2;
    return result;
}

bool XeFgGuides::ensure(Gpu& gpu, uint32_t width, uint32_t height)
{
    if (!width || !height || width > max_guide_extent || height > max_guide_extent) return false;
    if (depth_ && width_ == width && height_ == height && filled_) return true;
    if (!depth_ || width_ != width || height_ != height) {
        reset();
        ID3D12Device* device = gpu.d3d_device();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = width;
        desc.Height = height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R32_FLOAT;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth_))))
            return false;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&zeroMotion_))))
            return false;
        for (auto& motion : motion_)
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&motion))))
                return false;

        UINT64 depthBytes{};
        UINT64 motionBytes{};
        const auto depthDesc = depth_->GetDesc();
        const auto motionDesc = zeroMotion_->GetDesc();
        device->GetCopyableFootprints(&depthDesc, 0, 1, 0, &depthFp_, nullptr, nullptr, &depthBytes);
        device->GetCopyableFootprints(&motionDesc, 0, 1, 0, &motionFp_, nullptr, nullptr, &motionBytes);
        D3D12_HEAP_PROPERTIES upload{};
        upload.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        buffer.Width = depthBytes;
        if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&depthUpload_))))
            return false;
        buffer.Width = motionBytes;
        if (FAILED(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&zeroUpload_))))
            return false;
        void* mapped{};
        const D3D12_RANGE noRead{0, 0};
        if (FAILED(depthUpload_->Map(0, &noRead, &mapped))) return false;
        for (uint32_t y = 0; y < height; ++y) {
            auto* row = reinterpret_cast<float*>(static_cast<uint8_t*>(mapped) +
                size_t{y} * depthFp_.Footprint.RowPitch);
            for (uint32_t x = 0; x < width; ++x) row[x] = 1.0f;
        }
        depthUpload_->Unmap(0, nullptr);
        if (FAILED(zeroUpload_->Map(0, &noRead, &mapped))) return false;
        std::memset(mapped, 0, static_cast<size_t>(motionBytes));
        zeroUpload_->Unmap(0, nullptr);
        width_ = width;
        height_ = height;
        filled_ = false;
    }
    auto* depth = depth_.Get();
    auto* zero = zeroMotion_.Get();
    auto* first = motion_[0].Get();
    auto* second = motion_[1].Get();
    auto& depthFp = depthFp_;
    auto& motionFp = motionFp_;
    const auto fence = gpu.record_draw([&](ID3D12GraphicsCommandList* cmd) {
        const auto copy = [&](ID3D12Resource* target, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
                              ID3D12Resource* upload) {
            auto barrier = transition(target, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            cmd->ResourceBarrier(1, &barrier);
            D3D12_TEXTURE_COPY_LOCATION destination{target, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
            D3D12_TEXTURE_COPY_LOCATION source{upload, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fp};
            cmd->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
            cmd->ResourceBarrier(1, &barrier);
        };
        copy(depth, depthFp, depthUpload_.Get());
        copy(zero, motionFp, zeroUpload_.Get());
        copy(first, motionFp, zeroUpload_.Get());
        copy(second, motionFp, zeroUpload_.Get());
    });
    if (!fence) return false;
    filled_ = true;
    return true;
}

#ifdef NR_FG_TEST_MOCK_XESS
bool XeFgGuides::verify_neutral(ID3D12Device* device, ID3D12CommandQueue* queue, DWORD timeoutMs) const
{
    if (!device || !queue || !depth_ || !width_ || !height_) return false;
    const auto desc = depth_->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 bytes{};
    device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES readHeap{};
    readHeap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(device->CreateCommittedResource(&readHeap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback))))
        return false;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            IID_PPV_ARGS(&list))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
        return false;
    auto barrier = transition(depth_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION destination{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, footprint};
    D3D12_TEXTURE_COPY_LOCATION source{depth_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
    list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
    if (FAILED(list->Close())) return false;
    ID3D12CommandList* lists[]{list.Get()};
    queue->ExecuteCommandLists(1, lists);
    if (FAILED(queue->Signal(fence.Get(), 1))) return false;
    EventHandle event;
    event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event.value || FAILED(fence->SetEventOnCompletion(1, event.value))) return false;
    if (WaitForSingleObject(event.value, timeoutMs) != WAIT_OBJECT_0 || fence->GetCompletedValue() != 1)
        return false;
    void* mapped{};
    const D3D12_RANGE readRange{0, static_cast<SIZE_T>(bytes)};
    if (FAILED(readback->Map(0, &readRange, &mapped))) return false;
    bool neutral = true;
    for (uint32_t y = 0; y < height_ && neutral; ++y) {
        const auto* row = static_cast<const uint8_t*>(mapped) +
            size_t{y} * footprint.Footprint.RowPitch;
        for (uint32_t x = 0; x < width_; ++x) {
            float value = 0.0f;
            std::memcpy(&value, row + size_t{x} * sizeof(float), sizeof(value));
            if (value != 1.0f) { neutral = false; break; }
        }
    }
    const D3D12_RANGE noWrite{0, 0};
    readback->Unmap(0, &noWrite);
    return neutral;
}
#endif

struct XeFgPresenter::Impl {
    Gpu& gpu;
    Session& session;
    FILE* log;
    TraceSink* trace;
    std::unique_ptr<XeFgRuntime> runtime;
    xefg_swapchain_handle_t swapchain{};
    xell_context_handle_t xell{};
    ComPtr<IDXGISwapChain3> proxy;
    XeFgGuides guides;
    // One unlock transaction per provider session. It stays installed for the
    // lifetime of the swapchain and is rolled back in close() before the module
    // is released.
    UnlockSession unlock;
    uint32_t presentId{};
    uint64_t pairId{};
    uint64_t presents{};
    uint64_t lastPresentNs{};
    uint64_t summaryStartNs{}, summaryFrames{}, summaryResets{}, summaryDiscontinuities{},
        summaryShared{}, summaryObservedChanges{};
    xefg_swapchain_present_status_t lastPresent{};
    xefg_swapchain_result_t lastStatus{};
    uint32_t lastFrames{}, lastEnabled{};
    uint32_t requested{}, ceiling{}, configured{}, reportedMax{};
    LONG lastObserved{};
    // Last live request already acted on. A refused count is not retried on
    // every present; only a newly published request is processed.
    LONG lastRequest{};
    bool statusLogged{}, sleepFailureLogged{}, faulted{}, closed{}, initialized{}, latencyReduction{};
    bool forcedNotice{};
    bool stockRecovery{}, recoveryReported{};
    // Pacing hooks exist exactly while a session runs more than two outputs.
    // paced is the session's own fact; stockFallback marks the in-open relaunch
    // that capped it at two when the hooks could not be installed.
    PaceState pace;
    bool paced{}, stockFallback{};
    double extElapsedMs{};

    [[nodiscard]] bool summarize() const noexcept
    {
        return !trace || !trace->enabled || trace->limitBytes > 0;
    }

    template<class... Fields>
    void detail(const char* format, Fields... fields)
    {
        if (!trace || !trace->enabled ||
            (trace->limitBytes > 0 && trace->writtenBytes >= trace->limitBytes)) return;
        char line[384];
        const int n = std::snprintf(line, sizeof(line), format, fields...);
        if (n > 0 && static_cast<size_t>(n) < sizeof(line)) trace->send(line, n);
    }

    void report_frames(uint64_t now, bool final = false)
    {
        if (!log || !summaryFrames || (!final && now - summaryStartNs < 5'000'000'000ULL)) return;
        const auto n = [](uint64_t value) { return static_cast<unsigned long long>(value); };
        fprintf(log,
            "event=xefg_frame_summary window_ms=%llu frames=%llu resets=%llu discontinuities=%llu "
            "shared_mv=%llu observed_changes=%llu requested=%u configured=%u observed=%ld result=%d enabled=%u\n",
            n((now - summaryStartNs) / 1'000'000), n(summaryFrames), n(summaryResets),
            n(summaryDiscontinuities), n(summaryShared), n(summaryObservedChanges),
            requested, configured, lastObserved, static_cast<int>(lastStatus), lastEnabled);
        summaryStartNs = now;
        summaryFrames = summaryResets = summaryDiscontinuities = summaryShared = summaryObservedChanges = 0;
    }
};

XeFgPresenter::XeFgPresenter(Gpu& gpu, Session& session, FILE* log, TraceSink* trace)
    : impl_(new Impl{gpu, session, log, trace})
{}

XeFgPresenter::~XeFgPresenter() { (void)close(); }

unsigned XeFgPresenter::version_tag() const noexcept
{
    if (!impl_->runtime) return 0;
    const auto version = impl_->runtime->swapchain_version();
    return (static_cast<unsigned>(version.major) << 16) | (static_cast<unsigned>(version.minor) << 8) |
        version.patch;
}

bool XeFgPresenter::faulted() const noexcept { return impl_->faulted; }

bool XeFgPresenter::open(std::unique_ptr<XeFgRuntime>&& runtime)
{
    auto& s = *impl_;
    if (s.initialized || !runtime || !runtime->loaded()) return false;
    s.runtime = std::move(runtime);
    auto& a = s.runtime->api();
    auto fail = [&](const char* stage, long long result) {
        if (s.log) fprintf(s.log, "event=xefg_init_failed stage=%s result=%lld\n", stage, result);
        (void)close();
        return false;
    };
    auto xellResult = a.xell_create(s.gpu.d3d_device(), &s.xell);
    if (xellResult != XELL_RESULT_SUCCESS) return fail("xell_create", xellResult);
    // XeSS-FG 3.0.2's 2x path on the tested drivers requires XeLL sleep-on AND
    // the latency-reduction link: sleep-off+link returns -15 from SetEnabled,
    // and sleep-on without the link fails init with -15. XeFg therefore forces
    // XeLL sleep for every UI low-latency value; the UI toggle cannot disable
    // 2x silently, and the forced state is exposed in telemetry.
    xell_sleep_params_t sleep{};
    sleep.bLowLatencyMode = 1;
    if (!InterlockedCompareExchange(&s.session.lowLatency, 0, 0) && s.log) {
        s.forcedNotice = true;
        fprintf(s.log, "event=xefg_low_latency_forced session=0\n");
    }
    xellResult = a.xell_set_sleep_mode(s.xell, &sleep);
    if (xellResult != XELL_RESULT_SUCCESS) return fail("xell_set_sleep_mode", xellResult);
    // The request is the live shared-memory value. Zero is the controller's
    // stock-2x recovery marker: no count request and no setter, so a provider
    // whose setter already failed is never asked again.
    const LONG liveRequest = InterlockedCompareExchange(&s.session.xefgRequestMultiplier, 0, 0);
    s.lastRequest = liveRequest;
    s.stockRecovery = liveRequest == 0;
    s.requested = s.stockRecovery ? 2u
                                  : std::clamp<uint32_t>(static_cast<uint32_t>(liveRequest), 2u, 6u);
    s.configured = 2;
    s.ceiling = 1;
    const bool countExports = a.set_num_interpolated_frames != nullptr &&
        a.d3d12_get_initialization_parameters != nullptr;
    const uint32_t stabilityMask = static_cast<uint32_t>(
        InterlockedCompareExchange(&s.session.xefgStabilityMask, 0, 0));
    // The pacing switch owns every count above two. Without it the request is the
    // stock double: no unlock, no burst descriptor and no hooks. The sheet never
    // offers such a request, so this is the presenter's backstop.
    const bool pacingOff = !s.stockRecovery && s.requested > 2 &&
        (stabilityMask & xefg_mask_extra_pacing) == 0;
    const bool burstWanted = !s.stockRecovery && s.requested > 2 && !pacingOff;
    // The unlock is written into the mapped provider image before the context
    // exists, then confirmed against the provider's own report. A refused or
    // unchanged report rolls every site back before initialization.
    const bool unlockWanted = burstWanted && countExports &&
        (stabilityMask & xefg_mask_mfg_unlock) != 0;
    HMODULE fgModule = nullptr;
    if (const auto getVersion = a.get_version)
        (void)GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(getVersion), &fgModule);
    const auto extBegin = clock_ns();
    UnlockReport unlockReport{};
    if (unlockWanted && fgModule)
        unlockReport = xefg_ext::install(s.unlock, s.session.backend, fgModule, s.requested);
    auto result = a.d3d12_create_context(s.gpu.d3d_device(), &s.swapchain);
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("d3d12_create_context", result);
    xefg_swapchain_properties_t properties{};
    result = a.get_properties(s.swapchain, &properties);
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("get_properties", result);
    s.reportedMax = properties.maxSupportedInterpolations;
    if (!properties.maxSupportedInterpolations) return fail("max_supported_interpolations", 0);
    if (unlockReport.applied)
        unlockReport = s.unlock.confirm(properties.maxSupportedInterpolations, s.requested);
    // Init asks for the session ceiling, never the caller's count: the ceiling
    // is what allows a later in-place switch, and a 2x request keeps one
    // interpolation so the stock provider sees its documented configuration.
    if (countExports && unlockReport.applied)
        s.ceiling = std::min<uint32_t>(properties.maxSupportedInterpolations, xe_fg_session_ceiling);
    uint32_t interpolations = s.ceiling;
    result = a.set_latency_reduction(s.swapchain, s.xell);
    if (s.log) fprintf(s.log, "event=xefg_latency_reduction result=%d\n", static_cast<int>(result));
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("set_latency_reduction", result);
    // Size the proxy for the session ceiling, not the count selected right
    // now: a 4x session that later selects 6x must already own enough buffers
    // for the five-frame burst. A stock ceiling keeps the historical
    // three-buffer descriptor byte for byte, with no flag and no latency call.
    const uint32_t plannedConfigured =
        s.stockRecovery ? 2u : std::min<uint32_t>(s.requested, s.ceiling + 1);
    const uint32_t bufferCount = s.ceiling <= 1 ? 3u : std::min<uint32_t>(8u, s.ceiling + 1u + 3u);
    const UINT waitableFlag = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    bool waitableRequested = plannedConfigured > 2;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = s.session.width;
    desc.Height = s.session.height;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = bufferCount;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.Flags = waitableRequested ? waitableFlag : 0u;
    xefg_swapchain_d3d12_init_params_t params{};
    params.pApplicationSwapChain = nullptr;
    params.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_NONE;
    params.maxInterpolatedFrames = interpolations;
    params.creationNodeMask = params.visibleNodeMask = 1;
    params.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE;
    auto initFromDesc = [&] {
        return a.d3d12_init_from_desc(s.swapchain, s.gpu.window(), &desc, nullptr,
            s.gpu.drawQueue.Get(), s.gpu.dxgi_factory(), &params);
    };
    result = initFromDesc();
    uint32_t appliedBufferCount = bufferCount;
    bool waitableApplied = waitableRequested;
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS && waitableRequested) {
        // A provider that refuses the waitable flag still gets the burst depth;
        // only the queue-latency cap is dropped.
        if (s.log) fprintf(s.log,
            "event=xefg_desc_retry reason=flag_rejected buffers=%u result=%d\n",
            bufferCount, static_cast<int>(result));
        desc.Flags = 0u;
        waitableApplied = false;
        result = initFromDesc();
    }
    bool descFallback = false;
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS && appliedBufferCount > 3) {
        // Both extended descriptors were refused. The stock three-buffer
        // descriptor is the configuration the provider always accepts, so the
        // session continues as the stock-2x recovery instead of faulting; the
        // original request and the reason stay in the log.
        if (s.log) fprintf(s.log,
            "event=xefg_desc_fallback requested=%u ceiling=%u buffers=3 flag=none result=%d "
            "reason=descriptor_rejected route=stock_2x\n",
            s.requested, s.ceiling, static_cast<int>(result));
        if (unlockWanted && unlockReport.applied) {
            s.unlock.rollback();
            unlockReport.applied = false;
            unlockReport.sites = 0;
            unlockReport.reason = "descriptor_rejected";
        }
        descFallback = true;
        desc.BufferCount = appliedBufferCount = 3u;
        desc.Flags = 0u;
        waitableApplied = false;
        waitableRequested = false;
        params.maxInterpolatedFrames = 1;
        interpolations = 1;
        s.stockRecovery = true;
        s.requested = 2;
        s.ceiling = 1;
        result = initFromDesc();
    }
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("d3d12_init_from_swapchain_desc", result);
    result = a.d3d12_get_swapchain_ptr(s.swapchain, IID_PPV_ARGS(&s.proxy));
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("d3d12_get_swapchain_ptr", result);
    // Pacing is forced for every session that will actually present more than
    // two outputs, and only after the provider context exists. A refused install
    // is not fatal: the burst proxy is torn down and relaunched on the stock
    // three-buffer descriptor, so the first present runs at two outputs. The
    // request and the reason stay in the log.
    if (burstWanted && plannedConfigured > 2 && !s.stockRecovery) {
        int64_t displayTickNs = 0;
        {
            MONITORINFOEXW monitor{};
            monitor.cbSize = sizeof(monitor);
            DEVMODEW mode{};
            mode.dmSize = sizeof(mode);
            if (GetMonitorInfoW(MonitorFromWindow(s.gpu.window(), MONITOR_DEFAULTTONEAREST), &monitor) &&
                EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
                mode.dmDisplayFrequency > 1)
                displayTickNs = 1'000'000'000LL / mode.dmDisplayFrequency;
        }
        s.pace.reason = install_pacing(s.pace, fgModule, s.log, displayTickNs);
        s.paced = s.pace.installed;
        if (!s.paced) {
            if (s.log) fprintf(s.log,
                "event=xefg_pace_retry requested=%u detail=%s route=stock_2x\n",
                s.requested, s.pace.reason.data());
            s.stockFallback = true;
            if (unlockReport.applied) {
                s.unlock.rollback();
                unlockReport.applied = false;
                unlockReport.sites = 0;
                unlockReport.reason = "pacing_unavailable";
            }
            s.proxy.Reset();
            auto relaunched = s.swapchain ? a.destroy(s.swapchain) : XEFG_SWAPCHAIN_RESULT_SUCCESS;
            s.swapchain = nullptr;
            if (relaunched != XEFG_SWAPCHAIN_RESULT_SUCCESS)
                return fail("pace_retry_destroy", relaunched);
            relaunched = a.d3d12_create_context(s.gpu.d3d_device(), &s.swapchain);
            if (relaunched != XEFG_SWAPCHAIN_RESULT_SUCCESS)
                return fail("pace_retry_create_context", relaunched);
            relaunched = a.get_properties(s.swapchain, &properties);
            if (relaunched != XEFG_SWAPCHAIN_RESULT_SUCCESS)
                return fail("pace_retry_properties", relaunched);
            s.reportedMax = properties.maxSupportedInterpolations;
            relaunched = a.set_latency_reduction(s.swapchain, s.xell);
            if (relaunched != XEFG_SWAPCHAIN_RESULT_SUCCESS)
                return fail("pace_retry_latency_reduction", relaunched);
            desc.BufferCount = 3u;
            desc.Flags = 0u;
            params.maxInterpolatedFrames = 1;
            interpolations = 1;
            s.ceiling = 1;
            appliedBufferCount = 3u;
            waitableApplied = false;
            waitableRequested = false;
            result = initFromDesc();
            if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("pace_retry_init", result);
            result = a.d3d12_get_swapchain_ptr(s.swapchain, IID_PPV_ARGS(&s.proxy));
            if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) return fail("pace_retry_swapchain_ptr", result);
        }
    }
    // The waitable flag is what makes SetMaximumFrameLatency legal: without it
    // DXGI answers INVALID_CALL, so a stock or retried descriptor only records
    // that the cap was skipped. A failed cap is never fatal.
    uint32_t appliedLatency = 0;
    if (waitableApplied) {
        // A paced burst must not run ahead of the composition queue: with the
        // old buffer-count-minus-one cap the provider could queue a whole burst
        // and the display then spaced those frames on its own, quantized clock.
        // One frame in flight makes each generated present wait for the previous
        // display, so the paced cadence is the displayed cadence.
        const uint32_t latencyCap = s.paced ? 1u : appliedBufferCount - 1u;
        ComPtr<IDXGISwapChain2> chain2;
        HRESULT latencyResult = s.proxy.As(&chain2);
        if (SUCCEEDED(latencyResult))
            latencyResult = chain2->SetMaximumFrameLatency(latencyCap);
        if (SUCCEEDED(latencyResult)) {
            appliedLatency = latencyCap;
            if (s.log) fprintf(s.log,
                "event=xefg_latency latency=%u flag=waitable buffers=%u paced=%d\n", appliedLatency,
                appliedBufferCount, s.paced ? 1 : 0);
        } else if (s.log) {
            fprintf(s.log, "event=xefg_latency latency=failed flag=waitable hr=0x%08lX\n",
                static_cast<unsigned long>(latencyResult));
        }
    } else if (s.log) {
        fprintf(s.log, "event=xefg_latency latency=skipped flag=none reason=%s\n",
            descFallback ? "descriptor_rejected"
            : waitableRequested ? "flag_rejected"
            : s.stockFallback ? "pacing_unavailable"
            : "stock_2x");
    }
    s.latencyReduction = true;
    result = a.set_enabled(s.swapchain, 1);
    if (result != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
        if (result == XEFG_SWAPCHAIN_RESULT_ERROR_LATENCY_REDUCTION_UNSUPPORTED && s.log)
            fprintf(s.log, "event=xefg_set_enabled_refused reason=latency_reduction\n");
        return fail("set_enabled", result);
    }
    // Read back the ceiling the provider actually applied, then select the
    // measured count. Both count exports are optional: without them the session
    // keeps one interpolation and never calls the setter.
    const char* countSource = "absent";
    InterlockedExchange(&s.session.xefgRefusalCode, 0);
    if (countExports) {
        xefg_swapchain_d3d12_init_params_t applied{};
        if (a.d3d12_get_initialization_parameters(s.swapchain, &applied) ==
                XEFG_SWAPCHAIN_RESULT_SUCCESS && applied.maxInterpolatedFrames) {
            s.ceiling = std::clamp<uint32_t>(applied.maxInterpolatedFrames, 1u, xe_fg_session_ceiling);
            countSource = "getter";
        } else {
            countSource = "params";
        }
        s.configured = std::clamp<uint32_t>(s.requested, 2u, s.ceiling + 1);
        if (s.configured > 2) {
            const auto count = s.configured - 1;
            const auto selected = a.set_num_interpolated_frames(s.swapchain, count);
            if (selected != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                InterlockedExchange(&s.session.xefgRefusalCode, static_cast<LONG>(selected));
                const bool invalid = selected == XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
                if (s.log) fprintf(s.log,
                    "event=xefg_setter_refused requested=%u count=%u ceiling=%u configured=2 "
                    "result=%d reason=%s%s\n",
                    s.requested, count, s.ceiling, static_cast<int>(selected),
                    invalid ? "invalid_argument" : "provider_error",
                    invalid ? "" : " relaunch=stock_2x");
                if (invalid) {
                    s.configured = 2;
                } else {
                    // The provider disabled generation itself; only a new
                    // stock-2x session can present, so fail into that recovery.
                    s.faulted = true;
                    (void)close();
                    return false;
                }
            }
        }
    }
    InterlockedExchange(&s.session.xefgRequested, static_cast<LONG>(s.requested));
    InterlockedExchange(&s.session.xefgConfigured, static_cast<LONG>(s.configured));
    const char* countReason = "ok";
    if (s.stockRecovery) countReason = "stock_recovery";
    else if (s.stockFallback) countReason = "pacing_unavailable";
    else if (pacingOff) countReason = "pacing_off";
    else if (!countExports) countReason = "count_exports_absent";
    else if (s.requested > 2 && !unlockWanted) countReason = "unlock_off";
    else if (unlockWanted && !unlockReport.applied) countReason = unlockReport.reason;
    else if (s.configured < s.requested) countReason = "ceiling_exceeded";
    if (s.log) {
        fprintf(s.log,
            "event=xefg_count requested=%u ceiling=%u configured=%u reported_max=%u observed=%ld "
            "source=%s reason=%s recovery=%d\n",
            s.requested, s.ceiling, s.configured, s.reportedMax, s.lastObserved, countSource,
            countReason, s.stockRecovery ? 1 : 0);
        if (unlockWanted)
            fprintf(s.log, "event=xefg_unlock applied=%d family=%s sites=%u/%u reason=%s\n",
                unlockReport.applied ? 1 : 0, unlockReport.family, unlockReport.sites,
                xe_fg_session_ceiling, unlockReport.reason);
    }
    // One bounded summary of the two provider modules, emitted before the first
    // present. A reason is present exactly when a module declined; detail names
    // the refusal the module itself reported.
    s.extElapsedMs = static_cast<double>(clock_ns() - extBegin) / 1e6;
    if (s.log) {
        const char* extReason = nullptr;
        const char* extDetail = nullptr;
        if (s.stockFallback) {
            extReason = "pacing_unavailable";
            extDetail = s.pace.reason.data();
        } else if (!s.paced) {
            if (!burstWanted) extReason = "count_is_two";
            else extReason = unlockWanted && !unlockReport.applied ? unlockReport.reason : countReason;
            if (pacingOff) extReason = "pacing_off";
        }
        fprintf(s.log,
            "event=xefg_ext elapsed_ms=%.2f unlock=%d pace=%d family=%s sites=%u/%u "
            "requested=%u configured=%u reported_max=%u",
            s.extElapsedMs, unlockReport.applied ? 1 : 0, s.paced ? 1 : 0,
            unlockWanted ? unlockReport.family : "stock",
            unlockReport.applied ? unlockReport.sites : 0u, xe_fg_session_ceiling,
            s.requested, s.configured, s.reportedMax);
        if (extReason) fprintf(s.log, " reason=%s", extReason);
        if (extDetail) fprintf(s.log, " detail=%s", extDetail);
        fputc('\n', s.log);
    }
    if (a.set_scene_change_threshold) {
        const auto threshMilli = InterlockedCompareExchange(&s.session.xefgSceneThresholdMilli, 0, 0);
        const float thresh = threshMilli ? static_cast<float>(threshMilli) / 1000.0f : 0.7f;
        const auto threshResult = a.set_scene_change_threshold(s.swapchain, thresh);
        if (s.log) fprintf(s.log, "event=xefg_scene_threshold value=%.3f result=%d\n",
            thresh, static_cast<int>(threshResult));
    }
    const auto requestedUiMode = InterlockedCompareExchange(&s.session.xefgUiMode, 0, 0);
    if (requestedUiMode > 1 && s.log) {
        fprintf(s.log, "event=xefg_ui_mode requested=%ld applied=0 reason=ui_mode_none_policy\n",
            requestedUiMode);
    }
    s.initialized = true;
    if (s.log) {
        const auto version = s.runtime->swapchain_version();
        fprintf(s.log,
            "event=xefg_initialized version=%u.%u.%u max_interpolations=%u max_supported=%u ui_mode=%u "
            "render=%ux%u draws=%p latency_reduction=%d low_latency=1 forced=%d "
            "buffer_count=%u latency=%u flag=%s\n",
            version.major, version.minor, version.patch, interpolations,
            properties.maxSupportedInterpolations, static_cast<unsigned>(XEFG_SWAPCHAIN_UI_MODE_NONE),
            s.session.width, s.session.height, static_cast<void*>(s.proxy.Get()),
            s.latencyReduction ? 1 : 0, s.forcedNotice ? 1 : 0, appliedBufferCount, appliedLatency,
            waitableApplied ? "waitable" : "none");
    }
    return true;
}

bool XeFgPresenter::close() noexcept
{
    auto& s = *impl_;
    if (s.closed && !s.runtime && !s.swapchain && !s.xell) return true;
    if (s.summaryFrames) s.report_frames(clock_ns(), true);
    xefg_swapchain_result_t destroyed = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    xell_result_t xellDestroyed = XELL_RESULT_SUCCESS;
    // The detours go first: once the provider is destroyed nothing may enter a
    // detour whose engine is gone. The counters are the paced-frame evidence.
    const bool paced = s.pace.installed;
    const PaceCounters counters = s.pace.engine ? s.pace.engine->counters() : PaceCounters{};
    const unsigned unrestored = uninstall_pacing(s.pace);
    if (s.log && paced)
        fprintf(s.log,
            "event=xefg_pace_done frames=%llu scheduler_calls=%llu refused=%llu deadlines=%llu "
            "rebased=%llu clamped=%llu\n",
            static_cast<unsigned long long>(counters.calls),
            static_cast<unsigned long long>(counters.calls),
            static_cast<unsigned long long>(counters.refused),
            static_cast<unsigned long long>(counters.deadlines),
            static_cast<unsigned long long>(counters.rebased),
            static_cast<unsigned long long>(counters.clamped));
    if (s.log && unrestored)
        fprintf(s.log, "event=xefg_pace_restore_failed sites=%u\n", unrestored);
    s.proxy.Reset();
    if (s.swapchain && s.runtime) {
        destroyed = s.runtime->api().destroy(s.swapchain);
        s.swapchain = nullptr;
    }
    // The provider image outlives this generation: restore every staged byte
    // before the module is released, whichever way the session ended.
    s.unlock.rollback();
    if (s.xell && s.runtime) {
        xellDestroyed = s.runtime->api().xell_destroy(s.xell);
        s.xell = nullptr;
    }
    s.guides.reset();
    if (s.runtime) {
        s.runtime->close();
        s.runtime.reset();
    }
    s.initialized = false;
    s.closed = true;
    const bool ok = destroyed == XEFG_SWAPCHAIN_RESULT_SUCCESS && xellDestroyed == XELL_RESULT_SUCCESS;
    if (s.log) fprintf(s.log,
        "event=xefg_teardown destroy_result=%d xell_destroy_result=%d ok=%d presents=%llu\n",
        static_cast<int>(destroyed), static_cast<int>(xellDestroyed), ok ? 1 : 0,
        static_cast<unsigned long long>(s.presents));
    return ok;
}

std::optional<FgPairTicket> XeFgPresenter::submit_pair(const FgPairDesc& pair, unsigned prevIndex,
    unsigned currIndex)
{
    auto& s = *impl_;
    if (!s.initialized) return {};
    // No backend subframes: the next original Present is what makes XeFG emit
    // every generated frame the configured count asks for, so the pair only
    // carries the tick identity and the measured total.
    return FgPairTicket{++s.pairId, prevIndex, currIndex, pair.effectiveMultiplier, 0, 0};
}

bool XeFgPresenter::subframe_ready(const FgPairTicket&, uint32_t sub)
{
    // lastSubmittedSub == 0: the pair is retired by the original Present.
    return sub == 0;
}

void XeFgPresenter::resolve_subframe(ID3D12GraphicsCommandList*, const FgPairTicket&, ID3D12Resource*, uint32_t)
{}

bool XeFgPresenter::tag_resource(ID3D12GraphicsCommandList* cmd, uint32_t presentId,
    const XeFgTagRequest& tag)
{
    auto& s = *impl_;
    xefg_swapchain_d3d12_resource_data_t data{};
    data.type = tag.type;
    data.validity = tag.validity;
    data.resourceBase = {0, 0};
    data.resourceSize = {tag.width, tag.height};
    data.pResource = tag.resource;
    data.incomingState = tag.state;
    const auto result = s.runtime->api().d3d12_tag_resource(s.swapchain, cmd, presentId, &data);
    if (!succeeded(result) && s.log)
        fprintf(s.log, "event=xefg_tag_failed resource=%s present_id=%u result=%d\n",
            tag.name, presentId, static_cast<int>(result));
    return succeeded(result);
}

bool XeFgPresenter::drain_draw_queue(DWORD timeoutMs)
{
    auto& s = *impl_;
    ComPtr<ID3D12Fence> fence;
    EventHandle event;
    if (FAILED(s.gpu.d3d_device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
    event.value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event.value) return false;
    if (FAILED(s.gpu.drawQueue->Signal(fence.Get(), 1)) ||
        FAILED(fence->SetEventOnCompletion(1, event.value))) return false;
    if (WaitForSingleObject(event.value, timeoutMs) != WAIT_OBJECT_0 || fence->GetCompletedValue() != 1) {
        if (s.log) fprintf(s.log, "event=xefg_drain_timeout timeout_ms=%lu\n", timeoutMs);
        return false;
    }
    return true;
}

void XeFgPresenter::log_present_status(uint32_t presentId)
{
    auto& s = *impl_;
    xefg_swapchain_present_status_t status{};
    if (s.runtime->api().get_last_present_status(s.swapchain, &status) != XEFG_SWAPCHAIN_RESULT_SUCCESS)
        return;
    s.lastPresent = status;
    // Observed is what the provider reports it presented, never what the
    // request asked for. The sheet may only call a recovery complete once this
    // reaches the two stock frames.
    if (status.framesPresented) {
        const auto observed = std::clamp<uint32_t>(status.framesPresented, 1u, 6u);
        if (static_cast<LONG>(observed) != s.lastObserved) {
            s.lastObserved = static_cast<LONG>(observed);
            InterlockedExchange(&s.session.xefgObserved, static_cast<LONG>(observed));
            if (s.summarize()) ++s.summaryObservedChanges;
            s.detail(
                "event=xefg_observed observed=%u configured=%u requested=%u ceiling=%u present_id=%u\n",
                observed, s.configured, s.requested, s.ceiling, presentId);
            if (s.stockRecovery && observed == 2 && !s.recoveryReported) {
                s.recoveryReported = true;
                if (s.log) fprintf(s.log,
                    "event=xefg_recovery_observed observed=2 requested=2 configured=2 recovery=stock_2x\n");
            }
        }
    }
    if (s.statusLogged && status.frameGenResult == s.lastStatus && status.framesPresented == s.lastFrames &&
        status.isFrameGenEnabled == s.lastEnabled)
        return;
    s.statusLogged = true;
    s.lastStatus = status.frameGenResult;
    s.lastFrames = status.framesPresented;
    s.lastEnabled = status.isFrameGenEnabled;
    s.detail(
        "event=xefg_present_status present_id=%u frames=%u result=%d enabled=%u\n", presentId,
        status.framesPresented, static_cast<int>(status.frameGenResult), status.isFrameGenEnabled);
}

XeFgPresentStatus XeFgPresenter::last_present_status() const noexcept
{
    const auto& s = *impl_;
    if (!s.statusLogged) return {};
    return {s.lastPresent.framesPresented, static_cast<int32_t>(s.lastPresent.frameGenResult),
        s.lastPresent.isFrameGenEnabled, true};
}

uint32_t XeFgPresenter::last_presented_count() const noexcept
{
    const auto& s = *impl_;
    return s.statusLogged && s.lastPresent.framesPresented >= 1 ? s.lastPresent.framesPresented : 1u;
}

std::optional<UINT> XeFgPresenter::present_original(const FgOriginalDesc& original)
{
    auto& s = *impl_;
    if (!s.initialized || !s.proxy || !s.swapchain) return std::nullopt;
    // A live request may arrive after open. The initialized ceiling is the hard
    // limit: only a session that can reach more than three outputs changes count
    // in place; a stock 2x ceiling asks its caller to reopen instead of silently
    // ignoring the request.
    if (const LONG liveRequest = InterlockedCompareExchange(&s.session.xefgRequestMultiplier, 0, 0);
        liveRequest > 0 && liveRequest != s.lastRequest) {
        s.lastRequest = liveRequest;
        const auto wanted = std::clamp<uint32_t>(static_cast<uint32_t>(liveRequest), 2u, 6u);
        s.requested = wanted;
        InterlockedExchange(&s.session.xefgRequested, static_cast<LONG>(wanted));
        const auto& api = s.runtime->api();
        if (!api.set_num_interpolated_frames || !api.d3d12_get_initialization_parameters) {
            if (s.log) fprintf(s.log,
                "event=xefg_count_reopen_required requested=%u ceiling=%u configured=%u "
                "reason=count_exports_absent\n",
                wanted, s.ceiling, s.configured);
        } else if (wanted <= 2 && s.paced) {
            // Hooks belong to the session, not to the count: dropping to the
            // stock double would leave the detours live at 2x, so the presenter
            // reopens instead of toggling them.
            if (s.log) fprintf(s.log,
                "event=xefg_count_reopen_required requested=%u ceiling=%u configured=%u "
                "reason=pacing_boundary\n",
                wanted, s.ceiling, s.configured);
        } else if (s.ceiling > 2) {
            const auto count = wanted - 1;
            const auto selected = api.set_num_interpolated_frames(s.swapchain, count);
            if (selected == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                s.configured = wanted;
                InterlockedExchange(&s.session.xefgConfigured, static_cast<LONG>(s.configured));
                InterlockedExchange(&s.session.xefgRefusalCode, 0);
                if (s.log) fprintf(s.log,
                    "event=xefg_count requested=%u ceiling=%u configured=%u reported_max=%u observed=%ld "
                    "source=setter reason=ok recovery=0\n",
                    s.requested, s.ceiling, s.configured, s.reportedMax, s.lastObserved);
            } else if (selected == XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT) {
                // The provider refused the count (above its recorded ceiling):
                // keep the previous count and report the refusal, not a fault.
                InterlockedExchange(&s.session.xefgRefusalCode, static_cast<LONG>(selected));
                if (s.log) fprintf(s.log,
                    "event=xefg_setter_refused requested=%u count=%u ceiling=%u configured=%u "
                    "result=%d reason=invalid_argument\n",
                    wanted, count, s.ceiling, s.configured, static_cast<int>(selected));
            } else {
                InterlockedExchange(&s.session.xefgRefusalCode, static_cast<LONG>(selected));
                if (s.log) fprintf(s.log,
                    "event=xefg_setter_refused requested=%u count=%u ceiling=%u configured=%u "
                    "result=%d reason=provider_error relaunch=stock_2x\n",
                    wanted, count, s.ceiling, s.configured, static_cast<int>(selected));
                s.faulted = true;
                throw ipc::Error(ipc::Status::ProtocolError, E_FAIL, "XeFG count setter failed");
            }
        } else if (s.log) {
            fprintf(s.log,
                "event=xefg_count_reopen_required requested=%u ceiling=%u configured=%u "
                "reason=stock_ceiling\n",
                wanted, s.ceiling, s.configured);
        }
    }
    const auto& flow = original.flow;
    // A repeat re-presents the anchor's pixels: it is a hold, not a motion
    // pair. It always tags the neutral guide so the provider duplicates the
    // image instead of interpolating motion that no longer applies.
    const bool shared = !original.repeat && flow.owner == ipc::FlowOwner::NrOwned &&
        flow.provenance == ipc::FlowProvenance::Valid && flow.motion && flow.guideWidth && flow.guideHeight;
    const uint32_t guideWidth = shared ? flow.guideWidth : s.session.width;
    const uint32_t guideHeight = shared ? flow.guideHeight : s.session.height;
    if (s.guides.width() && (s.guides.width() != guideWidth || s.guides.height() != guideHeight) &&
        !drain_draw_queue(2000))
        throw ipc::Error(ipc::Status::ProtocolError, E_FAIL, "XeFG guide extent drain");
    if (!s.guides.ensure(s.gpu, guideWidth, guideHeight)) return std::nullopt;
    auto* depth = s.guides.depth();
    auto* motion = s.guides.take_motion_slot();
    auto* zero = s.guides.zero_motion();
    if (!depth || !motion || !zero) return std::nullopt;
    const auto now = clock_ns();
    const float renderTimeMs = s.lastPresentNs && now > s.lastPresentNs
        ? static_cast<float>(static_cast<double>(now - s.lastPresentNs) / 1e6) : 0.0f;
    s.lastPresentNs = now;
    // A repeat must never reset history. Real usage showed every held/menu
    // present arriving with resetHistory=1, so the provider answered
    // RESULT_WARNING_TOO_FEW_FRAMES with one frame (observed=1, result=3) and
    // blocked Present for the whole burst: the 1x/15 fps menu stall. A hold
    // that keeps its history generates the configured count of identical
    // frames, and the first real frame after the hold still resets exactly
    // once through its own discontinuity.
    const bool repeated = original.repeat;
    const XeFgFrameInput input{original.shotCut || flow.shotCut,
        original.discontinuity, repeated ? false : flow.reset || !shared,
        sanitized_scale(flow.mvScaleX), sanitized_scale(flow.mvScaleY), renderTimeMs,
        s.session.width, s.session.height};
    const auto constants = xefg_frame_constants(input);
    const bool reset = constants.resetHistory != 0;
    uint32_t presentId = ++s.presentId;
    if (!presentId) presentId = s.presentId = 1;
    ComPtr<ID3D12Resource> backbuffer;
    if (FAILED(s.proxy->GetBuffer(s.proxy->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&backbuffer)))) {
        if (s.log) fprintf(s.log, "event=xefg_get_buffer_failed present_id=%u\n", presentId);
        s.faulted = true;
        throw ipc::Error(ipc::Status::ProtocolError, E_FAIL, "XeFG proxy backbuffer");
    }
    const char* failedCall{};
    xefg_swapchain_result_t failedResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    auto* runtime = s.runtime.get();
    const bool presentShared = shared;
    const auto fence = s.gpu.record_draw([&](ID3D12GraphicsCommandList* cmd) {
        if (presentShared) copy_texture(cmd, flow.motion, motion);
        else copy_texture(cmd, zero, motion);
        if (!tag_resource(cmd, presentId, {depth, XEFG_SWAPCHAIN_RES_DEPTH,
                XEFG_SWAPCHAIN_RV_ONLY_NOW, D3D12_RESOURCE_STATE_COMMON, guideWidth, guideHeight,
                "depth"})) {
            failedCall = "TagFrameResourceDepth";
        }
        if (!tag_resource(cmd, presentId, {motion, XEFG_SWAPCHAIN_RES_MOTION_VECTOR,
                XEFG_SWAPCHAIN_RV_ONLY_NOW, D3D12_RESOURCE_STATE_COMMON, guideWidth, guideHeight,
                "motion"})) {
            failedCall = "TagFrameResourceMotion";
        }
        if (!tag_resource(cmd, presentId, {backbuffer.Get(), XEFG_SWAPCHAIN_RES_BACKBUFFER,
                XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT, D3D12_RESOURCE_STATE_PRESENT, s.session.width,
                s.session.height, "backbuffer"})) {
            failedCall = "TagFrameResourceBackbuffer";
        }
        const auto constantsResult = runtime->api().tag_frame_constants(s.swapchain, presentId, &constants);
        if (!succeeded(constantsResult) && !failedCall) {
            failedCall = "TagFrameConstants";
            failedResult = constantsResult;
        }
        const auto idResult = runtime->api().set_present_id(s.swapchain, presentId);
        if (!succeeded(idResult) && !failedCall) {
            failedCall = "SetPresentId";
            failedResult = idResult;
        }
        s.gpu.record_present_copy(cmd, {original.color, backbuffer.Get(), -1, 50, false});
    });
    if (!fence) return std::nullopt;
    s.gpu.mark_inputs_read(original.index, original.index, fence);
    if (failedCall) {
        s.faulted = true;
        if (s.log) fprintf(s.log, "event=xefg_call_failed call=%s present_id=%u result=%d\n",
            failedCall, presentId, static_cast<int>(failedResult));
        throw ipc::Error(ipc::Status::ProtocolError, E_FAIL, failedCall);
    }
    auto& a = s.runtime->api();
    // XeFgPresenter::open forces XeLL sleep on because the official 2x path
    // requires it on the tested drivers. A live UI toggle to off must not turn
    // sleep off and silently lose frame generation, so keep it on and expose
    // the forced state once.
    if (!s.forcedNotice && !InterlockedCompareExchange(&s.session.lowLatency, 0, 0)) {
        s.forcedNotice = true;
        if (s.log) fprintf(s.log, "event=xefg_low_latency_forced session=0\n");
    }
    if (s.latencyReduction) {
        const auto result = a.xell_sleep(s.xell, presentId);
        if (result != XELL_RESULT_SUCCESS && !s.sleepFailureLogged && s.log) {
            s.sleepFailureLogged = true;
            fprintf(s.log, "event=xefg_sleep_failed result=%d\n", static_cast<int>(result));
        }
    }
    (void)a.xell_add_marker(s.xell, presentId, XELL_SIMULATION_START);
    (void)a.xell_add_marker(s.xell, presentId, XELL_SIMULATION_END);
    (void)a.xell_add_marker(s.xell, presentId, XELL_RENDERSUBMIT_START);
    (void)a.xell_add_marker(s.xell, presentId, XELL_RENDERSUBMIT_END);
    (void)a.xell_add_marker(s.xell, presentId, XELL_PRESENT_START);
    const HRESULT present = s.proxy->Present(0, 0);
    (void)a.xell_add_marker(s.xell, presentId, XELL_PRESENT_END);
    if (FAILED(present)) {
        s.faulted = true;
        if (s.log) fprintf(s.log, "event=xefg_present_failed present_id=%u hr=0x%08lX\n", presentId,
            static_cast<unsigned long>(present));
        throw ipc::Error(ipc::Status::ProtocolError, present, "XeFG proxy Present");
    }
    ++s.presents;
    s.detail(
        "event=xefg_frame present_id=%u reset=%d shot_cut=%d discontinuity=%d repeat=%d shared_mv=%d "
        "guide=%ux%u mv_scale=%.4f,%.4f render=%ux%u fence=%llu\n",
        presentId, reset ? 1 : 0, original.shotCut || flow.shotCut ? 1 : 0, original.discontinuity ? 1 : 0,
        original.repeat ? 1 : 0, shared ? 1 : 0, guideWidth, guideHeight,
        input.mvScaleX, input.mvScaleY, s.session.width, s.session.height,
        static_cast<unsigned long long>(fence));
    log_present_status(presentId);
    if (s.summarize()) {
        if (!s.summaryStartNs) s.summaryStartNs = now;
        ++s.summaryFrames;
        s.summaryResets += reset;
        s.summaryDiscontinuities += original.discontinuity;
        s.summaryShared += shared;
        s.report_frames(now);
    }
    UINT count{};
    (void)s.proxy->GetLastPresentCount(&count);
    return count ? count : static_cast<UINT>(s.presents);
}
} // namespace nr::fg::vfg
