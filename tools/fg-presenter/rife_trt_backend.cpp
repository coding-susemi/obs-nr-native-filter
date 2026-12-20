// SPDX-License-Identifier: GPL-3.0-only
#include "rife_trt_backend.h"
#include "rife_pad_color_pack_shader.h"
#include "rife_pad_color_unpack_shader.h"

#include <bcrypt.h>

#pragma warning(push)
#pragma warning(disable : 4100 4996)
#include <NvInfer.h>
#include <cuda.h>
#include <cuda_runtime.h>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace nr::fg::vfg {
namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

uint64_t now_ns() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

std::string sha256_file_hex(const fs::path& path, std::string& error)
{
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        error = "RIFE missing or invalid size: " + path.string();
        return {};
    }
    BCRYPT_ALG_HANDLE alg{};
    BCRYPT_HASH_HANDLE hash{};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        error = "BCryptOpenAlgorithmProvider failed";
        return {};
    }
    auto closeAlg = [&] {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    };
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) < 0) {
        closeAlg();
        error = "BCryptCreateHash failed";
        return {};
    }
    std::array<char, 65536> buf{};
    uint64_t total = 0;
    while (ifs) {
        ifs.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = static_cast<ULONG>(ifs.gcount());
        if (got) {
            total += got;
            if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(buf.data()), got, 0) < 0) {
                closeAlg();
                error = "BCryptHashData failed";
                return {};
            }
        }
    }
    if (total == 0) {
        closeAlg();
        error = "RIFE missing or invalid size: " + path.string();
        return {};
    }
    std::array<uint8_t, 32> digest{};
    if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) {
        closeAlg();
        error = "BCryptFinishHash failed";
        return {};
    }
    closeAlg();
    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (const uint8_t b : digest) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0xF]);
    }
    return out;
}

bool extract_json_string(std::string_view obj, std::string_view key, std::string& out)
{
    const std::string pat = "\"" + std::string(key) + "\"";
    auto pos = obj.find(pat);
    if (pos == std::string_view::npos) return false;
    pos = obj.find(':', pos + pat.size());
    if (pos == std::string_view::npos) return false;
    pos = obj.find('"', pos + 1);
    if (pos == std::string_view::npos) return false;
    auto end = pos + 1;
    while (end < obj.size() && obj[end] != '"') {
        if (obj[end] == '\\' && end + 1 < obj.size()) end += 2;
        else ++end;
    }
    if (end >= obj.size()) return false;
    out = std::string(obj.substr(pos + 1, end - pos - 1));
    return true;
}

bool extract_json_bool(std::string_view obj, std::string_view key, bool& out)
{
    const std::string pat = "\"" + std::string(key) + "\"";
    auto pos = obj.find(pat);
    if (pos == std::string_view::npos) return false;
    pos = obj.find(':', pos + pat.size());
    if (pos == std::string_view::npos) return false;
    while (pos + 1 < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos + 1]))) ++pos;
    if (obj.substr(pos + 1).starts_with("true")) {
        out = true;
        return true;
    }
    if (obj.substr(pos + 1).starts_with("false")) {
        out = false;
        return true;
    }
    return false;
}

bool extract_json_u64(std::string_view obj, std::string_view key, uint64_t& out)
{
    const std::string pat = "\"" + std::string(key) + "\"";
    auto pos = obj.find(pat);
    if (pos == std::string_view::npos) return false;
    pos = obj.find(':', pos + pat.size());
    if (pos == std::string_view::npos) return false;
    while (pos + 1 < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos + 1]))) ++pos;
    if (pos + 1 >= obj.size() || !std::isdigit(static_cast<unsigned char>(obj[pos + 1]))) return false;
    out = std::strtoull(std::string(obj.substr(pos + 1, 24)).c_str(), nullptr, 10);
    return true;
}

class TrtLogger final : public nvinfer1::ILogger {
public:
    FILE* file{};
    void log(Severity severity, char const* msg) noexcept override
    {
        if (severity > Severity::kWARNING) return;
        if (file) std::fprintf(file, "event=rife_trt_log severity=%d msg=%s\n", static_cast<int>(severity), msg ? msg : "");
    }
};

struct DynApi {
    HMODULE cudart{};
    HMODULE plugin{};
    HMODULE nvinfer{};
    HMODULE nvcuda{};

    using CreateRuntimeFn = void* (*)(void*, int32_t);
    using InitPluginsFn = bool (*)(void*, char const*);

    CreateRuntimeFn createRuntime{};
    InitPluginsFn initPlugins{};

    // CUDA Runtime
    cudaError_t (*cudaSetDevice)(int){};
    cudaError_t (*cudaStreamCreateWithPriority)(cudaStream_t*, unsigned int, int){};
    cudaError_t (*cudaStreamGetPriority)(cudaStream_t, int*){};
    cudaError_t (*cudaStreamDestroy)(cudaStream_t){};
    cudaError_t (*cudaStreamSynchronize)(cudaStream_t){};
    cudaError_t (*cudaStreamBeginCapture)(cudaStream_t, cudaStreamCaptureMode){};
    cudaError_t (*cudaStreamEndCapture)(cudaStream_t, cudaGraph_t*){};
    cudaError_t (*cudaGraphInstantiate)(cudaGraphExec_t*, cudaGraph_t, unsigned long long){};
    cudaError_t (*cudaGraphLaunch)(cudaGraphExec_t, cudaStream_t){};
    cudaError_t (*cudaGraphDestroy)(cudaGraph_t){};
    cudaError_t (*cudaGraphExecDestroy)(cudaGraphExec_t){};
    cudaError_t (*cudaEventCreateWithFlags)(cudaEvent_t*, unsigned int){};
    cudaError_t (*cudaEventRecord)(cudaEvent_t, cudaStream_t){};
    cudaError_t (*cudaEventQuery)(cudaEvent_t){};
    cudaError_t (*cudaEventSynchronize)(cudaEvent_t){};
    cudaError_t (*cudaEventElapsedTime)(float*, cudaEvent_t, cudaEvent_t){};
    cudaError_t (*cudaEventDestroy)(cudaEvent_t){};
    cudaError_t (*cudaMalloc)(void**, size_t){};
    cudaError_t (*cudaFree)(void*){};
    cudaError_t (*cudaMemcpyAsync)(void*, const void*, size_t, cudaMemcpyKind, cudaStream_t){};
    cudaError_t (*cudaGetLastError)(){};

    // CUDA Driver API (external memory / semaphore D3D12 interop)
    CUresult (*cuInit)(unsigned int){};
    CUresult (*cuDeviceGetCount)(int*){};
    CUresult (*cuDeviceGet)(CUdevice*, int){};
    CUresult (*cuDeviceGetLuid)(char*, unsigned int*, CUdevice){};
    CUresult (*cuImportExternalMemory)(CUexternalMemory*, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC*){};
    CUresult (*cuExternalMemoryGetMappedBuffer)(CUdeviceptr*, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC*){};
    CUresult (*cuDestroyExternalMemory)(CUexternalMemory){};
    CUresult (*cuImportExternalSemaphore)(CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC*){};
    CUresult (*cuWaitExternalSemaphoresAsync)(const CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS*, unsigned int, CUstream){};
    CUresult (*cuSignalExternalSemaphoresAsync)(const CUexternalSemaphore*, const CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS*, unsigned int, CUstream){};
    CUresult (*cuDestroyExternalSemaphore)(CUexternalSemaphore){};

