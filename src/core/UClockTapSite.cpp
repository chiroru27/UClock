#include "core/UClockTapSite.h"
#include "core/ClockVisualController.h"
#include "common/Config.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"

#include <cwchar>
#include <iterator>
#include <sstream>

namespace uclock::core {

namespace {

void SignalNamedEvent(const wchar_t* eventName) {
    HANDLE hEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName);
    if (hEvent) {
        SetEvent(hEvent);
        CloseHandle(hEvent);
    }
}

std::wstring FormatHr(HRESULT hr) {
    std::wostringstream oss;
    oss << L"0x" << std::hex << std::uppercase << static_cast<unsigned long>(hr);
    return oss.str();
}

struct WorkerThreadContext {
    winrt::com_ptr<UClockTapSite> site;
};

} // namespace

UClockTapSite::UClockTapSite(HMODULE dllModule)
    : m_dllModule(dllModule) {}

UClockTapSite::~UClockTapSite() {
    ShutdownAndRestore();
    if (m_workerThread) {
        CloseHandle(m_workerThread);
        m_workerThread = nullptr;
    }
}

HRESULT STDMETHODCALLTYPE UClockTapSite::SetSite(IUnknown* pUnkSite) {
    try {
        if (!pUnkSite) {
            Logger::Info(L"SetSite(nullptr) を受信しました。クリーンアップを実行します。");
            ShutdownAndRestore();
            return S_OK;
        }

        std::wstring baseDir = ipc::ReadAppBaseDirFromSharedState();
        if (baseDir.empty()) {
            baseDir = ConfigManager::GetModuleDirectory(m_dllModule);
        }
        const std::wstring iniPath = baseDir + L"\\uclock.ini";
        const std::wstring logPath = baseDir + L"\\uclock.log";
        const UClockConfig cfg = ConfigManager::Load(iniPath);

        Logger::Initialize(logPath, cfg.enableLog);
        Logger::Info(L"=== UClockCore SetSite 開始 ===");

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_shutdownStarted.store(false);
            m_stopMonitor.store(false);
            m_visualTreeAdvised.store(false);

            m_site.copy_from(pUnkSite);

            HRESULT hr = pUnkSite->QueryInterface(IID_PPV_ARGS(m_xamlDiagnostics.put()));
            if (FAILED(hr) || !m_xamlDiagnostics) {
                Logger::Error(L"IXamlDiagnostics の取得に失敗しました: hr=" + FormatHr(hr));
                return hr;
            }

            // IVisualTreeService3 を優先取得し、不可の場合は基底 IVisualTreeService へフォールバック
            winrt::com_ptr<IVisualTreeService3> vts3;
            hr = m_xamlDiagnostics->QueryInterface(IID_PPV_ARGS(vts3.put()));
            if (SUCCEEDED(hr) && vts3) {
                m_visualTreeService = vts3;
            } else {
                hr = m_xamlDiagnostics->QueryInterface(IID_PPV_ARGS(m_visualTreeService.put()));
                if (FAILED(hr) || !m_visualTreeService) {
                    Logger::Warn(L"IVisualTreeService の取得に失敗しました (hr=" + FormatHr(hr) + L")。フォールバック探索を試みます。");
                }
            }

            m_controller = std::make_shared<ClockVisualController>(m_dllModule, baseDir, cfg);
        }

        // AdviseVisualTreeChange は SetSite 内で同期実行するとスレッド競合で失敗する場合があるため、
        // 専用ワーカースレッドから安全に初期化＋IPC 監視を行う
        StartWorkerThread();
        return S_OK;
    } catch (const winrt::hresult_error& e) {
        Logger::Error(L"SetSite で WinRT 例外が発生: " + std::wstring(e.message().c_str()));
        return e.code();
    } catch (...) {
        Logger::Error(L"SetSite で不明な例外が発生しました。");
        return E_FAIL;
    }
}

