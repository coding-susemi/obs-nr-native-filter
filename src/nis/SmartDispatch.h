// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "Spatial.h"

namespace nr {
struct SmartSR::Impl {
    static constexpr UINT rows = kSmartSrProbeRows;
    static constexpr UINT bytes = UINT(kSmartSrProbes)*rows*16;
    struct Filter {
        UINT input,lines,output,vertical,phase,q,p,flags,domain,pad[3];
        std::array<float,kSmartSrTaps> taps;
    };
    static_assert(sizeof(Filter)==4*kSmartSrConstants);
    struct Residual {
        UINT width,count,reduced,base,span,index,domain,scaler;
        float weights[8];
    };
    const Extent source;
    scale::Compute luma, residual, horizontal, vertical;
    scale::Texture reduced, stats, readback, intermediate;
    std::array<SmartSrAxis,kSmartSrProbes> axes;
    SmartSrAxis x,y;
    SmartSrCoding coding = SmartSrCoding::None;
    SmartSrTarget current{}, last{};
    UINT frames=0, streak=0;
    scale::ComPtr<ID3D12Fence> pending;
    UINT64 signal=0;
    bool invalidated=false;

    Impl(ID3D12Device* d,Extent e,const std::filesystem::path& path)
        : source(e), luma(d,path/"SmartSrProbeReduce.dxil"), residual(d,path/"SmartSrProbeResidual.dxil"),
          horizontal(d,path/"SmartSrReduce.dxil"), vertical(d,path/"SmartSrReduce.dxil"),
          reduced(scale::texture(d,{e.width,rows},DXGI_FORMAT_R32_FLOAT)),
          stats(scale::buffer(d,bytes,D3D12_HEAP_TYPE_DEFAULT)), readback(scale::buffer(d,bytes,D3D12_HEAP_TYPE_READBACK)),
          intermediate(scale::texture(d,e)) {
        for (size_t i=0;i<kSmartSrCandidates.size();++i)
            axes[i]=smartSrInverseAxis(e.width,smartSrRenderExtent(e,kSmartSrCandidates[i]).width);
        if (!(e.height%4)) axes.back()=smartSrInverseAxis(e.width,e.width/2,SmartSrScaler::Aligned2x);
    }
    bool probe(scale::List* cmd,scale::Resource* input,ProbeSubmission submission) {
        using namespace scale;
        const UINT w=source.width, base=source.height/10, span=source.height*8/10;
        const Views a{input,reduced.Get()}, b{input,stats.Get(),reduced.Get()};
        bool any=false;
        for (UINT i=0;i<axes.size();++i) {
            const auto& axis=axes[i];
            if (!axis.q) continue;
            any=true;
            luma.bind(cmd,a);
            for (UINT j=0;j<axis.q;++j) {
                Filter f{w,rows,axis.lowLength,base,j,axis.q,axis.p,span,UINT(coding),{},axis.taps[j]};
                luma.dispatch(cmd,f,{groups(axis.lowLength,64*axis.q),groups(rows,4)});
            }
            luma.finish(cmd,a);
            residual.bind(cmd,b);
            Residual r{w,rows,axis.lowLength,base,span,i,UINT(coding),UINT(axis.scaler),{}};
            for (UINT k=0;k<4;++k) {
                r.weights[k]=float(kSmartSrAlignedEven[k]);
                r.weights[k+4]=float(kSmartSrAlignedOdd[k]);
            }
            residual.dispatch(cmd,r,{rows,1});
            residual.finish(cmd,b);
        }
        if (!any) return false;
        barrier(cmd,stats.Get(),{common,D3D12_RESOURCE_STATE_COPY_SOURCE});
        cmd->CopyResource(readback.Get(),stats.Get());
        barrier(cmd,stats.Get(),{D3D12_RESOURCE_STATE_COPY_SOURCE,common});
        pending=submission.fence;
        signal=submission.signal;
        invalidated=false;
        return true;
    }
    void vote(const float* data) {
        std::array<double,kSmartSrCandidates.size()> errors{};
        double aligned=0;
        for (size_t i=0;i<axes.size();++i) {
            double error=std::numeric_limits<double>::quiet_NaN();
            if (axes[i].q) {
                double energy=0,loss=0;
                for (UINT j=0;j<rows;++j) {
                    const auto* row=data+4*(i*rows+j);
                    energy+=std::max(0.,double(row[2])-double(row[1])*row[1]/source.width);
                    loss+=row[0];
                }
                if (!(energy>=kSmartSrMinDeviation*kSmartSrMinDeviation*rows*source.width) || !std::isfinite(loss)) return;
                error=loss/energy;
            }
            if (i==kSmartSrAlignedProbe) aligned=error;
            else errors[i]=error;
        }
        const auto target=smartSrVote(smartSrDecide(errors,aligned,source.height/2),current);
        streak=target==last ? streak+1 : 1;
        last=target;
        if (streak!=smartSrVotesNeeded(target,current) || target==current) return;
        const auto e=smartSrRenderExtent(source,target.height);
        x=smartSrInverseAxis(source.width,e.width,target.scaler);
        y=smartSrInverseAxis(source.height,e.height,target.scaler);
        current=x.q && y.q && e.width*4>=source.width && e.height*4>=source.height ? target : SmartSrTarget{};
    }
    Extent collect(SmartSrCoding domain) {
        if (coding!=domain) {
            invalidated=true;
            current=last={};
            frames=streak=0;
            coding=domain;
        }
        if (pending) {
            const auto value=pending->GetCompletedValue();
            if (value==UINT64_MAX) { current={}; return {}; }
            if (value>=signal) {
                pending.Reset();
                if (!invalidated) {
                    void* data=nullptr;
                    D3D12_RANGE range{0,bytes}, none{};
                    scale::checked(readback->Map(0,&range,&data));
                    std::array<float,bytes/4> copy{};
                    std::memcpy(copy.data(),data,bytes);
                    readback->Unmap(0,&none);
                    vote(copy.data());
                }
            }
        }
        return smartSrRenderExtent(source,current.height);
    }
    void reduce(scale::List* cmd,ScaleFrame frame) {
        using namespace scale;
        for (UINT column : {0u,1u}) {
            const auto& axis=column ? y : x;
            auto& pass=column ? vertical : horizontal;
            const UINT lines=column ? x.lowLength : source.height;
            const Views v=column ? Views{intermediate.Get(),frame.output} : Views{frame.input,intermediate.Get()};
            pass.bind(cmd,v);
            for (UINT j=0;j<axis.q;++j) {
                Filter f{axis.highLength,lines,axis.lowLength,column,j,axis.q,axis.p,
                         (column ? 2u : 1u) | (UINT(coding)<<2),0,{},axis.taps[j]};
                const UINT along=groups(axis.lowLength,axis.q*16), across=groups(lines,16);
                pass.dispatch(cmd,f,column ? Grid{across,along} : Grid{along,across});
            }
            pass.finish(cmd,v);
        }
    }
};

SmartSR::SmartSR(ID3D12Device* d,Extent source,const std::filesystem::path& path) {
    if (!d || !source.width || !source.height || source.width>16384 || source.height>16384)
        throw std::invalid_argument("invalid SmartSR extent");
    impl = std::make_unique<Impl>(d,source,path);
}
SmartSR::~SmartSR() = default;
Extent SmartSR::update(SmartSrSource source) { return impl->collect(source.coding()); }
bool SmartSR::probe(ID3D12GraphicsCommandList* cmd,ID3D12Resource* input,ProbeSubmission submission) {
    if (!cmd || !submission.fence || !submission.signal || submission.signal==UINT64_MAX ||
        submission.fence->GetCompletedValue()>=submission.signal || scale::size(input)!=impl->source ||
        input->GetDesc().Format!=scale::linear || impl->pending || impl->coding==SmartSrCoding::None) return false;
    if (impl->frames++ % kSmartSrProbeInterval) return false;
    return impl->probe(cmd,input,submission);
}
bool SmartSR::reduce(ID3D12GraphicsCommandList* cmd,ScaleFrame frame,SmartSrSource source) {
    const auto extent = update(source);
    if (!cmd || !extent.width || !scale::valid(frame) || scale::size(frame.input)!=impl->source ||
        scale::size(frame.output)!=extent) return false;
    impl->reduce(cmd,frame);
    return true;
}
}