    ~DynApi()
    {
        if (nvinfer) FreeLibrary(nvinfer);
        if (plugin) FreeLibrary(plugin);
        if (cudart) FreeLibrary(cudart);
        if (nvcuda) FreeLibrary(nvcuda);
    }

    template <class Fn>
    bool sym(HMODULE mod, const char* name, Fn& out) noexcept
    {
        out = reinterpret_cast<Fn>(GetProcAddress(mod, name));
        return out != nullptr;
    }

    bool load(const fs::path& trtBinDir, std::string& error)
    {
        if (!trtBinDir.empty()) SetDllDirectoryW(trtBinDir.c_str());
        auto grab = [&](const wchar_t* name, bool useAltered) -> HMODULE {
            if (!trtBinDir.empty()) {
                const fs::path p = trtBinDir / name;
                if (fs::exists(p)) {
                    if (auto* m = LoadLibraryExW(p.c_str(), nullptr, useAltered ? LOAD_WITH_ALTERED_SEARCH_PATH : 0)) {
                        return m;
                    }
                }
            }
            return LoadLibraryW(name);
        };
        cudart = grab(L"cudart64_12.dll", true);
        plugin = grab(L"nvinfer_plugin_10.dll", true);
        nvinfer = grab(L"nvinfer_10.dll", true);
        nvcuda = LoadLibraryW(L"nvcuda.dll");
        if (!cudart || !plugin || !nvinfer || !nvcuda) {
            error = "RIFE missing TensorRT 10.8 or CUDA 12 runtime DLLs";
            return false;
        }
        bool ok = true;
        ok &= sym(nvinfer, "createInferRuntime_INTERNAL", createRuntime);
        sym(plugin, "initLibNvInferPlugins", initPlugins);
        ok &= sym(cudart, "cudaSetDevice", cudaSetDevice);
        ok &= sym(cudart, "cudaStreamCreateWithPriority", cudaStreamCreateWithPriority);
        ok &= sym(cudart, "cudaStreamGetPriority", cudaStreamGetPriority);
        ok &= sym(cudart, "cudaStreamDestroy", cudaStreamDestroy);
        ok &= sym(cudart, "cudaStreamSynchronize", cudaStreamSynchronize);
        ok &= sym(cudart, "cudaStreamBeginCapture", cudaStreamBeginCapture);
        ok &= sym(cudart, "cudaStreamEndCapture", cudaStreamEndCapture);
        ok &= sym(cudart, "cudaGraphInstantiate", cudaGraphInstantiate);
        ok &= sym(cudart, "cudaGraphLaunch", cudaGraphLaunch);
        ok &= sym(cudart, "cudaGraphDestroy", cudaGraphDestroy);
        ok &= sym(cudart, "cudaGraphExecDestroy", cudaGraphExecDestroy);
        ok &= sym(cudart, "cudaEventCreateWithFlags", cudaEventCreateWithFlags);
        ok &= sym(cudart, "cudaEventRecord", cudaEventRecord);
        ok &= sym(cudart, "cudaEventQuery", cudaEventQuery);
        ok &= sym(cudart, "cudaEventSynchronize", cudaEventSynchronize);
        ok &= sym(cudart, "cudaEventElapsedTime", cudaEventElapsedTime);
        ok &= sym(cudart, "cudaEventDestroy", cudaEventDestroy);
        ok &= sym(cudart, "cudaMalloc", cudaMalloc);
        ok &= sym(cudart, "cudaFree", cudaFree);
        ok &= sym(cudart, "cudaMemcpyAsync", cudaMemcpyAsync);
        ok &= sym(cudart, "cudaGetLastError", cudaGetLastError);

        ok &= sym(nvcuda, "cuInit", cuInit);
        ok &= sym(nvcuda, "cuDeviceGetCount", cuDeviceGetCount);
        ok &= sym(nvcuda, "cuDeviceGet", cuDeviceGet);
        ok &= sym(nvcuda, "cuDeviceGetLuid", cuDeviceGetLuid);
        ok &= sym(nvcuda, "cuImportExternalMemory", cuImportExternalMemory);
        ok &= sym(nvcuda, "cuExternalMemoryGetMappedBuffer", cuExternalMemoryGetMappedBuffer);
        ok &= sym(nvcuda, "cuDestroyExternalMemory", cuDestroyExternalMemory);
        ok &= sym(nvcuda, "cuImportExternalSemaphore", cuImportExternalSemaphore);
        ok &= sym(nvcuda, "cuWaitExternalSemaphoresAsync", cuWaitExternalSemaphoresAsync);
        ok &= sym(nvcuda, "cuSignalExternalSemaphoresAsync", cuSignalExternalSemaphoresAsync);
        ok &= sym(nvcuda, "cuDestroyExternalSemaphore", cuDestroyExternalSemaphore);
        if (!ok) {
            error = "RIFE failed to resolve required TensorRT/CUDA exports";
            return false;
        }
        return true;
    }
};

struct TrtDeleter {
    template <class T>
    void operator()(T* ptr) const noexcept
    {
        delete ptr;
    }
};

struct EngineSlot {
    RifeEngineEntry entry;
    std::unique_ptr<nvinfer1::ICudaEngine, TrtDeleter> engine;
    std::unique_ptr<nvinfer1::IExecutionContext, TrtDeleter> context;
    std::string img0Name{"img0"};
    std::string img1Name{"img1"};
    std::string timestepName{"timestep"};
    std::string outputName{"output"};
};

struct SharedBuffer {
    ComPtr<ID3D12Resource> d3d;
    HANDLE handle{};
    CUexternalMemory extMem{};
    CUdeviceptr cudaPtr{};
    size_t bytes{};
    void release(const DynApi* api) noexcept
    {
        if (api && extMem) {
            api->cuDestroyExternalMemory(extMem);
            extMem = nullptr;
        }
        cudaPtr = 0;
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
        d3d.Reset();
    }
};

struct GraphKey {
    size_t bank{};
    uint32_t sub{};
    bool half{};
};
} // namespace

