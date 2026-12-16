// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include "../nr_runtime.h"
#include "../obs_upscale_vsr.h"
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <bit>

namespace nr::obs_upscale {
namespace fs = std::filesystem;
struct Pin {
    HANDLE file = INVALID_HANDLE_VALUE;
    ~Pin() { if (file != INVALID_HANDLE_VALUE) CloseHandle(file); }
    Pin() = default;
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;
    bool open(const fs::path& path) {
        file = CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        return file != INVALID_HANDLE_VALUE && GetFileInformationByHandle(file,&info) &&
               !(info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY));
    }
    bool matches(HMODULE image) const {
        wchar_t name[32768]{};
        const auto length = GetModuleFileNameW(image,name,DWORD(std::size(name)));
        Pin loaded;
        FILE_ID_INFO a{},b{};
        return image && length && length < std::size(name) && loaded.open(name) &&
            GetFileInformationByHandleEx(file,FileIdInfo,&a,sizeof a) &&
            GetFileInformationByHandleEx(loaded.file,FileIdInfo,&b,sizeof b) && !std::memcmp(&a,&b,sizeof a);
    }
    bool admit(const fs::path& path) {
        // Veyra 2.2.5 THIRD_PARTY_NOTICES: NVIDIA VSR 1.8.3.0, not the older 1.6 NGX package.
        constexpr DWORD length = 59120752;
        constexpr BYTE digest[]{0x0c,0xc9,0x86,0x43,0xa7,0x6c,0x05,0xca,0x6d,0x73,0xec,0x81,0xa8,0x98,0xd5,0x45,
                                0xb1,0x8e,0x5c,0x08,0x06,0x67,0xd7,0x28,0x54,0xa1,0xbf,0xae,0xbd,0x56,0xe1,0xed};
        LARGE_INTEGER bytes{};
        if (!path.is_absolute() || _wcsicmp(path.filename().c_str(),L"nvngx_vsr.dll") || !open(path) ||
            !GetFileSizeEx(file,&bytes) || bytes.QuadPart != length || fs::canonical(path) != path) return false;
        std::vector<BYTE> image(length);
        BYTE hash[32]{};
        DWORD got = 0, count = sizeof hash;
        if (!ReadFile(file,image.data(),length,&got,nullptr) || got != length ||
            !CryptHashCertificate2(L"SHA256",0,nullptr,image.data(),length,hash,&count) || count != sizeof digest ||
            std::memcmp(hash,digest,sizeof hash)) return false;
        WINTRUST_FILE_INFO info{sizeof info,path.c_str(),file,nullptr};
        WINTRUST_DATA trust{};
        trust.cbStruct = sizeof trust;
        trust.dwUIChoice = WTD_UI_NONE;
        trust.dwUnionChoice = WTD_CHOICE_FILE;
        trust.pFile = &info;
        trust.dwStateAction = WTD_STATEACTION_VERIFY;
        trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
        GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        const LONG status = WinVerifyTrust(nullptr,&action,&trust);
        auto* provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
        auto* signer = provider ? WTHelperGetProvSignerFromChain(provider,0,FALSE,0) : nullptr;
        wchar_t name[128]{};
        if (signer && signer->csCertChain && signer->pasCertChain[0].pCert)
            CertGetNameStringW(signer->pasCertChain[0].pCert,CERT_NAME_SIMPLE_DISPLAY_TYPE,0,nullptr,name,128);
        trust.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(nullptr,&action,&trust);
        return status == ERROR_SUCCESS && std::wstring_view(name) == L"NVIDIA Corporation";
    }
};

