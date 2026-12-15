// SPDX-License-Identifier: GPL-3.0-only
#include "native_vfg_impl.h"
#include <algorithm>
#include <array>
#include <cwchar>
#include <string>

namespace nr::fg::vfg {
namespace {
namespace fs = std::filesystem;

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

NativeVfg::NativeVfg(const fs::path& runtimeDir, Gpu& gpu, const Session& session, bool gpuShotChange,
    const std::function<void()>& beat)
    : impl_(std::make_unique<Impl>(gpu, std::clamp<uint32_t>(session.multiplier, 2, max_fractional_multiplier)))
{
    auto& p = *impl_;
    HMODULE nvcuda = LoadLibraryW(L"nvcuda.dll");
    if (!nvcuda) check(HRESULT_FROM_WIN32(GetLastError()), "load nvcuda.dll");
    p.libraries.push_back(nvcuda);

    p.cuInit = bind_sym<decltype(p.cuInit)>(nvcuda, "cuInit");
    p.cuDeviceGetCount = bind_sym<decltype(p.cuDeviceGetCount)>(nvcuda, "cuDeviceGetCount");
    p.cuDeviceGet = bind_sym<decltype(p.cuDeviceGet)>(nvcuda, "cuDeviceGet");
    p.cuDeviceGetLuid = bind_sym<decltype(p.cuDeviceGetLuid)>(nvcuda, "cuDeviceGetLuid");
    p.cuDeviceGetAttribute = bind_sym<decltype(p.cuDeviceGetAttribute)>(nvcuda, "cuDeviceGetAttribute");
    p.cuDevicePrimaryCtxRetain = bind_sym<decltype(p.cuDevicePrimaryCtxRetain)>(nvcuda, "cuDevicePrimaryCtxRetain");
    p.cuDevicePrimaryCtxRelease = bind_sym<decltype(p.cuDevicePrimaryCtxRelease)>(nvcuda, "cuDevicePrimaryCtxRelease");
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
        Handle fenceHandle;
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
    if (const auto f32 = GetProcAddress(core, "NvVFX_SetF32")) {
        std::memcpy(&p.setF32, &f32, sizeof(f32));
    }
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
            p.cu_check(p.cuExternalMemoryGetMappedBuffer(&buf.pointer, buf.memory, &bdesc), "cuExternalMemoryGetMappedBuffer");
            p.cv_check(p.imageCreate(session.width, session.height, pixFmt, compType, layout, 0 /* NVCV_CUDA */, 1, &buf.image),
                "NvCVImage_Create");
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
    p.cv_check(p.setU32(p.effect, "FrameMultiplier", p.activeMultiplier), "initial FrameMultiplier");
}

NativeVfg::~NativeVfg()
{
    if (impl_ && impl_->pending) {
        // A failed submission may still own every bank member. Leak the impl
        // so no member destructor releases a D3D12/CUDA owner; the process
        // exits after the drain failure is reported.
        (void)impl_.release();
    }
}
} // namespace nr::fg::vfg
