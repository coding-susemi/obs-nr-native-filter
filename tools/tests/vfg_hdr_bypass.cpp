// SPDX-License-Identifier: GPL-3.0-only
#include "fg_controller.h"
#include "vfg_guard_fixture.h"
#include <filesystem>
#include <fstream>

namespace {
using namespace guard_test;
namespace ipc = nr::fg::ipc;
namespace fs = std::filesystem;

struct Source {
    LUID luid;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    explicit Source(LUID adapterId) : luid(adapterId)
    {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"factory");
        check(factory->EnumAdapterByLuid(luid,IID_PPV_ARGS(&adapter)),"source adapter");
        check(D3D11CreateDevice(adapter.Get(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,
            D3D11_SDK_VERSION,&device,nullptr,&context),"D3D11 source");
    }
};

std::string read_log(const fs::path& path)
{
    std::ifstream file(path);
    return {std::istreambuf_iterator<char>(file),{}};
}

void passthrough(const Source& source, LaunchOptions options, const fs::path& path)
{
    const auto log = path / "presenter.log";
    fs::create_directories(path);
    SetEnvironmentVariableW(L"OBS_NR_VFG_LOG",log.c_str());
    const bool linear = options.backend != Backend::RifeTrt;
    const ipc::Shape shape{320,180,linear ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM,
        linear ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020};
    const D3D11_TEXTURE2D_DESC desc{shape.width,shape.height,1,1,shape.format,{1,0},D3D11_USAGE_DEFAULT,
        D3D11_BIND_RENDER_TARGET};
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11RenderTargetView> target;
    check(source.device->CreateTexture2D(&desc,nullptr,&texture),"HDR source texture");
    check(source.device->CreateRenderTargetView(texture.Get(),nullptr,&target),"HDR source RTV");
    Controller controller(options);
    const auto initial = controller.live_settings().multiplier;
    expect(initial == (path.filename() == "runtimeless" ? 1u : 3u),"backend launch did not exercise requested mode");
    const auto key = L"Local\\vfg-hdr-" + std::to_wstring(GetCurrentProcessId()) + path.filename().wstring();
    ipc::Producer producer(source.device.Get(),key,shape);
    expect(controller.offer(producer.connect(controller.peer()),shape,source.luid),"HDR offer");
    if (options.backend == Backend::XeFg) controller.set_multiplier(4);
    const auto live = controller.live_settings();
    expect(live.multiplier == 1 && live.xefgRequestMultiplier == 0,"HDR backend admission");
    expect(WaitForSingleObject(producer.control_event(),10000) == WAIT_OBJECT_0 &&
        producer.status() == ipc::Status::Ok,"HDR handshake");
    for (unsigned i = 1; i <= 2; ++i) {
        const float c = (linear ? 2.f : 569.f/1023.f) / float(i);
        const float rgba[]{c,c,c,1};
        source.context->ClearRenderTargetView(target.Get(),rgba);
        const auto now = clock_ns();
        expect(producer.publish(texture.Get(),now,now) == ipc::Status::Ok,"HDR publish");
        const auto event = "event=present_original generation=" + std::to_string(producer.generation()) +
            " b=" + std::to_string(i) + " ";
        while (read_log(log).find(event) == std::string::npos)
            expect(clock_ns()-now < 5'000'000'000 && WaitForSingleObject(controller.peer().process,10) == WAIT_TIMEOUT,
                "HDR original not presented");
    }
    controller.stop(true);
    expect(controller.await_exit_cleanup(5000) && producer.retire() == ipc::Status::Ok,"HDR teardown");
    const auto receipt = read_log(log);
    expect(receipt.find("event=offer mode=1x") != std::string::npos &&
        receipt.find("event=initialized backend=original ") != std::string::npos &&
        receipt.find("event=xefg_unavailable") == std::string::npos &&
        receipt.find("event=rife_initialized") == std::string::npos &&
        receipt.find("event=present_vfg_subframe") == std::string::npos &&
        receipt.find("event=stage_queued") == std::string::npos &&
        receipt.find("event=error") == std::string::npos &&
        receipt.find("worker_result=0") != std::string::npos,"unexpected HDR synthesis or presenter fault");
    std::printf("%s launch=%ux HDR=1x originals=2 synthetic=0\n",path.filename().string().c_str(),initial);
}
}

void hdr_bypass(LUID adapter, wchar_t** argv)
{
    // No P210 enumerator in the pinned OBS or DXGI headers: use the media FOURCC.
    constexpr auto p210 = static_cast<DXGI_FORMAT>(0x30313250u);
    expect(!ipc::rgb_capture_format(DXGI_FORMAT_Y210) && !ipc::rgb_capture_format(p210) &&
        ipc::rgb_capture_format(DXGI_FORMAT_R16G16B16A16_FLOAT),"Y210/P210 capture exclusion");
    std::puts("Y210/P210 excluded before RGB conversion");
    const auto scratch = fs::path(argv[2])/std::to_wstring(GetCurrentProcessId());
    fs::create_directories(scratch);
    SetEnvironmentVariableW(L"OBS_NR_VFG_PRESENTER",argv[1]);
    SetEnvironmentVariableW(L"OBS_NR_VFG_TRACE",L"1");
    SetEnvironmentVariableW(L"LOCALAPPDATA",scratch.c_str());
    SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME",nullptr);
    SetEnvironmentVariableW(L"OBS_NR_VFG_DML_RUNTIME",nullptr);
    expect(Controller::find_runtime_dir().empty() && Controller::find_dml_runtime_dir().empty(),"runtime isolation");
    Source source(adapter);
    LaunchOptions options{};
    options.multiplier = 3;
    passthrough(source,options,scratch/"runtimeless");
    options.backend = Backend::XeFg;
    options.xessRuntimeDir = (scratch/L"mock-provider").wstring();
    passthrough(source,options,scratch/"mock-XeFG");
    options.backend = Backend::RifeTrt;
    options.xessRuntimeDir.clear();
    passthrough(source,options,scratch/"RIFE");
    // Discovery fixtures only. No provider should be loaded for this offer.
    const auto cuda = scratch/L"cuda-only";
    fs::create_directories(cuda);
    for (auto* name : {L"NVVideoEffects.dll",L"NVCVImage.dll",L"nvVFXVideoFrameGeneration.dll",
                       L"nvngxruntime.dll",L"cudart64_12.dll"})
        std::ofstream(cuda/name) << "discovery only";
    SetEnvironmentVariableW(L"OBS_NR_VFG_RUNTIME",cuda.c_str());
    expect(!Controller::find_runtime_dir().empty(),"CUDA-only discovery");
    options.backend = Backend::NativeVfg;
    passthrough(source,options,scratch/"CUDA-only");
}
