// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "native_vfg.h"
#include "vfg_ampere_compat.h"
#include "vfg_flow_scale_patch.h"
#include "vfg_pair_layout.h"
#include <atomic>
#include <array>
#include <chrono>
#include <cstring>
#include <future>
#include <vector>

namespace nr::fg::vfg {
inline constexpr uint32_t max_fractional_multiplier = 8;

using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUstream = void*;
using CUevent = void*;
using CUexternalMemory = void*;
using CUexternalSemaphore = void*;
using CUdeviceptr = unsigned long long;

inline constexpr CUresult CUDA_SUCCESS = 0;
inline constexpr CUresult CUDA_ERROR_NOT_READY = 600;
inline constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75;
inline constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR = 76;
inline constexpr unsigned int CU_STREAM_NON_BLOCKING = 1;
inline constexpr int CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE = 5;
inline constexpr unsigned int CU_EXTERNAL_MEMORY_DEDICATED = 1;
inline constexpr int CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE = 4;

struct CUDA_EXTERNAL_MEMORY_HANDLE_DESC {
    int type;
    union {
        int fd;
        struct {
            void* handle;
            const void* name;
        } win32;
        const void* nvSciBufObject;
    } handle;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};
struct CUDA_EXTERNAL_MEMORY_BUFFER_DESC {
    unsigned long long offset;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};
struct CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC {
    int type;
    union {
        int fd;
        struct {
            void* handle;
            const void* name;
        } win32;
        const void* nvSciSyncObj;
    } handle;
    unsigned int flags;
    unsigned int reserved[16];
};
struct CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS {
    struct {
        struct { unsigned long long value; } fence;
        union {
            void* fence;
            unsigned long long reserved;
        } nvSciSync;
        struct {
            unsigned long long key;
            unsigned int timeoutMs;
        } keyedMutex;
        unsigned int reserved[10];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

static_assert(sizeof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC) == 104);
static_assert(offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, handle) == 8);
static_assert(offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, size) == 24);
static_assert(offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, flags) == 32);
static_assert(sizeof(CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC) == 96);
static_assert(offsetof(CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC, handle) == 8);
static_assert(offsetof(CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC, flags) == 24);
static_assert(sizeof(CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS) == 144);
static_assert(offsetof(CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS, params.fence.value) == 0);
static_assert(offsetof(CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS, flags) == 72);
struct CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS {
    struct {
        struct { uint64_t value; } fence;
        uint64_t nvSciSync, keyedMutex;
        unsigned reserved[12];
    } params;
    unsigned flags, reserved[16];
};
static_assert(sizeof(CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS) == 144);
static_assert(offsetof(CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS, flags) == 72);

struct NativeVfg::Impl {
    std::vector<HMODULE> libraries;

