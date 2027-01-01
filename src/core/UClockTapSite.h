#pragma once

// C++/WinRT でクラシック COM インターフェースを実装するため <unknwn.h> を先に読み込む
#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <unknwn.h>
#include <ocidl.h>
#include <xamlom.h>
#include <winrt/base.h>

#include <atomic>
#include <memory>
#include <mutex>

namespace uclock::core {

class ClockVisualController;

// XAML Diagnostics (TAP) の接続サイト兼ビジュアルツリー監視コールバック
class UClockTapSite : public winrt::implements<
    UClockTapSite,
    IObjectWithSite,
    IVisualTreeServiceCallback2,
    IVisualTreeServiceCallback> {
public:
    explicit UClockTapSite(HMODULE dllModule);
    ~UClockTapSite() override;

    // IObjectWithSite
    HRESULT STDMETHODCALLTYPE SetSite(IUnknown* pUnkSite) override;
    HRESULT STDMETHODCALLTYPE GetSite(REFIID riid, void** ppvSite) override;

    // IVisualTreeServiceCallback
    HRESULT STDMETHODCALLTYPE OnVisualTreeChange(
        ParentChildRelation relation,
        VisualElement element,
        VisualMutationType mutationType) override;

    // IVisualTreeServiceCallback2
    HRESULT STDMETHODCALLTYPE OnElementStateChanged(
        InstanceHandle element,
        VisualElementState elementState,
        LPCWSTR context) override;

private:
    void StartWorkerThread();
    void WorkerThreadMain();
    void IpcMonitorLoop();
    void ShutdownAndRestore();

    HMODULE m_dllModule = nullptr;
    std::mutex m_mutex;
    std::atomic<bool> m_shutdownStarted{ false };
    std::atomic<bool> m_standby{ false };
    std::atomic<bool> m_stopMonitor{ false };
    std::atomic<bool> m_visualTreeAdvised{ false };

    winrt::com_ptr<IUnknown> m_site;
    winrt::com_ptr<IXamlDiagnostics> m_xamlDiagnostics;
    winrt::com_ptr<IVisualTreeService> m_visualTreeService;

    std::shared_ptr<ClockVisualController> m_controller;
    HANDLE m_workerThread = nullptr;
};

} // namespace uclock::core
