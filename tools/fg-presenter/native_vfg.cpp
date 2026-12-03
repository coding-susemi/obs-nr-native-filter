// SPDX-License-Identifier: GPL-3.0-only
#include "native_vfg.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <future>
#include <intrin.h>
#include <string>
#include <vector>

namespace nr::fg::vfg {
namespace {
namespace fs = std::filesystem;

using CUresult = int;
using CUdevice = int;
using CUcontext = void*;
using CUstream = void*;
using CUevent = void*;
using CUexternalMemory = void*;
using CUexternalSemaphore = void*;
using CUdeviceptr = unsigned long long;

constexpr CUresult CUDA_SUCCESS = 0;
constexpr CUresult CUDA_ERROR_NOT_READY = 600;
constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR = 75;
constexpr int CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR = 76;
constexpr unsigned int CU_STREAM_NON_BLOCKING = 1;
constexpr int CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE = 5;
constexpr unsigned int CU_EXTERNAL_MEMORY_DEDICATED = 1;
constexpr int CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE = 4;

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
// Win64 CUDA Driver API v1 layouts, including the unused union alternatives
// and reserved fields; the presenter resolves CUDA symbols without a toolkit.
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

template<class T> T bind_sym(HMODULE dll, const char* name)
{
    auto p = GetProcAddress(dll, name);
    if (!p) check(E_FAIL, name);
    T out{};
    static_assert(sizeof(out) == sizeof(p));
    std::memcpy(&out, &p, sizeof(p));
    return out;
}

HMODULE load_dll(const fs::path& path, const char* op)
{
    constexpr DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS;
    HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, flags);
    if (!dll) check(HRESULT_FROM_WIN32(GetLastError()), op);
    return dll;
}
} // namespace

struct NativeVfg::Impl {
    std::vector<HMODULE> libraries;

    // CUDA driver symbols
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
    CUresult (__stdcall* cuStreamDestroy)(CUstream){};
    CUresult (__stdcall* cuStreamQuery)(CUstream){};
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

    // NvVFX & NvCVImage symbols (public C API signatures)
    int (__cdecl* createEffect)(const char*, void**){};
    void (__cdecl* destroyEffect)(void*){};
    int (__cdecl* setU32)(void*, const char*, unsigned){};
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
    static constexpr size_t maxExchange = 2 + (max_multiplier - 1);
    // A pair bank owns every D3D12/CUDA allocation one in-flight pair touches.
    // It becomes reusable only after its producer CUDA work and every queued
    // consumer GPU draw that reads it have completed; activePair is retained
    // past retirement so a reused bank can never be mistaken for the old pair.
    struct PairBank {
        std::array<ComPtr<ID3D12Resource>, maxExchange> exchange;
        std::array<Handle, maxExchange> exported;
        std::array<MappedBuffer, maxExchange> mapped{};
        size_t mappedCount{};
        std::array<CUevent, max_multiplier> subEvents{};
        std::optional<FgPairTicket> activePair;
        bool retired{true};
        ComPtr<ID3D12Fence> consumeFence;
        uint64_t consumeValue{};
    };
    Gpu& gpu;
    std::array<PairBank, batch_capacity> banks;
    ComPtr<ID3D12Fence> stageFence;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};

    CUdevice device{};
    CUcontext cudaContext{};
    CUstream stream{};
    CUexternalSemaphore stageSemaphore{};
    bool retained{};
    void* effect{};
    const uint32_t ceiling;
    uint32_t activeMultiplier;
    uint64_t nextPairId{};
    bool failed{}, pending{};
    unsigned version{};
    struct EnqueueTimes { uint64_t workNs, endNs; };
    std::future<EnqueueTimes> enqueue;
    size_t enqueueBank{};
    decltype(FgPairDesc::onEnqueued) notifyEnqueued;

    // One effect and one CUDA stream: even a synchronous submission must not
    // rebind the effect while the prior CPU enqueue is still issuing commands.
    bool finish_enqueue(bool wait = false)
    {
        if (!enqueue.valid()) return true;
        if (!wait && enqueue.wait_for(std::chrono::seconds{0}) != std::future_status::ready) return false;
        const auto times = enqueue.get();
        if (notifyEnqueued) notifyEnqueued(times.workNs, times.endNs);
        notifyEnqueued = {};
        return true;
    }

    Impl(Gpu& owner, uint32_t limit) : gpu(owner), ceiling(limit), activeMultiplier(limit) {}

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
        // job's owner; the existing pending-work fail-fast still covers GPU use.
        if (enqueue.valid()) enqueue.wait();
        if (retained && cuCtxPushCurrent && cuCtxPopCurrent) {
            CUcontext prev{};
            if (cuCtxPushCurrent(cudaContext) == CUDA_SUCCESS) {
                // Never free imported resources while a failed submission may
                // still own them. The outer worker watchdog covers a wedged API.
                if (pending) {
                    TerminateProcess(GetCurrentProcess(), 5);
                    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
                }
                if (stageSemaphore) (void)cuDestroyExternalSemaphore(stageSemaphore);
                if (effect && destroyEffect) destroyEffect(effect);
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
        for (auto it = libraries.rbegin(); it != libraries.rend(); ++it) {
            if (*it) FreeLibrary(*it);
        }
    }
};

