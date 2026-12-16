// SPDX-License-Identifier: GPL-3.0-only
#include "nis/GpuTest.h"
#include "obs_upscale_vsr.h"
using namespace nr;
using namespace nr::scale;
using namespace nr::scale::test;
using namespace nr::obs_upscale;

constexpr Extent full{1920,1080};
void interop_case(ID3D11Device* d,bool hdr,const VsrPaths& paths) {
    auto context=interop::Context::create(d);
    const FrameDescriptor desc{full,{0,0,1920,1080},hdr ? PixelFormat::Rgba16Float : PixelFormat::Rgba8,
        hdr ? ColorSpace::ScRgbLinear : ColorSpace::Rec709Srgb,AlphaMode::Opaque,80};
    interop::Bridge bridge(context,1,desc,shader("nr_interop_vertex.cso"),shader("nr_interop_pixel.cso"));
    D3D11_TEXTURE2D_DESC td{};
    td.Width=full.width; td.Height=full.height;
    td.Format=interop::source_format(desc.format);
    td.MipLevels=td.ArraySize=td.SampleDesc.Count=1;
    td.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    std::vector<UINT> data(full.width*full.height*(hdr ? 2 : 1),0xff808080u);
    if (hdr) for (size_t i=0;i<data.size();i+=2) {
        data[i]=0x44004400; data[i+1]=0x3c004400; // scRGB 4,4,4,1
    }
    else data[960]=0xff909090u;
    D3D11_SUBRESOURCE_DATA pixels{data.data(),full.width*(hdr ? 8u : 4u),0};
    ComPtr<ID3D11Texture2D> source,stage;
    checked(d->CreateTexture2D(&td,&pixels,&source));
    td.Usage=D3D11_USAGE_STAGING; td.BindFlags=0; td.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    checked(d->CreateTexture2D(&td,nullptr,&stage));
    ObsUpscaleVsr vsr(context->device(),{full,full},paths);
    const JobKey key{{1,1,1},1,1,1};
    const auto t=bridge.capture(key,source.Get());
    require(t.has_value(),"D3D11 capture failed");
    require(!bridge.capture(key,source.Get()),"stale key replayed");
    const auto route=vsr.submit(bridge,*t,false);
    require(route==DeblurResult::Cas,"missing VSR did not record CAS");
    wait(bridge.worker_fence(),bridge.ownership(t->slot).worker);
    const auto view=bridge.acquire_output(*t);
    require(view.has_value(),"D3D12 result unavailable");
    ComPtr<ID3D11DeviceContext> graphics;
    d->GetImmediateContext(&graphics);
    graphics->CopyResource(stage.Get(),view->texture);
    auto event=interop::ConsumerEvent::create();
    require(event && bridge.end_consumer(*view,event) && WaitForSingleObject(event->handle(),10000)==WAIT_OBJECT_0,"D3D11 consumer fence");
    D3D11_MAPPED_SUBRESOURCE map{};
    checked(graphics->Map(stage.Get(),0,D3D11_MAP_READ,0,&map));
    const auto* row=static_cast<const UINT*>(map.pData);
    const bool preserved=hdr ? row[0]==0x44004400 && row[1]==0x3c004400 : row[0]==0xff808080 && (row[960]&255)>144;
    graphics->Unmap(stage.Get(),0);
    require(preserved,"CAS edge or HDR restore mismatch");
    require(bridge.close(),"lease not drained");
    clean(context->device());
}
int main() try {
    for (UINT q=11;q<=16;++q) require(Deblur{full,full,q}.valid()==(q>=12 && q<=15),"quality admission");
    require(!Deblur{full,{3840,2160}}.valid() && !Deblur{full,{1920,1079}}.valid(),"resize admitted");
    require(!Deblur{full,full,13,NAN}.valid(),"NaN strength admitted");
    DeblurBudget budget;
    for (int i=0;i<4;++i) { budget.observe(true); require(budget.select(15)==15,"early demotion"); }
    budget.observe(true);
    require(budget.select(15)==13 && budget.select(14)==14,"slow quality policy");
    budget.observe(false);
    require(budget.select(15)==15,"stale pressure");
    debug();
    ComPtr<ID3D11Device> device;
    checked(D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,&device,nullptr,nullptr));
    const auto here=std::filesystem::current_path();
    const VsrPaths paths{here/"absent"/"nvngx_vsr.dll",here/"cache",here};
    require(!std::filesystem::exists(paths.dll),"missing-runtime fixture contaminated");
    interop_case(device.Get(),false,paths);
    interop_case(device.Get(),true,paths);
    std::puts("PASS 1080p Deblur contract; D3D11/12 NT handles, CAS edge and HDR restore; live NGX not exercised");
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"FAIL: %s\n",e.what());
    return 1;
}
