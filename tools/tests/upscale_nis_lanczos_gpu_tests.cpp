// SPDX-License-Identifier: GPL-3.0-only
#include "nis/GpuTest.h"
using namespace nr;
using namespace nr::scale;
using namespace nr::scale::test;

int main() try {
    Gpu gpu;
    constexpr Extent a{1920,1080}, b{3840,2160};
    auto* d=gpu.d.Get();
    auto* cmd=gpu.cmd.Get();
    Lanczos2Reduce lanczos(d,".");
    auto output=texture(d,b), back=texture(d,a);
    for (bool hdr : {false,true}) {
        const float hi=hdr ? 3.f : .75f;
        auto input=gpu.input(a,[hi](UINT x,UINT){return x<960 ? .125f : hi;});
        NisScaler nis(d,{a,b,hdr},".");
        require(!nis.record(cmd,{input.Get(),input.Get()}),"aliased NIS accepted");
        require(!nis.record(cmd,{input.Get(),back.Get()}),"wrong NIS extent accepted");
        require(nis.record(cmd,{input.Get(),output.Get()}),"NIS failed");
        const auto enlarged=gpu.read<HalfPixel>(output.Get());
        require(lanczos.record(cmd,{output.Get(),back.Get()},hdr),"Lanczos reduction failed");
        const auto reduced=gpu.read<HalfPixel>(back.Get());
        for (UINT i=0;i<a.width*a.height;++i) {
            const UINT x=i%a.width;
            if (x>=954 && x<966) continue;
            const float expected=x<960 ? .125f : hi;
            require(std::abs(XMConvertHalfToFloat(reduced[i][0])-expected)<.012f,"reduced color drift");
            const float actual=XMConvertHalfToFloat(enlarged[2*x+2*(i/a.width)*b.width][0]);
            if (!(std::abs(actual-expected)<.012f)) {
                std::fprintf(stderr,"NIS hdr=%d (%u,%u) expected %.6f actual %.6f\n",hdr,x,i/a.width,expected,actual);
                throw std::runtime_error("NIS color drift");
            }
        }
        require(lanczos.record(cmd,{input.Get(),output.Get()},hdr),"Lanczos enlargement failed");
        const auto direct=gpu.read<HalfPixel>(output.Get());
        for (UINT x=0;x<b.width;++x) {
            const float value=XMConvertHalfToFloat(direct[x][0]);
            require(value>=.125f && value<=hi,"Lanczos ringing");
            if (x==1919) require(value>.125f && value<hi,"Lanczos edge not interpolated");
        }
    }
    std::puts("PASS D3D12 debug SDR/HDR NIS 1080p->4K; Lanczos2 both ways");
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr,"FAIL: %s\n",error.what());
    return 1;
}