HRESULT STDMETHODCALLTYPE UClockTapSite::GetSite(REFIID riid, void** ppvSite) {
    if (!ppvSite) return E_POINTER;
    *ppvSite = nullptr;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_site) return E_FAIL;
    return m_site->QueryInterface(riid, ppvSite);
}

HRESULT STDMETHODCALLTYPE UClockTapSite::OnVisualTreeChange(
    ParentChildRelation /*relation*/,
    VisualElement element,
    VisualMutationType mutationType) {
    if (m_shutdownStarted.load() || m_standby.load()) {
        return S_OK;
    }

    try {
        std::shared_ptr<ClockVisualController> controller;
        winrt::com_ptr<IXamlDiagnostics> diag;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            controller = m_controller;
            diag = m_xamlDiagnostics;
        }

        if (!controller || !diag) {
            return S_OK;
        }

        if (mutationType == Add) {
            controller->OnElementAdded(
                diag.get(),
                element.Handle,
                element.Type ? element.Type : L"",
                element.Name ? element.Name : L"");
        } else if (mutationType == Remove) {
            controller->OnElementRemoved(element.Handle);
        }
    } catch (const winrt::hresult_error& e) {
        Logger::Warn(L"OnVisualTreeChange 例外: " + std::wstring(e.message().c_str()));
    } catch (...) {
        // explorer.exe を絶対に道連れクラッシュさせない
    }

    return S_OK;
}

HRESULT STDMETHODCALLTYPE UClockTapSite::OnElementStateChanged(
    InstanceHandle /*element*/,
    VisualElementState /*elementState*/,
    LPCWSTR /*context*/) {
    return S_OK;
}

void UClockTapSite::StartWorkerThread() {
    auto* ctx = new WorkerThreadContext();
    ctx->site = get_strong();

    auto threadProc = [](LPVOID param) -> DWORD {
        std::unique_ptr<WorkerThreadContext> context(reinterpret_cast<WorkerThreadContext*>(param));
        if (context && context->site) {
            context->site->WorkerThreadMain();
        }
        return 0;
    };

    m_workerThread = CreateThread(nullptr, 0, threadProc, ctx, 0, nullptr);
    if (!m_workerThread) {
        delete ctx;
        Logger::Error(L"初期化・IPC 監視スレッドの起動に失敗しました。");
        ShutdownAndRestore();
    }
}