NativeVfg::NativeVfg(const fs::path& runtimeDir, Gpu& gpu, const Session& session,
    bool gpuShotChange, const std::function<void()>& beat)
    : impl_(std::make_unique<Impl>(gpu, std::clamp<uint32_t>(session.multiplier, 2, max_multiplier)))
{
    auto& p = *impl_;
    if (beat) beat();

    wchar_t sysDir[MAX_PATH]{};
    const auto n = GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    if (!n || n >= ARRAYSIZE(sysDir)) check(E_FAIL, "GetSystemDirectoryW");

    HMODULE nvcuda = load_dll(fs::path(sysDir) / L"nvcuda.dll", "load nvcuda.dll");
    p.libraries.push_back(nvcuda);

    p.cuInit = bind_sym<decltype(p.cuInit)>(nvcuda, "cuInit");
    p.cuDeviceGetCount = bind_sym<decltype(p.cuDeviceGetCount)>(nvcuda, "cuDeviceGetCount");
    p.cuDeviceGet = bind_sym<decltype(p.cuDeviceGet)>(nvcuda, "cuDeviceGet");
    p.cuDeviceGetLuid = bind_sym<decltype(p.cuDeviceGetLuid)>(nvcuda, "cuDeviceGetLuid");
    p.cuDeviceGetAttribute = bind_sym<decltype(p.cuDeviceGetAttribute)>(nvcuda, "cuDeviceGetAttribute");
    p.cuDevicePrimaryCtxRetain = bind_sym<decltype(p.cuDevicePrimaryCtxRetain)>(nvcuda, "cuDevicePrimaryCtxRetain");
    p.cuDevicePrimaryCtxRelease = bind_sym<decltype(p.cuDevicePrimaryCtxRelease)>(nvcuda, "cuDevicePrimaryCtxRelease_v2");
    p.cuCtxPushCurrent = bind_sym<decltype(p.cuCtxPushCurrent)>(nvcuda, "cuCtxPushCurrent_v2");
    p.cuCtxPopCurrent = bind_sym<decltype(p.cuCtxPopCurrent)>(nvcuda, "cuCtxPopCurrent_v2");
    p.cuStreamCreate = bind_sym<decltype(p.cuStreamCreate)>(nvcuda, "cuStreamCreate");
    p.cuStreamDestroy = bind_sym<decltype(p.cuStreamDestroy)>(nvcuda, "cuStreamDestroy_v2");
    p.cuStreamQuery = bind_sym<decltype(p.cuStreamQuery)>(nvcuda, "cuStreamQuery");
    p.cuEventCreate = bind_sym<decltype(p.cuEventCreate)>(nvcuda, "cuEventCreate");
    p.cuEventDestroy = bind_sym<decltype(p.cuEventDestroy)>(nvcuda, "cuEventDestroy_v2");
    p.cuEventRecord = bind_sym<decltype(p.cuEventRecord)>(nvcuda, "cuEventRecord");
    p.cuEventQuery = bind_sym<decltype(p.cuEventQuery)>(nvcuda, "cuEventQuery");
    p.cuImportExternalMemory = bind_sym<decltype(p.cuImportExternalMemory)>(nvcuda, "cuImportExternalMemory");
    p.cuExternalMemoryGetMappedBuffer = bind_sym<decltype(p.cuExternalMemoryGetMappedBuffer)>(nvcuda, "cuExternalMemoryGetMappedBuffer");
    p.cuDestroyExternalMemory = bind_sym<decltype(p.cuDestroyExternalMemory)>(nvcuda, "cuDestroyExternalMemory");
    p.cuImportExternalSemaphore = bind_sym<decltype(p.cuImportExternalSemaphore)>(nvcuda, "cuImportExternalSemaphore");
    p.cuWaitExternalSemaphoresAsync = bind_sym<decltype(p.cuWaitExternalSemaphoresAsync)>(nvcuda, "cuWaitExternalSemaphoresAsync");
    p.cuDestroyExternalSemaphore = bind_sym<decltype(p.cuDestroyExternalSemaphore)>(nvcuda, "cuDestroyExternalSemaphore");
    p.cuMemFree = bind_sym<decltype(p.cuMemFree)>(nvcuda, "cuMemFree_v2");

    p.cu_check(p.cuInit(0), "cuInit");
    int count = 0;
    p.cu_check(p.cuDeviceGetCount(&count), "cuDeviceGetCount");
    bool matched = false;
    for (int i = 0; i < count; ++i) {
        CUdevice dev = 0;
        LUID luid{};
        unsigned int mask = 0;
        p.cu_check(p.cuDeviceGet(&dev, i), "cuDeviceGet");
        if (p.cuDeviceGetLuid(reinterpret_cast<char*>(&luid), &mask, dev) == CUDA_SUCCESS &&
            luid.LowPart == session.adapter.LowPart && luid.HighPart == session.adapter.HighPart && mask != 0) {
            p.device = dev;
            matched = true;
            break;
        }
    }
    if (!matched) check(E_FAIL, "CUDA/D3D12 LUID mismatch");

    int major = 0, minor = 0;
    p.cu_check(p.cuDeviceGetAttribute(&major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, p.device), "compute major");
    p.cu_check(p.cuDeviceGetAttribute(&minor, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, p.device), "compute minor");
    if (major < 8 || (major == 8 && minor < 9)) {
        // Ada (8.9) and Blackwell (10+) supported natively without binary patches.
        check(E_NOTIMPL, "NVIDIA VFG native path requires Ada (RTX 40) or newer");
    }

    p.cu_check(p.cuDevicePrimaryCtxRetain(&p.cudaContext, p.device), "cuDevicePrimaryCtxRetain");
    p.retained = true;
    Impl::CtxGuard ctx(p);
    p.cu_check(p.cuStreamCreate(&p.stream, CU_STREAM_NON_BLOCKING), "cuStreamCreate");
    {
        Handle fenceHandle; // A Win32 NT handle remains owned by this process after import.
        check(gpu.d3d_device()->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&p.stageFence)),
            "CUDA staging fence");
        check(gpu.d3d_device()->CreateSharedHandle(p.stageFence.Get(), nullptr, GENERIC_ALL, nullptr, &fenceHandle.h),
            "CUDA staging fence NT handle");
        CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC desc{};
        desc.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;
        desc.handle.win32.handle = fenceHandle.h;
        p.cu_check(p.cuImportExternalSemaphore(&p.stageSemaphore, &desc), "cuImportExternalSemaphore");
    }
    for (auto& bank : p.banks) {
        for (uint32_t s = 1; s < p.ceiling; ++s) {
            p.cu_check(p.cuEventCreate(&bank.subEvents[s], 2u /* CU_EVENT_DISABLE_TIMING */), "cuEventCreate");
        }
    }

    const std::array<const wchar_t*, 5> deps{
        L"cudart64_12.dll", L"NVCVImage.dll", L"nvngxruntime.dll", L"NVVideoEffects.dll", L"nvVFXVideoFrameGeneration.dll"
    };
    HMODULE core{}, image{};
    for (const auto* name : deps) {
        HMODULE dll = load_dll(runtimeDir / name, "load NVIDIA VFG runtime DLL");
        p.libraries.push_back(dll);
        if (std::wcscmp(name, L"NVVideoEffects.dll") == 0) core = dll;
        if (std::wcscmp(name, L"NVCVImage.dll") == 0) image = dll;
        if (beat) beat();
    }

    p.createEffect = bind_sym<decltype(p.createEffect)>(core, "NvVFX_CreateEffect");
    p.destroyEffect = bind_sym<decltype(p.destroyEffect)>(core, "NvVFX_DestroyEffect");
    p.setU32 = bind_sym<decltype(p.setU32)>(core, "NvVFX_SetU32");
    p.setImage = bind_sym<decltype(p.setImage)>(core, "NvVFX_SetImage");
    p.setStream = bind_sym<decltype(p.setStream)>(core, "NvVFX_SetCudaStream");
    p.loadEffect = bind_sym<decltype(p.loadEffect)>(core, "NvVFX_Load");
    p.runEffect = bind_sym<decltype(p.runEffect)>(core, "NvVFX_Run");
    p.getVersion = bind_sym<decltype(p.getVersion)>(core, "NvVFX_GetVersion");

    p.imageCreate = bind_sym<decltype(p.imageCreate)>(image, "NvCVImage_Create");
    p.imageDealloc = bind_sym<decltype(p.imageDealloc)>(image, "NvCVImage_Dealloc");
    p.imageDestroy = bind_sym<decltype(p.imageDestroy)>(image, "NvCVImage_Destroy");
    p.imageInit = bind_sym<decltype(p.imageInit)>(image, "NvCVImage_Init");
    p.fromD3D = bind_sym<decltype(p.fromD3D)>(image, "NvCVImage_FromD3DFormat");

    p.cv_check(p.getVersion(&p.version), "NvVFX_GetVersion");

    int pixFmt = 0, compType = 0;
    unsigned char layout = 0;
    p.cv_check(p.fromD3D(DXGI_FORMAT_R8G8B8A8_UNORM, &pixFmt, &compType, &layout), "NvCVImage_FromD3DFormat");

    auto* device = gpu.d3d_device();
    const auto texture = gpu.input.front()->GetDesc();
    uint64_t bytes{};
    device->GetCopyableFootprints(&texture, 0, 1, 0, &p.footprint, nullptr, nullptr, &bytes);
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = bytes; buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto allocated = device->GetResourceAllocationInfo(0, 1, &buffer).SizeInBytes;
    const size_t total = 2 + (p.ceiling - 1);
    for (auto& bank : p.banks) {
        for (size_t i = 0; i < total; ++i) {
            check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &buffer,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&bank.exchange[i])), "CUDA exchange buffer");
            check(device->CreateSharedHandle(bank.exchange[i].Get(), nullptr, GENERIC_ALL, nullptr, &bank.exported[i].h),
                "CUDA resource NT handle");
            auto& buf = bank.mapped[i];
            CUDA_EXTERNAL_MEMORY_HANDLE_DESC hdesc{};
            hdesc.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
            hdesc.handle.win32.handle = bank.exported[i].h;
            hdesc.size = allocated;
            hdesc.flags = CU_EXTERNAL_MEMORY_DEDICATED;
            p.cu_check(p.cuImportExternalMemory(&buf.memory, &hdesc), "cuImportExternalMemory");
            bank.mappedCount = i + 1;

            CUDA_EXTERNAL_MEMORY_BUFFER_DESC bdesc{};
            bdesc.size = bytes;
            p.cu_check(p.cuExternalMemoryGetMappedBuffer(&buf.pointer, buf.memory, &bdesc),
                "cuExternalMemoryGetMappedBuffer");
            p.cv_check(p.imageCreate(1, 1, pixFmt, compType, layout, 0, 1, &buf.image), "NvCVImage_Create");
            p.imageDealloc(buf.image);
            p.cv_check(p.imageInit(buf.image, session.width, session.height,
                static_cast<int>(p.footprint.Footprint.RowPitch), reinterpret_cast<void*>(buf.pointer), pixFmt, compType,
                layout, 1), "NvCVImage_Init");
        }
    }

    const auto mode = static_cast<unsigned>(decode_quality(session.quality));
    p.cv_check(p.createEffect("VideoFrameGeneration", &p.effect), "NvVFX_CreateEffect");
    p.cv_check(p.setStream(p.effect, "CudaStream", p.stream), "NvVFX_SetCudaStream");
    p.cv_check(p.setU32(p.effect, "InputWidth", session.width), "InputWidth");
    p.cv_check(p.setU32(p.effect, "InputHeight", session.height), "InputHeight");
    p.cv_check(p.setU32(p.effect, "Mode", mode), "Mode");
    p.cv_check(p.setU32(p.effect, "AutomaticShotChangeDetectionEnabled", gpuShotChange ? 0u : 1u),
        "AutomaticShotChangeDetectionEnabled");
    p.cv_check(p.setImage(p.effect, "SrcImage0", p.banks[0].mapped[0].image), "initial SrcImage0");
    p.cv_check(p.setImage(p.effect, "SrcImage1", p.banks[0].mapped[1].image), "initial SrcImage1");
    if (beat) beat();
    p.cv_check(p.loadEffect(p.effect), "NvVFX_Load");
    if (beat) beat();
    p.cv_check(p.setImage(p.effect, "DstImage0", p.banks[0].mapped[2].image), "initial DstImage0");
    p.cv_check(p.setU32(p.effect, "FrameMultiplier", p.activeMultiplier), "FrameMultiplier");
}

