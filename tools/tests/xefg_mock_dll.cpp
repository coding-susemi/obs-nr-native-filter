// SPDX-License-Identifier: GPL-3.0-only
// Test fixture for the official XeSS 3.0.2 ABI. Two copies are built with
// different export macros and output names (libxess_fg.dll, libxell.dll). Every
// entry point appends a line to OBS_NR_TEST_XESS_CALL_LOG so the presenter test
// can assert 2D constants, tag extents, and destroy order from outside the
// child process. The real swapchain is created through the factory the
// presenter passes in, exactly like the official library creates its proxy.
#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <utility>

namespace {
void log_line(const char* format, ...)
{
    wchar_t path[1024]{};
    const DWORD length = GetEnvironmentVariableW(L"OBS_NR_TEST_XESS_CALL_LOG", path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path)) return;
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"a") != 0 || !file) return;
    va_list args;
    va_start(args, format);
    vfprintf(file, format, args);
    va_end(args);
    fputc('\n', file);
    fclose(file);
}
bool sleep_unsupported()
{
    wchar_t value[8]{};
    return GetEnvironmentVariableW(L"OBS_NR_TEST_XESS_SLEEP_UNSUPPORTED", value,
               ARRAYSIZE(value)) == 1 && value[0] == L'1';
}
void record_sleep_mode(uint32_t low)
{
    SetEnvironmentVariableW(L"OBS_NR_TEST_XESS_LAST_SLEEP_LOW", low ? L"1" : L"0");
}
bool sleep_is_low()
{
    wchar_t value[8]{};
    return GetEnvironmentVariableW(L"OBS_NR_TEST_XESS_LAST_SLEEP_LOW", value,
               ARRAYSIZE(value)) == 1 && value[0] == L'1';
}
}

#ifdef XEFG_MOCK_LIBRARY_FG
#include <dxgi1_5.h>
#include <wrl/client.h>
#include "xess_fg/xefg_swapchain_d3d12.h"

#ifdef XEFG_MOCK_LIBRARY_FG_EXT
#pragma section(".unlocktext", execute, read)
#endif

