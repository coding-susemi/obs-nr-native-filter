// SPDX-License-Identifier: GPL-3.0-only
#include "VfgMediumOnnxBuilder.h"
#include "vfg_dml_runtime.h"
#include <wrl/client.h>
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace {
using namespace nr::fg::vfg;
namespace fs = std::filesystem;
using Weights = std::unordered_map<std::string, FgxTensor>;
using Bytes = std::vector<uint8_t>;

void require(bool ok, const std::string& why)
{
    if (!ok) throw std::runtime_error(why);
}

void ir9(const Bytes& model)
{
    // ModelProto: ir_version (varint), producer_name, graph and opset_import.
    require(model.size() > 4 && model[0] == 8 && model[1] == 9 && model[2] == 18, "not ONNX IR v9");
    size_t pos = 4u + model[3];
    require(pos < model.size() && model[pos++] == 58, "missing GraphProto");
    size_t length = 0;
    for (unsigned shift = 0; ; shift += 7) {
        require(shift < 32 && pos < model.size(), "bad graph size");
        const auto byte = model[pos++];
        length |= size_t(byte & 127) << shift;
        if (!(byte & 128)) break;
    }
    require(length && length < model.size() - pos && model[pos] == 10 && model[pos + length] == 66,
        "missing nodes or opset");
}

uint32_t com_ref_count(IUnknown* obj)
{
    if (!obj) return 0;
    obj->AddRef();
    return static_cast<uint32_t>(obj->Release());
}

void session_test(const fs::path& directory, const Bytes& stage)
{
    using Microsoft::WRL::ComPtr;
    VfgDmlRuntime runtime(directory);
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDMLDevice> dml;
    ComPtr<ID3D12Fence> fence;
    require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))), "D3D12 device");
    D3D12_COMMAND_QUEUE_DESC desc{};
    require(SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))), "direct queue");
    require(SUCCEEDED(runtime.create_device(device.Get(), &dml)), "DML device");
    require(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "D3D12 fence");
    std::unique_ptr<void, decltype(&CloseHandle)> fenceEvent(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    require(fenceEvent != nullptr, "fence event");

    // Conflicting options (graph capture + disabled fusion) must fail fast.
    bool rejectedConflict = false;
    try {
        (void)runtime.create_session(stage, dml.Get(), queue.Get(), {true, true});
    } catch (const std::invalid_argument&) {
        rejectedConflict = true;
    }
    require(rejectedConflict, "conflicting graph-capture + disable-fusion accepted");

    auto verifySignature = [&](const VfgDmlRuntime::Session& s, const char* label) {
        size_t inputs{}, outputs{};
        runtime.check(runtime.ort().SessionGetInputCount(s.get(), &inputs));
        runtime.check(runtime.ort().SessionGetOutputCount(s.get(), &outputs));
        require(inputs == 3 && outputs == 1, std::string("unexpected Stage1 signature: ") + label);
    };
    verifySignature(runtime.create_session(stage, dml.Get(), queue.Get(), {false, false}), "plain");
    verifySignature(runtime.create_session(stage, dml.Get(), queue.Get(), {false, true}), "no-fusion");

    uint64_t fenceValue = 0;
    auto drain = [&] {
        require(SUCCEEDED(queue->Signal(fence.Get(), ++fenceValue)), "signal fence");
        require(SUCCEEDED(fence->SetEventOnCompletion(fenceValue, fenceEvent.get())), "set fence event");
        require(WaitForSingleObject(fenceEvent.get(), 10000) == WAIT_OBJECT_0, "Stage1 replay drain timeout");
    };

    // Declare ORT objects in dependency order so teardown drains GPU first,
    // then releases bindings -> runOpts -> tensors -> session -> memInfo -> runtime.
    {
        OrtMemoryInfo* rawMemInfo{};
        runtime.check(runtime.ort().CreateMemoryInfo("DML", OrtDeviceAllocator, 0, OrtMemTypeDefault, &rawMemInfo));
        std::unique_ptr<OrtMemoryInfo, decltype(OrtApi::ReleaseMemoryInfo)> memInfo(
            rawMemInfo, runtime.ort().ReleaseMemoryInfo);

        const auto replaySession = runtime.create_session(stage, dml.Get(), queue.Get(), {true, false});
        verifySignature(replaySession, "graph-capture");

        struct BoundTensor {
            const VfgDmlRuntime* rt{};
            ComPtr<ID3D12Resource> res;
            void* alloc{};
            OrtValue* val{};
            explicit BoundTensor(const VfgDmlRuntime* r) : rt(r) {}
            BoundTensor(const BoundTensor&) = delete;
            BoundTensor& operator=(const BoundTensor&) = delete;
            BoundTensor(BoundTensor&& o) noexcept
                : rt(o.rt), res(std::move(o.res)), alloc(o.alloc), val(o.val) {
                o.rt = nullptr;
                o.alloc = nullptr;
                o.val = nullptr;
            }
            BoundTensor& operator=(BoundTensor&&) = delete;
            ~BoundTensor() {
                if (!rt) return;
                if (val) rt->ort().ReleaseValue(val);
                if (alloc) {
                    if (OrtStatus* st = rt->dml().FreeGPUAllocation(alloc); st) rt->ort().ReleaseStatus(st);
                }
            }
        };
        auto makeTensor = [&](const std::vector<int64_t>& shape) {
            BoundTensor t(&runtime);
            uint64_t elems = 1;
            for (int64_t d : shape) elems *= static_cast<uint64_t>(d);
            const uint64_t tensorBytes = elems * 2u;
            const uint64_t alignedBytes = ((std::max<uint64_t>(tensorBytes, 4u)) + 255u) & ~255ull;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            D3D12_RESOURCE_DESC rd{};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = alignedBytes;
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            require(SUCCEEDED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&t.res))), "Stage1 tensor resource");
            runtime.check(runtime.dml().CreateGPUAllocationFromD3DResource(t.res.Get(), &t.alloc));
            runtime.check(runtime.ort().CreateTensorWithDataAsOrtValue(
                memInfo.get(), t.alloc, static_cast<size_t>(tensorBytes), shape.data(), shape.size(),
                ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT16, &t.val));
            return t;
        };

        auto tAttn2 = makeTensor({1, 16, 32, 32});
        auto tImg4x = makeTensor({1, 6, 32, 32});
        auto tTimestep = makeTensor({1, 1, 1, 1});
        auto tStage1 = makeTensor({1, 12, 32, 32});

        OrtRunOptions* rawRunOpts{};
        runtime.check(runtime.ort().CreateRunOptions(&rawRunOpts));
        std::unique_ptr<OrtRunOptions, decltype(OrtApi::ReleaseRunOptions)> runOpts(
            rawRunOpts, runtime.ort().ReleaseRunOptions);
        runtime.check(runtime.ort().AddRunConfigEntry(runOpts.get(), "disable_synchronize_execution_providers", "1"));

        OrtIoBinding* rawBinding{};
        runtime.check(runtime.ort().CreateIoBinding(replaySession.get(), &rawBinding));
        std::unique_ptr<OrtIoBinding, decltype(OrtApi::ReleaseIoBinding)> binding(
            rawBinding, runtime.ort().ReleaseIoBinding);
        runtime.check(runtime.ort().BindInput(binding.get(), "attn2_ps", tAttn2.val));
        runtime.check(runtime.ort().BindInput(binding.get(), "img_4x", tImg4x.val));
        runtime.check(runtime.ort().BindInput(binding.get(), "timestep", tTimestep.val));
        runtime.check(runtime.ort().BindOutput(binding.get(), "stage1_out", tStage1.val));

        struct DrainGuard {
            decltype(drain)& fn;
            ~DrainGuard() { try { fn(); } catch (...) {} }
        } drainOnExit{drain};

        // Prime graph capture once, then verify 240 replays keep COM ref counts bounded.
        runtime.check(runtime.ort().RunWithBinding(replaySession.get(), runOpts.get(), binding.get()));
        drain();
        const uint32_t queueBefore = com_ref_count(queue.Get());
        const uint32_t dmlBefore = com_ref_count(dml.Get());
        const uint32_t attnBefore = com_ref_count(tAttn2.res.Get());
        const uint32_t imgBefore = com_ref_count(tImg4x.res.Get());
        const uint32_t stepBefore = com_ref_count(tTimestep.res.Get());
        const uint32_t outBefore = com_ref_count(tStage1.res.Get());

        for (int i = 0; i < 240; ++i) {
            runtime.check(runtime.ort().RunWithBinding(replaySession.get(), runOpts.get(), binding.get()));
            drain(); // This fixture has a single replay ID, not a bank ring.
        }

        require(com_ref_count(queue.Get()) == queueBefore, "Stage1 replay queue COM ref count grew");
        require(com_ref_count(dml.Get()) == dmlBefore, "Stage1 replay DML device COM ref count grew");
        require(com_ref_count(tAttn2.res.Get()) == attnBefore &&
            com_ref_count(tImg4x.res.Get()) == imgBefore &&
            com_ref_count(tTimestep.res.Get()) == stepBefore &&
            com_ref_count(tStage1.res.Get()) == outBefore, "Stage1 replay tensor COM ref count grew");
        std::printf("DirectML 1.15.4 / ORT 1.24.4 Stage1 graph-capture 240x replay PASS "
            "(queueRefs=%u dmlRefs=%u tensorRefs=%u/%u/%u/%u)\n",
            queueBefore, dmlBefore, attnBefore, imgBefore, stepBefore, outBefore);
    }
}

