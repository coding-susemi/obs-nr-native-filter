// SPDX-License-Identifier: GPL-3.0-only
#include "VfgMediumOnnxBuilder.h"
#include "vfg_dml_runtime.h"
#include <wrl/client.h>
#include <cstdio>
#include <fstream>
#include <numeric>
#include <stdexcept>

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

void session_test(const fs::path& directory, const Bytes& stage)
{
    using Microsoft::WRL::ComPtr;
    VfgDmlRuntime runtime(directory);
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDMLDevice> dml;
    require(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))), "D3D12 device");
    D3D12_COMMAND_QUEUE_DESC desc{};
    require(SUCCEEDED(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue))), "direct queue");
    require(SUCCEEDED(runtime.create_device(device.Get(), &dml)), "DML device");
    const auto session = runtime.create_session(stage, dml.Get(), queue.Get());
    size_t inputs{}, outputs{};
    runtime.check(runtime.ort().SessionGetInputCount(session.get(), &inputs));
    runtime.check(runtime.ort().SessionGetOutputCount(session.get(), &outputs));
    require(inputs == 3 && outputs == 1, "unexpected Stage1 session signature");
    std::puts("DirectML 1.15.4 / ORT 1.24.4 Stage1 session: 3 inputs, 1 output");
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