bool load_rife_manifest(const fs::path& manifestPath, RifeEngineManifest& out, std::string& error)
{
    out = {};
    std::ifstream ifs(manifestPath);
    if (!ifs) {
        error = "RIFE unapproved manifest";
        return false;
    }
    const std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    uint64_t ver = 0;
    if (!extract_json_u64(raw, "schema_version", ver)) {
        error = "RIFE unapproved manifest";
        return false;
    }
    out.schemaVersion = static_cast<uint32_t>(ver);
    (void)extract_json_bool(raw, "fp8_go", out.fp8Go);
    (void)extract_json_string(raw, "policy", out.policy);

    const auto arrPos = raw.find("\"engines\"");
    if (arrPos == std::string::npos) {
        error = "RIFE unapproved manifest";
        return false;
    }
    const auto openBracket = raw.find('[', arrPos);
    if (openBracket == std::string::npos) {
        error = "RIFE unapproved manifest";
        return false;
    }
    size_t cur = openBracket + 1;
    while (cur < raw.size()) {
        const auto openBrace = raw.find('{', cur);
        const auto closeBracket = raw.find(']', cur);
        if (openBrace == std::string::npos || (closeBracket != std::string::npos && closeBracket < openBrace)) break;
        const auto closeBrace = raw.find('}', openBrace);
        if (closeBrace == std::string::npos) {
            error = "RIFE unapproved manifest";
            return false;
        }
        const std::string_view obj(raw.data() + openBrace, closeBrace - openBrace + 1);
        RifeEngineEntry e;
        uint64_t tmp = 0;
        (void)extract_json_string(obj, "name", e.name);
        (void)extract_json_string(obj, "profile", e.profile);
        (void)extract_json_string(obj, "file", e.file);
        (void)extract_json_string(obj, "sha256", e.sha256);
        (void)extract_json_string(obj, "flowMode", e.flowMode);
        (void)extract_json_string(obj, "precision", e.precision);
        (void)extract_json_string(obj, "tensorPrecision", e.tensorPrecision);
        if (extract_json_u64(obj, "width", tmp)) e.width = static_cast<uint32_t>(tmp);
        if (extract_json_u64(obj, "height", tmp)) e.height = static_cast<uint32_t>(tmp);
        if (extract_json_u64(obj, "padWidth", tmp)) e.padWidth = static_cast<uint32_t>(tmp);
        if (extract_json_u64(obj, "padHeight", tmp)) e.padHeight = static_cast<uint32_t>(tmp);
        (void)extract_json_u64(obj, "sizeBytes", e.sizeBytes);
        (void)extract_json_bool(obj, "approved", e.approved);
        out.engines.push_back(std::move(e));
        cur = closeBrace + 1;
    }
    if (out.engines.empty()) {
        error = "RIFE unapproved manifest";
        return false;
    }
    return true;
}

bool validate_rife_engine_entry(const fs::path& baseDir, const RifeEngineEntry& entry, std::string& error)
{
    if (!entry.approved) {
        error = "RIFE resolution not approved";
        return false;
    }
    if (entry.tensorPrecision != "FP32") {
        error = "RIFE unapproved manifest";
        return false;
    }
    const fs::path enginePath = baseDir / entry.file;
    std::error_code ec;
    const auto fsize = fs::file_size(enginePath, ec);
    if (ec || fsize == 0 || (entry.sizeBytes && fsize != entry.sizeBytes)) {
        error = "RIFE missing or invalid size: " + enginePath.generic_string();
        return false;
    }
    const std::string actual = sha256_file_hex(enginePath, error);
    if (actual.empty()) return false;
    if (actual != entry.sha256) {
        error = "RIFE engine SHA-256 mismatch";
        return false;
    }
    return true;
}

ExclusiveBuildSlot::~ExclusiveBuildSlot() { release(); }

bool ExclusiveBuildSlot::try_acquire(const fs::path& dir, std::string& error)
{
    release();
    std::error_code ec;
    fs::create_directories(dir, ec);
    path_ = dir / "build.lock";
    HANDLE h = CreateFileW(path_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = "Exclusive GPU build slot busy";
        return false;
    }
    lockFile_ = h;
    return true;
}

void ExclusiveBuildSlot::release() noexcept
{
    if (lockFile_ != INVALID_HANDLE_VALUE) {
        CloseHandle(lockFile_);
        lockFile_ = INVALID_HANDLE_VALUE;
    }
}

struct RifeTrtBackend::Impl {
    Gpu& gpu;
    Session session;
    FILE* log{};
    DynApi api;
    TrtLogger logger;
    std::unique_ptr<nvinfer1::IRuntime, TrtDeleter> runtime;
    EngineSlot fullSlot;
    EngineSlot halfSlot;
    bool hasFull{};
    bool hasHalf{};
    bool useHalf{};
    bool autoMode{};
    bool cudaGraphEnabled{};
    bool faulted{};
    bool forceCloseFailure{};

    cudaStream_t stream{};
    int streamPriority{};

    // D3D12 compute resources for RGBA8 <-> FP32 NCHW padding/packing
    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> packPso;
    ComPtr<ID3D12PipelineState> unpackPso;
    ComPtr<ID3D12DescriptorHeap> descHeap;
    UINT descStride{};
    ComPtr<ID3D12GraphicsCommandList> packList;
    ComPtr<ID3D12Fence> packed;
    CUexternalSemaphore packedSem{};
    ComPtr<ID3D12Fence> sharedFence;
    HANDLE sharedFenceHandle{};
    CUexternalSemaphore cudaSem{};
    uint64_t fenceSeq{};

    struct Bank {
        ComPtr<ID3D12CommandAllocator> packAlloc;
        bool reserved{}, retired{};
        SharedBuffer img0;
        SharedBuffer img1;
        std::array<SharedBuffer, max_pair_subframes> out{};
        std::array<void*, max_pair_subframes> tsDev{};
        std::array<cudaEvent_t, max_pair_subframes> subEvents{};
        std::array<cudaEvent_t, 2> benchEvents{};
        std::array<cudaGraphExec_t, max_pair_subframes> graphsFull{};
        std::array<cudaGraphExec_t, max_pair_subframes> graphsHalf{};
        std::array<float, max_pair_subframes> capturedTsFull{};
        std::array<float, max_pair_subframes> capturedTsHalf{};
        uint64_t pairId{};
        uint64_t gpuReadyFence{};
        ComPtr<ID3D12Fence> consumeFence;
        uint64_t consumeValue{};
        uint32_t lastSubmittedSub{};
        bool activeHalf{};
        uint32_t activeCount{};
        uint64_t prevSerial{};
        uint64_t currSerial{};
    };
    std::array<Bank, batch_capacity> banks{};
    uint64_t nextPairId{};
    double lastCudaMs{};
    double lastSubmitMs{};
    double lastStageMs{};
    uint32_t autoOverBudgetStreak{};

    Impl(Gpu& g, const Session& s, FILE* l) : gpu(g), session(s), log(l) { logger.file = l; }