void real_graphs(const fs::path& file, const fs::path& runtime)
{
    std::string error;
    Weights weights;
    require(loadFgxMediumWeights(file.wstring(), weights, error), error);
    require(weights.size() == 138, "Medium tensor count");
    size_t bytes{};
    for (const auto& [name, tensor] : weights) {
        const auto elements = std::accumulate(tensor.dims.begin(), tensor.dims.end(), size_t{1}, std::multiplies<>{});
        require(elements == tensor.fp16.size(), "bad FP16 shape: " + name);
        bytes += 2 * elements;
    }
    require(bytes == 0x94BAD8 - 0x04A608, "Medium weight coverage");
    Bytes graph;
    require(buildFgxMediumBackboneOnnx(weights, 128, 128, graph, error), error);
    ir9(graph);
    for (bool gelu : {false, true}) {
        FgxMediumHybridBackbonePlan medium;
        require(buildFgxMediumHybridBackbone(weights, 128, 128, gelu, medium, error), error);
        require(medium.segOnnx.size() == (gelu ? 17 : 9), "Medium segment count");
        for (const auto& segment : medium.segOnnx) ir9(segment);
    }
    require(buildFgxMediumStage1Onnx(weights, 128, 128, graph, error), error);
    ir9(graph);
    if (!runtime.empty()) session_test(runtime, graph);
    require(buildFgxMediumStage2Onnx(weights, 128, 128, graph, error), error);
    ir9(graph);
    std::printf("Medium: 138 tensors, %zu bytes, backbone + 9/17 segments + both decoders IR9\n", bytes);
    require(loadFgxEma32Weights(file.wstring(), weights, error), error);
    FgxHybridBackbonePlan high;
    require(buildFgxEma32HybridBackbone(weights, 128, 128, high, error), error);
    for (const auto& segment : high.segOnnx) ir9(segment);
    require(buildFgxEma32FlowB0Onnx(weights, 128, 128, graph, error), error);
    ir9(graph);
    require(buildFgxEma32FlowB1Onnx(weights, 128, 128, graph, error), error);
    ir9(graph);
    std::printf("EMA32: %zu tensors, 9 segments + B0/B1 IR9\n", weights.size());
}

