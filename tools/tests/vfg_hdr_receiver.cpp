// SPDX-License-Identifier: GPL-3.0-only
#include "fg/fg_ipc.h"
#include "fg/fg_vfg_session.h"
#include <wrl/client.h>
#include <fstream>
#include <filesystem>
#include <memory>

namespace {
using namespace nr::fg;
using Microsoft::WRL::ComPtr;
void require(bool ok, const char* why)
{
    if (!ok) throw std::runtime_error(why);
}

void first_frame(vfg::Session& session, HANDLE parent, std::ofstream& log)
{
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC direct{};
    require(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumAdapterByLuid(session.adapter, IID_PPV_ARGS(&adapter))) &&
        SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) &&
        SUCCEEDED(device->CreateCommandQueue(&direct, IID_PPV_ARGS(&queue))), "receiver device");
    ipc::Consumer consumer(queue.Get(), {session.mapping, session.generation}, ipc::identity(parent));
    require(WaitForSingleObject(consumer.frame_event(), 4000) == WAIT_OBJECT_0, "first frame timeout");
    const auto frame = consumer.frame(0);
    require(frame && frame->serial == 1 && frame->shape.width == 320 && frame->shape.height == 180 &&
        static_cast<UINT>(frame->shape.format) == session.shapeFormat &&
        static_cast<UINT>(frame->shape.colorSpace) == session.shapeColorSpace,
        "first frame does not match offer");
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
    const D3D12_RESOURCE_DESC buffer{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 320 * 180 * 8, 1, 1, 1,
        DXGI_FORMAT_UNKNOWN, {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    ComPtr<ID3D12Resource> pixels;
    require(SUCCEEDED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&pixels))), "receiver readback");
    const std::unique_ptr<void, decltype(&CloseHandle)> ready(CreateEventW(nullptr, FALSE, FALSE, nullptr), CloseHandle);
    require(ready && consumer.arm_return(0, ready.get()) == ipc::Status::Ok &&
        consumer.copy(0, pixels.Get()) == ipc::Status::Ok &&
        WaitForSingleObject(ready.get(), 3000) == WAIT_OBJECT_0, "copy first IPC texture");
    void* mapped{};
    require(SUCCEEDED(pixels->Map(0, nullptr, &mapped)), "readback map");
    const auto* words = static_cast<const UINT*>(mapped);
    log << "event=offer pid=" << GetCurrentProcessId() << " fmt=" << session.shapeFormat
        << " cs=" << session.shapeColorSpace << " pixel=" << std::hex << words[0];
    if (session.shapeFormat == DXGI_FORMAT_R16G16B16A16_FLOAT) log << ':' << words[1];
    log << std::dec << std::endl;
    log.close(); // Release the write handle so the host receives FILE_NOTIFY_CHANGE_LAST_WRITE.
    pixels->Unmap(0, nullptr);
    while (InterlockedCompareExchange64(&session.state, 0, 0) == 1)
        require(WaitForSingleObject(parent, 5) == WAIT_TIMEOUT, "parent exited");
    require(consumer.close() == ipc::Status::Closed, "receiver close");
}
}

int hdr_receiver(wchar_t** argv)
{
    const auto inherited = [](const wchar_t* arg) { return reinterpret_cast<HANDLE>(wcstoull(arg, nullptr, 10)); };
    const auto parent = inherited(argv[1]);
    const std::unique_ptr<void, decltype(&UnmapViewOfFile)> mapping(
        MapViewOfFile(inherited(argv[2]), FILE_MAP_WRITE, 0, 0, sizeof(vfg::Session)), UnmapViewOfFile);
    std::ofstream log(std::filesystem::path(argv[4]), std::ios::app);
    if (!mapping || !log) return 2;
    auto& session = *static_cast<vfg::Session*>(mapping.get());
    try {
        while (WaitForSingleObject(parent, 5) == WAIT_TIMEOUT) {
            const auto state = InterlockedCompareExchange64(&session.state, 0, 0);
            if (state < 0) return 0;
            if (state == 1) {
                if (!log.is_open()) log.open(std::filesystem::path(argv[4]), std::ios::app);
                first_frame(session, parent, log);
            }
            InterlockedCompareExchange64(&session.state, 3, 2);
        }
    } catch (const std::exception& e) { log << "FAIL " << e.what() << std::endl; }
    return 1;
}