namespace {
xefg_swapchain_handle_t fg_context()
{
    return reinterpret_cast<xefg_swapchain_handle_t>(static_cast<uintptr_t>(0x58454746));
}
Microsoft::WRL::ComPtr<IDXGISwapChain1> fg_swap;

// OBS_NR_TEST_XESS_DESC_REJECT models a provider that refuses a descriptor:
// "flag" rejects the waitable flag, "extended" rejects any depth above the
// stock three buffers, and a plain number rejects that many init calls.
bool reject_init_descriptor(const DXGI_SWAP_CHAIN_DESC1& description)
{
    wchar_t value[16]{};
    const DWORD length = GetEnvironmentVariableW(L"OBS_NR_TEST_XESS_DESC_REJECT", value,
        ARRAYSIZE(value));
    if (!length || length >= ARRAYSIZE(value)) return false;
    if (wcscmp(value, L"flag") == 0)
        return (description.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
    if (wcscmp(value, L"extended") == 0) return description.BufferCount > 3u;
    wchar_t* end{};
    const auto parsed = wcstoul(value, &end, 10);
    if (!end || *end) return false;
    static uint32_t remaining = 0;
    static bool primed = false;
    if (!primed) {
        primed = true;
        remaining = static_cast<uint32_t>(parsed);
    }
    if (!remaining) return false;
    --remaining;
    return true;
}
}

#ifdef XEFG_MOCK_LIBRARY_FG_EXT
namespace {
// The fixture carries the fg78 layout verbatim: the five patch sites at their
// reference RVAs, three 16-byte pacing thunk slots, and the fg78 build identity
// in its own NT headers. install() therefore runs against a real mapped image
// with no test-only branch in the production unlock path.
constexpr uint32_t kExtSignatureRvas[5] = {0x20DA4Du, 0x1A5DE0u, 0x1A5170u, 0x1A45BEu, 0x20973Bu};
constexpr uint32_t kExtSignatureSizes[5] = {11, 15, 18, 15, 10};
// The complete U1..U5 signatures with their wildcards filled in, embedded at
// the signature start RVA (`patch RVA - imm offset`). The scanner must find
// each one exactly once, and the patch window inside it must match the
// reference expected bytes.
constexpr uint8_t kExtSignatureBytes[5][18] = {
    {0x84, 0xC0, 0x0F, 0x85, 0xCC, 0x00, 0x00, 0x00, 0x83, 0xFB, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00},
    {0x80, 0x79, 0x4D, 0x00, 0x74, 0x09, 0x80, 0x79, 0x64, 0x00, 0x74, 0x03, 0xB0, 0x01, 0xC3,
        0x00, 0x00, 0x00},
    {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF9, 0xBB, 0x03,
        0x00, 0x00, 0x00},
    {0x84, 0xC0, 0x75, 0x00, 0xC7, 0x87, 0x6C, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00},
    {0xB8, 0x01, 0x00, 0x00, 0x00, 0x89, 0x47, 0x20, 0x33, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00},
};
constexpr uint32_t kExtThunkRvas[3] = {0x20F000u, 0x20F040u, 0x20F080u};
constexpr uint8_t kExtThunkPrefix[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
constexpr uint32_t kExtThunkSize = 16;
constexpr uint32_t kExtStamp = 0x69CB0F4Du;
constexpr uint32_t kExtSizeOfImage = 0x015ED000u;
constexpr uint32_t kExtU3ImmRva = 0x1A517Du + 1;

// The provider-side count state the extended fixture exposes. The stock,
// ext and xell builds share one translation unit, so every count symbol lives
// behind the ext macro: the stock library deliberately exports neither count
// function and keeps reporting two frames.
uint32_t g_init_ceiling = 1;
uint32_t g_active_frames = 1;

uint32_t env_count(const wchar_t* name)
{
    wchar_t value[16]{};
    const DWORD length = GetEnvironmentVariableW(name, value, ARRAYSIZE(value));
    if (!length || length >= ARRAYSIZE(value)) return 0;
    wchar_t* end{};
    const auto parsed = wcstoul(value, &end, 10);
    return end && !*end && parsed ? static_cast<uint32_t>(parsed) : 0;
}

LONG env_setter_failure()
{
    wchar_t value[16]{};
    const DWORD length = GetEnvironmentVariableW(L"OBS_NR_TEST_XESS_SETTER_FAIL", value,
        ARRAYSIZE(value));
    if (!length || length >= ARRAYSIZE(value)) return 0;
    wchar_t* end{};
    const auto parsed = wcstol(value, &end, 10);
    return end && !*end ? parsed : 0;
}

// Zero-filled code payload wide enough to contain every reference RVA. It is
// referenced from ext_prepare so the linker keeps it, and it lives in its own
// executable section so the fixture never has to touch the code section.
__declspec(allocate(".unlocktext")) volatile unsigned char g_ext_image_pad[0x210000] = {};

uint16_t read_u16_le(const uint8_t* data) noexcept
{
    return static_cast<uint16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8));
}

uint32_t read_u32_le(const uint8_t* data) noexcept
{
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8)
        | (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

void write_u32_le(uint8_t* data, uint32_t value) noexcept
{
    data[0] = static_cast<uint8_t>(value);
    data[1] = static_cast<uint8_t>(value >> 8);
    data[2] = static_cast<uint8_t>(value >> 16);
    data[3] = static_cast<uint8_t>(value >> 24);
}

struct ExtHeaders {
    uint32_t nt_offset = 0;
    uint32_t optional_offset = 0;
};

uintptr_t pad_begin() noexcept
{
    return reinterpret_cast<uintptr_t>(const_cast<unsigned char*>(g_ext_image_pad));
}

uintptr_t pad_end() noexcept
{
    return pad_begin() + sizeof g_ext_image_pad;
}

bool parse_ext_headers(const uint8_t* image, ExtHeaders& out) noexcept
{
    if (!image || image[0] != 'M' || image[1] != 'Z') return false;
    const uint32_t nt = read_u32_le(image + 0x3C);
    if (std::memcmp(image + nt, "PE\0\0", 4) != 0) return false;
    const uint32_t optional = nt + 24;
    if (read_u16_le(image + optional) != 0x020Bu) return false;
    out.nt_offset = nt;
    out.optional_offset = optional;
    return true;
}

bool inside_pad(const uint8_t* image, uint32_t rva, uint32_t size) noexcept
{
    const uintptr_t target = reinterpret_cast<uintptr_t>(image) + rva;
    if (target < pad_begin() || target > pad_end()) return false;
    return size <= pad_end() - target;
}

void ext_prepare(HINSTANCE self)
{
    uint8_t* image = reinterpret_cast<uint8_t*>(self);
    ExtHeaders headers{};
    if (!parse_ext_headers(image, headers)) return;

    // The payload section is read-only after mapping. The fixture makes it
    // writable, fills the five reference sites and the three thunk slots, then
    // restores the page protection.
    DWORD previous = 0;
    const uintptr_t writable_begin = pad_begin() & ~static_cast<uintptr_t>(0xFFF);
    if (VirtualProtect(reinterpret_cast<void*>(writable_begin), pad_end() - writable_begin,
            PAGE_EXECUTE_READWRITE, &previous)) {
        for (size_t index = 0; index < 5; ++index) {
            if (inside_pad(image, kExtSignatureRvas[index], kExtSignatureSizes[index]))
                std::memcpy(image + kExtSignatureRvas[index], kExtSignatureBytes[index],
                    kExtSignatureSizes[index]);
        }
        for (const uint32_t rva : kExtThunkRvas) {
            if (!inside_pad(image, rva, kExtThunkSize)) continue;
            uint8_t slot[kExtThunkSize]{};
            std::memcpy(slot, kExtThunkPrefix, sizeof kExtThunkPrefix);
            slot[14] = 0xCC;
            slot[15] = 0xCC;
            std::memcpy(image + rva, slot, sizeof slot);
        }
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(pad_begin()),
            sizeof g_ext_image_pad);
        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(writable_begin), pad_end() - writable_begin,
            previous, &ignored);
    }