void rejection_test(const fs::path& model)
{
    const auto dir = fs::current_path() / ("vfg-weights-" + std::to_string(GetCurrentProcessId()));
    require(fs::create_directory(dir), "create isolated fixture");
    struct Cleanup {
        fs::path dir;
        ~Cleanup() { std::error_code ec; fs::remove_all(dir, ec); }
    } cleanup{dir};
    const auto fixture = dir / "weights.bin";
    std::vector<char> bytes(0x94BAD8);
    if (!model.empty()) {
        std::ifstream source(model, std::ios::binary);
        require(bool(source.read(bytes.data(), bytes.size())), "read Medium fixture range");
    }
    const auto save = [&] {
        std::ofstream stream(fixture, std::ios::binary);
        stream.write(bytes.data(), bytes.size());
        stream.close();
        require(stream.good(), "write isolated fixture");
    };
    std::string error;
    Weights weights{{"stale", {}}};
    bytes[0x04A607] ^= 1;
    if (!model.empty()) {
        save();
        require(loadFgxMediumWeights(fixture.wstring(), weights, error), "wrong hash boundary: " + error);
    }
    bytes[0x04A608] ^= 1;
    save();
    require(!loadFgxMediumWeights(fixture.wstring(), weights, error) && weights.empty() &&
        error.find("SHA-256 mismatch") != std::string::npos, "tampered blob accepted or stale tensors returned");
    fs::resize_file(fixture, 31);
    require(!loadFgxMediumWeights(fixture.wstring(), weights, error) && error.ends_with("too small"), "short Medium");
    require(!loadFgxEma32Weights(fixture.wstring(), weights, error) && error.ends_with("too small"), "short EMA32");
    std::puts("Rejected SHA-256 mismatch and both truncated inputs; no stale tensors");
}

