// SPDX-License-Identifier: GPL-3.0-only
// allow: SIZE_OK — Veyra 2.2.5 model-specific ONNX graph and its weight layout, kept together for upstream comparison.
#include "VfgEma32OnnxBuilder.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <set>

namespace nr::fg::vfg {
namespace {

// ============================================================================
// IEEE-754 float32 <-> float16 conversion (round-to-nearest-even)
// ============================================================================
uint16_t f32ToF16(float value) {
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int32_t exp = int32_t((bits >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return uint16_t(sign);
        mant = (mant | 0x00800000u) >> (1 - exp);
        if (mant & 0x00001000u) mant += 0x00002000u;
        return uint16_t(sign | (mant >> 13));
    }
    if (exp >= 31) {
        return uint16_t(sign | 0x7C00u);
    }
    if (mant & 0x00001000u) {
        mant += 0x00002000u;
        if (mant & 0x00800000u) {
            mant = 0;
            if (exp + 1 >= 31) return uint16_t(sign | 0x7C00u);
            return uint16_t(sign | uint32_t(exp + 1) << 10);
        }
    }
    return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

float f16ToF32(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x0400u) == 0) { m <<= 1; --e; }
            m &= 0x03FFu;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

// ============================================================================
// Minimal zero-dependency Protobuf wire writer (spec-exact ONNX IR v9 / opset 17)
// ============================================================================
struct PbWriter {
    std::vector<uint8_t> buf;

    void writeVarint(uint64_t v) {
        while (v >= 0x80u) {
            buf.push_back(uint8_t((v & 0x7Fu) | 0x80u));
            v >>= 7;
        }
        buf.push_back(uint8_t(v));
    }
    void writeTag(uint32_t field, uint32_t wireType) {
        writeVarint((uint64_t(field) << 3) | wireType);
    }
    void writeInt64(uint32_t field, int64_t v) {
        writeTag(field, 0);
        writeVarint(uint64_t(v));
    }
    void writeFloat(uint32_t field, float v) {
        writeTag(field, 5);
        uint32_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        for (int i = 0; i < 4; ++i) buf.push_back(uint8_t((bits >> (i * 8)) & 0xFFu));
    }
    void writeBytes(uint32_t field, const void* data, size_t size) {
        writeTag(field, 2);
        writeVarint(uint64_t(size));
        const auto* p = static_cast<const uint8_t*>(data);
        buf.insert(buf.end(), p, p + size);
    }
    void writeString(uint32_t field, const std::string& s) {
        writeBytes(field, s.data(), s.size());
    }
    void writeMessage(uint32_t field, const PbWriter& sub) {
        writeBytes(field, sub.buf.data(), sub.buf.size());
    }
};

// ONNX TensorProto DataType enum
constexpr int64_t ONNX_INT32   = 6;
constexpr int64_t ONNX_INT64   = 7;
constexpr int64_t ONNX_FLOAT16 = 10;

// ONNX AttributeProto AttributeType enum
constexpr int64_t ATTR_FLOAT  = 1;
constexpr int64_t ATTR_INT    = 2;
constexpr int64_t ATTR_STRING = 3;
constexpr int64_t ATTR_INTS   = 7;

PbWriter makeAttrInt(const std::string& name, int64_t v) {
    PbWriter w;
    w.writeString(1, name);
    w.writeInt64(3, v);
    w.writeInt64(20, ATTR_INT);
    return w;
}
PbWriter makeAttrFloat(const std::string& name, float v) {
    PbWriter w;
    w.writeString(1, name);
    w.writeFloat(2, v);
    w.writeInt64(20, ATTR_FLOAT);
    return w;
}
PbWriter makeAttrString(const std::string& name, const std::string& s) {
    PbWriter w;
    w.writeString(1, name);
    w.writeString(4, s);
    w.writeInt64(20, ATTR_STRING);
    return w;
}
PbWriter makeAttrInts(const std::string& name, const std::vector<int64_t>& vals) {
    PbWriter w;
    w.writeString(1, name);
    for (int64_t v : vals) w.writeInt64(8, v);
    w.writeInt64(20, ATTR_INTS);
    return w;
}

PbWriter makeTensorProto(const std::string& name, int64_t dtype,
                         const std::vector<int64_t>& dims,
                         const void* rawData, size_t rawBytes) {
    PbWriter w;
    for (int64_t d : dims) w.writeInt64(1, d);
    w.writeInt64(2, dtype);
    w.writeString(8, name);
    w.writeBytes(9, rawData, rawBytes);
    return w;
}

PbWriter makeValueInfo(const std::string& name, int64_t dtype, const std::vector<int64_t>& dims) {
    PbWriter shape;
    for (int64_t d : dims) {
        PbWriter dim;
        dim.writeInt64(1, d);
        shape.writeMessage(1, dim);
    }
    PbWriter tensorType;
    tensorType.writeInt64(1, dtype);
    tensorType.writeMessage(2, shape);
    PbWriter typeProto;
    typeProto.writeMessage(1, tensorType);
    PbWriter vi;
    vi.writeString(1, name);
    vi.writeMessage(2, typeProto);
    return vi;
}

// ============================================================================
// ONNX Graph Construction Helper
// ============================================================================
struct OnnxBuilder {
    std::string prefix;
    uint32_t uid = 0;
    std::vector<PbWriter> nodes;
    std::vector<PbWriter> inits;
    std::unordered_map<std::string, bool> initSet;

    explicit OnnxBuilder(std::string p) : prefix(std::move(p)) {}

    std::string nextName(const std::string& hint = "t") {
        return prefix + hint + "_" + std::to_string(++uid);
    }

    std::string constFp16(const std::vector<uint16_t>& vals, const std::vector<int64_t>& dims, const std::string& name = "") {
        std::string n = name.empty() ? nextName("c16") : name;
        if (!initSet.count(n)) {
            initSet[n] = true;
            inits.push_back(makeTensorProto(n, ONNX_FLOAT16, dims, vals.data(), vals.size() * sizeof(uint16_t)));
        }
        return n;
    }

    std::string constScalarFp16(float v, const std::string& name = "") {
        std::vector<uint16_t> data = { f32ToF16(v) };
        return constFp16(data, {}, name);
    }

    std::string constI32(const std::vector<int32_t>& vals, const std::string& name = "") {
        std::string n = name.empty() ? nextName("ci32") : name;
        if (!initSet.count(n)) {
            initSet[n] = true;
            inits.push_back(makeTensorProto(n, ONNX_INT32, { int64_t(vals.size()) }, vals.data(), vals.size() * sizeof(int32_t)));
        }
        return n;
    }

    std::string constI64(const std::vector<int64_t>& vals, const std::string& name = "") {
        std::string n = name.empty() ? nextName("ci64") : name;
        if (!initSet.count(n)) {
            initSet[n] = true;
            inits.push_back(makeTensorProto(n, ONNX_INT64, { int64_t(vals.size()) }, vals.data(), vals.size() * sizeof(int64_t)));
        }
        return n;
    }

    std::string addNode(const std::string& opType,
                        const std::vector<std::string>& inputs,
                        const std::string& outputName = "",
                        const std::string& nodeName = "",
                        const std::vector<PbWriter>& attrs = {},
                        const std::string& domain = "") {
        std::string out = outputName.empty() ? nextName(opType) : outputName;
        std::string nm = nodeName.empty() ? nextName("n_" + opType) : nodeName;
        PbWriter node;
        for (const auto& i : inputs) node.writeString(1, i);
        node.writeString(2, out);
        node.writeString(3, nm);
        node.writeString(4, opType);
        for (const auto& a : attrs) node.writeMessage(5, a);
        if (!domain.empty()) node.writeString(7, domain);
        nodes.push_back(std::move(node));
        return out;
    }

    const FgxTensor* req(const std::unordered_map<std::string, FgxTensor>& w, const std::string& key,
                         std::string& err, size_t rank = 0) {
        auto it = w.find(key);
        if (it == w.end()) {
            err = "Missing FGXEMA32 tensor: " + key;
            return nullptr;
        }
        if (rank != 0 && it->second.dims.size() != rank) {
            err = "Unexpected FGXEMA32 tensor rank: " + key;
            return nullptr;
        }
        return &it->second;
    }

    const FgxTensor* reqShape(const std::unordered_map<std::string, FgxTensor>& w, const std::string& key,
                              std::string& err, std::initializer_list<int64_t> shape) {
        const auto* tensor = req(w, key, err);
        if (!tensor) return nullptr;
        size_t elements = 1;
        for (const auto dim : shape) elements *= size_t(dim);
        if (!std::ranges::equal(tensor->dims, shape) || tensor->fp16.size() != elements) {
            err = "Unexpected FGXEMA32 tensor shape: " + key;
            return nullptr;
        }
        return tensor;
    }

    std::string conv2d(const std::string& x, const FgxTensor& wt, const FgxTensor* bt,
                       int64_t stride, int64_t pad, int64_t dilation, int64_t groups, const std::string& tag) {
        std::string wn = constFp16(wt.fp16, wt.dims, tag + "_w");
        std::vector<std::string> ins = { x, wn };
        if (bt) ins.push_back(constFp16(bt->fp16, bt->dims, tag + "_b"));
        int64_t kh = wt.dims[2], kw = wt.dims[3];
        return addNode("Conv", ins, "", tag, {
            makeAttrInts("kernel_shape", { kh, kw }),
            makeAttrInts("strides", { stride, stride }),
            makeAttrInts("pads", { pad, pad, pad, pad }),
            makeAttrInts("dilations", { dilation, dilation }),
            makeAttrInt("group", groups),
        });
    }

    std::string prelu(const std::string& x, const FgxTensor& slope, const std::string& tag) {
        std::string sn = constFp16(slope.fp16, { slope.dims[0], 1, 1 }, tag + "_s");
        return addNode("PRelu", { x, sn }, "", tag);
    }

    std::string convPrelu(const std::string& x, const std::unordered_map<std::string, FgxTensor>& w,
                          const std::string& wk, const std::string& bk, const std::string& pk,
                          int64_t stride, const std::string& tag, std::string& err) {
        const auto* wt = req(w, wk, err, 4); if (!wt) return {};
        const auto* bt = req(w, bk, err, 1); if (!bt) return {};
        const auto* pt = req(w, pk, err, 1); if (!pt) return {};
        std::string y = conv2d(x, *wt, bt, stride, 1, 1, 1, tag);
        return prelu(y, *pt, tag + "_prelu");
    }

    std::string reshape(const std::string& x, const std::vector<int64_t>& shape) {
        return addNode("Reshape", { x, constI64(shape) });
    }

    std::string transpose(const std::string& x, const std::vector<int64_t>& perm) {
        return addNode("Transpose", { x }, "", "", { makeAttrInts("perm", perm) });
    }

    std::string sliceAxes(const std::string& x, const std::vector<int64_t>& starts,
                          const std::vector<int64_t>& ends, const std::vector<int64_t>& axes) {
        return addNode("Slice", { x, constI64(starts), constI64(ends), constI64(axes) });
    }

    std::string layerNorm(const std::string& x, const FgxTensor& wt, const FgxTensor& bt, const std::string& tag) {
        std::string wn = constFp16(wt.fp16, wt.dims, tag + "_w");
        std::string bn = constFp16(bt.fp16, bt.dims, tag + "_b");
        return addNode("LayerNormalization", { x, wn, bn }, "", tag, {
            makeAttrInt("axis", -1),
            makeAttrFloat("epsilon", 1e-5f),
        });
    }

    std::string linear2D(const std::string& x, int64_t M, int64_t K, int64_t N,
                         const FgxTensor& wt, const FgxTensor& bt,
                         const std::vector<int64_t>& outShape, const std::string& tag) {
        std::string wn = constFp16(wt.fp16, wt.dims, tag + "_w");
        std::string bn = constFp16(bt.fp16, bt.dims, tag + "_b");
        std::string x2 = reshape(x, { M, K });
        std::string y2 = addNode("Gemm", { x2, wn, bn }, "", tag + "_gemm", {
            makeAttrFloat("alpha", 1.0f),
            makeAttrFloat("beta", 1.0f),
            makeAttrInt("transA", 0),
            makeAttrInt("transB", 0),
        });
        if (outShape.size() == 2 && outShape[0] == M && outShape[1] == N) return y2;
        return reshape(y2, outShape);
    }

    std::string linear2DRaw(const std::string& x, int64_t M, int64_t K, int64_t N,
                            const std::vector<uint16_t>& wFp16, const std::vector<uint16_t>& bFp16,
                            const std::vector<int64_t>& outShape, const std::string& tag) {
        std::string wn = constFp16(wFp16, { K, N }, tag + "_w");
        std::string bn = constFp16(bFp16, { N }, tag + "_b");
        std::string x2 = reshape(x, { M, K });
        std::string y2 = addNode("Gemm", { x2, wn, bn }, "", tag + "_gemm", {
            makeAttrFloat("alpha", 1.0f),
            makeAttrFloat("beta", 1.0f),
            makeAttrInt("transA", 0),
            makeAttrInt("transB", 0),
        });
        if (outShape.size() == 2 && outShape[0] == M && outShape[1] == N) return y2;
        return reshape(y2, outShape);
    }

    std::string fastGelu(const std::string& x, const std::string& tag) {
        // com.microsoft::FastGelu maps directly to fused DML_OPERATOR_ACTIVATION_GELU (tanh approx),
        // avoiding ORT's 9-node FP32 CastLike/Pow/Sqrt/Tanh expansion of opset-20 Gelu(approximate="tanh")!
        return addNode("FastGelu", { x }, "", tag, {}, "com.microsoft");
    }

    std::string resizeBilinear4D(const std::string& x, int64_t N, int64_t C, int64_t outH, int64_t outW) {
        return addNode("Resize", { x, "", "", constI64({ N, C, outH, outW }) }, "", "", {
            makeAttrString("mode", "linear"),
            makeAttrString("coordinate_transformation_mode", "half_pixel"),
        });
    }

    std::string ps2Ps2(const std::string& x) {
        std::string y = addNode("DepthToSpace", { x }, "", "", {
            makeAttrInt("blocksize", 2),
            makeAttrString("mode", "CRD"),
        });
        return addNode("DepthToSpace", { y }, "", "", {
            makeAttrInt("blocksize", 2),
            makeAttrString("mode", "CRD"),
        });
    }

    std::vector<uint8_t> serializeModel(const std::string& graphName,
                                        const std::vector<PbWriter>& inputs,
                                        const std::vector<PbWriter>& outputs,
                                        int64_t opsetVer = 20,
                                        bool includeMsDomain = false) {
        PbWriter graph;
        for (const auto& n : nodes) graph.writeMessage(1, n);
        graph.writeString(2, graphName);
        for (const auto& init : inits) graph.writeMessage(5, init);
        for (const auto& in : inputs) graph.writeMessage(11, in);
        for (const auto& out : outputs) graph.writeMessage(12, out);

        PbWriter opset;
        opset.writeString(1, "");
        opset.writeInt64(2, opsetVer);

        PbWriter model;
        model.writeInt64(1, 9); // ir_version = 9 (supports opset 17..20)
        model.writeString(2, "NV-VFG-Turbo-EMA32");
        model.writeMessage(7, graph);
        model.writeMessage(8, opset);
        if (includeMsDomain) {
            PbWriter msOp;
            msOp.writeString(1, "com.microsoft");
            msOp.writeInt64(2, 1);
            model.writeMessage(8, msOp);
        }
        return std::move(model.buf);
    }
};

//   - corWinSingle [1, nW, 49, md] (broadcasts across batch=2 in Sub!)
//   - corHeads     [2*nW, nH, 49, md/nH] (for Concat with V_h)
bool makeCorEmbedFp16(int64_t H, int64_t W,
                      int64_t padL, int64_t padR, int64_t padT, int64_t padB,
                      int64_t shift, int64_t numHeads,
                      const FgxTensor& cew, const FgxTensor& ceb,
                      std::vector<uint16_t>& outCorWinSingle,
                      std::vector<uint16_t>& outCorHeads,
                      int64_t ws = 7) {
    const int64_t Hp = H + padT + padB;
    const int64_t Wp = W + padL + padR;
    const int64_t mdH = 8;
    const int64_t md = numHeads * mdH;
    if (cew.dims != std::vector<int64_t>{2, md} || cew.fp16.size() != size_t(2 * md) ||
        ceb.dims != std::vector<int64_t>{md} || ceb.fp16.size() != size_t(md)) {
        return false;
    }
    const int64_t nWh = Hp / ws, nWw = Wp / ws, nW = nWh * nWw, N = ws * ws;

    std::vector<float> coords(size_t(Hp * Wp * 2), 0.0f);
    for (int64_t y = 0; y < H; ++y) {
        const float yn = (H > 1) ? (-1.0f + 2.0f * float(y) / float(H - 1)) : 0.0f;
        for (int64_t x = 0; x < W; ++x) {
            const float xn = (W > 1) ? (-1.0f + 2.0f * float(x) / float(W - 1)) : 0.0f;
            const size_t idx = size_t(((y + padT) * Wp + (x + padL)) * 2);
            coords[idx + 0] = xn;
            coords[idx + 1] = yn;
        }
    }
    // Optional roll(-shift, -shift)
    std::vector<float> rolled(coords.size(), 0.0f);
    for (int64_t y = 0; y < Hp; ++y) {
        const int64_t sy = (y + shift) % Hp;
        for (int64_t x = 0; x < Wp; ++x) {
            const int64_t sx = (x + shift) % Wp;
            const size_t dst = size_t((y * Wp + x) * 2);
            const size_t src = size_t((sy * Wp + sx) * 2);
            rolled[dst + 0] = coords[src + 0];
            rolled[dst + 1] = coords[src + 1];
        }
    }
    // cew is [2, md], ceb is [md]
    const size_t mdSz = static_cast<size_t>(md);
    std::vector<float> w0(mdSz), w1(mdSz), b(mdSz);
    for (int64_t c = 0; c < md; ++c) {
        w0[size_t(c)] = f16ToF32(cew.fp16[size_t(c)]);
        w1[size_t(c)] = f16ToF32(cew.fp16[size_t(md + c)]);
        b[size_t(c)]  = f16ToF32(ceb.fp16[size_t(c)]);
    }

    outCorWinSingle.resize(size_t(nW * N * md));
    std::vector<uint16_t> headsSingle(size_t(nW * numHeads * N * mdH));
    for (int64_t wy = 0; wy < nWh; ++wy) {
        for (int64_t wx = 0; wx < nWw; ++wx) {
            const int64_t wIdx = wy * nWw + wx;
            for (int64_t ty = 0; ty < ws; ++ty) {
                for (int64_t tx = 0; tx < ws; ++tx) {
                    const int64_t tok = ty * ws + tx;
                    const size_t cIdx = size_t(((wy * ws + ty) * Wp + (wx * ws + tx)) * 2);
                    const float cx = rolled[cIdx + 0];
                    const float cy = rolled[cIdx + 1];
                    for (int64_t c = 0; c < md; ++c) {
                        const uint16_t val = f32ToF16(cx * w0[size_t(c)] + cy * w1[size_t(c)] + b[size_t(c)]);
                        outCorWinSingle[size_t((wIdx * N + tok) * md + c)] = val;
                        const int64_t h = c / mdH;
                        const int64_t d = c % mdH;
                        headsSingle[size_t(((wIdx * numHeads + h) * N + tok) * mdH + d)] = val;
                    }
                }
            }
        }
    }
    outCorHeads.clear();
    outCorHeads.reserve(headsSingle.size() * 2);
    outCorHeads.insert(outCorHeads.end(), headsSingle.begin(), headsSingle.end());
    outCorHeads.insert(outCorHeads.end(), headsSingle.begin(), headsSingle.end());
    return true;
}

// Precompute exact 1-step Gather index tables that fuse:
//   - Forward: symmetric zero-pad + roll(-shift, -shift) + 7x7 window partition ([H*W + 1] -> [nW * 49])
//   - Reverse: 7x7 window reverse + roll(+shift, +shift) + symmetric crop       ([nW * 49] -> [H*W])
void makeWindowGatherIndices(int64_t H, int64_t W,
                             int64_t padL, int64_t padR, int64_t padT, int64_t padB,
                             int64_t shift,
                             std::vector<int32_t>& outFwdIdx,
                             std::vector<int32_t>& outRevIdx,
                             int64_t ws = 7) {
    const int64_t Hp = H + padT + padB;
    const int64_t Wp = W + padL + padR;
    const int64_t nWh = Hp / ws, nWw = Wp / ws, nW = nWh * nWw;
    const int32_t padSentinel = static_cast<int32_t>(H * W);

    outFwdIdx.resize(static_cast<size_t>(nW * ws * ws));
    for (int64_t wy = 0; wy < nWh; ++wy) {
        for (int64_t wx = 0; wx < nWw; ++wx) {
            const int64_t wBase = (wy * nWw + wx) * (ws * ws);
            for (int64_t ty = 0; ty < ws; ++ty) {
                const int64_t ry = wy * ws + ty;
                const int64_t py = (ry + shift) % Hp;
                const int64_t y  = py - padT;
                for (int64_t tx = 0; tx < ws; ++tx) {
                    const int64_t rx = wx * ws + tx;
                    const int64_t px = (rx + shift) % Wp;
                    const int64_t x  = px - padL;
                    const size_t dst = static_cast<size_t>(wBase + ty * ws + tx);
                    if (y >= 0 && y < H && x >= 0 && x < W) {
                        outFwdIdx[dst] = static_cast<int32_t>(y * W + x);
                    } else {
                        outFwdIdx[dst] = padSentinel;
                    }
                }
            }
        }
    }

    outRevIdx.resize(static_cast<size_t>(H * W));
    for (int64_t y = 0; y < H; ++y) {
        const int64_t py = y + padT;
        const int64_t ry = (py - shift + Hp) % Hp;
        const int64_t wy = ry / ws, ty = ry % ws;
        for (int64_t x = 0; x < W; ++x) {
            const int64_t px = x + padL;
            const int64_t rx = (px - shift + Wp) % Wp;
            const int64_t wx = rx / ws, tx = rx % ws;
            outRevIdx[static_cast<size_t>(y * W + x)] =
                static_cast<int32_t>((wy * nWw + wx) * (ws * ws) + ty * ws + tx);
        }
    }
}

} // namespace

FgxFlowGeometry computeFgxFlowGeometry(uint32_t srcW, uint32_t srcH, uint32_t targetShort) {
    FgxFlowGeometry g{};
    g.srcW = srcW;
    g.srcH = srcH;
    const uint32_t shortEdge = std::min(srcW, srcH);
    const double scale = (shortEdge > targetShort && targetShort > 0) ? (double(targetShort) / double(shortEdge)) : 1.0;
    g.flowW = std::max(32u, uint32_t(std::lround(double(srcW) * scale)));
    g.flowH = std::max(32u, uint32_t(std::lround(double(srcH) * scale)));
    g.padW = ((g.flowW + 31u) / 32u) * 32u;
    g.padH = ((g.flowH + 31u) / 32u) * 32u;
    g.padT = (g.padH - g.flowH) / 2u;
    g.padB = g.padH - g.flowH - g.padT;
    g.padL = (g.padW - g.flowW) / 2u;
    g.padR = g.padW - g.flowW - g.padL;
    return g;
}

bool loadFgxEma32Weights(const std::wstring& dllOrContainerPath,
                         std::unordered_map<std::string, FgxTensor>& outWeights,
                         std::string& error) {
    error.clear();
    outWeights.clear();
    std::filesystem::path target(dllOrContainerPath);
    std::error_code ec;
    if (std::filesystem::is_directory(target, ec)) {
        target /= L"nvVFXVideoFrameGeneration.dll";
    }
    if (!std::filesystem::is_regular_file(target, ec)) {
        error = "VFG weight source file not found";
        return false;
    }

    struct ModelMapping {
        HANDLE file = INVALID_HANDLE_VALUE;
        HANDLE mapping = nullptr;
        const uint8_t* bytes = nullptr;

        ~ModelMapping() {
            if (bytes) UnmapViewOfFile(bytes);
            if (mapping) CloseHandle(mapping);
            if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        }
    } model;

    model.file = CreateFileW(target.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (model.file == INVALID_HANDLE_VALUE) {
        error = "Cannot open VFG weight source file (win32=" + std::to_string(GetLastError()) + ")";
        return false;
    }
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(model.file, &fileSize) || fileSize.QuadPart < 32) {
        error = "VFG weight source file too small";
        return false;
    }
    model.mapping = CreateFileMappingW(model.file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (model.mapping) model.bytes = static_cast<const uint8_t*>(MapViewOfFile(model.mapping, FILE_MAP_READ, 0, 0, 0));
    if (!model.bytes) {
        error = "Failed to memory-map VFG weight source file";
        return false;
    }

    const uint8_t* base = model.bytes;
    const size_t totalBytes = size_t(fileSize.QuadPart);
    static constexpr char kMagic[] = "FGXEMA32";
    constexpr size_t headerBytes = 16;
    constexpr size_t tensorHeaderBytes = 84;
    const auto* header = std::search(base, base + totalBytes, kMagic, kMagic + 8);
    const size_t offset = size_t(header - base);
    if (totalBytes - offset < headerBytes) {
        error = "FGXEMA32 weight header not found in file";
        return false;
    }

    uint32_t version = 0, count = 0;
    std::memcpy(&version, header + 8, sizeof(version));
    std::memcpy(&count, header + 12, sizeof(count));
    if (version != 1 || count == 0 || count > 4096) {
        error = "Unsupported FGXEMA32 header version/count";
        return false;
    }

    std::unordered_map<std::string, FgxTensor> weights;
    size_t pos = offset + headerBytes;
    for (uint32_t i = 0; i < count; ++i) {
        if (totalBytes - pos < tensorHeaderBytes) {
            error = "Truncated FGXEMA32 tensor header";
            return false;
        }
        uint32_t nameLen = 0, ndim = 0, dtype = 0;
        uint64_t dimsRaw[8]{};
        uint64_t nbytes = 0;
        std::memcpy(&nameLen, base + pos, sizeof(nameLen));
        std::memcpy(&ndim, base + pos + 4, sizeof(ndim));
        std::memcpy(dimsRaw, base + pos + 8, sizeof(dimsRaw));
        std::memcpy(&dtype, base + pos + 72, sizeof(dtype));
        std::memcpy(&nbytes, base + pos + 76, sizeof(nbytes));
        pos += tensorHeaderBytes;
        if (ndim > std::size(dimsRaw) || nameLen == 0 || nameLen > 512 || nameLen > totalBytes - pos ||
            nbytes > totalBytes - pos - nameLen) {
            error = "Malformed FGXEMA32 tensor entry";
            return false;
        }
        const std::string name(reinterpret_cast<const char*>(base + pos), nameLen);
        const uint8_t* payload = base + pos + nameLen;
        pos += nameLen + size_t(nbytes);

        if (name.find(".__fgx_") != std::string::npos || name.starts_with("unet.")) continue;
        if (dtype != 2 || nbytes % sizeof(uint16_t) != 0) {
            error = "Unexpected FGXEMA32 dtype for tensor: " + name;
            return false;
        }
        const uint64_t elements = nbytes / sizeof(uint16_t);
        uint64_t shapeElements = 1;
        for (uint32_t d = 0; d < ndim; ++d) {
            if (dimsRaw[d] == 0 || dimsRaw[d] > elements / shapeElements) {
                error = "Invalid FGXEMA32 tensor dimensions: " + name;
                return false;
            }
            shapeElements *= dimsRaw[d];
        }
        if (ndim == 0 || shapeElements != elements) {
            error = "FGXEMA32 tensor shape does not match payload: " + name;
            return false;
        }
        auto [it, inserted] = weights.try_emplace(name);
        if (!inserted) {
            error = "Duplicate FGXEMA32 tensor: " + name;
            return false;
        }
        auto& tensor = it->second;
        tensor.dims.assign(dimsRaw, dimsRaw + ndim);
        tensor.fp16.resize(size_t(elements));
        std::memcpy(tensor.fp16.data(), payload, size_t(nbytes));
    }
    if (weights.size() < 200) {
        error = "Incomplete FGXEMA32 tensor set (" + std::to_string(weights.size()) + " tensors)";
        return false;
    }
    outWeights = std::move(weights);
    return true;
}

bool buildFgxEma32FlowB0Onnx(const std::unordered_map<std::string, FgxTensor>& weights,
                             uint32_t padH, uint32_t padW,
                             std::vector<uint8_t>& outBytes,
                             std::string& error) {
    error.clear();
    outBytes.clear();
    OnnxBuilder gb("fb0_");
    const int64_t H = int64_t(padH), W = int64_t(padW);
    const int64_t h4 = H / 4, w4 = W / 4;

    const std::string cOne = gb.constScalarFp16(1.0f, "fb0_c_one");
    const std::string tIn = "timestep";
    const std::string oneMinusT = gb.addNode("Sub", { cOne, tIn });

    std::string b5M0 = gb.addNode("Mul", { gb.sliceAxes("b5_mot_ps", { 0 }, { 1 }, { 0 }), tIn });
    std::string b5M1 = gb.addNode("Mul", { gb.sliceAxes("b5_mot_ps", { 1 }, { 2 }, { 0 }), oneMinusT });
    std::string b5A0 = gb.sliceAxes("b5_app_ps", { 0 }, { 1 }, { 0 });
    std::string b5A1 = gb.sliceAxes("b5_app_ps", { 1 }, { 2 }, { 0 });

    std::string imgsQ = gb.resizeBilinear4D("imgs_pad", 2, 3, h4, w4);
    std::string prevQ = gb.sliceAxes(imgsQ, { 0 }, { 1 }, { 0 });
    std::string currQ = gb.sliceAxes(imgsQ, { 1 }, { 2 }, { 0 });
    std::string tOnesQ = gb.constFp16(std::vector<uint16_t>(size_t(h4 * w4), f32ToF16(1.0f)), { 1, 1, h4, w4 }, "t_ones_q");
    std::string tMapQ = gb.addNode("Mul", { tOnesQ, tIn });

    std::string b0In = gb.addNode("Concat", { b5M0, b5M1, b5A0, b5A1, prevQ, currQ, tMapQ }, "", "", { makeAttrInt("axis", 1) });
    std::string b0 = gb.convPrelu(b0In, weights, "block.0.conv.0.0.weight", "block.0.conv.0.0.bias", "block.0.conv.0.1.weight", 1, "blk0_c0", error); if (b0.empty()) return false;
    b0 = gb.convPrelu(b0, weights, "block.0.conv.1.0.weight", "block.0.conv.1.0.bias", "block.0.conv.1.1.weight", 1, "blk0_c1", error); if (b0.empty()) return false;
    const auto* b0c2w = gb.req(weights, "block.0.conv.2.0.weight", error, 4); if (!b0c2w) return false;
    const auto* b0c2b = gb.req(weights, "block.0.conv.2.0.bias", error, 1);   if (!b0c2b) return false;
    std::string b0Conv = gb.conv2d(b0, *b0c2w, b0c2b, 1, 1, 1, 1, "blk0_c2");
    gb.addNode("Identity", { b0Conv }, "b0_out");

    outBytes = gb.serializeModel(
        "vfg_ema32_flow_b0",
        {
            makeValueInfo("imgs_pad",  ONNX_FLOAT16, { 2, 3,  H,  W  }),
            makeValueInfo("b5_mot_ps", ONNX_FLOAT16, { 2, 32, h4, w4 }),
            makeValueInfo("b5_app_ps", ONNX_FLOAT16, { 2, 32, h4, w4 }),
            makeValueInfo("timestep",  ONNX_FLOAT16, { 1, 1,  1,  1  }),
        },
        {
            makeValueInfo("b0_out", ONNX_FLOAT16, { 1, 12, h4, w4 }),
        }, 20);
    return true;
}

bool buildFgxEma32FlowB1Onnx(const std::unordered_map<std::string, FgxTensor>& weights,
                             uint32_t padH, uint32_t padW,
                             std::vector<uint8_t>& outBytes,
                             std::string& error) {
    error.clear();
    outBytes.clear();
    OnnxBuilder gb("fb1_");
    const int64_t H = int64_t(padH), W = int64_t(padW);
    const int64_t h2 = H / 2, w2 = W / 2;
    const int64_t h4 = H / 4, w4 = W / 4;

    const std::string cOne  = gb.constScalarFp16(1.0f, "fb1_c_one");
    const std::string cTwo  = gb.constScalarFp16(2.0f, "fb1_c_two");
    const std::string cFour = gb.constScalarFp16(4.0f, "fb1_c_four");
    const std::string tIn = "timestep";
    const std::string oneMinusT = gb.addNode("Sub", { cOne, tIn });

    std::string b4M0 = gb.addNode("Mul", { gb.sliceAxes("b4_mot_ps", { 0 }, { 1 }, { 0 }), tIn });
    std::string b4M1 = gb.addNode("Mul", { gb.sliceAxes("b4_mot_ps", { 1 }, { 2 }, { 0 }), oneMinusT });
    std::string b4A0 = gb.sliceAxes("b4_app_ps", { 0 }, { 1 }, { 0 });
    std::string b4A1 = gb.sliceAxes("b4_app_ps", { 1 }, { 2 }, { 0 });
    std::string tOnesH = gb.constFp16(std::vector<uint16_t>(size_t(h2 * w2), f32ToF16(1.0f)), { 1, 1, h2, w2 }, "t_ones_h");
    std::string tMapH = gb.addNode("Mul", { tOnesH, tIn });

    // b1_extra is [1, 30, h2, w2] = concat([extraH(22), flowH(8)]) produced by HLSL FlowMidWarpCS
    std::string b1In = gb.addNode("Concat", { b4M0, b4M1, b4A0, b4A1, "b1_extra", tMapH }, "", "", { makeAttrInt("axis", 1) });
    std::string b1 = gb.convPrelu(b1In, weights, "block.1.conv.0.0.weight", "block.1.conv.0.0.bias", "block.1.conv.0.1.weight", 1, "blk1_c0", error); if (b1.empty()) return false;
    b1 = gb.convPrelu(b1, weights, "block.1.conv.1.0.weight", "block.1.conv.1.0.bias", "block.1.conv.1.1.weight", 1, "blk1_c1", error); if (b1.empty()) return false;
    const auto* b1c2w = gb.req(weights, "block.1.conv.2.0.weight", error, 4); if (!b1c2w) return false;
    const auto* b1c2b = gb.req(weights, "block.1.conv.2.0.bias", error, 1);   if (!b1c2b) return false;
    b1 = gb.conv2d(b1, *b1c2w, b1c2b, 1, 1, 1, 1, "blk1_c2");

    std::string b0Flow = gb.addNode("Mul", { gb.resizeBilinear4D(gb.sliceAxes("b0_out", { 0 }, { 8 }, { 1 }), 1, 8, H, W), cFour });
    std::string b0Mask = gb.resizeBilinear4D(gb.sliceAxes("b0_out", { 8 }, { 12 }, { 1 }), 1, 4, H, W);
    std::string b1Df   = gb.addNode("Mul", { gb.resizeBilinear4D(gb.sliceAxes(b1, { 0 }, { 8 }, { 1 }), 1, 8, H, W), cTwo });
    std::string b1Dm   = gb.resizeBilinear4D(gb.sliceAxes(b1, { 8 }, { 12 }, { 1 }), 1, 4, H, W);
    gb.addNode("Add", { b0Flow, b1Df }, "flow");
    gb.addNode("Add", { b0Mask, b1Dm }, "mask");

    outBytes = gb.serializeModel(
        "vfg_ema32_flow_b1",
        {
            makeValueInfo("b4_mot_ps", ONNX_FLOAT16, { 2, 16, h2, w2 }),
            makeValueInfo("b4_app_ps", ONNX_FLOAT16, { 2, 16, h2, w2 }),
            makeValueInfo("b1_extra",  ONNX_FLOAT16, { 1, 30, h2, w2 }),
            makeValueInfo("b0_out",    ONNX_FLOAT16, { 1, 12, h4, w4 }),
            makeValueInfo("timestep",  ONNX_FLOAT16, { 1, 1,  1,  1  }),
        },
        {
            makeValueInfo("flow", ONNX_FLOAT16, { 1, 8, H, W }),
            makeValueInfo("mask", ONNX_FLOAT16, { 1, 4, H, W }),
        }, 20);
    return true;
}

namespace {

std::vector<uint32_t> makeSwinMaskBitset(int64_t H, int64_t W,
                                         int64_t padL, int64_t padR, int64_t padT, int64_t padB,
                                         int64_t shift, int64_t ws = 7) {
    const int64_t Hp = H + padT + padB;
    const int64_t Wp = W + padL + padR;
    std::set<int64_t> hc = { 0, padT, Hp - padB, Hp };
    std::set<int64_t> wc = { 0, padL, Wp - padR, Wp };
    if (shift > 0) {
        hc.insert(Hp - ws); hc.insert(Hp - shift);
        wc.insert(Wp - ws); wc.insert(Wp - shift);
    }
    std::vector<int64_t> hCuts(hc.begin(), hc.end());
    std::vector<int64_t> wCuts(wc.begin(), wc.end());
    std::vector<int32_t> imgMask(static_cast<size_t>(Hp * Wp), 0);
    int32_t cnt = 0;
    for (size_t i = 0; i + 1 < hCuts.size(); ++i) {
        for (size_t j = 0; j + 1 < wCuts.size(); ++j) {
            for (int64_t y = hCuts[i]; y < hCuts[i + 1]; ++y) {
                for (int64_t x = wCuts[j]; x < wCuts[j + 1]; ++x) {
                    imgMask[static_cast<size_t>(y * Wp + x)] = cnt;
                }
            }
            ++cnt;
        }
    }
    const int64_t nWh = Hp / ws, nWw = Wp / ws, nW = nWh * nWw, N = ws * ws;
    std::vector<uint32_t> bits(static_cast<size_t>(nW * N * 2), 0u);
    for (int64_t wy = 0; wy < nWh; ++wy) {
        for (int64_t wx = 0; wx < nWw; ++wx) {
            const int64_t wIdx = wy * nWw + wx;
            int32_t vals[49];
            for (int64_t ty = 0; ty < ws; ++ty) {
                for (int64_t tx = 0; tx < ws; ++tx) {
                    vals[ty * ws + tx] = imgMask[static_cast<size_t>((wy * ws + ty) * Wp + (wx * ws + tx))];
                }
            }
            for (int64_t a = 0; a < N; ++a) {
                uint32_t lo = 0u, hi = 0u;
                for (int64_t b = 0; b < N; ++b) {
                    if (vals[a] != vals[b]) {
                        if (b < 32) lo |= (1u << uint32_t(b));
                        else        hi |= (1u << uint32_t(b - 32));
                    }
                }
                const size_t idx = static_cast<size_t>((wIdx * N + a) * 2);
                bits[idx + 0] = lo;
                bits[idx + 1] = hi;
            }
        }
    }
    return bits;
}

bool emitHybridPreAttn(OnnxBuilder& gb, const std::string& xFlat,
                       int64_t H, int64_t W,
                       int64_t padL, int64_t padR, int64_t padT, int64_t padB,
                       int64_t shift, const std::string& bp,
                       int64_t C, int64_t numHeads,
                       const std::unordered_map<std::string, FgxTensor>& weights,
                       const std::string& outXn1Name, const std::string& outQkvName,
                       std::string& err) {
    const int64_t ws = 7;
    const int64_t Hp = H + padT + padB, Wp = W + padL + padR;
    const int64_t nW = (Hp / ws) * (Wp / ws);
    const int64_t hd = C / numHeads;
    const float qScale = 1.0f / std::sqrt(float(hd));
    const bool needsPad = (padT != 0 || padB != 0 || padL != 0 || padR != 0);

    const auto* n1w = gb.reqShape(weights, bp + ".norm1.weight", err, {C}); if (!n1w) return false;
    const auto* n1b = gb.reqShape(weights, bp + ".norm1.bias", err, {C});   if (!n1b) return false;
    const auto* qw  = gb.reqShape(weights, bp + ".attn.q.weight", err, {C, C}); if (!qw) return false;
    const auto* qb  = gb.reqShape(weights, bp + ".attn.q.bias", err, {C});   if (!qb) return false;
    const auto* kvw = gb.reqShape(weights, bp + ".attn.kv.weight", err, {C, 2 * C}); if (!kvw) return false;
    const auto* kvb = gb.reqShape(weights, bp + ".attn.kv.bias", err, {2 * C});   if (!kvb) return false;

    std::vector<int32_t> fwdIdx, revIdx;
    makeWindowGatherIndices(H, W, padL, padR, padT, padB, shift, fwdIdx, revIdx, ws);
    const std::string fwdC = gb.constI32(fwdIdx, bp + "_fwd");

    std::string xn1 = gb.layerNorm(xFlat, *n1w, *n1b, bp + "_ln1");
    gb.addNode("Identity", { xn1 }, outXn1Name);

    std::string gatherSrc = xn1;
    if (needsPad) {
        std::vector<uint16_t> padTok(static_cast<size_t>(2 * C));
        std::memcpy(padTok.data(),     n1b->fp16.data(), static_cast<size_t>(C) * 2);
        std::memcpy(padTok.data() + C, n1b->fp16.data(), static_cast<size_t>(C) * 2);
        gatherSrc = gb.addNode("Concat", { xn1, gb.constFp16(padTok, { 2, 1, C }, bp + "_padtok") },
                               "", "", { makeAttrInt("axis", 1) });
    }
    std::string n1Win = gb.addNode("Gather", { gatherSrc, fwdC }, "", bp + "_wfwd", { makeAttrInt("axis", 1) });

    std::vector<uint16_t> qkvW(static_cast<size_t>(C * 3 * C));
    for (int64_t r = 0; r < C; ++r) {
        for (int64_t c = 0; c < C; ++c) {
            qkvW[static_cast<size_t>(r * 3 * C + c)] =
                f32ToF16(f16ToF32(qw->fp16[static_cast<size_t>(r * C + c)]) * qScale);
        }
        std::memcpy(&qkvW[static_cast<size_t>(r * 3 * C + C)],
                    &kvw->fp16[static_cast<size_t>(r * 2 * C)],
                    static_cast<size_t>(2 * C) * sizeof(uint16_t));
    }
    std::vector<uint16_t> qkvB(static_cast<size_t>(3 * C));
    for (int64_t c = 0; c < C; ++c) {
        qkvB[static_cast<size_t>(c)] = f32ToF16(f16ToF32(qb->fp16[static_cast<size_t>(c)]) * qScale);
    }
    std::memcpy(&qkvB[static_cast<size_t>(C)], kvb->fp16.data(), static_cast<size_t>(2 * C) * sizeof(uint16_t));

    std::string qkv = gb.linear2DRaw(n1Win, 2 * nW * 49, C, 3 * C, qkvW, qkvB, { 2, nW, 49, 3 * C }, bp + "_qkv");
    gb.addNode("Identity", { qkv }, outQkvName);
    return true;
}

bool emitHybridPostAttn(OnnxBuilder& gb,
                        const std::string& xn1In, const std::string& appWinIn, const std::string& motDiffIn,
                        int64_t H, int64_t W,
                        int64_t padL, int64_t padR, int64_t padT, int64_t padB,
                        int64_t shift, const std::string& bp,
                        int64_t C, int64_t md,
                        const std::unordered_map<std::string, FgxTensor>& weights,
                        std::string& outXFlat, std::string& outMotFlat,
                        std::string& err) {
    const int64_t ws = 7;
    const int64_t Hp = H + padT + padB, Wp = W + padL + padR;
    const int64_t nW = (Hp / ws) * (Wp / ws);
    const int64_t winTokens = 2 * nW * 49;
    const int64_t hwTokens  = 2 * H * W;

    const auto* mpw  = gb.req(weights, bp + ".attn.motion_proj.weight", err); if (!mpw) return false;
    const auto* mpb  = gb.req(weights, bp + ".attn.motion_proj.bias", err);   if (!mpb) return false;
    const auto* pw   = gb.req(weights, bp + ".attn.proj.weight", err); if (!pw) return false;
    const auto* pb   = gb.req(weights, bp + ".attn.proj.bias", err);   if (!pb) return false;
    const auto* n2w  = gb.req(weights, bp + ".norm2.weight", err); if (!n2w) return false;
    const auto* n2b  = gb.req(weights, bp + ".norm2.bias", err);   if (!n2b) return false;
    const auto* fc1w = gb.req(weights, bp + ".mlp.fc1.weight", err); if (!fc1w) return false;
    const auto* fc1b = gb.req(weights, bp + ".mlp.fc1.bias", err);   if (!fc1b) return false;
    const auto* dww  = gb.req(weights, bp + ".mlp.dwconv.dwconv.weight", err, 4); if (!dww) return false;
    const auto* dwb  = gb.req(weights, bp + ".mlp.dwconv.dwconv.bias", err, 1);   if (!dwb) return false;
    const auto* fc2w = gb.req(weights, bp + ".mlp.fc2.weight", err); if (!fc2w) return false;
    const auto* fc2b = gb.req(weights, bp + ".mlp.fc2.bias", err);   if (!fc2b) return false;

    std::vector<int32_t> fwdIdx, revIdx;
    makeWindowGatherIndices(H, W, padL, padR, padT, padB, shift, fwdIdx, revIdx, ws);
    const std::string revC = gb.constI32(revIdx, bp + "_rev");

    std::string motProj = gb.linear2D(motDiffIn, winTokens, md, md, *mpw, *mpb, { 2, nW * 49, md }, bp + "_mproj");
    outMotFlat = gb.addNode("Gather", { motProj, revC }, "", bp + "_mrev", { makeAttrInt("axis", 1) });

    std::string appProj = gb.linear2D(appWinIn, winTokens, C, C, *pw, *pb, { 2, nW * 49, C }, bp + "_aproj");
    std::string appRev  = gb.addNode("Gather", { appProj, revC }, "", bp + "_arev", { makeAttrInt("axis", 1) });
    std::string xMid    = gb.addNode("Add", { xn1In, appRev }, "", bp + "_attno");

    std::string xn2 = gb.layerNorm(xMid, *n2w, *n2b, bp + "_ln2");
    std::string fc1 = gb.linear2D(xn2, hwTokens, C, 4 * C, *fc1w, *fc1b, { 2, H, W, 4 * C }, bp + "_fc1");
    std::string dw  = gb.conv2d(gb.transpose(fc1, { 0, 3, 1, 2 }), *dww, dwb, 1, 1, 1, C * 4, bp + "_dw");
    std::string ge  = gb.transpose(gb.fastGelu(dw, bp + "_gelu"), { 0, 2, 3, 1 });
    std::string fc2 = gb.linear2D(ge, hwTokens, 4 * C, C, *fc2w, *fc2b, { 2, H * W, C }, bp + "_fc2");
    outXFlat = gb.addNode("Add", { xMid, fc2 }, "", bp + "_out");
    return true;
}

} // namespace

bool buildFgxEma32HybridBackbone(const std::unordered_map<std::string, FgxTensor>& weights,
                                 uint32_t padH, uint32_t padW,
                                 FgxHybridBackbonePlan& outPlan,
                                 std::string& error) {
    error.clear();
    outPlan = {};
    const int64_t H = int64_t(padH), W = int64_t(padW);
    const int64_t h2 = H / 2, w2 = W / 2;
    const int64_t h4 = H / 4, w4 = W / 4;
    const int64_t H4 = H / 8, W4 = W / 8;
    const int64_t H5 = H / 16, W5 = W / 16;
    const int64_t ws = 7;

    const int64_t Hp4 = ((H4 + ws - 1) / ws) * ws, Wp4 = ((W4 + ws - 1) / ws) * ws;
    const int64_t pT4 = (Hp4 - H4) / 2, pB4 = Hp4 - H4 - pT4;
    const int64_t pL4 = (Wp4 - W4) / 2, pR4 = Wp4 - W4 - pL4;
    const int64_t nW4 = (Hp4 / ws) * (Wp4 / ws);

    const int64_t Hp5 = ((H5 + ws - 1) / ws) * ws, Wp5 = ((W5 + ws - 1) / ws) * ws;
    const int64_t pT5 = (Hp5 - H5) / 2, pB5 = Hp5 - H5 - pT5;
    const int64_t pL5 = (Wp5 - W5) / 2, pR5 = Wp5 - W5 - pL5;
    const int64_t nW5 = (Hp5 / ws) * (Wp5 / ws);

    outPlan.b4NW = static_cast<uint32_t>(nW4);
    outPlan.b5NW = static_cast<uint32_t>(nW5);
    outPlan.b4MaskBits[0] = makeSwinMaskBitset(H4, W4, pL4, pR4, pT4, pB4, 0, ws);
    outPlan.b4MaskBits[1] = makeSwinMaskBitset(H4, W4, pL4, pR4, pT4, pB4, 3, ws);
    outPlan.b5MaskBits[0] = makeSwinMaskBitset(H5, W5, pL5, pR5, pT5, pB5, 0, ws);
    outPlan.b5MaskBits[1] = makeSwinMaskBitset(H5, W5, pL5, pR5, pT5, pB5, 3, ws);

    // Precompute cor_embed FP16 tables for all 8 attention blocks
    for (int bi = 0; bi < 4; ++bi) {
        const int64_t shift = (bi % 2 == 1) ? 3 : 0;
        std::vector<uint16_t> unusedHeads;
        const std::string p4 = "feature_bone.block4." + std::to_string(bi);
        auto itW4 = weights.find(p4 + ".attn.cor_embed.weight");
        auto itB4 = weights.find(p4 + ".attn.cor_embed.bias");
        if (itW4 == weights.end() || itB4 == weights.end()) { error = "Missing block4 cor_embed"; return false; }
        if (!makeCorEmbedFp16(H4, W4, pL4, pR4, pT4, pB4, shift, 8, itW4->second, itB4->second, outPlan.b4CorFp16[bi], unusedHeads, ws)) {
            error = "Unexpected FGXEMA32 coordinate embedding shape: " + p4;
            return false;
        }

        const std::string p5 = "feature_bone.block5." + std::to_string(bi);
        auto itW5 = weights.find(p5 + ".attn.cor_embed.weight");
        auto itB5 = weights.find(p5 + ".attn.cor_embed.bias");
        if (itW5 == weights.end() || itB5 == weights.end()) { error = "Missing block5 cor_embed"; return false; }
        if (!makeCorEmbedFp16(H5, W5, pL5, pR5, pT5, pB5, shift, 16, itW5->second, itB5->second, outPlan.b5CorFp16[bi], unusedHeads, ws)) {
            error = "Unexpected FGXEMA32 coordinate embedding shape: " + p5;
            return false;
        }
    }

    // Segment 0: Stem (block1..3) + patch_embed4 + block4.0 pre-attn
    {
        OnnxBuilder gb("s0_");
        std::string f1 = gb.convPrelu("imgs_pad", weights, "feature_bone.block1.conv.0.weight", "feature_bone.block1.conv.0.bias", "feature_bone.block1.conv.1.weight", 1, "b1_c0", error); if (f1.empty()) return false;
        f1 = gb.convPrelu(f1, weights, "feature_bone.block1.conv.2.weight", "feature_bone.block1.conv.2.bias", "feature_bone.block1.conv.3.weight", 1, "b1_c1", error); if (f1.empty()) return false;
        std::string f2 = gb.convPrelu(f1, weights, "feature_bone.patch_embed2.0.weight", "feature_bone.patch_embed2.0.bias", "feature_bone.patch_embed2.1.weight", 2, "pe2", error); if (f2.empty()) return false;
        f2 = gb.convPrelu(f2, weights, "feature_bone.block2.conv.0.weight", "feature_bone.block2.conv.0.bias", "feature_bone.block2.conv.1.weight", 1, "b2_c0", error); if (f2.empty()) return false;
        f2 = gb.convPrelu(f2, weights, "feature_bone.block2.conv.2.weight", "feature_bone.block2.conv.2.bias", "feature_bone.block2.conv.3.weight", 1, "b2_c1", error); if (f2.empty()) return false;
        std::string f3 = gb.convPrelu(f2, weights, "feature_bone.patch_embed3.0.weight", "feature_bone.patch_embed3.0.bias", "feature_bone.patch_embed3.1.weight", 2, "pe3", error); if (f3.empty()) return false;
        f3 = gb.convPrelu(f3, weights, "feature_bone.block3.conv.0.weight", "feature_bone.block3.conv.0.bias", "feature_bone.block3.conv.1.weight", 1, "b3_c0", error); if (f3.empty()) return false;
        f3 = gb.convPrelu(f3, weights, "feature_bone.block3.conv.2.weight", "feature_bone.block3.conv.2.bias", "feature_bone.block3.conv.3.weight", 1, "b3_c1", error); if (f3.empty()) return false;

        struct BranchSpec { std::string src; int idx; int64_t stride; int64_t dil; };
        const BranchSpec specs[7] = {
            { f3, 0, 2, 1 }, { f2, 1, 4, 1 }, { f2, 2, 4, 2 },
            { f1, 3, 8, 1 }, { f1, 4, 8, 2 }, { f1, 5, 8, 3 }, { f1, 6, 8, 4 },
        };
        std::vector<std::string> branches;
        for (const auto& s : specs) {
            const std::string kp = "feature_bone.patch_embed4.layers." + std::to_string(s.idx);
            const auto* wt = gb.req(weights, kp + ".weight", error, 4); if (!wt) return false;
            const auto* bt = gb.req(weights, kp + ".bias", error, 1);   if (!bt) return false;
            branches.push_back(gb.conv2d(s.src, *wt, bt, s.stride, s.dil, s.dil, 1, "pe4_l" + std::to_string(s.idx)));
        }
        std::string p4Cat = gb.addNode("Concat", branches, "", "", { makeAttrInt("axis", 1) });
        const auto* p4pw = gb.req(weights, "feature_bone.patch_embed4.proj.weight", error, 4); if (!p4pw) return false;
        const auto* p4pb = gb.req(weights, "feature_bone.patch_embed4.proj.bias", error, 1);   if (!p4pb) return false;
        const auto* p4nw = gb.req(weights, "feature_bone.patch_embed4.norm.weight", error); if (!p4nw) return false;
        const auto* p4nb = gb.req(weights, "feature_bone.patch_embed4.norm.bias", error);   if (!p4nb) return false;
        std::string p4Proj = gb.conv2d(p4Cat, *p4pw, p4pb, 1, 0, 1, 1, "pe4_proj");
        std::string p4Norm = gb.layerNorm(gb.reshape(gb.transpose(p4Proj, { 0, 2, 3, 1 }), { 2, H4 * W4, 256 }), *p4nw, *p4nb, "pe4_ln");

        if (!emitHybridPreAttn(gb, p4Norm, H4, W4, pL4, pR4, pT4, pB4, 0, "feature_bone.block4.0", 256, 8,
                               weights, "xn1_out", "qkv_out", error)) return false;

        outPlan.segOnnx[0] = gb.serializeModel("vfg_bb_s0",
            { makeValueInfo("imgs_pad", ONNX_FLOAT16, { 2, 3, H, W }) },
            {
                makeValueInfo("xn1_out", ONNX_FLOAT16, { 2, H4 * W4, 256 }),
                makeValueInfo("qkv_out", ONNX_FLOAT16, { 2, nW4, 49, 768 }),
            }, 17, true);
    }

    // Segments 1..3: block4.(k-1) post-attn + block4.k pre-attn
    for (int k = 1; k <= 3; ++k) {
        OnnxBuilder gb("s" + std::to_string(k) + "_");
        std::string xNext, motFlat;
        if (!emitHybridPostAttn(gb, "xn1_in", "app_win", "mot_diff",
                                H4, W4, pL4, pR4, pT4, pB4, ((k - 1) % 2 == 1) ? 3 : 0,
                                "feature_bone.block4." + std::to_string(k - 1), 256, 64,
                                weights, xNext, motFlat, error)) return false;
        gb.addNode("Identity", { motFlat }, "mot_out");
        if (!emitHybridPreAttn(gb, xNext, H4, W4, pL4, pR4, pT4, pB4, (k % 2 == 1) ? 3 : 0,
                               "feature_bone.block4." + std::to_string(k), 256, 8,
                               weights, "xn1_out", "qkv_out", error)) return false;

        outPlan.segOnnx[k] = gb.serializeModel("vfg_bb_s" + std::to_string(k),
            {
                makeValueInfo("xn1_in",   ONNX_FLOAT16, { 2, H4 * W4, 256 }),
                makeValueInfo("app_win",  ONNX_FLOAT16, { 2, nW4 * 49, 256 }),
                makeValueInfo("mot_diff", ONNX_FLOAT16, { 2, nW4 * 49, 64 }),
            },
            {
                makeValueInfo("mot_out", ONNX_FLOAT16, { 2, H4 * W4, 64 }),
                makeValueInfo("xn1_out", ONNX_FLOAT16, { 2, H4 * W4, 256 }),
                makeValueInfo("qkv_out", ONNX_FLOAT16, { 2, nW4, 49, 768 }),
            }, 17, true);
    }

    // Segment 4: block4.3 post-attn + norm4 + PS2x2(b4_mot/app) + patch_embed5 + block5.0 pre-attn
    {
        OnnxBuilder gb("s4_");
        std::string x4End, mot3;
        if (!emitHybridPostAttn(gb, "xn1_in", "app_win", "mot_diff",
                                H4, W4, pL4, pR4, pT4, pB4, 3, "feature_bone.block4.3", 256, 64,
                                weights, x4End, mot3, error)) return false;

        std::string mot4Cat = gb.addNode("Concat", { "mot0", "mot1", "mot2", mot3 }, "", "", { makeAttrInt("axis", 2) });
        std::string b4MotNchw = gb.transpose(gb.reshape(mot4Cat, { 2, H4, W4, 256 }), { 0, 3, 1, 2 });
        gb.addNode("Identity", { gb.ps2Ps2(b4MotNchw) }, "b4_mot_ps");

        const auto* n4w = gb.req(weights, "feature_bone.norm4.weight", error); if (!n4w) return false;
        const auto* n4b = gb.req(weights, "feature_bone.norm4.bias", error);   if (!n4b) return false;
        std::string b4AppNchw = gb.transpose(gb.reshape(gb.layerNorm(x4End, *n4w, *n4b, "norm4"), { 2, H4, W4, 256 }), { 0, 3, 1, 2 });
        gb.addNode("Identity", { gb.ps2Ps2(b4AppNchw) }, "b4_app_ps");

        const auto* p5pw = gb.req(weights, "feature_bone.patch_embed5.proj.weight", error, 4); if (!p5pw) return false;
        const auto* p5pb = gb.req(weights, "feature_bone.patch_embed5.proj.bias", error, 1);   if (!p5pb) return false;
        const auto* p5nw = gb.req(weights, "feature_bone.patch_embed5.norm.weight", error); if (!p5nw) return false;
        const auto* p5nb = gb.req(weights, "feature_bone.patch_embed5.norm.bias", error);   if (!p5nb) return false;
        std::string p5Conv = gb.conv2d(b4AppNchw, *p5pw, p5pb, 2, 1, 1, 1, "pe5_proj");
        std::string p5Norm = gb.layerNorm(gb.reshape(gb.transpose(p5Conv, { 0, 2, 3, 1 }), { 2, H5 * W5, 512 }), *p5nw, *p5nb, "pe5_ln");

        if (!emitHybridPreAttn(gb, p5Norm, H5, W5, pL5, pR5, pT5, pB5, 0, "feature_bone.block5.0", 512, 16,
                               weights, "xn1_out", "qkv_out", error)) return false;

        outPlan.segOnnx[4] = gb.serializeModel("vfg_bb_s4",
            {
                makeValueInfo("xn1_in",   ONNX_FLOAT16, { 2, H4 * W4, 256 }),
                makeValueInfo("app_win",  ONNX_FLOAT16, { 2, nW4 * 49, 256 }),
                makeValueInfo("mot_diff", ONNX_FLOAT16, { 2, nW4 * 49, 64 }),
                makeValueInfo("mot0",     ONNX_FLOAT16, { 2, H4 * W4, 64 }),
                makeValueInfo("mot1",     ONNX_FLOAT16, { 2, H4 * W4, 64 }),
                makeValueInfo("mot2",     ONNX_FLOAT16, { 2, H4 * W4, 64 }),
            },
            {
                makeValueInfo("b4_mot_ps", ONNX_FLOAT16, { 2, 16, h2, w2 }),
                makeValueInfo("b4_app_ps", ONNX_FLOAT16, { 2, 16, h2, w2 }),
                makeValueInfo("xn1_out",   ONNX_FLOAT16, { 2, H5 * W5, 512 }),
                makeValueInfo("qkv_out",   ONNX_FLOAT16, { 2, nW5, 49, 1536 }),
            }, 17, true);
    }

    // Segments 5..7: block5.(k-1) post-attn + block5.k pre-attn
    for (int k = 1; k <= 3; ++k) {
        const int segIdx = 4 + k;
        OnnxBuilder gb("s" + std::to_string(segIdx) + "_");
        std::string xNext, motFlat;
        if (!emitHybridPostAttn(gb, "xn1_in", "app_win", "mot_diff",
                                H5, W5, pL5, pR5, pT5, pB5, ((k - 1) % 2 == 1) ? 3 : 0,
                                "feature_bone.block5." + std::to_string(k - 1), 512, 128,
                                weights, xNext, motFlat, error)) return false;
        gb.addNode("Identity", { motFlat }, "mot_out");
        if (!emitHybridPreAttn(gb, xNext, H5, W5, pL5, pR5, pT5, pB5, (k % 2 == 1) ? 3 : 0,
                               "feature_bone.block5." + std::to_string(k), 512, 16,
                               weights, "xn1_out", "qkv_out", error)) return false;

        outPlan.segOnnx[segIdx] = gb.serializeModel("vfg_bb_s" + std::to_string(segIdx),
            {
                makeValueInfo("xn1_in",   ONNX_FLOAT16, { 2, H5 * W5, 512 }),
                makeValueInfo("app_win",  ONNX_FLOAT16, { 2, nW5 * 49, 512 }),
                makeValueInfo("mot_diff", ONNX_FLOAT16, { 2, nW5 * 49, 128 }),
            },
            {
                makeValueInfo("mot_out", ONNX_FLOAT16, { 2, H5 * W5, 128 }),
                makeValueInfo("xn1_out", ONNX_FLOAT16, { 2, H5 * W5, 512 }),
                makeValueInfo("qkv_out", ONNX_FLOAT16, { 2, nW5, 49, 1536 }),
            }, 17, true);
    }

    // Segment 8: block5.3 post-attn + norm5 + PS2x2(b5_mot/app)
    {
        OnnxBuilder gb("s8_");
        std::string x5End, mot3;
        if (!emitHybridPostAttn(gb, "xn1_in", "app_win", "mot_diff",
                                H5, W5, pL5, pR5, pT5, pB5, 3, "feature_bone.block5.3", 512, 128,
                                weights, x5End, mot3, error)) return false;

        std::string mot5Cat = gb.addNode("Concat", { "mot0", "mot1", "mot2", mot3 }, "", "", { makeAttrInt("axis", 2) });
        std::string b5MotNchw = gb.transpose(gb.reshape(mot5Cat, { 2, H5, W5, 512 }), { 0, 3, 1, 2 });
        gb.addNode("Identity", { gb.ps2Ps2(b5MotNchw) }, "b5_mot_ps");

        const auto* n5w = gb.req(weights, "feature_bone.norm5.weight", error); if (!n5w) return false;
        const auto* n5b = gb.req(weights, "feature_bone.norm5.bias", error);   if (!n5b) return false;
        std::string b5AppNchw = gb.transpose(gb.reshape(gb.layerNorm(x5End, *n5w, *n5b, "norm5"), { 2, H5, W5, 512 }), { 0, 3, 1, 2 });
        gb.addNode("Identity", { gb.ps2Ps2(b5AppNchw) }, "b5_app_ps");

        outPlan.segOnnx[8] = gb.serializeModel("vfg_bb_s8",
            {
                makeValueInfo("xn1_in",   ONNX_FLOAT16, { 2, H5 * W5, 512 }),
                makeValueInfo("app_win",  ONNX_FLOAT16, { 2, nW5 * 49, 512 }),
                makeValueInfo("mot_diff", ONNX_FLOAT16, { 2, nW5 * 49, 128 }),
                makeValueInfo("mot0",     ONNX_FLOAT16, { 2, H5 * W5, 128 }),
                makeValueInfo("mot1",     ONNX_FLOAT16, { 2, H5 * W5, 128 }),
                makeValueInfo("mot2",     ONNX_FLOAT16, { 2, H5 * W5, 128 }),
            },
            {
                makeValueInfo("b5_mot_ps", ONNX_FLOAT16, { 2, 32, h4, w4 }),
                makeValueInfo("b5_app_ps", ONNX_FLOAT16, { 2, 32, h4, w4 }),
            }, 17, true);
    }

    return true;
}

} // namespace nr::fg::vfg
