// SPDX-License-Identifier: GPL-3.0-only
#include "nis/GpuTest.h"
using namespace nr;
using namespace nr::scale;
using namespace nr::scale::test;

int main() try {
    double worst=0;
    for (UINT h : {1080u,1152u,1260u,1296u,1350u,1440u,1512u,1620u,1728u}) {
        const auto axis=smartSrInverseAxis(2160,h);
        const auto error=smartSrSelfCheck(axis);
        std::printf("2160->%u error %.8g\n",h,error);
        require(std::isfinite(error),"nonfinite inverse error");
        worst=std::max(worst,error);
    }
    require(worst<1e-4,"inverse reconstruction error");
    require(!smartSrInverseAxis(2160,2159).q,"unbounded phase count");
    Gpu gpu;
    constexpr Extent high{1920,1080}, low{1280,720};
    SmartSR smart(gpu.d.Get(),high,".");
    const SmartSrSource srgb{ColorSpace::Rec709Srgb};
    const auto render=[](int i){return .5+.2*std::sin(i*1.7)+.2*std::sin(i*.37)*std::cos(i*2.9);};
    const auto decode=[](double c){return float(std::pow((c+.055)/1.055,2.4));};
    auto input=gpu.input(high,[&](UINT j,UINT){
        const double x=(j+.5)*2/3-.5;
        const int i=int(std::floor(x));
        return decode(std::lerp(render(std::max(i,0)),render(std::min(i+1,1279)),x-i));
    });
    auto output=texture(gpu.d.Get(),low);
    auto probe=[&]{return smart.probe(gpu.cmd.Get(),input.Get(),{gpu.fence.Get(),gpu.serial+1});};
    for (const auto domain : {SmartSrSource{},SmartSrSource{ColorSpace::ScRgbLinear},SmartSrSource{ColorSpace::Rec2020Pq},
                              SmartSrSource{ColorSpace::Rec709Srgb,false,true},SmartSrSource{ColorSpace::Rec2020Pq,true,false,true}}) {
        require(!smart.update(domain).width && !probe(),"invalid domain admitted");
    }
    require(!smart.update({ColorSpace::Rec2020Pq,true}).width && probe(),"constant PQ not probed");
    smart.update(srgb);
    gpu.run();
    for (UINT i=0;i<=60;++i) {
        require(!smart.update(srgb).width,"stale or premature verdict");
        const bool recorded=probe();
        require(recorded==(i%30==0),"probe cadence");
        if (recorded) gpu.run();
    }
    require(smart.update(srgb)==low,"wrong render extent");
    const ScaleFrame frame{input.Get(),output.Get()};
    require(smart.reduce(gpu.cmd.Get(),frame,srgb),"descale rejected");
    const auto result=gpu.read<HalfPixel>(output.Get());
    for (int i=16;i<1264;++i)
        require(std::abs(XMConvertHalfToFloat(result[360*1280+i][0])-decode(render(i)))<.002f,"GPU inverse drift");
    require(!smart.reduce(gpu.cmd.Get(),frame,{ColorSpace::Rec709Srgb,false,false,true}) &&
            !smart.update(srgb).width,"curve change retained stale fit");
    std::printf("PASS 9/9 worst=%.8g; D3D12 debug 720p detected, reduced and invalidated\n",worst);
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr,"FAIL: %s\n",error.what());
    return 1;
}