NativeVfg::~NativeVfg() = default;

std::optional<FgPairTicket> NativeVfg::submit_pair(const FgPairDesc& pair, unsigned prevIndex, unsigned currIndex)
{
    auto& p = *impl_;
    if (pair.effectiveMultiplier < 2 || pair.effectiveMultiplier > p.ceiling)
        check(E_INVALIDARG, "Native VFG pair multiplier");
    if (!p.finish_enqueue()) return {};
    size_t bankIndex = p.banks.size();
    for (size_t b = 0; b < p.banks.size(); ++b) {
        if (p.bank_available(b)) {
            bankIndex = b;
            break;
        }
    }
    if (bankIndex == p.banks.size()) return {};
    auto& bank = p.banks[bankIndex];
    const auto stageFence = p.gpu.record_draw([&](ID3D12GraphicsCommandList* cmd) {
        p.copy(cmd, bank, pair.prevTex, 0);
        p.copy(cmd, bank, pair.currTex, 1);
    });
    if (!stageFence) return {};
    p.gpu.mark_inputs_read(prevIndex, currIndex, stageFence);
    // The draw queue also contains all previous resolves, so starting this
    // pair after this signal cannot overwrite an output still being read.
    p.pending = true;
    p.failed = true;
    check(p.gpu.drawQueue->Signal(p.stageFence.Get(), stageFence), "CUDA staging fence signal");
    if (pair.onStageQueued) pair.onStageQueued();
    // Only value-owned job inputs cross threads. D3D staging, ticket/bank
    // ownership, telemetry and all presentation remain on the scheduler.
    const auto issue = [&p, &bank, stageFence, mult = pair.effectiveMultiplier, cut = pair.shotCut] {
        const auto enqueueStart = clock_ns();
        {
            Impl::CtxGuard ctx(p);
            CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wait{};
            wait.params.fence.value = stageFence;
            p.cu_check(p.cuWaitExternalSemaphoresAsync(&p.stageSemaphore, &wait, 1, p.stream), "cuWaitExternalSemaphoresAsync");
            p.cv_check(p.setImage(p.effect, "SrcImage0", bank.mapped[0].image), "SetImage SrcImage0");
            p.cv_check(p.setImage(p.effect, "SrcImage1", bank.mapped[1].image), "SetImage SrcImage1");
            if (p.activeMultiplier != mult) {
                p.cv_check(p.setU32(p.effect, "FrameMultiplier", mult), "FrameMultiplier");
                p.activeMultiplier = mult;
            }
            p.cv_check(p.setU32(p.effect, "ShotChange", cut ? 1u : 0u), "SetU32 ShotChange");
            for (uint32_t sub = 1; sub < p.activeMultiplier; ++sub) {
                p.cv_check(p.setImage(p.effect, "DstImage0", bank.mapped[1 + sub].image), "SetImage DstImage0");
                p.cv_check(p.setU32(p.effect, "FrameIndex", sub), "SetU32 FrameIndex");
                p.cv_check(p.runEffect(p.effect, 1), "NvVFX_Run");
                p.cu_check(p.cuEventRecord(bank.subEvents[sub], p.stream), "cuEventRecord");
            }
        }
        const auto end = clock_ns();
        return Impl::EnqueueTimes{end - enqueueStart, end};
    };
    if (pair.deferNativeEnqueue) {
        p.notifyEnqueued = pair.onEnqueued;
        p.enqueueBank = bankIndex;
        p.enqueue = std::async(std::launch::async, issue);
    } else {
        const auto times = issue();
        if (pair.onEnqueued) pair.onEnqueued(times.workNs, times.endNs);
    }
    const auto id = ++p.nextPairId;
    bank.activePair.emplace(FgPairTicket{id, prevIndex, currIndex, pair.effectiveMultiplier, pair.effectiveMultiplier - 1,
        static_cast<uint32_t>(bankIndex)});
    bank.retired = false;
    bank.consumeFence.Reset();
    bank.consumeValue = 0;
    p.failed = false;
    return bank.activePair;
}