    CUresult (__stdcall* cuInit)(unsigned int){};
    CUresult (__stdcall* cuDeviceGetCount)(int*){};
    CUresult (__stdcall* cuDeviceGet)(CUdevice*, int){};
    CUresult (__stdcall* cuDeviceGetLuid)(char*, unsigned int*, CUdevice){};
    CUresult (__stdcall* cuDeviceGetAttribute)(int*, int, CUdevice){};
    CUresult (__stdcall* cuDevicePrimaryCtxRetain)(CUcontext*, CUdevice){};
    CUresult (__stdcall* cuDevicePrimaryCtxRelease)(CUdevice){};
    CUresult (__stdcall* cuCtxPushCurrent)(CUcontext){};
    CUresult (__stdcall* cuCtxPopCurrent)(CUcontext*){};
    CUresult (__stdcall* cuStreamCreate)(CUstream*, unsigned int){};
    CUresult (__stdcall* cuStreamCreateWithPriority)(CUstream*, unsigned int, int){};
    CUresult (__stdcall* cuCtxGetStreamPriorityRange)(int*, int*){};
    CUresult (__stdcall* cuStreamDestroy)(CUstream){};
    CUresult (__stdcall* cuSignalExternalSemaphoresAsync)(const CUexternalSemaphore*,
        const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS*, unsigned, CUstream){};
    CUresult (__stdcall* cuEventCreate)(CUevent*, unsigned int){};
    CUresult (__stdcall* cuEventDestroy)(CUevent){};
    CUresult (__stdcall* cuEventRecord)(CUevent, CUstream){};
    CUresult (__stdcall* cuEventQuery)(CUevent){};
    CUresult (__stdcall* cuImportExternalMemory)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*){};
    CUresult (__stdcall* cuExternalMemoryGetMappedBuffer)(CUdeviceptr*, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC*){};
    CUresult (__stdcall* cuDestroyExternalMemory)(CUexternalMemory){};
    CUresult (__stdcall* cuImportExternalSemaphore)(CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC*){};
    CUresult (__stdcall* cuWaitExternalSemaphoresAsync)(const CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS*, unsigned int, CUstream){};
    CUresult (__stdcall* cuDestroyExternalSemaphore)(CUexternalSemaphore){};
    CUresult (__stdcall* cuMemFree)(CUdeviceptr){};

    int (__cdecl* createEffect)(const char*, void**){};
    void (__cdecl* destroyEffect)(void*){};
    int (__cdecl* setU32)(void*, const char*, unsigned){};
    int (__cdecl* setF32)(void*, const char*, float){};
    int (__cdecl* setImage)(void*, const char*, void*){};
    int (__cdecl* setStream)(void*, const char*, CUstream){};
    int (__cdecl* loadEffect)(void*){};
    int (__cdecl* runEffect)(void*, int){};
    int (__cdecl* getVersion)(unsigned*){};

    int (__cdecl* imageCreate)(unsigned, unsigned, int, int, unsigned, unsigned, unsigned, void**){};
    void (__cdecl* imageDealloc)(void*){};
    void (__cdecl* imageDestroy)(void*){};
    int (__cdecl* imageInit)(void*, unsigned, unsigned, int, void*, int, int, unsigned, unsigned){};
    int (__cdecl* fromD3D)(DXGI_FORMAT, int*, int*, unsigned char*){};

    struct MappedBuffer {
        CUexternalMemory memory{};
        CUdeviceptr pointer{};
        void* image{};
    };
    static constexpr size_t maxExchange = 2 + (max_fractional_multiplier - 1);
    struct PairBank {
        std::array<ComPtr<ID3D12Resource>, maxExchange> exchange;
        std::array<Handle, maxExchange> exported;
        std::array<MappedBuffer, maxExchange> mapped{};
        size_t mappedCount{};
        std::array<CUevent, max_fractional_multiplier> subEvents{};
        std::optional<FgPairTicket> activePair;
        bool retired{true};
        bool reserved{};
        ComPtr<ID3D12Fence> consumeFence;
        uint64_t consumeValue{};
    };
    Gpu& gpu;
    std::array<PairBank, batch_capacity> banks;
    ComPtr<ID3D12Fence> stageFence;
    ComPtr<ID3D12Fence> completionFence;
    Handle completionEvent;
    CUexternalSemaphore completionSemaphore{};
    uint64_t completionValue{};
    std::atomic<int64_t> runStart{};
    std::array<unsigned, 3> modeRuns{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};

    CUdevice device{};
    CUcontext cudaContext{};
    CUstream stream{};
    CUexternalSemaphore stageSemaphore{};
    bool retained{};
    VfgAmpereCompat ampere;
    VfgFlowScalePatch flow;
    std::array<void*, 2> effects{};
    const PairLayout layout;
    const uint32_t ceiling;
    std::array<uint32_t, 2> activeMultiplier;
    uint64_t nextPairId{};
    bool failed{}, pending{};
    unsigned version{};
    struct EnqueueTimes { uint64_t workNs, endNs; };
    std::future<EnqueueTimes> enqueue;
    size_t enqueueBank{};
    decltype(FgPairDesc::onEnqueued) notifyEnqueued;

    bool finish_enqueue(bool wait = false,
        std::chrono::milliseconds timeout = std::chrono::seconds{5})
    {
        if (!enqueue.valid()) return true;
        const auto ready = enqueue.wait_for(wait ? timeout : std::chrono::seconds{0});
        if (ready != std::future_status::ready) return false;
        const auto times = enqueue.get();
        if (notifyEnqueued) notifyEnqueued(times.workNs, times.endNs);
        notifyEnqueued = {};
        return true;
    }

    Impl(Gpu& owner, uint32_t limit, Quality quality)
        : gpu(owner), layout{quality, limit >= 2}, ceiling(limit), activeMultiplier{limit, limit} {}

    void cu_check(CUresult r, const char* op) const
    {
        if (r != CUDA_SUCCESS) check(E_FAIL, op);
    }
    void cv_check(int r, const char* op) const
    {
        if (r != 0) check(E_FAIL, op);
    }

    struct CtxGuard {
        const Impl& owner;
        bool active{};
        explicit CtxGuard(const Impl& p) : owner(p)
        {
            owner.cu_check(owner.cuCtxPushCurrent(owner.cudaContext), "cuCtxPushCurrent");
            active = true;
        }
        ~CtxGuard()
        {
            if (active) {
                CUcontext prev{};
                (void)owner.cuCtxPopCurrent(&prev);
            }
        }
    };

    bool producer_complete(const PairBank& bank) const
    {
        if (!bank.activePair) return true;
        CtxGuard ctx(*this);
        for (uint32_t sub = 1; sub <= bank.activePair->lastSubmittedSub; ++sub) {
            const auto status = cuEventQuery(bank.subEvents[sub]);
            if (status == CUDA_ERROR_NOT_READY) return false;
            cu_check(status, "cuEventQuery");
        }
        return true;
    }

    bool bank_available(size_t index) const
    {
        const auto& bank = banks[index];
        if (!bank.activePair) return true;
        if (!bank.retired || !producer_complete(bank)) return false;
        if (!bank.consumeFence) return true;
        const auto completed = bank.consumeFence->GetCompletedValue();
        return completed != UINT64_MAX && completed >= bank.consumeValue;
    }

    void copy(ID3D12GraphicsCommandList* cmd, const PairBank& bank, ID3D12Resource* texture, size_t bufferIndex) const
    {
        const bool input = bufferIndex < 2;
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
            input ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST};
        cmd->ResourceBarrier(1, &barrier);
        const D3D12_TEXTURE_COPY_LOCATION tex{texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        const D3D12_TEXTURE_COPY_LOCATION buf{bank.exchange[bufferIndex].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT,
            footprint};
        cmd->CopyTextureRegion(input ? &buf : &tex, 0, 0, 0, input ? &tex : &buf, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        cmd->ResourceBarrier(1, &barrier);
    }

    ~Impl()
    {
        // Fault unwinding can bypass synchronize(). Never release a live CPU
        // job's owner; NativeVfg leaks this impl when a submission is pending.
        // pending is cleared only after finish_enqueue() consumed the future.
        if (enqueue.valid() && enqueue.wait_for(std::chrono::seconds{0}) == std::future_status::ready)
            (void)enqueue.get();
        if (retained && cuCtxPushCurrent && cuCtxPopCurrent) {
            CUcontext prev{};
            if (cuCtxPushCurrent(cudaContext) == CUDA_SUCCESS) {
                if (stageSemaphore) (void)cuDestroyExternalSemaphore(stageSemaphore);
                if (completionSemaphore) (void)cuDestroyExternalSemaphore(completionSemaphore);
                for (auto* effect : effects) if (effect && destroyEffect) destroyEffect(effect);
                for (auto& bank : banks) {
                    for (size_t i = 0; i < bank.mappedCount; ++i) {
                        if (bank.mapped[i].image && imageDestroy) imageDestroy(bank.mapped[i].image);
                        if (bank.mapped[i].pointer && cuMemFree) (void)cuMemFree(bank.mapped[i].pointer);
                        if (bank.mapped[i].memory && cuDestroyExternalMemory)
                            (void)cuDestroyExternalMemory(bank.mapped[i].memory);
                    }
                    for (auto& ev : bank.subEvents) {
                        if (ev && cuEventDestroy) (void)cuEventDestroy(ev);
                    }
                }
                if (stream && cuStreamDestroy) (void)cuStreamDestroy(stream);
                (void)cuCtxPopCurrent(&prev);
            }
            if (cuDevicePrimaryCtxRelease) (void)cuDevicePrimaryCtxRelease(device);
        }
        const bool flowRestored = flow.reset();
        if (!ampere.reset() || !flowRestored) return;
        for (auto it = libraries.rbegin(); it != libraries.rend(); ++it) FreeLibrary(*it);
    }
};
} // namespace nr::fg::vfg