void synthetic_stage()
{
    const auto g = computeFgxMediumGeometry(1920, 1080, 540);
    require(g.flowW == 960 && g.flowH == 540 && g.padH == 544 && g.padT == 2, "Medium geometry");
    Weights weights;
    for (int i = 1; i <= 3; ++i) {
        const auto prefix = "stage1.conv_out" + std::to_string(i);
        const int in = i == 1 ? 23 : 64, out = i == 3 ? 12 : 64;
        weights[prefix + ".weight"] = {{out, in, 3, 3}, std::vector<uint16_t>(out * in * 9)};
        weights[prefix + ".bias"] = {{out}, std::vector<uint16_t>(out)};
        if (i < 3) weights[prefix + ".prelu"] = {{out}, std::vector<uint16_t>(out)};
    }
    Bytes graph;
    std::string error;
    require(buildFgxMediumStage1Onnx(weights, g.padH, g.padW, graph, error), error);
    ir9(graph);
    require(!buildFgxMediumStage1Onnx(weights, g.flowH, g.padW, graph, error) && graph.empty(),
        "unaligned input returned a stale graph");
}
}

int wmain(int argc, wchar_t** argv)
{
    try {
        const fs::path model = argc > 1 ? argv[1] : L"";
        const fs::path runtime = argc > 2 ? argv[2] : L"";
        try {
            VfgDmlRuntime relative(L".");
            throw std::runtime_error("accepted relative DLL path");
        } catch (const std::invalid_argument&) {
            std::puts("Relative runtime directory rejected");
        }
        synthetic_stage();
        rejection_test(model);
        if (!model.empty()) real_graphs(model, runtime);
        else require(runtime.empty(), "runtime test requires a model");
        std::puts(model.empty() ? "PASS synthetic only (OBS_VFG_TEST_MODEL unset)" : "PASS real model");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