    ~Impl()
    {
        for (auto& b : banks) {
            for (size_t i = 0; i < max_pair_subframes; ++i) {
                if (b.graphsFull[i]) api.cudaGraphExecDestroy(b.graphsFull[i]);
                if (b.graphsHalf[i]) api.cudaGraphExecDestroy(b.graphsHalf[i]);
                if (b.subEvents[i]) api.cudaEventDestroy(b.subEvents[i]);
                if (b.tsDev[i]) api.cudaFree(b.tsDev[i]);
                b.out[i].release(&api);
            }
            for (auto& e : b.benchEvents) if (e) api.cudaEventDestroy(e);
            b.img0.release(&api);
            b.img1.release(&api);
        }
        if (cudaSem) api.cuDestroyExternalSemaphore(cudaSem);
        if (packedSem) api.cuDestroyExternalSemaphore(packedSem);
        if (sharedFenceHandle) CloseHandle(sharedFenceHandle);
        if (stream) api.cudaStreamDestroy(stream);
    }

    bool init_d3d12_pipelines(std::string& error)
    {
        ID3D12Device* dev = gpu.d3d_device();
        D3D12_DESCRIPTOR_RANGE srvRange{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE uavRange{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[3]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &srvRange};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &uavRange};

        D3D12_ROOT_SIGNATURE_DESC rsDesc{3, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> sigBlob, errBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &errBlob)) ||
            FAILED(dev->CreateRootSignature(0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(),
                IID_PPV_ARGS(&rootSig)))) {
            error = "RIFE root signature creation failed";
            return false;
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC pso{};
        pso.pRootSignature = rootSig.Get();
        pso.CS = {rife_pad_color_pack_shader, sizeof(rife_pad_color_pack_shader)};
        if (FAILED(dev->CreateComputePipelineState(&pso, IID_PPV_ARGS(&packPso)))) {
            error = "RIFE pack PSO creation failed";
            return false;
        }
        pso.CS = {rife_pad_color_unpack_shader, sizeof(rife_pad_color_unpack_shader)};
        if (FAILED(dev->CreateComputePipelineState(&pso, IID_PPV_ARGS(&unpackPso)))) {
            error = "RIFE unpack PSO creation failed";
            return false;
        }
        // Descriptor heap: 16 slots per bank * batch_capacity (plenty for pack & unpack passes)
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16 * batch_capacity,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&descHeap)))) {
            error = "RIFE descriptor heap failed";
            return false;
        }
        descStride = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        for (auto& bank : banks) {
            if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&bank.packAlloc)))) {
                error = "RIFE pack allocator creation failed";
                return false;
            }
        }
        if (FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, banks.front().packAlloc.Get(), nullptr,
                IID_PPV_ARGS(&packList))) ||
            FAILED(packList->Close())) {
            error = "RIFE command list creation failed";
            return false;
        }
        return true;
    }

    bool create_shared_buffer(SharedBuffer& buf, size_t bytes, std::string& error)
    {
        ID3D12Device* dev = gpu.d3d_device();
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width = (bytes + 255) & ~size_t(255);
        desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_SHARED, &desc,
                D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buf.d3d)))) {
            error = "RIFE D3D12 shared buffer failed";
            return false;
        }
        if (FAILED(dev->CreateSharedHandle(buf.d3d.Get(), nullptr, GENERIC_ALL, nullptr, &buf.handle))) {
            error = "RIFE D3D12 shared handle failed";
            return false;
        }
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC mh{};
        mh.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
        mh.handle.win32.handle = buf.handle;
        mh.size = desc.Width;
        mh.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
        if (api.cuImportExternalMemory(&buf.extMem, &mh) != CUDA_SUCCESS) {
            error = "RIFE cuImportExternalMemory failed";
            return false;
        }
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd{};
        bd.size = bytes;
        if (api.cuExternalMemoryGetMappedBuffer(&buf.cudaPtr, buf.extMem, &bd) != CUDA_SUCCESS) {
            error = "RIFE cuExternalMemoryGetMappedBuffer failed";
            return false;
        }
        buf.bytes = bytes;
        return true;
    }

    int select_cuda_device() const noexcept
    {
        int count = 0;
        if (api.cuInit(0) != CUDA_SUCCESS || api.cuDeviceGetCount(&count) != CUDA_SUCCESS || count <= 0)
            return 0;
        for (int i = 0; i < count; ++i) {
            CUdevice dev{};
            char luid[8]{};
            unsigned int nodeMask = 0;
            if (api.cuDeviceGet(&dev, i) == CUDA_SUCCESS &&
                api.cuDeviceGetLuid(luid, &nodeMask, dev) == CUDA_SUCCESS) {
                if (std::memcmp(luid, &session.adapter, sizeof(LUID)) == 0) return i;
            }
        }
        return 0;
    }

    bool load_engine(const fs::path& dir, const RifeEngineEntry& entry, EngineSlot& slot, std::string& error)
    {
        if (!validate_rife_engine_entry(dir, entry, error)) return false;
        const fs::path enginePath = dir / entry.file;
        std::ifstream ifs(enginePath, std::ios::binary | std::ios::ate);
        const auto sz = ifs.tellg();
        if (sz <= 0) {
            error = "RIFE missing or invalid size: " + enginePath.generic_string();
            return false;
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(sz));
        ifs.seekg(0);
        ifs.read(reinterpret_cast<char*>(bytes.data()), sz);
        slot.engine.reset(runtime->deserializeCudaEngine(bytes.data(), bytes.size()));
        if (!slot.engine) {
            error = "RIFE failed to deserialize TRT engine";
            return false;
        }
        slot.context.reset(slot.engine->createExecutionContext());
        if (!slot.context) {
            error = "RIFE failed to create TRT context";
            return false;
        }
        slot.entry = entry;
        return true;
    }

    bool run_trt_inference(EngineSlot& slot, CUdeviceptr img0, CUdeviceptr img1, void* tsDev, CUdeviceptr outPtr,
        cudaStream_t s) noexcept
    {
        auto* ctx = slot.context.get();
        if (!ctx->setTensorAddress(slot.img0Name.c_str(), reinterpret_cast<void*>(img0)) ||
            !ctx->setTensorAddress(slot.img1Name.c_str(), reinterpret_cast<void*>(img1)) ||
            !ctx->setTensorAddress(slot.timestepName.c_str(), tsDev) ||
            !ctx->setTensorAddress(slot.outputName.c_str(), reinterpret_cast<void*>(outPtr))) {
            return false;
        }
        return ctx->enqueueV3(s);
    }
};

