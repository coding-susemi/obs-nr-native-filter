// SPDX-License-Identifier: GPL-3.0-only
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#pragma warning(push)
#pragma warning(disable : 4100 4996)
#include <NvInfer.h>
#include <NvOnnxParser.h>
#include <cuda_runtime.h>
#pragma warning(pop)

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace {
namespace fs = std::filesystem;

class Logger final : public nvinfer1::ILogger {
public:
    bool verbose{};
    void log(Severity severity, char const* msg) noexcept override
    {
        if (!verbose && severity > Severity::kWARNING) return;
        const char* tag = "INFO";
        switch (severity) {
        case Severity::kINTERNAL_ERROR: tag = "INTERNAL"; break;
        case Severity::kERROR: tag = "ERROR"; break;
        case Severity::kWARNING: tag = "WARN"; break;
        case Severity::kINFO: tag = "INFO"; break;
        case Severity::kVERBOSE: tag = "VERBOSE"; break;
        }
        std::fprintf(stderr, "[trt:%s] %s\n", tag, msg ? msg : "");
    }
};

struct TrtModuleDeleter {
    template <class T>
    void operator()(T* ptr) const noexcept
    {
        delete ptr;
    }
};

struct TrtLoader {
    HMODULE cudart{};
    HMODULE plugin{};
    HMODULE nvinfer{};
    HMODULE parser{};
    HMODULE builderRes{};

    using CreateBuilderFn = void* (*)(void*, int32_t);
    using CreateRuntimeFn = void* (*)(void*, int32_t);
    using CreateParserFn = void* (*)(void*, void*, int32_t);
    using InitPluginsFn = bool (*)(void*, char const*);
    using CudaMallocFn = cudaError_t (*)(void**, size_t);
    using CudaFreeFn = cudaError_t (*)(void*);
    using CudaMemsetFn = cudaError_t (*)(void*, int, size_t);
    using CudaMemcpyFn = cudaError_t (*)(void*, const void*, size_t, cudaMemcpyKind);
    using CudaStreamCreateFn = cudaError_t (*)(cudaStream_t*);
    using CudaStreamDestroyFn = cudaError_t (*)(cudaStream_t);
    using CudaStreamSyncFn = cudaError_t (*)(cudaStream_t);
    using CudaEventCreateFn = cudaError_t (*)(cudaEvent_t*);
    using CudaEventDestroyFn = cudaError_t (*)(cudaEvent_t);
    using CudaEventRecordFn = cudaError_t (*)(cudaEvent_t, cudaStream_t);
    using CudaEventElapsedFn = cudaError_t (*)(float*, cudaEvent_t, cudaEvent_t);

    CreateBuilderFn createBuilder{};
    CreateRuntimeFn createRuntime{};
    CreateParserFn createParser{};
    InitPluginsFn initPlugins{};
    CudaMallocFn cudaMalloc{};
    CudaFreeFn cudaFree{};
    CudaMemsetFn cudaMemset{};
    CudaMemcpyFn cudaMemcpy{};
    CudaStreamCreateFn streamCreate{};
    CudaStreamDestroyFn streamDestroy{};
    CudaStreamSyncFn streamSync{};
    CudaEventCreateFn eventCreate{};
    CudaEventDestroyFn eventDestroy{};
    CudaEventRecordFn eventRecord{};
    CudaEventElapsedFn eventElapsed{};

    ~TrtLoader()
    {
        if (parser) FreeLibrary(parser);
        if (builderRes) FreeLibrary(builderRes);
        if (nvinfer) FreeLibrary(nvinfer);
        if (plugin) FreeLibrary(plugin);
        if (cudart) FreeLibrary(cudart);
    }

    bool load(const fs::path& trtBinDir, std::string& error)
    {
        if (!trtBinDir.empty()) SetDllDirectoryW(trtBinDir.c_str());
        auto loadDll = [&](const wchar_t* name, bool required) -> HMODULE {
            const fs::path full = trtBinDir.empty() ? fs::path(name) : (trtBinDir / name);
            HMODULE mod = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (!mod && !trtBinDir.empty()) mod = LoadLibraryW(name);
            if (!mod && required) error = "Failed to load DLL: " + fs::path(name).string();
            return mod;
        };
        cudart = loadDll(L"cudart64_12.dll", true);
        if (!cudart) return false;
        nvinfer = loadDll(L"nvinfer_10.dll", true);
        if (!nvinfer) return false;
        plugin = loadDll(L"nvinfer_plugin_10.dll", true);
        if (!plugin) return false;
        builderRes = loadDll(L"nvinfer_builder_resource_10.dll", true);
        if (!builderRes) return false;
        parser = loadDll(L"nvonnxparser_10.dll", true);
        if (!parser) return false;

        createBuilder = reinterpret_cast<CreateBuilderFn>(GetProcAddress(nvinfer, "createInferBuilder_INTERNAL"));
        createRuntime = reinterpret_cast<CreateRuntimeFn>(GetProcAddress(nvinfer, "createInferRuntime_INTERNAL"));
        createParser = reinterpret_cast<CreateParserFn>(GetProcAddress(parser, "createNvOnnxParser_INTERNAL"));
        initPlugins = reinterpret_cast<InitPluginsFn>(GetProcAddress(plugin, "initLibNvInferPlugins"));
        cudaMalloc = reinterpret_cast<CudaMallocFn>(GetProcAddress(cudart, "cudaMalloc"));
        cudaFree = reinterpret_cast<CudaFreeFn>(GetProcAddress(cudart, "cudaFree"));
        cudaMemset = reinterpret_cast<CudaMemsetFn>(GetProcAddress(cudart, "cudaMemset"));
        cudaMemcpy = reinterpret_cast<CudaMemcpyFn>(GetProcAddress(cudart, "cudaMemcpy"));
        streamCreate = reinterpret_cast<CudaStreamCreateFn>(GetProcAddress(cudart, "cudaStreamCreate"));
        streamDestroy = reinterpret_cast<CudaStreamDestroyFn>(GetProcAddress(cudart, "cudaStreamDestroy"));
        streamSync = reinterpret_cast<CudaStreamSyncFn>(GetProcAddress(cudart, "cudaStreamSynchronize"));
        eventCreate = reinterpret_cast<CudaEventCreateFn>(GetProcAddress(cudart, "cudaEventCreate"));
        eventDestroy = reinterpret_cast<CudaEventDestroyFn>(GetProcAddress(cudart, "cudaEventDestroy"));
        eventRecord = reinterpret_cast<CudaEventRecordFn>(GetProcAddress(cudart, "cudaEventRecord"));
        eventElapsed = reinterpret_cast<CudaEventElapsedFn>(GetProcAddress(cudart, "cudaEventElapsedTime"));
        if (!createBuilder || !createRuntime || !createParser || !cudaMalloc || !cudaFree || !cudaMemset ||
            !cudaMemcpy || !streamCreate || !streamDestroy || !streamSync || !eventCreate || !eventDestroy ||
            !eventRecord || !eventElapsed) {
            error = "Missing required TensorRT/CUDA exports";
            return false;
        }
        return true;
    }
};

std::string json_escape(std::string_view s)
{
    std::string out;
    out.reserve(s.size() + 16);
    for (const char c : s) {
        if (c == '\\' || c == '"') out.push_back('\\');
        if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(c);
    }
    return out;
}

size_t dims_volume(const nvinfer1::Dims& d) noexcept
{
    size_t n = 1;
    for (int i = 0; i < d.nbDims; ++i) n *= static_cast<size_t>(std::max<int64_t>(d.d[i], 1));
    return n;
}

size_t dtype_bytes(nvinfer1::DataType t) noexcept
{
    switch (t) {
    case nvinfer1::DataType::kFLOAT: return 4;
    case nvinfer1::DataType::kHALF: return 2;
    case nvinfer1::DataType::kINT8:
    case nvinfer1::DataType::kFP8: return 1;
    case nvinfer1::DataType::kINT32: return 4;
    case nvinfer1::DataType::kINT64: return 8;
    default: return 4;
    }
}
} // namespace

