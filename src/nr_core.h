// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "nr_contract.h"
#include <d3d12.h>
#include <memory>
#include <span>
#include <wrl/client.h>
namespace nr {
// Source-lock R1/R2 ordering and defaults; resource lifetime remains with the job owner.
inline ModelTuning core_default_tuning() { return {0,0,1,1,1,-1,true}; }
struct CodecConstants {
    uint32_t mode=0; float whitePoint=1; uint32_t width=0,height=0;
    float transferStrength=1,colourStrength=1,maxRatio=2; uint32_t passthrough=0;
    float strength=1; float padding[3]{};
};
static_assert(sizeof(CodecConstants)==48);
struct CoreTexture {
    void* const native;
    const Extent allocation;
    const Rect active;
    bool valid() const {
        return native && allocation.width && allocation.height && active.width && active.height &&
            active.x<=allocation.width && active.y<=allocation.height &&
            active.width<=allocation.width-active.x && active.height<=allocation.height-active.y;
    }
};
struct CoreResources {
    const CoreTexture raw,proxy,keep,model,output,depth,motion;
    // Shader-visible CBV/SRV/UAV heap: 25 private descriptors per in-flight job.
    ID3D12DescriptorHeap* const codecHeap;
};
struct CoreHistory { const uint64_t epoch; const bool valid,reset; };
struct CoreInput {
    const JobContract job;
    const Epochs epochs;
    const CoreResources resources;
    const CoreHistory history;
    void* const commands;
    const float whitePoint; // Task9 supplies source-appropriate linear709 divisor, default 1.
    const float mvScaleX,mvScaleY; // Working-image pixels; no second resolution scaling.
    const ColorSpace codecColor; // Task9 canonical linear709/SDR; original job descriptor stays intact.
    const AlphaMode codecAlpha; // Task9 unpremultiplies before codec, restores afterward.
    const uint32_t passes=1; // Actual contiguous ready count, not the requested Settings::passes.
    const CoreTexture workProxy{nullptr,{0,0},{0,0,0,0}}; // Required only below 100%.
    const CoreTexture modelB{nullptr,{0,0},{0,0,0,0}},modelC{nullptr,{0,0},{0,0,0,0}};
    // A=resources.model; B/C required only for actual passes>1. All three use the work extent.
};
struct ModelInput {
    const CoreInput& input;
    const CoreTexture& color;
    const CoreTexture& depth;
    const CoreTexture& motion;
    const CoreTexture& output;
    const ModelTuning& tuning;
    const uint32_t pass=0; // Zero-based runtime::Pass selector.
};
enum class EvaluationState { NotReady, Evaluated, Error };
struct EvaluationResult { EvaluationState state; uint32_t code; };
class ModelEvaluator {
public:
    virtual ~ModelEvaluator()=default;
    // Task4 adapter owns Feature18 and all per-instance history/creation completion.
    virtual EvaluationResult evaluate(const ModelInput&)=0;
};
class Codec {
public:
    virtual ~Codec()=default;
    virtual bool encode(const CoreInput&,const CodecConstants&)=0;
    virtual bool downsample(const CoreInput&,const CoreTexture& from,const CoreTexture& to)=0;
    virtual bool clamp(const CoreInput&,const CoreTexture& from,const CoreTexture& to,uint32_t slot)=0;
    virtual bool resolve(const CoreInput&,const CodecConstants&,const CoreTexture& source,const CoreTexture& answer)=0;
};
enum class CoreState { InvalidInput, Disabled, NotReady, EncodeError, EvaluationError, ResolveError, Recorded };
inline constexpr uint32_t core_clamp_refused=0xe019; // Codec refused before recording commands.
struct CoreResult {
    CoreState state;
    bool evaluated,composed;
    uint32_t error;
    uint32_t passes=0,passError=0,failedPass=0;
    // passes=completed evaluations; failedPass=one-based first failed/skipped pass, or zero.
    // passError is core_clamp_refused only for safe inter-pass refusal; error retains evaluator code.
    // Recorded is NOT GPU-completed, publication-ready, or an inference-quality claim.
};
class Core {
    const uint64_t instanceId_;
    std::unique_ptr<Codec> codec_;
    std::unique_ptr<ModelEvaluator> evaluator_;
public:
    Core(uint64_t,std::unique_ptr<Codec>,std::unique_ptr<ModelEvaluator>);
    Core(const Core&)=delete;
    Core& operator=(const Core&)=delete;
    CoreResult record(const CoreInput&);
};
// Production D3D12 encode/resolve, using actual compiled nr_codec.hlsl bytes.
// Raw arrives NON_PIXEL_SHADER_RESOURCE; native proxy/keep/output and work-size A/B/C/workProxy UAV.
// Encode leaves proxy/keep readable; downsample leaves workProxy readable.
// Clamp restores its answer to UAV and leaves C UAV; evaluator temporarily makes C readable.
// Resolve leaves the final A/B answer readable and output UAV. Other A/B/C remain UAV.
// The worker owns lists, barriers to external COMMON and fence retirement, never OBS context.
class D3D12Codec : public Codec {
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    UINT stride_;
    bool dispatch(const CoreInput&,const CodecConstants&,const CoreTexture&,const CoreTexture&,
        const CoreTexture&,const CoreTexture&,const CoreTexture&,uint32_t);
public:
    D3D12Codec(ID3D12Device*,std::span<const std::byte> shader);
    bool encode(const CoreInput&,const CodecConstants&) override;
    bool downsample(const CoreInput&,const CoreTexture&,const CoreTexture&) override;
    bool clamp(const CoreInput&,const CoreTexture&,const CoreTexture&,uint32_t) override;
    bool resolve(const CoreInput&,const CodecConstants&,const CoreTexture&,const CoreTexture&) override;
};

// Worker-private kernels. The owner settles the preceding submission before
// recording again. Each dispatch within one recording has its own table.
using NrImage=Microsoft::WRL::ComPtr<ID3D12Resource>;
using NrList=ID3D12GraphicsCommandList;
inline constexpr auto nrRead=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
inline constexpr auto nrWrite=D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
void nr_transition(NrList*,ID3D12Resource*,D3D12_RESOURCE_STATES,D3D12_RESOURCE_STATES);
NrImage nr_image(ID3D12Device*,Extent,DXGI_FORMAT=DXGI_FORMAT_R16G16B16A16_FLOAT);
struct NrDispatch {
    NrList* list;
    Extent size;
    UINT group;
    std::initializer_list<ID3D12Resource*> inputs,outputs;
    UINT slot=0;
};
class NrKernel {
    Microsoft::WRL::ComPtr<ID3D12Device> device_;
    Microsoft::WRL::ComPtr<ID3D12RootSignature> root_;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pipeline_;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap_;
    void dispatch(const NrDispatch&,const void*,UINT) const;
public:
    NrKernel(ID3D12Device*,std::span<const unsigned char>,UINT slots=1);
    template<class T> void run(const NrDispatch& job,const T& constants) const {
        static_assert(sizeof(T)%4==0 && sizeof(T)/4<=kNrResidualConstantCount);
        dispatch(job,&constants,sizeof(T)/4);
    }
};

// Uses the audited codec only for the inter-evaluation clamp. Output and keep
// remain linear BT.709 until the worker has applied temporal/hold/reuse.
class NrLinearCodec final : public D3D12Codec {
    NrKernel encode_,reduce_,half_,decode_,composite_;
    NrImage reduced_,decoded_,first_;
public:
    NrLinearCodec(ID3D12Device*,std::span<const std::byte>,const Settings&,Extent);
    bool encode(const CoreInput&,const CodecConstants&) override;
    bool downsample(const CoreInput&,const CoreTexture&,const CoreTexture&) override;
    bool resolve(const CoreInput&,const CodecConstants&,const CoreTexture&,const CoreTexture&) override;
    // Returns an SRV, released back to UAV by the caller when distinct from source.
    ID3D12Resource* finish(const CoreInput&,ID3D12Resource* source);
};
}
