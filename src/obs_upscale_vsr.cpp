// SPDX-License-Identifier: GPL-3.0-only
#include "obs_upscale_vsr.h"
#include "nr_upscale.h"
#include "nis/Compute.h"
#include "nis/VsrRuntime.h"

namespace nr::obs_upscale {
using namespace scale;
struct ObsUpscaleVsr::Impl {
    Deblur settings;
    DeblurBudget budget;
    VsrRuntime runtime;
    bool available = false;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12Fence> fence;
    UINT64 pending = 0;
    D3D12CasPass fallback;
    ComPtr<ID3D12DescriptorHeap> heap;
    Compute prepare, restore;
    Texture proxy, enhanced;

    Impl(ID3D12Device* d, Deblur cfg, const VsrPaths& paths)
        : settings(cfg), device(d), fallback(d,shader(paths.shaders / "nr_cas.dxil")), heap(descriptors(d)),
          prepare(d,paths.shaders / "ScaleBlit.dxil"), restore(d,paths.shaders / "HdrVideoSrRestore.dxil") {
        try { available = runtime.open(d,paths); }
        catch (const std::runtime_error&) { available = false; } // Missing/inaccessible driver: spatial for this generation.
    }
    bool idle() const {
        return !pending || (fence && interop::completion(pending,fence->GetCompletedValue()) == interop::Completion::Complete);
    }
    DeblurResult record(interop::WorkerView v,bool slow) {
        if (size(v.input) != settings.input || size(v.output) != settings.output || v.input == v.output)
            return DeblurResult::Rejected;
        ComPtr<ID3D12Device> owner;
        if (FAILED(v.commands->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device.Get()) return DeblurResult::Rejected;
        const auto format = v.input->GetDesc().Format;
        const bool hdr = format == linear;
        if ((!hdr && format != DXGI_FORMAT_R8G8B8A8_UNORM) || v.output->GetDesc().Format != format)
            return DeblurResult::Rejected;
        const auto [w,h] = settings.input;
        auto* cmd = v.commands;
        const auto base = v;
        if (hdr) {
            if (!proxy) proxy = texture(device.Get(),settings.input,DXGI_FORMAT_R10G10B10A2_UNORM);
            if (!enhanced) enhanced = texture(device.Get(),settings.output,DXGI_FORMAT_R10G10B10A2_UNORM);
            blit(prepare,cmd,{{v.input,proxy.Get()},3.f});
            v.input = proxy.Get();
            v.output = enhanced.Get();
        }
        budget.observe(slow);
        auto request = settings;
        request.quality = budget.select(settings.quality);
        barrier(cmd,v.input,{common,srv});
        barrier(cmd,v.output,{common,uav});
        if (available) available = runtime.evaluate(v,request);
        if (!available && !fallback.record(cmd,heap.Get(),{2,w,h,w,h,1,1,1,.35f,1.f},v.input,nullptr,v.output))
            return DeblurResult::Rejected;
        barrier(cmd,v.output,{uav,common});
        barrier(cmd,v.input,{srv,common});
        if (hdr) {
            const Views views{base.input,base.output,v.input,v.output};
            restore.bind(cmd,views);
            Compute::dispatch(cmd,std::array<UINT,8>{w,h,w,h},{groups(w,16),groups(h,16)});
            restore.finish(cmd,views);
        }
        return available ? DeblurResult::VideoSr : DeblurResult::Cas;
    }
};
ObsUpscaleVsr::ObsUpscaleVsr(ID3D12Device* device,Deblur cfg,const VsrPaths& paths) {
    if (!device || !cfg.valid()) throw std::invalid_argument("Deblur requires equal, valid extents and quality 12..15");
    impl = std::make_unique<Impl>(device,cfg,paths);
}
ObsUpscaleVsr::~ObsUpscaleVsr() {
    // Same retirement rule as Bridge: never release an unresolved GPU submission.
    if (!impl->idle() || !impl->runtime.close()) (void)impl.release();
}
DeblurResult ObsUpscaleVsr::submit(interop::Bridge& bridge,const interop::Ticket& ticket,bool slow) {
    if (!impl->idle()) return DeblurResult::Rejected;
    auto view = bridge.begin_worker(ticket);
    if (!view) return DeblurResult::Rejected;
    DeblurResult result;
    try { result = impl->record(*view,slow); }
    catch (const std::runtime_error&) { result = DeblurResult::Rejected; }
    if (result == DeblurResult::Rejected) {
        bridge.discard_recording(ticket);
        return result;
    }
    impl->fence = bridge.worker_fence();
    impl->pending = view->completionValue;
    return bridge.submit_worker(ticket) ? result : DeblurResult::Rejected;
}
}