    // Report the fg78 build identity that install() gates on. Only the loaded
    // copy changes; the file on disk stays the linker's output.
    if (VirtualProtect(image, 0x1000, PAGE_READWRITE, &previous)) {
        write_u32_le(image + headers.nt_offset + 8, kExtStamp);
        write_u32_le(image + headers.optional_offset + 56, kExtSizeOfImage);
        DWORD ignored = 0;
        VirtualProtect(image, 0x1000, previous, &ignored);
    }
    log_line("xefg_mock_ext layout stamp=0x%08x size=0x%x pad_rva=0x%x pad_size=0x%x", kExtStamp,
        kExtSizeOfImage, static_cast<unsigned>(pad_begin() - reinterpret_cast<uintptr_t>(image)),
        static_cast<unsigned>(sizeof g_ext_image_pad));
}

// The provider's own capability report is read back from the installed
// immediate, never from a constant: stock bytes report 3, an installed ceiling
// of 5 reports 5. This is what proves the coupling in xefg_ext_unlock_tests.
uint32_t ext_installed_interpolations()
{
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ext_installed_interpolations), &module))
        return 1;
    const uint8_t* image = reinterpret_cast<const uint8_t*>(module);
    const uintptr_t target = reinterpret_cast<uintptr_t>(image) + kExtU3ImmRva;
    if (target < pad_begin() || target > pad_end() || pad_end() - target < 4) return 1;
    return read_u32_le(reinterpret_cast<const uint8_t*>(target));
}
}

extern "C" BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) ext_prepare(self);
    return TRUE;
}
#endif