void UClockTapSite::WorkerThreadMain() {
    struct ComScope {
        HRESULT hr = E_FAIL;
        ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
        ~ComScope() {
            if (SUCCEEDED(hr)) {
                CoUninitialize();
            }
        }
    } comScope;

    std::shared_ptr<ClockVisualController> controller;
    winrt::com_ptr<IXamlDiagnostics> diag;
    winrt::com_ptr<IVisualTreeService> treeService;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        controller = m_controller;
        diag = m_xamlDiagnostics;
        treeService = m_visualTreeService;
    }

    // SetSite が確実に S_OK を返して InitializeXamlDiagnosticsEx のハンドシェイクが完了した後に
    // AdviseVisualTreeChange を呼ぶ（2 回目以降の高速再注入時の競合を防ぐ）
    if (!m_stopMonitor.load()) {
        Sleep(80);
    }
    if (m_stopMonitor.load()) {
        return;
    }

    bool ready = false;

    // 第 1 ルート: XAML ビジュアルツリー変更通知の購読
    if (treeService) {
        const HRESULT adviseHr = treeService->AdviseVisualTreeChange(
            static_cast<IVisualTreeServiceCallback2*>(this));
        if (SUCCEEDED(adviseHr)) {
            m_visualTreeAdvised.store(true);
            ready = true;
            Logger::Info(L"UClockCore の XAML 監視 (AdviseVisualTreeChange) を開始しました。");
            // 初回ビジュアルツリー走査が完全に終わった後に、保留していた時計候補を安全にアタッチする
            if (controller) {
                controller->FlushPendingAttaches();
            }
        } else {
            Logger::Warn(
                L"AdviseVisualTreeChange の登録に失敗しました (hr=" + FormatHr(adviseHr) +
                L")。他ツール (TranslucentTB 等) との競合回避のため直接探索へフォールバックします。");
        }
    }

    // 第 1 ルート成功直後に時計が 1 件も検出されない場合（OS 更新による要素名変更等）は
    // 少し待ってから直接探索＋現在時刻テキスト自動検出へ自動フォールバックする
    if (ready && controller && diag) {
        for (int waitIdx = 0; waitIdx < 15 && !m_stopMonitor.load(); ++waitIdx) {
            if (controller->HasBindings()) {
                break;
            }
            Sleep(100);
        }
        if (!controller->HasBindings() && !m_stopMonitor.load()) {
            Logger::Warn(L"通常監視で時計要素が見つからなかったため、自動検出フォールバックを試行します。");
            controller->AttachViaDiagnosticsFallback(diag.get());
        }
    }

    // 第 2 ルート: TranslucentTB 等と競合した場合の直接 XAML ツリー探索フォールバック
    if (!ready && controller && diag) {
        for (int attempt = 1; attempt <= 5 && !m_stopMonitor.load(); ++attempt) {
            if (controller->AttachViaDiagnosticsFallback(diag.get())) {
                ready = true;
                Logger::Info(L"フォールバック直接探索でタスクバー時計へのアタッチに成功しました。");
                break;
            }
            if (attempt < 5) {
                Sleep(500);
            }
        }
    }

    if (!ready) {
        Logger::Error(L"タスクバー時計への接続に失敗しました（通常監視・フォールバック探索ともに不可）。");
        ShutdownAndRestore();
        return;
    }

    // ローダーへ初期化完了を通知
    SignalNamedEvent(ipc::kReadyEventName);

    // 終了・設定再読み込み用の IPC 監視ループ
    IpcMonitorLoop();
}

