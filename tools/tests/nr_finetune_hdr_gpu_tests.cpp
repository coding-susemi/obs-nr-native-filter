// SPDX-License-Identifier: GPL-3.0-only
#include "nr_core_gpu_fixture.h"
#include "nr_model_passes.h"
#include "nr_stabilize.h"
#include <set>

namespace core_gpu {
constexpr Extent size{33,17};
constexpr size_t pixels=size.width*size.height;
constexpr size_t center=pixels/2;
Image constant(float x) {return Image(pixels,Pixel{x,x,x,1});}
NrImage input(Gpu& g,const Image& v) {
    auto t=g.texture(size);g.upload(t.Get(),v);return t;
}
void resume(Gpu& g,ID3D12Resource* result) {
    check(g.allocator->Reset());check(g.list->Reset(g.allocator.Get(),nullptr));
    check(g.device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(g.fence.ReleaseAndGetAddressOf())));
    g.barrier(result,D3D12_RESOURCE_STATE_COPY_SOURCE,nrWrite);
}
struct Vector {
    bool hdr;
    uint32_t scale;
    float stack;
    NrFineTuneSettings look{};
    bool proxy=false;
};
Image render(const std::vector<std::byte>& shader,Vector v) {
    Gpu g;
    const Extent native=v.scale==50?Extent{34,18}:size;
    const auto work=work_extent({0,0,native.width,native.height},v.scale);
    const float level=v.hdr?.01f:.4f;
    Image raw(size_t(native.width)*native.height,Pixel{level,level,level,1});
    if(v.hdr) {
        raw[0]={125,125,125,.5f}; // 10,000 nits at 80 nits per unit
        raw[1]={.15f,.0001f,.0002f,.375f};
    }
    auto src=g.texture(native),proxy=g.texture(native),keep=g.texture(native),out=g.texture(native);
    g.upload(src.Get(),raw);
    auto reduced=g.texture(work),answer=g.texture(work);
    g.upload(answer.Get(),Image(size_t(work.width)*work.height,v.hdr?Pixel{0,0,0,1}:Pixel{.6f,.6f,.6f,1}));
    g.barrier(answer.Get(),nrRead,nrWrite);
    auto heap=g.heap(25);
    const auto tex=[](const NrImage& t,Extent e){return CoreTexture{t.Get(),e,{0,0,e.width,e.height}};};
    const CoreResources r{tex(src,native),tex(proxy,native),tex(keep,native),tex(answer,work),tex(out,native),
        tex(src,native),tex(src,native),heap.Get()};
    const auto base=job(native,{v.scale,1,0,1,v.hdr});
    const Settings s{{1},true,"gpu",{1},core_default_tuning(),1,v.scale,{}, {},false,false,v.look,{},NrReuseMode::Off,{v.stack}};
    const JobContract j{base.key,{base.key.frame,2,1,1,1,1,SourceValidity::Valid,base.input.descriptor,s},3};
    const CoreInput in{j,{7,1,1,1},r,{1,true,false},g.list.Get(),1,1,1,j.input.descriptor.color,
        AlphaMode::Straight,1,tex(reduced,work)};
    NrLinearCodec codec(g.device.Get(),shader,s,native);
    require(codec.encode(in,{}),"parity encode");
    if(v.proxy) {g.barrier(proxy.Get(),nrRead,nrWrite);return g.finish(proxy.Get());}
    if(v.scale<100)require(codec.downsample(in,r.proxy,in.workProxy),"linear downsample");
    require(codec.resolve(in,{},v.scale<100?in.workProxy:r.proxy,r.model),"parity + residual");
    return g.finish(out.Get());
}
void hdrAndLook(const std::vector<std::byte>& shader) {
    const auto proxy=render(shader,{true,100,1,{},true});
    const float expected=1.055f*std::pow(.01f*80/203,1.f/2.4f)-.055f;
    std::set<int> codes;double sum=0;
    for(size_t i=2;i<pixels;++i) {
        const auto code=std::lround(proxy[i][0]*255);
        require(std::abs(float(code)-expected*255)<1.51f,"TPDF beyond one LSB plus rounding");
        codes.insert(int(code));sum+=code;
    }
    require(codes.size()==3 && std::abs(sum/(pixels-2)-expected*255)<.1,"TPDF missing or biased");
    for(UINT scale:{50u,75u,100u}) {
        const auto hdr=render(shader,{true,scale,1});
        for(auto p:hdr) {
            const auto [r,g,b,a]=p;
            require(std::isfinite(r+g+b+a) && .627404*r+.329283*g+.043313*b>=0 &&
                .069097*r+.919540*g+.011362*b>=0 && .016391*r+.088013*g+.895595*b>=0,"negative BT.2020");
        }
        require(hdr[0][0]>124 && hdr[0][3]==.5f && hdr[1][3]==.375f,"HDR headroom or alpha");
        require(hdr[center][0]>0 && hdr[center][0]<.01f,"shadow detail lost");
    }
    const auto first=render(shader,{false,100,0}),stack=render(shader,{false,100,1});
    require(std::abs(first[center][0]-.31855f)<.001 && stack[center][0]>first[center][0]+.04f,
        "fine off must retain linear parity and Oklab stack");
    NrFineTuneSettings look;look.enabled=true;look.maxBrighten=.125f;
    const auto limited=render(shader,{false,100,1,look});
    require(limited[center][0]>.132f && limited[center][0]<.159f,"two successive EV limits");
    std::puts("HDR 10000 nits: zero negative BT.2020; parity, stack, EV, TPDF verified");
}
void temporal(const std::filesystem::path& path) {
    Gpu g;
    NrTemporal pass(g.device.Get(),size,path);
    NrTemporal fallback(g.device.Get(),size,path.parent_path()/"absent"/path.filename());
    NrTemporal* active=&pass;
    auto base=input(g,constant(.25f)),old=input(g,constant(.5f)),now=input(g,constant(.375f)),mv=input(g,constant(0));
    const auto frame=[&](const NrTemporalSettings& cfg,ID3D12Resource* source,bool reset,bool hdr=false) {
        const Settings s{{1},true,"gpu",{1},core_default_tuning(),1,100,{},{},false,false,{},cfg};
        auto* result=active->record({g.list.Get(),base.Get(),source,mv.Get(),reset,hdr,16,s});
        const auto readback=g.finish(result);resume(g,result);return readback[center][0];
    };
    float flow=0;
    for(auto tier:{NrTemporalTier::Static,NrTemporalTier::Flow,NrTemporalTier::FlowPlus,NrTemporalTier::LowFrequency}) {
        const NrTemporalSettings cfg{tier,1};
        require(pass.effective(tier)==tier,"unexpected fallback");
        require(frame(cfg,old.Get(),false)==.5f,"tier switch leaked old history");
        const float blended=frame(cfg,now.Get(),false);
        if(tier==NrTemporalTier::Flow)flow=blended;
        require(blended>.46f && blended<.5f,"temporal history absent");
        require(frame(cfg,now.Get(),true)==.375f,"reset leaked history");
    }
    const NrTemporalSettings hold{NrTemporalTier::Flow,0,{1,.02f}};
    base=input(g,constant(.001f));
    require(frame(hold,old.Get(),true)==.5f,"hold reset");
    base=input(g,constant(.0014f));
    require(frame(hold,now.Get(),false)==.5f,"hold dark floor");
    require(fallback.effective(NrTemporalTier::LowFrequency)==NrTemporalTier::Flow,"missing reduce did not select flow");
    active=&fallback;base=input(g,constant(.25f));
    const NrTemporalSettings requested{NrTemporalTier::LowFrequency,1};
    require(frame(requested,old.Get(),true)==.5f && frame(requested,now.Get(),false)==flow,
        "missing reducer changed Flow output");
    // A polarity flip changes detail but not the mean of any complete 2x2 cell.
    active=&pass;
    base=input(g,constant(.5f));
    auto a=constant(.5f),b=a;
    for(size_t i=0;i<pixels;++i) {
        const float delta=(i%2==0)?.0625f:-.0625f; // odd row stride
        for(size_t ch=0;ch<3;++ch) {a[i][ch]+=delta;b[i][ch]-=delta;}
    }
    auto positive=input(g,a),negative=input(g,b);
    const auto flip=[&](NrTemporalTier tier) {
        const NrTemporalSettings cfg{tier,1};
        require(frame(cfg,positive.Get(),true)==.5625f,"checker reset");
        return frame(cfg,negative.Get(),false);
    };
    const float full=flip(NrTemporalTier::Flow),low=flip(NrTemporalTier::LowFrequency);
    std::printf("checker center error flow=%.6f low=%.6f\n",full-.4375f,low-.4375f);
    require(full>.4375f && full<.5625f && low==.4375f,"low tier smeared reversing detail");
    for(float level:{0.f,.25f,.5f,1.f,2.f}) {
        const bool hdr=level>=1;
        base=input(g,constant(level));
        auto pulse=input(g,constant(level+.25f));
        const float first=frame(requested,pulse.Get(),true,hdr);
        const float next=frame(requested,base.Get(),false,hdr);
        std::printf("low base=%.2f raw_step=.25 filtered_step=%.6f\n",level,first-next);
        require(first==level+.25f && std::abs(next-level-.25f*std::exp(-.2f))<.002f,
            "reduced guide rejected uniform history");
    }
    base=input(g,constant(.25f));
    require(frame(requested,base.Get(),false,true)==.25f,"stale HDR highlight survived guide change");
    // A nonuniform guide prevents a broken LowSize from passing by sampling
    // cell (0,0) for every pixel on this odd-sized frame.
    auto patch=constant(.125f);
    for(size_t y=5;y<12;++y)for(size_t x=13;x<20;++x)patch[y*size.width+x]={1,1,1,1};
    base=input(g,patch);
    auto white=input(g,constant(1.25f));
    require(frame(requested,white.Get(),true,true)==1.25f &&
        frame(requested,base.Get(),false,true)>1.19f,"interior half-resolution cell lost history");
    std::puts("four temporal tiers, reset, dark hold and missing-reducer fallback verified");
}
void motionWarp() {
    Gpu g;
    NrReuse reuse(g.device.Get(),size);
    auto change=constant(.25f);change[center+1]={.75f,.75f,.75f,1};
    auto source=input(g,constant(.25f)),key=input(g,change),flow=input(g,Image(pixels,Pixel{1,0,0,0}));
    auto out=g.texture(size);auto* list=g.list.Get();
    reuse.store(list,source.Get(),key.Get());
    auto* motion=reuse.compose(list,flow.Get(),false);
    reuse.warp(list,source.Get(),out.Get());
    g.barrier(motion,nrRead,nrWrite);
    const auto warped=g.finish(out.Get());
    require(warped[center][0]==.75f && warped[center+1][0]==.25f,"warp did not transport the residual");
    resume(g,out.Get());
    motion=reuse.compose(list,flow.Get(),true);
    auto fp=g.footprint(motion);auto copy=g.buffer(UINT64(fp.Footprint.RowPitch)*size.height,D3D12_HEAP_TYPE_READBACK);
    g.barrier(motion,nrRead,D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=motion;
    src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.pResource=copy.Get();dst.PlacedFootprint=fp;list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    g.finish(out.Get());
    void* data=nullptr;check(copy->Map(0,nullptr,&data));
    const float chained=DirectX::PackedVector::XMConvertHalfToFloat(static_cast<uint16_t*>(data)[2]);
    copy->Unmap(0,nullptr);require(chained==2,"motion did not reach last inference");
}
void policy() {
    model::NrReuseHistory h;
    h.submitted({1,0},false);
    const auto sample=[](uint64_t seq,bool hdr,NrFineTuneSettings fine={}) {
        const auto j=job(size,{100,1,0,1,hdr});
        const Settings s{{1},true,"gpu",{1},core_default_tuning(),1,100,{},{},false,false,fine,{},NrReuseMode::Half};
        return IngressSample{{7,1,seq},seq,seq-1,1,1,1,SourceValidity::Valid,j.input.descriptor,s};
    };
    const auto sdr=sample(2,false);
    require(h.warp(sdr,{2,1},false) && !h.warp(sdr,{2,1},true) && !h.warp(sample(2,true),{2,1},false)
        && !h.warp(sdr,{2,0},false),"SDR/reset/flow admission");
    NrFineTuneSettings fine;fine.enabled=true;fine.maxDarken=1;
    require(!h.warp(sample(2,false,fine),{2,1},false),"absolute limit accepted");
    fine.radius=std::numeric_limits<float>::quiet_NaN();
    require(!sample(2,false,fine).settings.valid(),"malformed look");
    h.submitted({2,1},true);
    require(h.chained() && h.lastInferred==1 && h.observed==2 && !h.warp(sample(3,false),{3,2},false),
        "two successive warps or stale inference identity");
}
}
int main(int argc,char** argv) try {
    using namespace core_gpu;
    require(argc==3,"expected codec and reducer paths");
    policy();hdrAndLook(bytes(argv[1]));temporal(argv[2]);motionWarp();
    std::puts("PASS nr_finetune_hdr_gpu: physical D3D12, synthetic inference answers");
    return 0;
} catch(const std::exception& e) {std::fprintf(stderr,"FAIL %s\n",e.what());return 1;}