RifeTrtBackend::RifeTrtBackend(Gpu& gpu, const Session& session, const fs::path& rifeDir,
    const fs::path& trtBinDir, FILE* log)
    : p_(std::make_unique<Impl>(gpu, session, log))
{
    if (session.backend != Backend::RifeTrt) {
        error_ = "RIFE backend not selected";
        p_->faulted = true;
        return;
    }
    if (session.width == 0 || session.height == 0) {
        error_ = "RIFE requires SDR RGBA8 Rec.709";
        p_->faulted = true;
        return;
    }

    RifeEngineManifest manifest;
    const fs::path manifestPath = rifeDir / "rife-engines.json";
    if (!load_rife_manifest(manifestPath, manifest, error_)) {
        p_->faulted = true;
        return;
    }

    // Policy enforcement: when fp8_go is false, no 1440p engine may ever be admitted.
    auto findEntry = [&](const char* mode) -> const RifeEngineEntry* {
        for (const auto& e : manifest.engines) {
            if (e.width == session.width && e.height == session.height && e.flowMode == mode) {
                return &e;
            }
        }
        return nullptr;
    };
    const auto* fullCandidate = findEntry("full");
    const auto* halfCandidate = findEntry("half");
    auto allowedForRes = [&](const RifeEngineEntry* e) -> bool {
        if (!e || !e->approved) return false;
        if (!manifest.fp8Go && (e->profile == "1440p" || e->height >= 1440)) return false;
        return true;
    };

    const RifeFlowMode mode = static_cast<RifeFlowMode>(session.rifeFlowMode);
    const bool needFull = (mode == RifeFlowMode::Full || mode == RifeFlowMode::Auto) && allowedForRes(fullCandidate);
    const bool needHalf = (mode == RifeFlowMode::Half || mode == RifeFlowMode::Auto) && allowedForRes(halfCandidate);
    if ((mode == RifeFlowMode::Full && !needFull) ||
        (mode == RifeFlowMode::Half && !needHalf) ||
        (!needFull && !needHalf)) {
        error_ = "RIFE resolution not approved";
        p_->faulted = true;
        return;
    }

    // Validate checksums and engine sizes BEFORE touching CUDA/TRT runtime.
    if (needFull && !validate_rife_engine_entry(rifeDir, *fullCandidate, error_)) {
        p_->faulted = true;
        return;
    }
    if (needHalf && !validate_rife_engine_entry(rifeDir, *halfCandidate, error_)) {
        p_->faulted = true;
        return;
    }

    if (!p_->api.load(trtBinDir, error_)) {
        p_->faulted = true;
        return;
    }
    if (p_->api.initPlugins) (void)p_->api.initPlugins(&p_->logger, "");

    const int devIdx = p_->select_cuda_device();
    if (p_->api.cudaSetDevice(devIdx) != cudaSuccess) {
        error_ = "RIFE cudaSetDevice failed";
        p_->faulted = true;
        return;
    }
    const int wantedPrio = (session.prioritySplitMode == 1 || session.prioritySplitMode == 3 || session.prioritySplitMode == 4) ? -1 : 0;
    if (p_->api.cudaStreamCreateWithPriority(&p_->stream, cudaStreamNonBlocking, wantedPrio) != cudaSuccess) {
        error_ = "RIFE cudaStreamCreateWithPriority failed";
        p_->faulted = true;
        return;
    }
    (void)p_->api.cudaStreamGetPriority(p_->stream, &p_->streamPriority);

    p_->runtime.reset(static_cast<nvinfer1::IRuntime*>(
        p_->api.createRuntime(&p_->logger, NV_TENSORRT_VERSION)));
    if (!p_->runtime) {
        error_ = "RIFE createInferRuntime failed";
        p_->faulted = true;
        return;
    }

    if (needFull) {
        if (!p_->load_engine(rifeDir, *fullCandidate, p_->fullSlot, error_)) {
            p_->faulted = true;
            return;
        }
        p_->hasFull = true;
    }
    if (needHalf) {
        if (!p_->load_engine(rifeDir, *halfCandidate, p_->halfSlot, error_)) {
            p_->faulted = true;
            return;
        }
        p_->hasHalf = true;
    }
    p_->autoMode = (mode == RifeFlowMode::Auto);
    p_->useHalf = (mode == RifeFlowMode::Half) || (p_->autoMode && !p_->hasFull);
    p_->cudaGraphEnabled = (session.cudaGraphEnabled != 0);

    if (!p_->init_d3d12_pipelines(error_)) {
        p_->faulted = true;
        return;
    }

    ID3D12Device* dev = gpu.d3d_device();
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&p_->sharedFence))) ||
        FAILED(dev->CreateSharedHandle(p_->sharedFence.Get(), nullptr, GENERIC_ALL, nullptr, &p_->sharedFenceHandle))) {
        error_ = "RIFE D3D12 shared fence failed";
        p_->faulted = true;
        return;
    }
    CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC sh{};
    sh.type = CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;
    sh.handle.win32.handle = p_->sharedFenceHandle;
    if (p_->api.cuImportExternalSemaphore(&p_->cudaSem, &sh) != CUDA_SUCCESS) {
        error_ = "RIFE cuImportExternalSemaphore failed";
        p_->faulted = true;
        return;
    }

    // Separate producer timelines: packing B/C must never signal completion
    // of A/B's CUDA output before TensorRT has written it.
    Handle packedHandle;
    if (FAILED(dev->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&p_->packed))) ||
        FAILED(dev->CreateSharedHandle(p_->packed.Get(), nullptr, GENERIC_ALL, nullptr, &packedHandle.h))) {
        error_ = "RIFE pack fence creation failed";
        p_->faulted = true;
        return;
    }
    sh.handle.win32.handle = packedHandle.h;
    if (p_->api.cuImportExternalSemaphore(&p_->packedSem, &sh) != CUDA_SUCCESS) {
        error_ = "RIFE pack fence import failed";
        p_->faulted = true;
        return;
    }
    const EngineSlot& primary = p_->useHalf ? p_->halfSlot : p_->fullSlot;
    const size_t tensorBytes = size_t{3} * primary.entry.padWidth * primary.entry.padHeight * sizeof(float);
    for (auto& b : p_->banks) {
        if (!p_->create_shared_buffer(b.img0, tensorBytes, error_) ||
            !p_->create_shared_buffer(b.img1, tensorBytes, error_)) {
            p_->faulted = true;
            return;
        }
        for (size_t s = 0; s < max_pair_subframes; ++s) {
            if (s < max_multiplier - 1) {
                if (!p_->create_shared_buffer(b.out[s], tensorBytes, error_)) {
                    p_->faulted = true;
                    return;
                }
            }
            if (p_->api.cudaMalloc(&b.tsDev[s], sizeof(float)) != cudaSuccess ||
                p_->api.cudaEventCreateWithFlags(&b.subEvents[s], cudaEventDisableTiming) != cudaSuccess) {
                error_ = "RIFE CUDA subframe allocation failed";
                p_->faulted = true;
                return;
            }
        }
        for (auto& ev : b.benchEvents) {
            if (p_->api.cudaEventCreateWithFlags(&ev, 0) != cudaSuccess) {
                error_ = "RIFE CUDA timing event failed";
                p_->faulted = true;
                return;
            }
        }
    }
    if (p_->log) {
        std::fprintf(p_->log, "event=rife_initialized mode=%s cuda_graph=%d stream_prio=%d\n",
            active_flow_mode().c_str(), p_->cudaGraphEnabled ? 1 : 0, p_->streamPriority);
    }
}

RifeTrtBackend::~RifeTrtBackend()
{
    if (!close() && p_ && p_->log) {
        std::fprintf(p_->log, "event=rife_destructor_close_failed error=%s\n", error_.c_str());
    }
}

bool RifeTrtBackend::faulted() const noexcept { return !p_ || p_->faulted; }