void UClockTapSite::IpcMonitorLoop() {
    HANDLE hShutdown = CreateEventW(nullptr, TRUE, FALSE, ipc::kShutdownEventName);
    HANDLE hFullShutdown = CreateEventW(nullptr, TRUE, FALSE, ipc::kFullShutdownEventName);
    HANDLE hResume = CreateEventW(nullptr, FALSE, FALSE, ipc::kResumeEventName);
    HANDLE hReload = CreateEventW(nullptr, FALSE, FALSE, ipc::kReloadConfigEventName);
    HANDLE hCancelTimer = CreateEventW(nullptr, FALSE, FALSE, ipc::kCancelTimerEventName);
    HANDLE hEyedropperSlotChanged = CreateEventW(nullptr, FALSE, FALSE, ipc::kEyedropperSlotChangedEventName);
    HANDLE hEyedropperResult = CreateEventW(nullptr, FALSE, FALSE, ipc::kEyedropperResultEventName);
    HANDLE hSearchElement = CreateEventW(nullptr, FALSE, FALSE, ipc::kSearchElementAtPointEventName);
    HANDLE hTouchpadWheel = CreateEventW(nullptr, FALSE, FALSE, ipc::kTouchpadWheelEventName);
    HANDLE hWindowPinResult = CreateEventW(nullptr, FALSE, FALSE, ipc::kWindowPinResultEventName);

    if (!hShutdown || !hFullShutdown || !hResume || !hReload || !hCancelTimer ||
        !hEyedropperSlotChanged || !hEyedropperResult ||
        !hSearchElement || !hTouchpadWheel || !hWindowPinResult) {
        if (hWindowPinResult) CloseHandle(hWindowPinResult);
        if (hTouchpadWheel) CloseHandle(hTouchpadWheel);
        if (hSearchElement) CloseHandle(hSearchElement);
        if (hEyedropperResult) CloseHandle(hEyedropperResult);
        if (hEyedropperSlotChanged) CloseHandle(hEyedropperSlotChanged);
        if (hCancelTimer) CloseHandle(hCancelTimer);
        if (hReload) CloseHandle(hReload);
        if (hResume) CloseHandle(hResume);
        if (hFullShutdown) CloseHandle(hFullShutdown);
        if (hShutdown) CloseHandle(hShutdown);
        return;
    }

    HANDLE hSharedMap = nullptr;
    ipc::SharedActionState* sharedView = nullptr;
    auto releaseSharedView = [&]() {
        if (sharedView) {
            UnmapViewOfFile(sharedView);
            sharedView = nullptr;
        }
        if (hSharedMap) {
            CloseHandle(hSharedMap);
            hSharedMap = nullptr;
        }
    };
    auto ensureSharedView = [&]() -> ipc::SharedActionState* {
        if (sharedView) {
            return sharedView;
        }
        hSharedMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ipc::kSharedActionStateMapName);
        if (!hSharedMap) {
            return nullptr;
        }
        void* view = MapViewOfFile(hSharedMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(ipc::SharedActionState));
        if (!view) {
            CloseHandle(hSharedMap);
            hSharedMap = nullptr;
            return nullptr;
        }
        sharedView = reinterpret_cast<ipc::SharedActionState*>(view);
        return sharedView;
    };

    HANDLE handles[9] = {
        hFullShutdown,
        hShutdown,
        hReload,
        hCancelTimer,
        hEyedropperSlotChanged,
        hEyedropperResult,
        hSearchElement,
        hTouchpadWheel,
        hWindowPinResult
    };
    while (!m_stopMonitor.load()) {
        const DWORD res = WaitForMultipleObjects(9, handles, FALSE, 500);
        if (res == WAIT_OBJECT_0) {
            Logger::Info(L"完全終了イベントを受信しました。時計を標準状態へ復元して完全終了します。");
            releaseSharedView();
            ShutdownAndRestore();
            break;
        } else if (res == WAIT_OBJECT_0 + 1) {
            if (WaitForSingleObject(hFullShutdown, 0) == WAIT_OBJECT_0) {
                Logger::Info(L"完全終了イベントを受信しました。時計を標準状態へ復元して完全終了します。");
                releaseSharedView();
                ShutdownAndRestore();
                break;
            }

            // 通常終了：時計・タイマー・フックを 100% 原状回復し、AdviseVisualTreeChange を
            // 再実行せずに済むよう最小限の休止待機（CPU 0%）へ移行する
            Logger::Info(L"終了イベントを受信しました。時計を標準状態へ復元して休止待機へ移行します。");
            m_standby.store(true);
            std::shared_ptr<ClockVisualController> controller;
            winrt::com_ptr<IXamlDiagnostics> diag;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
                diag = m_xamlDiagnostics;
            }
            if (controller) {
                controller->SuspendAndRestore();
            }
            releaseSharedView();
            // ローダー側が hShutdown を受け取る前に消さないよう、ここでは hShutdown をリセットしない
            ResetEvent(hResume);

            // ローダーへ休止中であることを示すマーカーイベントを先に作成してからクリーンアップ完了を通知
            HANDLE hStandbyMarker = CreateEventW(nullptr, TRUE, TRUE, ipc::kCoreStandbyEventName);
            SignalNamedEvent(ipc::kCleanupDoneEventName);
            Logger::Info(L"=== UClockCore 休止待機中 ===");

            HANDLE standbyHandles[2] = { hResume, hFullShutdown };
            bool resumed = false;
            while (!m_stopMonitor.load()) {
                const DWORD sRes = WaitForMultipleObjects(2, standbyHandles, FALSE, 1000);
                if (sRes == WAIT_OBJECT_0) {
                    if (hStandbyMarker) {
                        CloseHandle(hStandbyMarker);
                        hStandbyMarker = nullptr;
                    }
                    // 再開が確定した時点で hShutdown を確実にクリアしてから通常監視へ戻る
                    ResetEvent(hShutdown);
                    m_standby.store(false);
                    if (controller && controller->ResumeFromStandby(diag.get())) {
                        SignalNamedEvent(ipc::kReadyEventName);
                        resumed = true;
                        break;
                    }
                    // 再アタッチに失敗した場合は完全終了へフォールバック
                    Logger::Warn(L"休止からの復帰に失敗したため完全終了します。");
                    ShutdownAndRestore();
                    break;
                } else if (sRes == WAIT_OBJECT_0 + 1) {
                    if (hStandbyMarker) {
                        CloseHandle(hStandbyMarker);
                        hStandbyMarker = nullptr;
                    }
                    ShutdownAndRestore();
                    break;
                }
            }

            if (hStandbyMarker) {
                CloseHandle(hStandbyMarker);
                hStandbyMarker = nullptr;
            }
            if (!resumed) {
                break;
            }
            continue;
        } else if (res == WAIT_OBJECT_0 + 2) {
            Logger::Info(L"設定再読み込みイベントを受信しました。");
            std::shared_ptr<ClockVisualController> controller;
            winrt::com_ptr<IXamlDiagnostics> diag;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
                diag = m_xamlDiagnostics;
            }
            if (controller) {
                controller->RequestReloadConfig();
                if (!controller->HasBindings() && diag) {
                    controller->AttachViaDiagnosticsFallback(diag.get());
                }
            }
        } else if (res == WAIT_OBJECT_0 + 3) {
            Logger::Info(L"タイマーキャンセル確定イベントを受信しました。");
            std::shared_ptr<ClockVisualController> controller;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
            }
            if (controller) {
                controller->RequestCancelTimer();
            }
        } else if (res == WAIT_OBJECT_0 + 4) {
            int activeSlot = 0;
            if (auto* st = ensureSharedView()) {
                activeSlot = st->eyedropperActiveSlot;
            }
            std::shared_ptr<ClockVisualController> controller;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
            }
            if (controller) {
                controller->NotifyEyedropperSlotChanged(activeSlot);
            }
        } else if (res == WAIT_OBJECT_0 + 5) {
            int resultMode = 0;
            int resultSlot = 0;
            uint32_t rgb24 = 0;
            std::wstring hexText;
            if (auto* st = ensureSharedView()) {
                resultMode = st->eyedropperResultMode;
                resultSlot = st->eyedropperResultSlot;
                rgb24 = st->pickedColorRgb;
                const size_t hexLen = wcsnlen(st->pickedColorHex, std::size(st->pickedColorHex));
                hexText.assign(st->pickedColorHex, hexLen);
            }
            std::shared_ptr<ClockVisualController> controller;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
            }
            if (controller) {
                controller->NotifyEyedropperResult(resultMode, resultSlot, rgb24, hexText);
            }
        } else if (res == WAIT_OBJECT_0 + 6) {
            POINT clickPt{};
            if (auto* st = ensureSharedView()) {
                clickPt.x = st->searchClickX;
                clickPt.y = st->searchClickY;
            }

            std::shared_ptr<ClockVisualController> controller;
            winrt::com_ptr<IXamlDiagnostics> diag;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
                diag = m_xamlDiagnostics;
            }

            ElementSearchResult sr;
            if (controller && diag) {
                controller->SearchClockElementAtPoint(diag.get(), clickPt, sr);
            }

            if (auto* st = ensureSharedView()) {
                st->searchFound = sr.found ? 1 : 0;
                wcsncpy_s(st->searchTargetValue, sr.targetValue.c_str(), _TRUNCATE);
                wcsncpy_s(st->searchElementName, sr.elementName.c_str(), _TRUNCATE);
                wcsncpy_s(st->searchElementType, sr.elementType.c_str(), _TRUNCATE);
                wcsncpy_s(st->searchSampleText, sr.sampleText.c_str(), _TRUNCATE);
            }
            SignalNamedEvent(ipc::kSearchElementResultEventName);
        } else if (res == WAIT_OBJECT_0 + 7) {
            int delta = 0;
            if (auto* st = ensureSharedView()) {
                delta = static_cast<int>(
                    InterlockedExchange(reinterpret_cast<volatile LONG*>(&st->touchpadWheelDelta), 0));
            }
            if (delta != 0) {
                std::shared_ptr<ClockVisualController> controller;
                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    controller = m_controller;
                }
                if (controller) {
                    controller->NotifyTouchpadWheel(delta);
                }
            }
        } else if (res == WAIT_OBJECT_0 + 8) {
            int resultMode = 0;
            std::vector<PinnedWindowInfo> pinnedList;
            if (auto* st = ensureSharedView()) {
                resultMode = st->windowPinResultMode;
                const int count = std::clamp(
                    static_cast<int>(st->pinnedWindowCount),
                    0,
                    ipc::kMaxTrackedPinnedWindows);
                pinnedList.reserve(static_cast<size_t>(count));
                for (int i = 0; i < count; ++i) {
                    if (st->pinnedHwnds[i] == 0) continue;
                    PinnedWindowInfo info;
                    info.hwndValue = st->pinnedHwnds[i];
                    const size_t len = wcsnlen(st->pinnedTitles[i], std::size(st->pinnedTitles[i]));
                    info.title.assign(st->pinnedTitles[i], len);
                    if (info.title.empty()) {
                        info.title = L"ウィンドウ";
                    }
                    pinnedList.push_back(std::move(info));
                }
            }
            std::shared_ptr<ClockVisualController> controller;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                controller = m_controller;
            }
            if (controller) {
                controller->NotifyWindowPinResult(resultMode, pinnedList);
            }
        }
    }

    releaseSharedView();

    CloseHandle(hWindowPinResult);
    CloseHandle(hTouchpadWheel);
    CloseHandle(hSearchElement);
    CloseHandle(hEyedropperResult);
    CloseHandle(hEyedropperSlotChanged);
    CloseHandle(hCancelTimer);
    CloseHandle(hReload);
    CloseHandle(hResume);
    CloseHandle(hFullShutdown);
    CloseHandle(hShutdown);
}