extern "C" {
XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainGetVersion(xefg_swapchain_version_t* version)
{
    if (version) *version = xefg_swapchain_version_t{3, 0, 2, 0};
    log_line("xefg_get_version version=3.0.2");
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainGetProperties(xefg_swapchain_handle_t,
    xefg_swapchain_properties_t* properties)
{
    if (!properties) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *properties = {};
#ifdef XEFG_MOCK_LIBRARY_FG_EXT
    const uint32_t installed = ext_installed_interpolations();
    const auto reported = env_count(L"OBS_NR_TEST_XESS_REPORT_MAX");
    properties->maxSupportedInterpolations = reported ? reported : installed;
    log_line("xefg_get_properties max_interpolations=%u derived=1",
        properties->maxSupportedInterpolations);
#else
    properties->maxSupportedInterpolations = 3;
    log_line("xefg_get_properties max_interpolations=3");
#endif
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainDestroy(xefg_swapchain_handle_t)
{
    log_line("xefg_destroy");
    fg_swap.Reset();
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainSetEnabled(xefg_swapchain_handle_t, uint32_t enable)
{
    if (!sleep_is_low()) {
        log_line("xefg_enabled latency_mismatch sleep_low=0");
        return XEFG_SWAPCHAIN_RESULT_ERROR_LATENCY_REDUCTION_UNSUPPORTED;
    }
    log_line("xefg_enabled enabled=%u", enable);
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

#ifdef XEFG_MOCK_LIBRARY_FG_EXT
XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainSetNumInterpolatedFrames(
    xefg_swapchain_handle_t, uint32_t numInterpolatedFrames)
{
    // Counts above the ceiling recorded at initialization are refused exactly
    // like the documented ABI. OBS_NR_TEST_XESS_SETTER_FAIL forces any result on
    // every call so the presenter's stock-2x recovery path is observable.
    const LONG forced = env_setter_failure();
    if (forced) {
        log_line("xefg_set_num_interpolated_frames count=%u ceiling=%u result=%ld forced=1",
            numInterpolatedFrames, g_init_ceiling, forced);
        return static_cast<xefg_swapchain_result_t>(forced);
    }
    if (numInterpolatedFrames == 0 || numInterpolatedFrames > g_init_ceiling) {
        log_line("xefg_set_num_interpolated_frames count=%u ceiling=%u result=-4",
            numInterpolatedFrames, g_init_ceiling);
        return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    }
    g_active_frames = numInterpolatedFrames;
    log_line("xefg_set_num_interpolated_frames count=%u ceiling=%u result=0 active=%u",
        numInterpolatedFrames, g_init_ceiling, g_active_frames);
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainD3D12GetInitializationParameters(
    xefg_swapchain_handle_t, xefg_swapchain_d3d12_init_params_t* parameters)
{
    if (!parameters) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *parameters = {};
    parameters->maxInterpolatedFrames = g_init_ceiling;
    log_line("xefg_get_init_params max_interpolated_frames=%u active=%u", g_init_ceiling,
        g_active_frames);
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}
#endif

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainSetLatencyReduction(xefg_swapchain_handle_t, void* context)
{
    log_line("xefg_latency_reduction context=%p", context);
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainTagFrameConstants(xefg_swapchain_handle_t,
    uint32_t presentId, const xefg_swapchain_frame_constant_data_t* constants)
{
    if (!constants) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    log_line("xefg_tag_constants present_id=%u reset=%u view0=%.6f proj0=%.6f proj5=%.6f "
             "proj10=%.6f proj11=%.6f jitter=%.6f,%.6f mv_scale=%.6f,%.6f render_ms=%.3f",
        presentId, constants->resetHistory, constants->viewMatrix[0], constants->projectionMatrix[0],
        constants->projectionMatrix[5], constants->projectionMatrix[10], constants->projectionMatrix[11],
        constants->jitterOffsetX, constants->jitterOffsetY, constants->motionVectorScaleX,
        constants->motionVectorScaleY, constants->frameRenderTime);
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainSetPresentId(xefg_swapchain_handle_t, uint32_t presentId)
{
    log_line("xefg_present_id present_id=%u", presentId);
#ifdef XEFG_MOCK_LIBRARY_FG_EXT
    // A synthetic burst derived from the active count: the presenter can assert
    // per-present output counts above 2x without a real GPU workload.
    log_line("xefg_mock_ext burst frames=%u present_id=%u", 1u + g_active_frames, presentId);
#endif
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainGetLastPresentStatus(xefg_swapchain_handle_t,
    xefg_swapchain_present_status_t* status)
{
    if (!status) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *status = {};
#ifdef XEFG_MOCK_LIBRARY_FG_EXT
    // One fixture reports the count the presenter actually selected; the
    // OBS_NR_TEST_XESS_REPORT_COUNT override models a provider that keeps
    // reporting two frames even though it accepted a higher count.
    const auto forced = env_count(L"OBS_NR_TEST_XESS_REPORT_COUNT");
    status->framesPresented = forced ? forced : 1u + g_active_frames;
#else
    status->framesPresented = 2;
#endif
    status->frameGenResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
    status->isFrameGenEnabled = 1;
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainD3D12CreateContext(ID3D12Device* device,
    xefg_swapchain_handle_t* context)
{
    if (!device || !context) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    *context = fg_context();
    log_line("xefg_create_context device=%p", static_cast<void*>(device));
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainD3D12InitFromSwapChainDesc(
    xefg_swapchain_handle_t, HWND window, const DXGI_SWAP_CHAIN_DESC1* description,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, ID3D12CommandQueue* queue,
    IDXGIFactory2* factory, const xefg_swapchain_d3d12_init_params_t* parameters)
{
    if (!window || !description || !queue || !factory || !parameters)
        return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    log_line("xefg_init hwnd=%p size=%ux%u format=%u buffers=%u flags=0x%X swap_effect=%u "
             "scaling=%u samples=%u usage=%u max_interpolations=%u ui_mode=%u",
        static_cast<void*>(window), description->Width, description->Height, description->Format,
        description->BufferCount, description->Flags, static_cast<unsigned>(description->SwapEffect),
        static_cast<unsigned>(description->Scaling), description->SampleDesc.Count,
        description->BufferUsage, parameters->maxInterpolatedFrames,
        static_cast<unsigned>(parameters->uiMode));
    if (reject_init_descriptor(*description)) {
        log_line("xefg_init_rejected buffers=%u flags=0x%X max_interpolations=%u",
            description->BufferCount, description->Flags, parameters->maxInterpolatedFrames);
        return XEFG_SWAPCHAIN_RESULT_ERROR_HRESULT_FAILURE;
    }
#ifdef XEFG_MOCK_LIBRARY_FG_EXT
    g_init_ceiling = parameters->maxInterpolatedFrames ? parameters->maxInterpolatedFrames : 1;
    g_active_frames = g_init_ceiling;
    log_line("xefg_init_ceiling max_interpolated_frames=%u active=%u", g_init_ceiling,
        g_active_frames);
#endif
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap;
    const HRESULT hr = factory->CreateSwapChainForHwnd(queue, window, description, fullscreen, nullptr, &swap);
    if (FAILED(hr)) {
        log_line("xefg_init_failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return XEFG_SWAPCHAIN_RESULT_ERROR_HRESULT_FAILURE;
    }
    fg_swap = std::move(swap);
    // The applied descriptor is read back from DXGI, never echoed from the
    // argument, so a silently clamped depth or dropped flag cannot pass as a
    // success in the tests.
    DXGI_SWAP_CHAIN_DESC1 applied{};
    if (SUCCEEDED(fg_swap->GetDesc1(&applied)))
        log_line("xefg_desc buffers=%u flags=0x%X swap_effect=%u scaling=%u samples=%u usage=%u "
                 "format=%u max_interpolations=%u",
            applied.BufferCount, applied.Flags, static_cast<unsigned>(applied.SwapEffect),
            static_cast<unsigned>(applied.Scaling), applied.SampleDesc.Count, applied.BufferUsage,
            applied.Format, parameters->maxInterpolatedFrames);
    else
        log_line("xefg_desc_unavailable");
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainD3D12GetSwapChainPtr(xefg_swapchain_handle_t,
    REFIID iid, void** swapchain)
{
    if (!swapchain) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    if (!fg_swap) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_CONTEXT;
    const HRESULT hr = fg_swap->QueryInterface(iid, swapchain);
    log_line("xefg_get_swapchain_ptr hr=0x%08lX", static_cast<unsigned long>(hr));
    return SUCCEEDED(hr) ? XEFG_SWAPCHAIN_RESULT_SUCCESS : XEFG_SWAPCHAIN_RESULT_ERROR_DEVICE;
}

XEFG_SWAPCHAIN_API xefg_swapchain_result_t xefgSwapChainD3D12TagFrameResource(xefg_swapchain_handle_t,
    ID3D12CommandList* commandList, uint32_t presentId, const xefg_swapchain_d3d12_resource_data_t* data)
{
    if (!data || !data->pResource) return XEFG_SWAPCHAIN_RESULT_ERROR_INVALID_ARGUMENT;
    const auto description = data->pResource->GetDesc();
    log_line("xefg_tag_resource present_id=%u type=%d validity=%d state=%d w=%u h=%u format=%d cmd=%p",
        presentId, static_cast<int>(data->type), static_cast<int>(data->validity),
        static_cast<int>(data->incomingState), data->resourceSize.x, data->resourceSize.y,
        static_cast<int>(description.Format), static_cast<void*>(commandList));
    return XEFG_SWAPCHAIN_RESULT_SUCCESS;
}
}
#endif

#ifdef XEFG_MOCK_LIBRARY_XELL
#include "xell/xell_d3d12.h"

namespace {
xell_context_handle_t xell_context()
{
    return reinterpret_cast<xell_context_handle_t>(static_cast<uintptr_t>(0x58454C4C));
}
}

extern "C" {
XELL_EXPORT xell_result_t xellD3D12CreateContext(ID3D12Device* device, xell_context_handle_t* context)
{
    if (!device || !context) return XELL_RESULT_ERROR_INVALID_ARGUMENT;
    *context = xell_context();
    log_line("xell_create device=%p", static_cast<void*>(device));
    return XELL_RESULT_SUCCESS;
}

XELL_EXPORT xell_result_t xellSetSleepMode(xell_context_handle_t, const xell_sleep_params_t* parameters)
{
    const uint32_t low = parameters ? parameters->bLowLatencyMode : 0u;
    log_line("xell_sleep_mode low_latency=%u", low);
    if (sleep_unsupported()) {
        log_line("xell_sleep_unsupported");
        return XELL_RESULT_ERROR_UNSUPPORTED;
    }
    record_sleep_mode(low);
    return XELL_RESULT_SUCCESS;
}

XELL_EXPORT xell_result_t xellAddMarkerData(xell_context_handle_t, uint32_t frameId,
    xell_latency_marker_type_t marker)
{
    log_line("xell_marker frame_id=%u marker=%d", frameId, static_cast<int>(marker));
    return XELL_RESULT_SUCCESS;
}

XELL_EXPORT xell_result_t xellSleep(xell_context_handle_t, uint32_t frameId)
{
    log_line("xell_sleep frame_id=%u", frameId);
    return XELL_RESULT_SUCCESS;
}

XELL_EXPORT xell_result_t xellDestroyContext(xell_context_handle_t)
{
    log_line("xell_destroy");
    return XELL_RESULT_SUCCESS;
}

XELL_EXPORT xell_result_t xellGetVersion(xell_version_t* version)
{
    if (version) *version = xell_version_t{1, 3, 2, 0};
    log_line("xell_get_version version=1.3.2");
    return XELL_RESULT_SUCCESS;
}
}
#endif