bool NativeVfg::subframe_ready(const FgPairTicket& ticket, uint32_t subIndex)
{
    auto& p = *impl_;
    if (p.failed || ticket.slotParity >= p.banks.size()) return false;
    // Until the worker has recorded this job's events they still describe the
    // previous occupant of the bank (and can already be signaled).
    if (p.enqueueBank == ticket.slotParity && !p.finish_enqueue()) return false;
    auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || ticket != *bank.activePair || !subIndex || subIndex > ticket.lastSubmittedSub)
        return false;
    Impl::CtxGuard ctx(p);
    const auto status = p.cuEventQuery(bank.subEvents[subIndex]);
    if (status == CUDA_ERROR_NOT_READY) return false;
    p.failed = status != CUDA_SUCCESS;
    p.cu_check(status, "cuEventQuery");
    return true;
}

void NativeVfg::resolve_subframe(ID3D12GraphicsCommandList* cmd, const FgPairTicket& ticket,
    ID3D12Resource* outTex, uint32_t sub)
{
    const auto& p = *impl_;
    if (p.failed || ticket.slotParity >= p.banks.size()) check(E_INVALIDARG, "inactive Native VFG pair");
    const auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || ticket != *bank.activePair || !sub || sub > ticket.lastSubmittedSub)
        check(E_INVALIDARG, "inactive Native VFG pair");
    p.copy(cmd, bank, outTex, 1 + sub);
}

void NativeVfg::retire_pair(const FgPairTicket& ticket, ID3D12Fence* consumeFence, uint64_t consumeValue) noexcept
{
    auto& p = *impl_;
    if (ticket.slotParity >= p.banks.size()) return;
    auto& bank = p.banks[ticket.slotParity];
    if (!bank.activePair || *bank.activePair != ticket) return;
    bank.consumeFence = consumeFence;
    bank.consumeValue = consumeValue;
    bank.retired = true;
}

void NativeVfg::synchronize()
{
    auto& p = *impl_;
    p.finish_enqueue(true);
    Impl::CtxGuard ctx(p);
    const auto expiry = clock_ns() + 5'000'000'000;
    auto status = p.cuStreamQuery(p.stream);
    while (status == CUDA_ERROR_NOT_READY && clock_ns() < expiry) {
        Sleep(1);
        status = p.cuStreamQuery(p.stream);
    }
    p.failed = status != CUDA_SUCCESS;
    p.cu_check(status, "CUDA stream drain");
    p.pending = false;
}

unsigned NativeVfg::version_tag() const noexcept
{
    return impl_->version;
}

bool NativeVfg::faulted() const noexcept
{
    return impl_->failed;
}
} // namespace nr::fg::vfg
