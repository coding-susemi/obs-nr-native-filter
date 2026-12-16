// SPDX-License-Identifier: GPL-3.0-only
#include "nr_core.h"
#include "ParityEncode.h"
#include "ParityDecode.h"
#include "NrDownsampleEncode.h"
#include "NrDownsampleEncode2x.h"
#include "NrResidualComposite.h"
#include <stdexcept>
#include <utility>
namespace nr {
Core::Core(uint64_t id,std::unique_ptr<Codec> codec,std::unique_ptr<ModelEvaluator> evaluator)
    : instanceId_(id),codec_(std::move(codec)),evaluator_(std::move(evaluator)) {
    if(!id || !codec_ || !evaluator_) throw std::invalid_argument("core requires instance-owned adapters");
}
CoreResult Core::record(const CoreInput& in) {
    const auto& job=in.job;
    const auto& r=in.resources;
    const auto& d=job.input.descriptor;
    const auto& t=job.input.settings.tuning;
    const Extent native{d.active.width,d.active.height};
    const auto work=work_extent(d.active,job.input.settings.workScale);
    const bool reduced=job.input.settings.workScale<100;
    const auto compact=[](const CoreTexture& x,Extent size) {
        return x.valid() && x.allocation==size && x.active==Rect{0,0,size.width,size.height};
    };
    // Canonical source/keep/output stay native; only model-side images use the work extent.
    // Guide subrects remain independent, exactly as R2 SetModelRegions.
    if(input_problem(job.input,in.epochs)!=Reason::None || !job.key.valid() ||
        job.key.frame!=job.input.key || job.key.frame.instanceId!=instanceId_ ||
        job.key.historyEpoch!=in.epochs.historyEpoch || job.key.resourceGeneration!=in.epochs.resourceGeneration ||
        !job.deadlineTick || job.deadlineTick<=job.input.canonicalTick ||
        !in.commands || !r.codecHeap || !compact(r.raw,native) || !compact(r.proxy,native) || !compact(r.keep,native) ||
        !compact(r.model,work) || !compact(r.output,native) || !r.depth.valid() || !r.motion.valid() ||
        !in.passes || in.passes>2 || in.passes>job.input.settings.passes ||
        (reduced && !compact(in.workProxy,work)) ||
        (in.passes>1 && (!compact(in.modelB,work) || !compact(in.modelC,work))) ||
        !in.history.epoch || in.history.epoch!=job.key.historyEpoch || (!in.history.valid && !in.history.reset) ||
        !std::isfinite(in.whitePoint) || in.whitePoint<=0 ||
        !std::isfinite(in.mvScaleX) || !std::isfinite(in.mvScaleY) ||
        (in.codecColor!=ColorSpace::Rec709Srgb && in.codecColor!=ColorSpace::ScRgbLinear) ||
        ((d.color==ColorSpace::Rec709Srgb)!=(in.codecColor==ColorSpace::Rec709Srgb)) ||
        (in.codecAlpha!=AlphaMode::Straight && in.codecAlpha!=AlphaMode::Opaque))
        return {CoreState::InvalidInput,false,false,0};
    std::array<const CoreTexture*,8> textures{&r.raw,&r.proxy,&r.keep,&r.model,&r.output};
    size_t count=5;
    if(reduced) textures[count++]=&in.workProxy;
    if(in.passes>1) { textures[count++]=&in.modelB; textures[count++]=&in.modelC; }
    for(size_t i=0;i<count;++i) for(size_t j=0;j<i;++j)
        if(textures[i]->native==textures[j]->native) return {CoreState::InvalidInput,false,false,0};
    if(!job.input.settings.enabled) return {CoreState::Disabled,false,false,0};
    CodecConstants c;
    c.width=d.active.width; c.height=d.active.height; c.whitePoint=in.whitePoint;
    c.passthrough=in.codecColor==ColorSpace::Rec709Srgb ? 1u : 0u;
    c.strength=job.input.settings.strength.value;
    if(!codec_->encode(in,c)) return {CoreState::EncodeError,false,false,0};
    const auto& source=reduced?in.workProxy:r.proxy;
    if(reduced && !codec_->downsample(in,r.proxy,source)) return {CoreState::EncodeError,false,false,0};
    const auto& p2=job.input.settings.pass2Tuning?*job.input.settings.pass2Tuning:t;
    const ModelTuning later{p2.preset,p2.style,p2.intensity,p2.localStructure,
        job.input.settings.pass2Tuning?p2.localTone:0.0f,p2.skinStructure,p2.autoMask};
    uint32_t completed=0,code=0,passError=0,failedPass=0;
    for(uint32_t pass=0;pass<in.passes;++pass) {
        const auto& answer=pass%2?in.modelB:r.model;
        const ModelInput model{in,pass?in.modelC:source,r.depth,r.motion,answer,pass?later:t,pass};
        const auto result=evaluator_->evaluate(model);
        code=result.code;
        switch(result.state) {
        case EvaluationState::Error:
            return {CoreState::EvaluationError,completed!=0,false,code,completed,0,pass+1};
        case EvaluationState::NotReady:
            return {CoreState::NotReady,completed!=0,false,code,completed,0,pass+1};
        case EvaluationState::Evaluated: break;
        }
        ++completed;
        if(completed<in.passes && !codec_->clamp(in,answer,in.modelC,pass)) {
            // No clamp commands recorded: A/B retains the last answer, so one final resolve is safe.
            passError=core_clamp_refused;failedPass=pass+2;break;
        }
    }
    c.mode=1;
    const auto& answer=completed%2?r.model:in.modelB;
    if(!codec_->resolve(in,c,source,answer)) return {CoreState::ResolveError,true,false,0,completed,passError,failedPass};
    return {CoreState::Recorded,true,true,code,completed,passError,failedPass};
}
namespace {
void checked(HRESULT result) { if(FAILED(result)) throw std::runtime_error("D3D12 codec initialization failed"); }
}
void nr_transition(NrList* list,ID3D12Resource* texture,D3D12_RESOURCE_STATES before,D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{}; b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition={texture,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,before,after}; list->ResourceBarrier(1,&b);
}
NrImage nr_image(ID3D12Device* device,Extent size,DXGI_FORMAT format) {
    D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width=size.width;d.Height=size.height;d.Format=format;d.MipLevels=d.DepthOrArraySize=1;
    d.SampleDesc.Count=1;d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    NrImage image;
    checked(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,nrWrite,nullptr,IID_PPV_ARGS(&image)));
    return image;
}
NrKernel::NrKernel(ID3D12Device* device,std::span<const unsigned char> bytes,UINT slots):device_(device) {
    static_assert(kNrResidualConstantCount+1<=64);
    D3D12_DESCRIPTOR_RANGE ranges[]={{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,7,0,0,0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,3,0,0,7}};
    D3D12_ROOT_PARAMETER p[2]{};
    p[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    p[0].Constants={0,0,kNrResidualConstantCount};
    p[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;p[1].DescriptorTable={2,ranges};
    D3D12_STATIC_SAMPLER_DESC samplers[2]{};
    for(UINT i=0;i<2;++i) {
        auto& s=samplers[i];s.ShaderRegister=i;
        s.Filter=i?D3D12_FILTER_MIN_MAG_MIP_LINEAR:D3D12_FILTER_MIN_MAG_MIP_POINT;
        s.AddressU=s.AddressV=s.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s.MaxLOD=D3D12_FLOAT32_MAX;s.MaxAnisotropy=1;s.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    }
    D3D12_ROOT_SIGNATURE_DESC desc{2,p,2,samplers,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3DBlob> blob,error;
    checked(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error));
    checked(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root_)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC ps{};ps.pRootSignature=root_.Get();ps.CS={bytes.data(),bytes.size()};
    checked(device->CreateComputePipelineState(&ps,IID_PPV_ARGS(&pipeline_)));
    D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,10*slots,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    checked(device->CreateDescriptorHeap(&h,IID_PPV_ARGS(&heap_)));
}
void NrKernel::dispatch(const NrDispatch& job,const void* data,UINT count) const {
    auto* h=heap_.Get();auto* list=job.list;
    if(!list || !job.group || !job.inputs.size() || !job.outputs.size() || job.inputs.size()>7 ||
       job.outputs.size()>3 || job.slot>=h->GetDesc().NumDescriptors/10)
        throw std::invalid_argument("NR dispatch table");
    const UINT stride=device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu=h->GetCPUDescriptorHandleForHeapStart();auto gpu=h->GetGPUDescriptorHandleForHeapStart();
    cpu.ptr+=SIZE_T(job.slot)*10*stride;gpu.ptr+=UINT64(job.slot)*10*stride;
    for(UINT i=0;i<10;++i) {
        if(i<7)device_->CreateShaderResourceView(job.inputs.begin()[i%job.inputs.size()],nullptr,cpu);
        else device_->CreateUnorderedAccessView(job.outputs.begin()[(i-7)%job.outputs.size()],nullptr,nullptr,cpu);
        cpu.ptr+=stride;
    }
    list->SetDescriptorHeaps(1,&h);list->SetComputeRootSignature(root_.Get());list->SetPipelineState(pipeline_.Get());
    list->SetComputeRoot32BitConstants(0,count,data,0);list->SetComputeRootDescriptorTable(1,gpu);
    list->Dispatch((job.size.width+job.group-1)/job.group,(job.size.height+job.group-1)/job.group,1);
}
namespace {
ID3D12Resource* image(const CoreTexture& t) {return static_cast<ID3D12Resource*>(t.native);}
struct Parity {
    float white=1,transfer=1,color=1,hdr=0;
    Extent size;
    uint32_t srgb=0,bypass=0;
};
Parity parity(const CoreInput& in,Extent size) {
    const bool sdr=in.codecColor==ColorSpace::Rec709Srgb;
    return {1,1,1,sdr?0.f:1.f,size,sdr?1u:0u,0};
}
struct Residual {
    float total=1,darken=1,brighten=1,color=1,luminance=1,protection=0,feather=0,hdr=0;
    float regionsAndCorrection[28]{};
    float limit=.5f,detail=0,stackStrength=0,stack=0,encode=0,dither=0;
    std::array<float,kNrFineTuneConstantCount> fine{};
};
static_assert(offsetof(Residual,fine)==4*kNrFineTuneConstantOffset && sizeof(Residual)==4*kNrResidualConstantCount);
}
NrLinearCodec::NrLinearCodec(ID3D12Device* d,std::span<const std::byte> clampShader,const Settings& settings,Extent size)
    :D3D12Codec(d,clampShader),encode_(d,nr_ParityEncode),reduce_(d,nr_NrDownsampleEncode),
    half_(d,nr_NrDownsampleEncode2x),decode_(d,nr_ParityDecode),composite_(d,nr_NrResidualComposite,3) {
    const auto work=work_extent({0,0,size.width,size.height},settings.workScale);
    if(settings.workScale<100)reduced_=nr_image(d,work);
    decoded_=nr_image(d,work);first_=nr_image(d,size);
}
bool NrLinearCodec::encode(const CoreInput& in,const CodecConstants&) {
    const auto& r=in.resources;auto* list=static_cast<NrList*>(in.commands);
    const auto size=r.raw.allocation;
    const auto d=first_->GetDesc(),w=decoded_->GetDesc();
    if(!list || d.Width!=size.width || d.Height!=size.height || !in.job.input.settings.valid() ||
       w.Width!=r.model.allocation.width || w.Height!=r.model.allocation.height ||
       bool(reduced_)!=(in.job.input.settings.workScale<100))return false;
    encode_.run({list,size,16,{image(r.raw)},{image(r.proxy),image(r.keep)}},parity(in,size));
    for(auto* t:{image(r.proxy),image(r.keep)})nr_transition(list,t,nrWrite,nrRead);
    return true;
}
bool NrLinearCodec::downsample(const CoreInput& in,const CoreTexture& from,const CoreTexture& to) {
    if(!reduced_ || to.allocation!=in.resources.model.allocation)return false;
    auto* list=static_cast<NrList*>(in.commands);
    const auto s=from.allocation,w=to.allocation;
    const struct {Extent src,dst;float hdr;UINT x,y,pad;} c{s,w,parity(in,w).hdr,8,8,0};
    const auto& kernel=s.width==2*w.width && s.height==2*w.height?half_:reduce_;
    kernel.run({list,w,8,{image(in.resources.keep)},{reduced_.Get(),image(to)}},c);
    for(auto* t:{reduced_.Get(),image(to)})nr_transition(list,t,nrWrite,nrRead);
    return true;
}
bool NrLinearCodec::resolve(const CoreInput& in,const CodecConstants& c,const CoreTexture& source,const CoreTexture& answer) {
    auto* list=static_cast<NrList*>(in.commands);const auto& r=in.resources;
    auto* base=image(r.keep);auto* low=reduced_?reduced_.Get():base;
    const auto size=r.raw.allocation;const auto& s=in.job.input.settings;
    const auto params=parity(in,source.allocation);
    nr_transition(list,image(answer),nrWrite,nrRead);
    decode_.run({list,source.allocation,16,{low,image(source),image(answer)},{decoded_.Get()}},params);
    nr_transition(list,decoded_.Get(),nrWrite,nrRead);
    Residual k;k.hdr=params.hdr;k.total=c.strength;k.fine=s.fineTune.constants();
    composite_.run({list,size,16,{base,low,decoded_.Get()},{first_.Get()}},k);
    nr_transition(list,first_.Get(),nrWrite,nrRead);
    // Fine controls shape the look, never select the codec or disable the Lab layer.
    k.stack=1;k.stackStrength=s.stackStrength.value;
    composite_.run({list,size,16,{first_.Get(),base,decoded_.Get()},{image(r.output)},1},k);
    for(auto* t:{first_.Get(),decoded_.Get()})nr_transition(list,t,nrRead,nrWrite);
    if(reduced_)nr_transition(list,low,nrRead,nrWrite);
    return true;
}
ID3D12Resource* NrLinearCodec::finish(const CoreInput& in,ID3D12Resource* source) {
    if(in.codecColor!=ColorSpace::Rec709Srgb)return source;
    auto* list=static_cast<NrList*>(in.commands);
    Residual k;k.total=0;k.encode=1;k.dither=1.f/255;
    composite_.run({list,in.resources.raw.allocation,16,{source,image(in.resources.keep),image(in.resources.raw)},
        {first_.Get()},2},k);
    nr_transition(list,first_.Get(),nrWrite,nrRead);
    return first_.Get();
}
D3D12Codec::D3D12Codec(ID3D12Device* device,std::span<const std::byte> shader) : device_(device) {
    if(!device || shader.empty()) throw std::invalid_argument("device and compiled shader required");
    stride_=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0]={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,0,0,0};
    ranges[1]={D3D12_DESCRIPTOR_RANGE_TYPE_UAV,2,0,0,3};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants={0,0,sizeof(CodecConstants)/4};
    params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable={2,ranges};
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxLOD=D3D12_FLOAT32_MAX; sampler.MaxAnisotropy=1;
    sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
    D3D12_ROOT_SIGNATURE_DESC desc{2,params,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Microsoft::WRL::ComPtr<ID3DBlob> blob,error;
    checked(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error));
    checked(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&root_)));
    D3D12_COMPUTE_PIPELINE_STATE_DESC pso{}; pso.pRootSignature=root_.Get();
    pso.CS={shader.data(),shader.size()};
    checked(device->CreateComputePipelineState(&pso,IID_PPV_ARGS(&pipeline_)));
}
bool D3D12Codec::dispatch(const CoreInput& in,const CodecConstants& constants,
    const CoreTexture& source,const CoreTexture& model,const CoreTexture& original,
    const CoreTexture& target,const CoreTexture& keep,uint32_t offset) {
    auto* cmd=static_cast<ID3D12GraphicsCommandList*>(in.commands);
    auto* heap=in.resources.codecHeap;
    if(!cmd || !heap || !constants.width || !constants.height) return false;
    const auto hd=heap->GetDesc();
    if(hd.Type!=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || hd.NumDescriptors<25 ||
        !(hd.Flags&D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) return false;
    const CoreTexture* inputs[5]={&source,&model,&original,&target,&keep};
    ID3D12Resource* textures[5]{};
    for(unsigned i=0;i<5;++i) {
        const auto& input=*inputs[i];
        if(!input.valid()) return false;
        auto* texture=static_cast<ID3D12Resource*>(input.native);
        textures[i]=texture;
        const auto d=texture->GetDesc();
        if(d.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width!=input.allocation.width ||
            d.Height!=input.allocation.height || d.DepthOrArraySize!=1 || d.MipLevels!=1 ||
            d.SampleDesc.Count!=1 || (i>=3 && !(d.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))) return false;
        Microsoft::WRL::ComPtr<ID3D12Device> owner;
        if(FAILED(texture->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get()!=device_.Get()) return false;
    }
    if(target.active!=Rect{0,0,constants.width,constants.height}) return false;
    auto cpu=heap->GetCPUDescriptorHandleForHeapStart(); cpu.ptr+=static_cast<SIZE_T>(offset)*stride_;
    for(UINT i=0;i<5;++i) {
        const auto d=textures[i]->GetDesc();
        if(i<3) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view{}; view.Format=d.Format;
            view.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
            view.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; view.Texture2D.MipLevels=1;
            device_->CreateShaderResourceView(textures[i],&view,cpu);
        } else {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view{}; view.Format=d.Format; view.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2D;
            device_->CreateUnorderedAccessView(textures[i],nullptr,&view,cpu);
        }
        cpu.ptr+=stride_;
    }
    if(constants.mode==1) nr_transition(cmd,textures[1],nrWrite,nrRead);
    if(constants.mode==3) nr_transition(cmd,textures[0],nrWrite,nrRead);
    auto gpu=heap->GetGPUDescriptorHandleForHeapStart(); gpu.ptr+=static_cast<UINT64>(offset)*stride_;
    cmd->SetDescriptorHeaps(1,&heap); cmd->SetComputeRootSignature(root_.Get()); cmd->SetPipelineState(pipeline_.Get());
    cmd->SetComputeRoot32BitConstants(0,sizeof(CodecConstants)/4,&constants,0);
    cmd->SetComputeRootDescriptorTable(1,gpu); cmd->Dispatch((constants.width+7)/8,(constants.height+7)/8,1);
    if(constants.mode==0) {
        nr_transition(cmd,textures[3],nrWrite,nrRead);
        nr_transition(cmd,textures[4],nrWrite,nrRead);
    }
    if(constants.mode==2) nr_transition(cmd,textures[3],nrWrite,nrRead);
    if(constants.mode==3) nr_transition(cmd,textures[0],nrRead,nrWrite);
    return true;
}
bool D3D12Codec::encode(const CoreInput& in,const CodecConstants& c) {
    const auto& r=in.resources;
    const Rect full{0,0,c.width,c.height};
    if(r.raw.active!=full || r.proxy.active!=full || r.keep.active!=full) return false;
    return dispatch(in,c,r.raw,r.model,r.keep,r.proxy,r.keep,0);
}
bool D3D12Codec::resolve(const CoreInput& in,const CodecConstants& c,const CoreTexture& source,const CoreTexture& answer) {
    const auto& r=in.resources;
    if(source.allocation!=answer.allocation || source.active!=answer.active ||
        source.active!=Rect{0,0,source.allocation.width,source.allocation.height} ||
        r.keep.active!=Rect{0,0,c.width,c.height}) return false;
    return dispatch(in,c,source,answer,r.keep,r.output,r.keep,5);
}
bool D3D12Codec::downsample(const CoreInput& in,const CoreTexture& from,const CoreTexture& to) {
    if(from.active!=Rect{0,0,from.allocation.width,from.allocation.height} ||
        to.active!=Rect{0,0,to.allocation.width,to.allocation.height} ||
        from.allocation.width<to.allocation.width || from.allocation.height<to.allocation.height ||
        from.native==to.native) return false;
    CodecConstants c;c.mode=2;c.width=to.active.width;c.height=to.active.height;
    return dispatch(in,c,from,in.resources.model,in.resources.keep,to,in.resources.keep,10);
}
bool D3D12Codec::clamp(const CoreInput& in,const CoreTexture& from,const CoreTexture& to,uint32_t slot) {
    if(slot>1 || from.allocation!=to.allocation || from.active!=to.active ||
        from.active!=Rect{0,0,from.allocation.width,from.allocation.height} || from.native==to.native) return false;
    CodecConstants c;c.mode=3;c.width=to.active.width;c.height=to.active.height;
    return dispatch(in,c,from,in.resources.model,in.resources.keep,to,in.resources.keep,15+5*slot);
}
}