std::string RifeTrtBackend::active_flow_mode() const
{
    if (!p_) return "faulted";
    return p_->useHalf ? "half" : "full";
}

double RifeTrtBackend::last_cuda_event_ms() const noexcept { return p_ ? p_->lastCudaMs : 0.0; }
double RifeTrtBackend::last_cpu_submit_ms() const noexcept { return p_ ? p_->lastSubmitMs : 0.0; }
double RifeTrtBackend::last_stage_ms() const noexcept { return p_ ? p_->lastStageMs : 0.0; }
int RifeTrtBackend::stream_priority() const noexcept { return p_ ? p_->streamPriority : 0; }
void RifeTrtBackend::force_close_failure_for_test() noexcept { if (p_) p_->forceCloseFailure = true; }

std::optional<uint32_t> RifeTrtBackend::try_reserve_bank() noexcept
{
    if (faulted()) return {};
    const auto produced = p_->sharedFence->GetCompletedValue();
    if (produced == UINT64_MAX) return {};
    for (uint32_t i = 0; i < batch_capacity; ++i) {
        const auto index = static_cast<uint32_t>((p_->nextPairId + i) % batch_capacity);
        auto& bank = p_->banks[index];
        if (bank.reserved || (bank.pairId && !bank.retired) || produced < bank.gpuReadyFence) continue;
        if (bank.consumeFence) {
            const auto done = bank.consumeFence->GetCompletedValue();
            if (done == UINT64_MAX || done < bank.consumeValue) continue;
        }
        bank.reserved = true;
        return index;
    }
    return {};
}

void RifeTrtBackend::release_reserved_bank(uint32_t index) noexcept
{
    if (p_ && index < batch_capacity) p_->banks[index].reserved = false;
}