void UClockTapSite::ShutdownAndRestore() {
    bool expected = false;
    if (!m_shutdownStarted.compare_exchange_strong(expected, true)) {
        return;
    }

    m_stopMonitor.store(true);

    // 1. まず時計側の XAML 復元・タイマー停止・イベント解除を完了させる
    std::shared_ptr<ClockVisualController> controller;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        controller = std::move(m_controller);
    }
    if (controller) {
        controller->ShutdownAndRestore();
    }

    // 2. XAML 診断インターフェースが有効な間に UnadviseVisualTreeChange を呼び、完了後に COM 参照を解放する
    winrt::com_ptr<IVisualTreeService> treeService;
    winrt::com_ptr<IXamlDiagnostics> diag;
    winrt::com_ptr<IUnknown> site;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        treeService = std::move(m_visualTreeService);
        diag = std::move(m_xamlDiagnostics);
        site = std::move(m_site);
    }

    try {
        if (treeService && m_visualTreeAdvised.exchange(false)) {
            const HRESULT unadviseHr = treeService->UnadviseVisualTreeChange(
                static_cast<IVisualTreeServiceCallback2*>(this));
            Logger::Info(L"UnadviseVisualTreeChange 完了: hr=" + FormatHr(unadviseHr));
        }
    } catch (...) {
        // 解除時例外は無視して続行
    }

    treeService = nullptr;
    diag = nullptr;
    site = nullptr;

    // ローダーへクリーンアップ完了を通知
    SignalNamedEvent(ipc::kCleanupDoneEventName);
    Logger::Info(L"=== UClockCore クリーンアップ完了 ===");
}

} // namespace uclock::core