int main(int argc, char** argv)
{
    fs::path onnxPath, enginePath, inspectJsonPath, trtBinDir;
    bool fp16 = false, fp8Qdq = false, verbose = false;
    int benchIters = 0;
    size_t workspaceMiB = 4096;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        auto needVal = [&](const char* flag) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Missing value for %s\n", flag);
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--onnx") onnxPath = needVal("--onnx");
        else if (arg == "--engine") enginePath = needVal("--engine");
        else if (arg == "--trt-bin") trtBinDir = needVal("--trt-bin");
        else if (arg == "--inspect-json") inspectJsonPath = needVal("--inspect-json");
        else if (arg == "--workspace-mib") workspaceMiB = static_cast<size_t>(std::strtoull(needVal("--workspace-mib"), nullptr, 10));
        else if (arg == "--benchmark") benchIters = std::atoi(needVal("--benchmark"));
        else if (arg == "--fp16") fp16 = true;
        else if (arg == "--fp8-qdq") fp8Qdq = true;
        else if (arg == "--verbose") verbose = true;
        else {
            std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    if (enginePath.empty() || (onnxPath.empty() && !fs::exists(enginePath))) {
        std::fprintf(stderr, "Usage: rife_trt_builder [--onnx path] --engine path [--trt-bin dir] [--fp16] [--fp8-qdq] [--inspect-json path] [--benchmark N]\n");
        return 2;
    }

    TrtLoader trt;
    std::string err;
    if (!trt.load(trtBinDir, err)) {
        std::fprintf(stderr, "Load error: %s\n", err.c_str());
        return 1;
    }

    Logger logger;
    logger.verbose = verbose;
    if (trt.initPlugins) (void)trt.initPlugins(&logger, "");

    std::vector<uint8_t> planBytes;
    if (!onnxPath.empty()) {
        std::unique_ptr<nvinfer1::IBuilder, TrtModuleDeleter> builder(
            static_cast<nvinfer1::IBuilder*>(trt.createBuilder(&logger, NV_TENSORRT_VERSION)));
        if (!builder) {
            std::fprintf(stderr, "createInferBuilder returned null\n");
            return 1;
        }
        const uint32_t flags = 1U << static_cast<uint32_t>(nvinfer1::NetworkDefinitionCreationFlag::kSTRONGLY_TYPED);
        (void)flags;
        std::unique_ptr<nvinfer1::INetworkDefinition, TrtModuleDeleter> network(builder->createNetworkV2(0U));
        std::unique_ptr<nvonnxparser::IParser, TrtModuleDeleter> parser(
            static_cast<nvonnxparser::IParser*>(trt.createParser(network.get(), &logger, NV_ONNX_PARSER_VERSION)));
        if (!network || !parser) {
            std::fprintf(stderr, "Failed to create TRT network or ONNX parser\n");
            return 1;
        }
        const std::string onnxStr = onnxPath.string();
        if (!parser->parseFromFile(onnxStr.c_str(), static_cast<int32_t>(nvinfer1::ILogger::Severity::kWARNING))) {
            std::fprintf(stderr, "Failed to parse ONNX: %s\n", onnxStr.c_str());
            return 1;
        }
        // Pin all network I/O tensors to FP32 per RifeTrtBackend contract.
        for (int32_t i = 0; i < network->getNbInputs(); ++i) {
            network->getInput(i)->setType(nvinfer1::DataType::kFLOAT);
        }
        for (int32_t i = 0; i < network->getNbOutputs(); ++i) {
            network->getOutput(i)->setType(nvinfer1::DataType::kFLOAT);
        }
        std::unique_ptr<nvinfer1::IBuilderConfig, TrtModuleDeleter> config(builder->createBuilderConfig());
        if (!config) return 1;
        config->setMemoryPoolLimit(nvinfer1::MemoryPoolType::kWORKSPACE, workspaceMiB * 1024ULL * 1024ULL);
        if (fp16) config->setFlag(nvinfer1::BuilderFlag::kFP16);
        if (fp8Qdq) {
            config->setFlag(nvinfer1::BuilderFlag::kFP8);
            config->setFlag(nvinfer1::BuilderFlag::kOBEY_PRECISION_CONSTRAINTS);
        }
        if (!inspectJsonPath.empty()) {
            config->setProfilingVerbosity(nvinfer1::ProfilingVerbosity::kDETAILED);
        }

        const auto t0 = std::chrono::steady_clock::now();
        std::unique_ptr<nvinfer1::IHostMemory, TrtModuleDeleter> serialized(
            builder->buildSerializedNetwork(*network, *config));
        const auto dtMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (!serialized || !serialized->data() || !serialized->size()) {
            std::fprintf(stderr, "buildSerializedNetwork failed\n");
            return 1;
        }
        planBytes.resize(serialized->size());
        std::memcpy(planBytes.data(), serialized->data(), serialized->size());

        fs::create_directories(enginePath.parent_path());
        std::ofstream ofs(enginePath, std::ios::binary | std::ios::trunc);
        ofs.write(reinterpret_cast<const char*>(planBytes.data()), static_cast<std::streamsize>(planBytes.size()));
        if (!ofs) {
            std::fprintf(stderr, "Failed writing engine: %s\n", enginePath.string().c_str());
            return 1;
        }
        std::printf("Built %s (%zu bytes) in %.1f ms\n", enginePath.string().c_str(), planBytes.size(), dtMs);
    } else {
        std::ifstream ifs(enginePath, std::ios::binary | std::ios::ate);
        const auto sz = ifs.tellg();
        if (sz <= 0) return 1;
        planBytes.resize(static_cast<size_t>(sz));
        ifs.seekg(0);
        ifs.read(reinterpret_cast<char*>(planBytes.data()), sz);
    }

    if (inspectJsonPath.empty() && benchIters <= 0) return 0;

    std::unique_ptr<nvinfer1::IRuntime, TrtModuleDeleter> runtime(
        static_cast<nvinfer1::IRuntime*>(trt.createRuntime(&logger, NV_TENSORRT_VERSION)));
    if (!runtime) return 1;
    std::unique_ptr<nvinfer1::ICudaEngine, TrtModuleDeleter> engine(
        runtime->deserializeCudaEngine(planBytes.data(), planBytes.size()));
    if (!engine) {
        std::fprintf(stderr, "deserializeCudaEngine failed\n");
        return 1;
    }

    if (!inspectJsonPath.empty()) {
        std::unique_ptr<nvinfer1::IEngineInspector, TrtModuleDeleter> inspector(engine->createEngineInspector());
        const int32_t nbLayers = engine->getNbLayers();
        int fp8Kernels = 0;
        int fp16Kernels = 0;
        int int8Kernels = 0;
        if (inspector) {
            for (int32_t li = 0; li < nbLayers; ++li) {
                const char* info = inspector->getLayerInformation(li, nvinfer1::LayerInformationFormat::kJSON);
                const std::string_view sv = info ? info : "";
                if (sv.find("\"FP8\"") != std::string_view::npos || sv.find("f8") != std::string_view::npos ||
                    sv.find("FP8") != std::string_view::npos) {
                    ++fp8Kernels;
                }
                if (sv.find("\"FP16\"") != std::string_view::npos || sv.find("Half") != std::string_view::npos) {
                    ++fp16Kernels;
                }
                if (sv.find("\"INT8\"") != std::string_view::npos) {
                    ++int8Kernels;
                }
            }
        }
        fs::create_directories(inspectJsonPath.parent_path());
        std::ofstream jfs(inspectJsonPath, std::ios::trunc);
        jfs << "{\n"
            << "  \"engine\": \"" << json_escape(enginePath.filename().string()) << "\",\n"
            << "  \"total_layers\": " << nbLayers << ",\n"
            << "  \"fp8_kernels\": " << fp8Kernels << ",\n"
            << "  \"fp16_kernels\": " << fp16Kernels << ",\n"
            << "  \"int8_kernels\": " << int8Kernels << ",\n"
            << "  \"io_tensors\": " << engine->getNbIOTensors() << "\n"
            << "}\n";
    }

    if (benchIters > 0) {
        std::unique_ptr<nvinfer1::IExecutionContext, TrtModuleDeleter> ctx(engine->createExecutionContext());
        if (!ctx) return 1;
        cudaStream_t stream{};
        cudaEvent_t evStart{}, evEnd{};
        if (trt.streamCreate(&stream) != cudaSuccess || trt.eventCreate(&evStart) != cudaSuccess ||
            trt.eventCreate(&evEnd) != cudaSuccess) return 1;
        std::vector<void*> bufs;
        for (int32_t i = 0; i < engine->getNbIOTensors(); ++i) {
            const char* name = engine->getIOTensorName(i);
            const auto d = engine->getTensorShape(name);
            const size_t bytes = dims_volume(d) * dtype_bytes(engine->getTensorDataType(name));
            void* ptr{};
            if (trt.cudaMalloc(&ptr, bytes) != cudaSuccess) return 1;
            trt.cudaMemset(ptr, 0, bytes);
            bufs.push_back(ptr);
            ctx->setTensorAddress(name, ptr);
        }
        for (int w = 0; w < 20; ++w) {
            if (!ctx->enqueueV3(stream)) return 1;
        }
        trt.streamSync(stream);
        std::vector<double> times;
        times.reserve(static_cast<size_t>(benchIters));
        for (int it = 0; it < benchIters; ++it) {
            trt.eventRecord(evStart, stream);
            if (!ctx->enqueueV3(stream)) return 1;
            trt.eventRecord(evEnd, stream);
            trt.streamSync(stream);
            float ms = 0.0f;
            trt.eventElapsed(&ms, evStart, evEnd);
            times.push_back(static_cast<double>(ms));
        }
        std::sort(times.begin(), times.end());
        double sum = 0.0;
        for (const double t : times) sum += t;
        const double meanMs = sum / times.size();
        const double p95Ms = times[std::min(times.size() - 1, (times.size() * 95) / 100)];
        std::printf("BENCH_RESULT mean_ms=%.3f p95_ms=%.3f mean_3x_ms=%.3f p95_3x_ms=%.3f\n",
            meanMs, p95Ms, meanMs * 3.0, p95Ms * 3.0);
        for (void* p : bufs) trt.cudaFree(p);
        trt.eventDestroy(evStart);
        trt.eventDestroy(evEnd);
        trt.streamDestroy(stream);
    }
    return 0;
}