std::optional<FgPairTicket> RifeTrtBackend::submit_pair(const FgPairDesc& pair, unsigned prevIndex, unsigned currIndex)
{
    if (faulted() || !pair.prevTex || !pair.currTex || pair.discontinuity) return {};

    const auto prevDesc = pair.prevTex->GetDesc();
    const auto currDesc = pair.currTex->GetDesc();
    if (prevDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || currDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM ||
        prevDesc.Width != p_->session.width || prevDesc.Height != p_->session.height ||
        currDesc.Width != p_->session.width || currDesc.Height != p_->session.height) {
        error_ = "RIFE non-SDR or invalid input texture";
        p_->faulted = true;
        return {};
    }

    uint32_t subCount = pair.plan.count;
    std::array<float, max_pair_subframes> timesteps{};
    uint32_t mult = pair.effectiveMultiplier ? pair.effectiveMultiplier : 2;
    if (subCount > 0) {
        subCount = std::min<uint32_t>(subCount, max_multiplier - 1);
        for (uint32_t i = 0; i < subCount; ++i) timesteps[i] = pair.plan.timesteps[i];
    } else {
        mult = std::clamp<uint32_t>(mult, 2, max_multiplier);
        subCount = mult - 1;
        for (uint32_t i = 0; i < subCount; ++i) {
            timesteps[i] = static_cast<float>(i + 1) / static_cast<float>(mult);
        }
    }
    if (subCount == 0) return {};

    if (p_->autoMode && p_->hasFull && p_->hasHalf && p_->autoOverBudgetStreak >= 3) {
        p_->useHalf = true;
    }
    EngineSlot& activeSlot = p_->useHalf ? p_->halfSlot : p_->fullSlot;
    const auto reservation = pair.reservedBank ? pair.reservedBank : try_reserve_bank();
    if (!reservation || *reservation >= batch_capacity || !p_->banks[*reservation].reserved) return {};
    const auto bankIdx = *reservation;
    auto& bank = p_->banks[bankIdx];
    bank.reserved = bank.retired = false;
    bank.pairId = ++p_->nextPairId;
    bank.activeHalf = p_->useHalf;
    bank.activeCount = subCount;
    bank.lastSubmittedSub = subCount;
    bank.consumeFence = nullptr;
    bank.consumeValue = 0;
    bank.prevSerial = pair.prevSerial;
    bank.currSerial = pair.currSerial;

    const uint64_t submitStart = now_ns();
    const uint64_t stageStart = submitStart;

    ID3D12Device* dev = p_->gpu.d3d_device();
    const DescriptorStager stager(dev);
    const auto heapCpu = p_->descHeap->GetCPUDescriptorHandleForHeapStart();
    const auto heapGpu = p_->descHeap->GetGPUDescriptorHandleForHeapStart();
    const UINT baseSlot = bankIdx * 16;

    auto cpuAt = [&](UINT idx) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{heapCpu.ptr + SIZE_T{idx} * p_->descStride};
    };
    auto gpuAt = [&](UINT idx) {
        return D3D12_GPU_DESCRIPTOR_HANDLE{heapGpu.ptr + SIZE_T{idx} * p_->descStride};
    };

    // Prepare descriptors: [0]=prev SRV, [1]=img0 RAW UAV, [2]=curr SRV, [3]=img1 RAW UAV
    stager.write_srv(pair.prevTex, nullptr, cpuAt(baseSlot + 0));
    stager.write_srv(pair.currTex, nullptr, cpuAt(baseSlot + 2));

    auto writeRawUav = [&](ID3D12Resource* res, size_t bytes, UINT slotIdx) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R32_TYPELESS;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer.NumElements = static_cast<UINT>(bytes / 4);
        uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        ComPtr<ID3D12DescriptorHeap> tmp;
        D3D12_DESCRIPTOR_HEAP_DESC td{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (SUCCEEDED(dev->CreateDescriptorHeap(&td, IID_PPV_ARGS(&tmp)))) {
            const auto src = tmp->GetCPUDescriptorHandleForHeapStart();
            dev->CreateUnorderedAccessView(res, nullptr, &uav, src);
            dev->CopyDescriptorsSimple(1, cpuAt(slotIdx), src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
    };
    writeRawUav(bank.img0.d3d.Get(), bank.img0.bytes, baseSlot + 1);
    writeRawUav(bank.img1.d3d.Get(), bank.img1.bytes, baseSlot + 3);

    if (FAILED(bank.packAlloc->Reset()) || FAILED(p_->packList->Reset(bank.packAlloc.Get(), p_->packPso.Get()))) {
        error_ = "RIFE D3D12 command list reset failed";
        p_->faulted = true;
        return {};
    }
    ID3D12DescriptorHeap* heaps[] = {p_->descHeap.Get()};
    p_->packList->SetDescriptorHeaps(1, heaps);
    p_->packList->SetComputeRootSignature(p_->rootSig.Get());
    const uint32_t dims[4]{activeSlot.entry.width, activeSlot.entry.height, activeSlot.entry.padWidth,
        activeSlot.entry.padHeight};
    p_->packList->SetComputeRoot32BitConstants(0, 4, dims, 0);

    D3D12_RESOURCE_BARRIER pre[4]{};
    pre[0].Transition = {pair.prevTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    pre[1].Transition = {pair.currTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    pre[2].Transition = {bank.img0.d3d.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    pre[3].Transition = {bank.img1.d3d.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    p_->packList->ResourceBarrier(4, pre);

    const UINT gx = (activeSlot.entry.padWidth + 15) / 16;
    const UINT gy = (activeSlot.entry.padHeight + 15) / 16;
    p_->packList->SetComputeRootDescriptorTable(1, gpuAt(baseSlot + 0));
    p_->packList->SetComputeRootDescriptorTable(2, gpuAt(baseSlot + 1));
    p_->packList->Dispatch(gx, gy, 1);

    p_->packList->SetComputeRootDescriptorTable(1, gpuAt(baseSlot + 2));
    p_->packList->SetComputeRootDescriptorTable(2, gpuAt(baseSlot + 3));
    p_->packList->Dispatch(gx, gy, 1);

    D3D12_RESOURCE_BARRIER post[4] = {pre[0], pre[1], pre[2], pre[3]};
    for (auto& b : post) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    p_->packList->ResourceBarrier(4, post);
    if (FAILED(p_->packList->Close())) {
        error_ = "RIFE pack list close failed";
        p_->faulted = true;
        return {};
    }
    ID3D12CommandList* lists[] = {p_->packList.Get()};
    p_->gpu.drawQueue->ExecuteCommandLists(1, lists);
    p_->gpu.mark_external_inputs_read(prevIndex, currIndex);
    const uint64_t d3dReadyVal = ++p_->fenceSeq;
    if (FAILED(p_->gpu.drawQueue->Signal(p_->packed.Get(), d3dReadyVal))) {
        error_ = "RIFE shared fence signal failed";
        p_->faulted = true;
        return {};
    }
    const uint64_t stageEnd = now_ns();
    p_->lastStageMs = static_cast<double>(stageEnd - stageStart) / 1e6;
    if (pair.onStageQueued) pair.onStageQueued();

    CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};
    wp.params.fence.value = d3dReadyVal;
    if (p_->api.cuWaitExternalSemaphoresAsync(&p_->packedSem, &wp, 1, reinterpret_cast<CUstream>(p_->stream)) != CUDA_SUCCESS) {
        error_ = "RIFE CUDA wait semaphore failed";
        p_->faulted = true;
        return {};
    }

    p_->api.cudaEventRecord(bank.benchEvents[0], p_->stream);
    for (uint32_t s = 0; s < subCount; ++s) {
        p_->api.cudaMemcpyAsync(bank.tsDev[s], &timesteps[s], sizeof(float), cudaMemcpyHostToDevice, p_->stream);
        bool enqueued = false;
        if (p_->cudaGraphEnabled) {
            if (!replay_pair_graph(bankIdx, s, timesteps[s], p_->stream)) {
                if (capture_pair_graph(bankIdx, s, timesteps[s], p_->stream)) {
                    enqueued = replay_pair_graph(bankIdx, s, timesteps[s], p_->stream);
                }
            } else {
                enqueued = true;
            }
        }
        if (!enqueued) {
            if (!p_->run_trt_inference(activeSlot, bank.img0.cudaPtr, bank.img1.cudaPtr, bank.tsDev[s],
                    bank.out[s].cudaPtr, p_->stream)) {
                error_ = "RIFE TRT enqueueV3 failed";
                p_->faulted = true;
                return {};
            }
        }
        p_->api.cudaEventRecord(bank.subEvents[s], p_->stream);
    }
    p_->api.cudaEventRecord(bank.benchEvents[1], p_->stream);

    bank.gpuReadyFence = ++p_->fenceSeq;
    CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};
    sp.params.fence.value = bank.gpuReadyFence;
    if (p_->api.cuSignalExternalSemaphoresAsync(&p_->cudaSem, &sp, 1, reinterpret_cast<CUstream>(p_->stream)) != CUDA_SUCCESS) {
        error_ = "RIFE CUDA signal semaphore failed";
        p_->faulted = true;
        return {};
    }

    const uint64_t endNs = now_ns();
    p_->lastSubmitMs = static_cast<double>(endNs - submitStart) / 1e6;
    if (pair.onEnqueued) pair.onEnqueued(endNs - submitStart, endNs);

    return FgPairTicket{bank.pairId, prevIndex, currIndex, mult, subCount, bankIdx};
}

bool RifeTrtBackend::subframe_ready(const FgPairTicket& ticket, uint32_t sub)
{
    if (faulted() || ticket.slotParity >= batch_capacity || sub == 0 || sub > max_pair_subframes) return false;
    auto& bank = p_->banks[ticket.slotParity];
    if (bank.pairId != ticket.pairId || bank.retired || sub > bank.lastSubmittedSub) return false;
    if (p_->sharedFence->GetCompletedValue() < bank.gpuReadyFence &&
        p_->api.cudaEventQuery(bank.subEvents[sub - 1]) != cudaSuccess) {
        return false;
    }
    if (sub == bank.lastSubmittedSub && p_->api.cudaEventQuery(bank.benchEvents[1]) == cudaSuccess) {
        float ms = 0.0f;
        if (p_->api.cudaEventElapsedTime(&ms, bank.benchEvents[0], bank.benchEvents[1]) == cudaSuccess) {
            p_->lastCudaMs = static_cast<double>(ms);
            if (p_->autoMode && !p_->useHalf && ms > 8.5f) ++p_->autoOverBudgetStreak;
            else if (ms <= 8.5f) p_->autoOverBudgetStreak = 0;
        }
    }
    return true;
}

void RifeTrtBackend::retire_pair(const FgPairTicket& ticket, ID3D12Fence* consumeFence, uint64_t consumeValue) noexcept
{
    if (!p_ || ticket.slotParity >= batch_capacity) return;
    auto& bank = p_->banks[ticket.slotParity];
    if (bank.pairId != ticket.pairId || bank.retired) return;
    bank.retired = true;
    bank.consumeFence = consumeFence;
    bank.consumeValue = consumeValue;
}

bool RifeTrtBackend::retired_work_complete(const FgPairTicket& ticket)
{
    if (faulted()) return false;
    if (ticket.slotParity >= batch_capacity) return true;
    const auto& bank = p_->banks[ticket.slotParity];
    if (bank.pairId != ticket.pairId) return true;
    const auto produced = p_->sharedFence->GetCompletedValue();
    if (!bank.retired || produced == UINT64_MAX || produced < bank.gpuReadyFence) return false;
    if (bank.consumeFence) {
        const auto done = bank.consumeFence->GetCompletedValue();
        if (done == UINT64_MAX || done < bank.consumeValue) return false;
    }
    return true;
}

void RifeTrtBackend::resolve_subframe(ID3D12GraphicsCommandList* cmd, const FgPairTicket& ticket,
    ID3D12Resource* outTex, uint32_t sub)
{
    if (faulted() || !cmd || !outTex || ticket.slotParity >= batch_capacity || sub == 0 ||
        sub > max_multiplier - 1) return;
    const auto& bank = p_->banks[ticket.slotParity];
    if (bank.pairId != ticket.pairId || bank.retired || sub > bank.lastSubmittedSub) return;
    check(p_->gpu.drawQueue->Wait(p_->sharedFence.Get(), bank.gpuReadyFence), "RIFE output wait");

    ID3D12Device* dev = p_->gpu.d3d_device();
    const DescriptorStager stager(dev);
    const auto heapCpu = p_->descHeap->GetCPUDescriptorHandleForHeapStart();
    const auto heapGpu = p_->descHeap->GetGPUDescriptorHandleForHeapStart();
    const UINT baseSlot = ticket.slotParity * 16 + 4 + (sub - 1) * 2;
    auto cpuAt = [&](UINT idx) {
        return D3D12_CPU_DESCRIPTOR_HANDLE{heapCpu.ptr + SIZE_T{idx} * p_->descStride};
    };
    auto gpuAt = [&](UINT idx) {
        return D3D12_GPU_DESCRIPTOR_HANDLE{heapGpu.ptr + SIZE_T{idx} * p_->descStride};
    };

    const auto& buf = bank.out[sub - 1];
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = DXGI_FORMAT_R32_TYPELESS;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Buffer.NumElements = static_cast<UINT>(buf.bytes / 4);
    srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    stager.write_srv(buf.d3d.Get(), &srv, cpuAt(baseSlot + 0));
    stager.write_uav(outTex, cpuAt(baseSlot + 1));

    ID3D12DescriptorHeap* heaps[] = {p_->descHeap.Get()};
    cmd->SetDescriptorHeaps(1, heaps);
    cmd->SetComputeRootSignature(p_->rootSig.Get());
    cmd->SetPipelineState(p_->unpackPso.Get());

    const EngineSlot& slot = bank.activeHalf ? p_->halfSlot : p_->fullSlot;
    const uint32_t dims[4]{slot.entry.width, slot.entry.height, slot.entry.padWidth, slot.entry.padHeight};
    cmd->SetComputeRoot32BitConstants(0, 4, dims, 0);

    D3D12_RESOURCE_BARRIER pre[2]{};
    pre[0].Transition = {buf.d3d.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
    pre[1].Transition = {outTex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    cmd->ResourceBarrier(2, pre);

    cmd->SetComputeRootDescriptorTable(1, gpuAt(baseSlot + 0));
    cmd->SetComputeRootDescriptorTable(2, gpuAt(baseSlot + 1));
    cmd->Dispatch((slot.entry.width + 15) / 16, (slot.entry.height + 15) / 16, 1);

    D3D12_RESOURCE_BARRIER post[2] = {pre[0], pre[1]};
    for (auto& b : post) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    cmd->ResourceBarrier(2, post);
}

void RifeTrtBackend::synchronize()
{
    if (!p_ || p_->faulted || !p_->stream) return;
    if (p_->api.cudaStreamSynchronize(p_->stream) != cudaSuccess ||
        FAILED(p_->gpu.d3d_device()->GetDeviceRemovedReason())) {
        error_ = "RIFE synchronize failed";
        p_->faulted = true;
    }
}

bool RifeTrtBackend::close() noexcept
{
    if (!p_) return true;
    // A failed close is terminal: the destructor must not retry the same
    // bounded waits after a drain failure already reported them.
    if (closeAttempted_) return false;
    closeAttempted_ = true;
    try {
        if (p_->forceCloseFailure || FAILED(p_->gpu.d3d_device()->GetDeviceRemovedReason())) {
            error_ = "RIFE close drain failure on removed or stalled device";
            p_->faulted = true;
            return false;
        }
        if (p_->stream && p_->api.cudaStreamSynchronize && p_->api.cudaStreamSynchronize(p_->stream) != cudaSuccess) {
            error_ = "RIFE CUDA stream drain failed";
            p_->faulted = true;
            return false;
        }
        p_.reset();
        return true;
    } catch (...) {
        p_->faulted = true;
        return false;
    }
}

bool RifeTrtBackend::supports_cuda_graph() const noexcept
{
    return p_ && !p_->faulted && p_->cudaGraphEnabled;
}

bool RifeTrtBackend::capture_pair_graph(size_t bankIdx, uint32_t subIndex, float timestep, void* rawStream)
{
    if (!supports_cuda_graph() || bankIdx >= batch_capacity || subIndex >= max_pair_subframes) return false;
    auto& bank = p_->banks[bankIdx];
    auto* stream = rawStream ? static_cast<cudaStream_t>(rawStream) : p_->stream;
    EngineSlot& slot = p_->useHalf ? p_->halfSlot : p_->fullSlot;
    auto& slotGraph = p_->useHalf ? bank.graphsHalf[subIndex] : bank.graphsFull[subIndex];
    if (slotGraph) {
        p_->api.cudaGraphExecDestroy(slotGraph);
        slotGraph = nullptr;
    }
    p_->api.cudaMemcpyAsync(bank.tsDev[subIndex], &timestep, sizeof(float), cudaMemcpyHostToDevice, stream);
    cudaGraph_t graph{};
    if (p_->api.cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal) != cudaSuccess) return false;
    const bool enq = p_->run_trt_inference(slot, bank.img0.cudaPtr, bank.img1.cudaPtr, bank.tsDev[subIndex],
        bank.out[subIndex].cudaPtr, stream);
    if (p_->api.cudaStreamEndCapture(stream, &graph) != cudaSuccess || !enq) {
        if (graph) p_->api.cudaGraphDestroy(graph);
        return false;
    }
    const bool instOk = p_->api.cudaGraphInstantiate(&slotGraph, graph, 0) == cudaSuccess;
    p_->api.cudaGraphDestroy(graph);
    if (!instOk) {
        slotGraph = nullptr;
        return false;
    }
    if (p_->useHalf) bank.capturedTsHalf[subIndex] = timestep;
    else bank.capturedTsFull[subIndex] = timestep;
    return true;
}

bool RifeTrtBackend::replay_pair_graph(size_t bankIdx, uint32_t subIndex, float timestep, void* rawStream)
{
    if (!supports_cuda_graph() || bankIdx >= batch_capacity || subIndex >= max_pair_subframes) return false;
    auto& bank = p_->banks[bankIdx];
    auto* stream = rawStream ? static_cast<cudaStream_t>(rawStream) : p_->stream;
    auto* slotGraph = p_->useHalf ? bank.graphsHalf[subIndex] : bank.graphsFull[subIndex];
    if (!slotGraph) return false;
    const float capturedTs = p_->useHalf ? bank.capturedTsHalf[subIndex] : bank.capturedTsFull[subIndex];
    if (capturedTs != timestep) {
        p_->api.cudaMemcpyAsync(bank.tsDev[subIndex], &timestep, sizeof(float), cudaMemcpyHostToDevice, stream);
    }
    return p_->api.cudaGraphLaunch(slotGraph, stream) == cudaSuccess;
}

} // namespace nr::fg::vfg
