#include <windows.h>
#include <unknwn.h>
#include <winrt/base.h>

#include "common/IpcProtocol.h"
#include "core/UClockTapSite.h"

namespace {

HMODULE g_dllModule = nullptr;

// COM クラスファクトリ（InitializeXamlDiagnosticsEx が TAP インスタンス生成時に呼び出す）
struct UClockClassFactory : winrt::implements<UClockClassFactory, IClassFactory> {
    HRESULT STDMETHODCALLTYPE CreateInstance(
        IUnknown* pUnkOuter,
        REFIID riid,
        void** ppvObject) override {
        if (!ppvObject) return E_POINTER;
        *ppvObject = nullptr;
        if (pUnkOuter) return CLASS_E_NOAGGREGATION;

        try {
            auto site = winrt::make<uclock::core::UClockTapSite>(g_dllModule);
            return site.as(riid, ppvObject);
        } catch (const winrt::hresult_error& e) {
            return e.code();
        } catch (...) {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT STDMETHODCALLTYPE LockServer(BOOL fLock) override {
        if (fLock) {
            ++winrt::get_module_lock();
        } else {
            --winrt::get_module_lock();
        }
        return S_OK;
    }
};

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ulReasonForCall, LPVOID /*lpReserved*/) {
    if (ulReasonForCall == DLL_PROCESS_ATTACH) {
        g_dllModule = hModule;
        DisableThreadLibraryCalls(hModule);
    }
    return TRUE;
}

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;

    if (!IsEqualCLSID(rclsid, uclock::ipc::kTapClsid)) {
        return CLASS_E_CLASSNOTAVAILABLE;
    }

    try {
        auto factory = winrt::make<UClockClassFactory>();
        return factory.as(riid, ppv);
    } catch (const winrt::hresult_error& e) {
        return e.code();
    } catch (...) {
        return E_OUTOFMEMORY;
    }
}

extern "C" HRESULT __stdcall DllCanUnloadNow() {
    return (winrt::get_module_lock() == 0) ? S_OK : S_FALSE;
}