template<typename F, typename... Args>
__declspec(noinline) NVSDK_NGX_Result guarded(F fn, Args... args) noexcept {
    __try { return fn(args...); }
    __except(EXCEPTION_EXECUTE_HANDLER) { return NVSDK_NGX_Result_FAIL_PlatformError; }
}
class VsrRuntime {
    using Init = NVSDK_NGX_Result (NVSDK_CONV *)(unsigned long long,const wchar_t*,ID3D12Device*,NVSDK_NGX_Version,const NVSDK_NGX_FeatureCommonInfo*);
    using Shutdown = NVSDK_NGX_Result (NVSDK_CONV *)(ID3D12Device*,unsigned*);
    Pin vsr, core;
    HMODULE driver = nullptr, feature = nullptr;
    Shutdown shutdown = nullptr;
    runtime::Dispatch api;
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::wstring directory, cache;
    const wchar_t* location = nullptr;
    NVSDK_NGX_FeatureCommonInfo info{};
    template<class Fn> Fn symbol(const char* name) const {
        const auto address = GetProcAddress(driver,name);
        MEMORY_BASIC_INFORMATION region{};
        if (!address || !VirtualQuery(std::bit_cast<const void*>(address),&region,sizeof region) || region.AllocationBase != driver)
            throw std::runtime_error("missing NGX D3D12 export");
        return std::bit_cast<Fn>(address);
    }
public:
    bool open(ID3D12Device* d,const VsrPaths& paths) {
        if (!vsr.admit(paths.dll) || !paths.cache.is_absolute()) return false;
        if (auto image = GetModuleHandleW(L"nvngx_vsr.dll"); image && !vsr.matches(image)) return false;
        const auto binding = runtime::resolve_driver();
        const auto& path = binding.identity.canonicalPath;
        if (!binding.signatureVerified || !core.open(path)) return false;
        const auto current = runtime::resolve_driver();
        if (!current.signatureVerified || current.identity.canonicalPath != path || current.identity.sha256 != binding.identity.sha256) return false;
        constexpr DWORD flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32;
        driver = LoadLibraryExW(path.c_str(),nullptr,flags);
        if (!driver || !core.matches(driver)) return false;
        const auto init = symbol<Init>("NVSDK_NGX_D3D12_Init_Ext");
        shutdown = symbol<Shutdown>("NVSDK_NGX_D3D12_Shutdown1");
        api.allocate = symbol<decltype(api.allocate)>("NVSDK_NGX_D3D12_AllocateParameters");
        api.destroy = symbol<decltype(api.destroy)>("NVSDK_NGX_D3D12_DestroyParameters");
        api.create = symbol<decltype(api.create)>("NVSDK_NGX_D3D12_CreateFeature");
        api.evaluate = symbol<decltype(api.evaluate)>("NVSDK_NGX_D3D12_EvaluateFeature");
        api.release = symbol<decltype(api.release)>("NVSDK_NGX_D3D12_ReleaseFeature");
        feature = LoadLibraryExW(paths.dll.c_str(),nullptr,flags);
        if (!feature || !vsr.matches(feature)) return false;
        fs::create_directories(paths.cache);
        directory = paths.dll.parent_path().wstring();
        cache = paths.cache.wstring();
        location = directory.c_str();
        info.PathListInfo.Path = &location;
        info.PathListInfo.Length = 1;
        if (NVSDK_NGX_FAILED(guarded(init,0x24480451ull,cache.c_str(),d,NVSDK_NGX_Version_API,&info))) return false;
        device = d;
        return NVSDK_NGX_SUCCEED(guarded(api.allocate,&params)) && params;
    }
    bool evaluate(const interop::WorkerView& view,const Deblur& cfg) {
        const auto [w,h] = cfg.input;
        if (!handle) {
            params->Set("CreationNodeMask",1u); params->Set("VisibilityNodeMask",1u);
            params->Set("Width",w); params->Set("Height",h);
            params->Set("OutWidth",w); params->Set("OutHeight",h);
            NVSDK_NGX_Handle* created = nullptr;
            if (NVSDK_NGX_FAILED(guarded(api.create,view.commands,NVSDK_NGX_Feature_Reserved16,params,&created)) || !created) return false;
            handle = created;
        }
        params->Set("Input1",view.input); params->Set("Output",view.output);
        for (auto key : {"Rect.X","Rect.Y","OutRect.X","OutRect.Y"}) params->Set(key,0u);
        for (auto key : {"Rect.W","OutRect.W"}) params->Set(key,w);
        for (auto key : {"Rect.H","OutRect.H"}) params->Set(key,h);
        params->Set("VSR.QualityLevel",cfg.quality);
        params->Set("VSR.ModelStrength",std::clamp(cfg.modelStrength,0.f,1.f));
        return NVSDK_NGX_SUCCEED(guarded(api.evaluate,view.commands,handle,params,nullptr));
    }
    bool close() {
        unsigned remaining = 0;
        if (handle && NVSDK_NGX_FAILED(guarded(api.release,handle))) return false;
        if (params && NVSDK_NGX_FAILED(guarded(api.destroy,params))) return false;
        if (device && NVSDK_NGX_FAILED(guarded(shutdown,device.Get(),&remaining))) return false;
        if (feature) FreeLibrary(feature);
        if (driver) FreeLibrary(driver);
        return true;
    }
};
}
