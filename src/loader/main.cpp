#include "common/Config.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"
#include "loader/EyedropperTool.h"
#include "loader/HintTooltipWindow.h"
#include "loader/QuickActionWindow.h"
#include "loader/ResourceIds.h"
#include "loader/SettingsWindow.h"
#include "loader/ShortcutExecutor.h"
#include "loader/XamlInjector.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

namespace {

// 既存インスタンスへイベントを送って安全終了させる
int SendShutdownSignal() {
    HANDLE hShutdown = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kShutdownEventName);
    if (!hShutdown) {
        return 0;
    }

    HANDLE hDone = OpenEventW(SYNCHRONIZE, FALSE, uclock::ipc::kCleanupDoneEventName);
    SetEvent(hShutdown);
    CloseHandle(hShutdown);

    if (hDone) {
        // コアDLL側の原状回復完了を最大5秒待機
        WaitForSingleObject(hDone, 5000);
        CloseHandle(hDone);
    }
    return 0;
}

// 既存インスタンスへ設定再読み込みを通知する
int SendReloadSignal() {
    HANDLE hReload = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kReloadConfigEventName);
    if (hReload) {
        SetEvent(hReload);
        CloseHandle(hReload);
    }
    return 0;
}

// 既存インスタンスへ設定ウィンドウ表示を通知する
int SendOpenSettingsSignal() {
    HANDLE hOpenSettings = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kOpenSettingsEventName);
    if (hOpenSettings) {
        SetEvent(hOpenSettings);
        CloseHandle(hOpenSettings);
    }
    return 0;
}

// 既存インスタンスへクイックアクション設定ウィンドウ表示を通知する
int SendOpenQuickActionSignal() {
    HANDLE hOpen = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kOpenQuickActionEventName);
    if (hOpen) {
        SetEvent(hOpen);
        CloseHandle(hOpen);
    }
    return 0;
}

std::atomic<bool> g_cancelConfirmOpen{ false };

// 共有メモリから最新のタイマー・ヒント状態を読み取る
uclock::ipc::SharedActionState ReadSharedActionState(HANDLE hMap) {
    uclock::ipc::SharedActionState st{};
    if (!hMap) return st;
    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(uclock::ipc::SharedActionState));
    if (view) {
        st = *reinterpret_cast<const uclock::ipc::SharedActionState*>(view);
        st.hintText[std::size(st.hintText) - 1] = L'\0';
        st.shortcutKeys[std::size(st.shortcutKeys) - 1] = L'\0';
        st.pickedColorHex[std::size(st.pickedColorHex) - 1] = L'\0';
        for (int i = 0; i < 5; ++i) {
            st.paletteHex[i][std::size(st.paletteHex[i]) - 1] = L'\0';
        }
        UnmapViewOfFile(view);
    }
    return st;
}

// Windows 11 通知センターへ「◯分タイマー終了」をネイティブ通知する（常駐トレイアイコンを残さない）
void ShowTimerFinishedToastAsync(HINSTANCE hInstance, int finishedMinutes) {
    std::thread([hInstance, finishedMinutes]() {
        constexpr wchar_t kToastWndClass[] = L"UClock_ToastHostWindow_v1";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = hInstance;
        wc.lpszClassName = kToastWndClass;
        RegisterClassExW(&wc);

        HWND hwnd = CreateWindowExW(
            0, kToastWndClass, L"", WS_OVERLAPPED,
            0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
        if (!hwnd) {
            return;
        }

        HICON hSmallIcon = static_cast<HICON>(LoadImageW(
            hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
        HICON hBigIcon = static_cast<HICON>(LoadImageW(
            hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 101;
        nid.uFlags = NIF_ICON | NIF_TIP | NIF_INFO;
        nid.hIcon = hSmallIcon ? hSmallIcon : hBigIcon;
        nid.hBalloonIcon = hBigIcon ? hBigIcon : hSmallIcon;
        nid.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON;

        wcsncpy_s(nid.szTip, L"UClock", _TRUNCATE);
        wcsncpy_s(nid.szInfoTitle, L"UClock", _TRUNCATE);

        std::wstring msg = (finishedMinutes > 0)
            ? (std::to_wstring(finishedMinutes) + L"分タイマーが終了しました。")
            : L"タイマーが終了しました。";
        wcsncpy_s(nid.szInfo, msg.c_str(), _TRUNCATE);

        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            // 通知センターへ確実に渡ったあと一時アイコンを撤去
            Sleep(8000);
            Shell_NotifyIconW(NIM_DELETE, &nid);
        }

        if (hSmallIcon) DestroyIcon(hSmallIcon);
        if (hBigIcon) DestroyIcon(hBigIcon);
        DestroyWindow(hwnd);
    }).detach();
}

// タイマーキャンセル確認ダイアログをローダー側で安全に表示する
void ShowCancelConfirmDialogAsync(int remainingSeconds, HANDLE hCancelTimerEvent) {
    bool expected = false;
    if (!g_cancelConfirmOpen.compare_exchange_strong(expected, true)) {
        return;
    }

    std::thread([remainingSeconds, hCancelTimerEvent]() {
        const int mins = (remainingSeconds > 0) ? (remainingSeconds / 60) : 0;
        const int secs = (remainingSeconds > 0) ? (remainingSeconds % 60) : 0;
        wchar_t timeBuf[32]{};
        swprintf_s(timeBuf, L"%02d:%02d", mins, secs);

        const std::wstring text =
            L"実行中のタイマー（残り " + std::wstring(timeBuf) + L"）を停止しますか？";
        const int res = MessageBoxW(
            nullptr,
            text.c_str(),
            L"UClock - タイマーの停止",
            MB_YESNO | MB_ICONQUESTION | MB_TOPMOST | MB_SETFOREGROUND);

        if (res == IDYES && hCancelTimerEvent) {
            SetEvent(hCancelTimerEvent);
        }
        g_cancelConfirmOpen.store(false);
    }).detach();
}

// 既存インスタンスへ「終了＋エクスプローラー再起動」を通知する
int SendShutdownAndRestartExplorerSignal() {
    HANDLE hRestart = OpenEventW(EVENT_MODIFY_STATE, FALSE, uclock::ipc::kShutdownRestartExplorerEventName);
    if (hRestart) {
        SetEvent(hRestart);
        CloseHandle(hRestart);
    }
    return 0;
}

// explorer.exe を安全に終了して再起動する（DLL ロック完全解除用）
void RestartExplorerProcess(DWORD explorerPid) {
    uclock::Logger::Info(L"エクスプローラーを再起動します。");

    HANDLE hExplorer = (explorerPid != 0)
        ? OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, explorerPid)
        : nullptr;

    // まず正規のシェル終了メッセージで穏便に終了を試みる
    HWND trayWnd = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (trayWnd) {
        PostMessageW(trayWnd, WM_USER + 436, 0, 0);
    }

    if (hExplorer) {
        if (WaitForSingleObject(hExplorer, 3000) != WAIT_OBJECT_0) {
            TerminateProcess(hExplorer, 0);
            WaitForSingleObject(hExplorer, 3000);
        }
        CloseHandle(hExplorer);
    } else {
        Sleep(1000);
    }

    // OS が自動再起動しなかった場合のみ explorer.exe を明示起動（フォルダ誤起動を防ぐ）
    Sleep(500);
    if (!FindWindowW(L"Shell_TrayWnd", nullptr)) {
        wchar_t winDir[MAX_PATH]{};
        const UINT len = GetWindowsDirectoryW(winDir, MAX_PATH);
        std::wstring explorerPath = (len > 0 && len < MAX_PATH)
            ? (std::wstring(winDir, len) + L"\\explorer.exe")
            : L"explorer.exe";

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(
                explorerPath.c_str(),
                nullptr,
                nullptr,
                nullptr,
                FALSE,
                0,
                nullptr,
                nullptr,
                &si,
                &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        } else {
            uclock::Logger::Warn(L"explorer.exe の起動に失敗しました。");
        }
    }
}

bool HasCommandLineFlag(const wchar_t* flag) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;

    bool found = false;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], flag) == 0) {
            found = true;
            break;
        }
    }
    LocalFree(argv);
    return found;
}

} // namespace

int WINAPI wWinMain(
    _In_ HINSTANCE hInstance,
    _In_opt_ HINSTANCE /*hPrevInstance*/,
    _In_ LPWSTR /*lpCmdLine*/,
    _In_ int /*nShowCmd*/) {
    // コマンドライン制御 (--unload / --unload-restart / --reload / --settings)
    if (HasCommandLineFlag(L"--unload-restart") || HasCommandLineFlag(L"/unload-restart")) {
        return SendShutdownAndRestartExplorerSignal();
    }
    if (HasCommandLineFlag(L"--unload") || HasCommandLineFlag(L"/unload")) {
        return SendShutdownSignal();
    }
    if (HasCommandLineFlag(L"--reload") || HasCommandLineFlag(L"/reload")) {
        return SendReloadSignal();
    }
    if (HasCommandLineFlag(L"--settings") || HasCommandLineFlag(L"/settings")) {
        return SendOpenSettingsSignal();
    }
    if (HasCommandLineFlag(L"--quick-action") || HasCommandLineFlag(L"/quick-action")) {
        return SendOpenQuickActionSignal();
    }

    // 多重起動防止（すでに起動中の場合は設定画面を開く）
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, uclock::ipc::kLoaderMutexName);
    if (!hMutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        SendOpenSettingsSignal();
        return 0;
    }

    const std::wstring baseDir = uclock::ConfigManager::GetModuleDirectory(hInstance);
    const std::wstring iniPath = baseDir + L"\\uclock.ini";
    const std::wstring logPath = baseDir + L"\\uclock.log";
    const std::wstring coreDllPath = baseDir + L"\\UClockCore.dll";

    // 初回起動時に uclock.ini が未存在であれば埋め込み既定値から自動生成する
    uclock::ConfigManager::EnsureDefaultIniExists(iniPath, hInstance, IDR_DEFAULT_INI);

    const uclock::UClockConfig cfg = uclock::ConfigManager::Load(iniPath);
    uclock::Logger::Initialize(logPath, cfg.enableLog);
    uclock::Logger::Info(L"=== UClock ローダー起動 ===");

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    // IPC 同期イベントを作成（すべて手動リセットまたは用途に応じて初期化）
    HANDLE hShutdownEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kShutdownEventName);
    HANDLE hReadyEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kReadyEventName);
    HANDLE hCleanupDoneEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kCleanupDoneEventName);
    HANDLE hReloadEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kReloadConfigEventName);
    HANDLE hOpenSettingsEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kOpenSettingsEventName);
    HANDLE hOpenQuickActionEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kOpenQuickActionEventName);
    HANDLE hTimerFinishedEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kTimerFinishedEventName);
    HANDLE hConfirmCancelEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kConfirmCancelTimerEventName);
    HANDLE hCancelTimerEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kCancelTimerEventName);
    HANDLE hUpdateHintEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kUpdateHintEventName);
    HANDLE hExecuteShortcutEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kExecuteShortcutEventName);
    HANDLE hSetCaffeineEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kSetCaffeineStateEventName);
    HANDLE hStartEyedropperEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kStartEyedropperEventName);
    HANDLE hEyedropperSlotChangedEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kEyedropperSlotChangedEventName);
    HANDLE hEyedropperResultEvent = CreateEventW(nullptr, FALSE, FALSE, uclock::ipc::kEyedropperResultEventName);
    HANDLE hShutdownRestartEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kShutdownRestartExplorerEventName);
    HANDLE hSharedStateMap = CreateFileMappingW(
        INVALID_HANDLE_VALUE,
        nullptr,
        PAGE_READWRITE,
        0,
        sizeof(uclock::ipc::SharedActionState),
        uclock::ipc::kSharedActionStateMapName);

    if (!hShutdownEvent || !hReadyEvent || !hCleanupDoneEvent || !hReloadEvent ||
        !hOpenSettingsEvent || !hOpenQuickActionEvent || !hTimerFinishedEvent ||
        !hConfirmCancelEvent || !hCancelTimerEvent || !hUpdateHintEvent ||
        !hExecuteShortcutEvent || !hSetCaffeineEvent || !hStartEyedropperEvent ||
        !hEyedropperSlotChangedEvent || !hEyedropperResultEvent || !hShutdownRestartEvent) {
        uclock::Logger::Error(L"IPC イベントの作成に失敗しました。");
        if (hSharedStateMap) CloseHandle(hSharedStateMap);
        if (hShutdownRestartEvent) CloseHandle(hShutdownRestartEvent);
        if (hEyedropperResultEvent) CloseHandle(hEyedropperResultEvent);
        if (hEyedropperSlotChangedEvent) CloseHandle(hEyedropperSlotChangedEvent);
        if (hStartEyedropperEvent) CloseHandle(hStartEyedropperEvent);
        if (hSetCaffeineEvent) CloseHandle(hSetCaffeineEvent);
        if (hExecuteShortcutEvent) CloseHandle(hExecuteShortcutEvent);
        if (hUpdateHintEvent) CloseHandle(hUpdateHintEvent);
        if (hCancelTimerEvent) CloseHandle(hCancelTimerEvent);
        if (hConfirmCancelEvent) CloseHandle(hConfirmCancelEvent);
        if (hTimerFinishedEvent) CloseHandle(hTimerFinishedEvent);
        if (hOpenQuickActionEvent) CloseHandle(hOpenQuickActionEvent);
        if (hOpenSettingsEvent) CloseHandle(hOpenSettingsEvent);
        if (hReloadEvent) CloseHandle(hReloadEvent);
        if (hCleanupDoneEvent) CloseHandle(hCleanupDoneEvent);
        if (hReadyEvent) CloseHandle(hReadyEvent);
        if (hShutdownEvent) CloseHandle(hShutdownEvent);
        if (SUCCEEDED(coHr)) CoUninitialize();
        CloseHandle(hMutex);
        return 1;
    }

    // 初回および explorer.exe 再起動時の自動再注入ループ
    bool running = true;
    bool firstAttempt = true;
    while (running) {
        ResetEvent(hReadyEvent);
        ResetEvent(hCleanupDoneEvent);

        // Windows 起動直後のサインイン時はタスクバー準備に時間がかかる場合があるため最大60秒待機
        DWORD explorerPid = 0;
        for (int waitIdx = 0; waitIdx < 120; ++waitIdx) {
            explorerPid = uclock::loader::XamlInjector::FindTaskbarExplorerPid();
            if (explorerPid != 0) break;
            if (WaitForSingleObject(hShutdownEvent, 500) == WAIT_OBJECT_0) {
                running = false;
                break;
            }
        }
        if (!running || explorerPid == 0) {
            break;
        }

        const HRESULT hr = uclock::loader::XamlInjector::InjectTap(explorerPid, coreDllPath);
        if (FAILED(hr)) {
            uclock::Logger::Error(L"UClockCore.dll の注入に失敗しました。");
            if (firstAttempt) {
                MessageBoxW(
                    nullptr,
                    L"タスクバーへの UClock 接続に失敗しました。\n同フォルダの uclock.log を確認してください。",
                    L"UClock エラー",
                    MB_OK | MB_ICONERROR);
                break;
            }
            // 再起動復帰時の失敗なら少し待って再試行
            if (WaitForSingleObject(hShutdownEvent, 3000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }
        firstAttempt = false;

        // explorer.exe プロセス終了・設定GUI・ヒント・通知・終了イベントを低負荷待機
        HANDLE hExplorer = OpenProcess(SYNCHRONIZE, FALSE, explorerPid);
        bool needReinject = false;
        while (running && !needReinject) {
            HANDLE waitHandles[11] = {
                hShutdownEvent,
                hShutdownRestartEvent,
                hOpenSettingsEvent,
                hOpenQuickActionEvent,
                hTimerFinishedEvent,
                hConfirmCancelEvent,
                hUpdateHintEvent,
                hExecuteShortcutEvent,
                hSetCaffeineEvent,
                hStartEyedropperEvent,
                hExplorer
            };
            const DWORD handleCount = hExplorer ? 11 : 10;
            const DWORD waitResult = WaitForMultipleObjects(handleCount, waitHandles, FALSE, INFINITE);

            if (waitResult == WAIT_OBJECT_0) {
                // 通常終了イベントを受信（右クリック「終了」または --unload）
                uclock::Logger::Info(L"終了シグナルを受信しました。コアDLLのクリーンアップ完了を待機します。");
                SetThreadExecutionState(ES_CONTINUOUS);
                uclock::loader::EyedropperTool::CancelIfActive();
                uclock::loader::HintTooltipWindow::Hide();
                uclock::loader::SettingsWindow::CloseIfOpen();
                uclock::loader::QuickActionWindow::CloseIfOpen();
                WaitForSingleObject(hCleanupDoneEvent, 5000);
                running = false;
            } else if (waitResult == WAIT_OBJECT_0 + 1) {
                // 終了＋エクスプローラー再起動イベントを受信（Shift 押下中の終了）
                uclock::Logger::Info(L"終了＋エクスプローラー再起動シグナルを受信しました。");
                SetThreadExecutionState(ES_CONTINUOUS);
                uclock::loader::EyedropperTool::CancelIfActive();
                uclock::loader::HintTooltipWindow::Hide();
                uclock::loader::SettingsWindow::CloseIfOpen();
                uclock::loader::QuickActionWindow::CloseIfOpen();
                SetEvent(hShutdownEvent);
                WaitForSingleObject(hCleanupDoneEvent, 5000);
                if (hExplorer) {
                    CloseHandle(hExplorer);
                    hExplorer = nullptr;
                }
                RestartExplorerProcess(explorerPid);
                running = false;
            } else if (waitResult == WAIT_OBJECT_0 + 2) {
                // 時計書式の設定 GUI 表示要求を受信
                uclock::loader::SettingsWindow::OpenOrActivate(
                    hInstance,
                    iniPath,
                    [hReloadEvent]() { SetEvent(hReloadEvent); });
            } else if (waitResult == WAIT_OBJECT_0 + 3) {
                // クイックアクション設定 GUI 表示要求を受信
                uclock::loader::QuickActionWindow::OpenOrActivate(
                    hInstance,
                    iniPath,
                    [hReloadEvent]() { SetEvent(hReloadEvent); });
            } else if (waitResult == WAIT_OBJECT_0 + 4) {
                // タイマー完了通知要求を受信 -> Windows 通知センターへ送出
                const auto st = ReadSharedActionState(hSharedStateMap);
                ShowTimerFinishedToastAsync(hInstance, st.finishedMinutes);
            } else if (waitResult == WAIT_OBJECT_0 + 5) {
                // タイマーキャンセル確認ダイアログ表示要求を受信
                const auto st = ReadSharedActionState(hSharedStateMap);
                ShowCancelConfirmDialogAsync(st.remainingSeconds, hCancelTimerEvent);
            } else if (waitResult == WAIT_OBJECT_0 + 6) {
                // 操作ヒントツールチップ更新要求を受信
                const auto st = ReadSharedActionState(hSharedStateMap);
                uclock::loader::HintTooltipWindow::Update(
                    hInstance,
                    st.hintText,
                    st.hintAnchorX,
                    st.hintAnchorY,
                    st.hintPlaceBelow != 0);
            } else if (waitResult == WAIT_OBJECT_0 + 7) {
                // チャージ完了によるショートカットキー実行要求を受信
                const auto st = ReadSharedActionState(hSharedStateMap);
                const std::wstring keys = st.shortcutKeys;
                if (!keys.empty()) {
                    std::thread([keys]() {
                        uclock::loader::ShortcutExecutor::Execute(keys);
                    }).detach();
                }
            } else if (waitResult == WAIT_OBJECT_0 + 8) {
                // カフェイン（スリープ／画面消灯抑止）状態切替要求を受信
                const auto st = ReadSharedActionState(hSharedStateMap);
                if (st.caffeineEnabled != 0) {
                    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
                    uclock::Logger::Info(L"カフェインを有効化しました（スリープ・画面消灯を抑止）。");
                } else {
                    SetThreadExecutionState(ES_CONTINUOUS);
                    uclock::Logger::Info(L"カフェインを解除しました。");
                }
            } else if (waitResult == WAIT_OBJECT_0 + 9) {
                // 画面スポイト（カラーピッカー）開始要求を受信
                const auto reqSt = ReadSharedActionState(hSharedStateMap);
                uclock::loader::EyedropperStartParams eyeParams;
                eyeParams.slotIndex = std::clamp(static_cast<int>(reqSt.eyedropperSlotIndex), 0, uclock::kColorPaletteSlots - 1);
                eyeParams.autoCopyOnPick = (reqSt.eyedropperAutoCopy != 0);
                eyeParams.loopPalette = (reqSt.eyedropperLoop != 0);
                eyeParams.wheelEnterDir = reqSt.eyedropperWheelEnterDir;
                if (reqSt.clockRectRight > reqSt.clockRectLeft && reqSt.clockRectBottom > reqSt.clockRectTop) {
                    eyeParams.hasClockRect = true;
                    eyeParams.clockRect = RECT{
                        reqSt.clockRectLeft,
                        reqSt.clockRectTop,
                        reqSt.clockRectRight,
                        reqSt.clockRectBottom
                    };
                }
                for (int i = 0; i < uclock::kColorPaletteSlots; ++i) {
                    eyeParams.paletteHasColor[static_cast<size_t>(i)] = (reqSt.paletteHasColor[i] != 0);
                    eyeParams.paletteRgb[static_cast<size_t>(i)] = reqSt.paletteRgb[i];
                    eyeParams.paletteHex[static_cast<size_t>(i)] = reqSt.paletteHex[i];
                }

                uclock::loader::HintTooltipWindow::Hide();
                uclock::loader::EyedropperTool::StartAsync(
                    hInstance,
                    eyeParams,
                    [hSharedStateMap, hEyedropperSlotChangedEvent](int newSlotIndex) {
                        if (hSharedStateMap) {
                            void* view = MapViewOfFile(hSharedStateMap, FILE_MAP_WRITE, 0, 0, sizeof(uclock::ipc::SharedActionState));
                            if (view) {
                                auto* st = reinterpret_cast<uclock::ipc::SharedActionState*>(view);
                                st->eyedropperActiveSlot = std::clamp(newSlotIndex, 0, uclock::kColorPaletteSlots - 1);
                                UnmapViewOfFile(view);
                            }
                        }
                        if (hEyedropperSlotChangedEvent) {
                            SetEvent(hEyedropperSlotChangedEvent);
                        }
                    },
                    [iniPath, hSharedStateMap, hEyedropperResultEvent](
                        uclock::loader::EyedropperOutcome outcome,
                        int slotIndex,
                        uint32_t rgb24,
                        const std::wstring& hexText) {
                        if (outcome == uclock::loader::EyedropperOutcome::PickedNewColor && !hexText.empty()) {
                            // 選択中パレットへ新規色を上書き保存（uclock.ini へ永続化）
                            uclock::UClockConfig latestCfg = uclock::ConfigManager::Load(iniPath);
                            const int idx = std::clamp(slotIndex, 0, uclock::kColorPaletteSlots - 1);
                            latestCfg.colorPalette[static_cast<size_t>(idx)] = hexText;
                            uclock::ConfigManager::Save(iniPath, latestCfg);
                        }

                        if (hSharedStateMap) {
                            void* view = MapViewOfFile(hSharedStateMap, FILE_MAP_WRITE, 0, 0, sizeof(uclock::ipc::SharedActionState));
                            if (view) {
                                auto* st = reinterpret_cast<uclock::ipc::SharedActionState*>(view);
                                st->eyedropperResultMode = static_cast<int32_t>(outcome);
                                st->eyedropperResultSlot = static_cast<int32_t>(slotIndex);
                                st->pickedColorRgb = (outcome != uclock::loader::EyedropperOutcome::Cancelled) ? rgb24 : 0;
                                wcsncpy_s(
                                    st->pickedColorHex,
                                    (outcome != uclock::loader::EyedropperOutcome::Cancelled) ? hexText.c_str() : L"",
                                    _TRUNCATE);
                                UnmapViewOfFile(view);
                            }
                        }
                        if (hEyedropperResultEvent) {
                            SetEvent(hEyedropperResultEvent);
                        }
                    });
            } else if (hExplorer && waitResult == WAIT_OBJECT_0 + 10) {
                // explorer.exe が再起動された -> 新しい explorer.exe へ自動再接続
                uclock::Logger::Warn(L"explorer.exe の終了を検知しました。再起動後に自動再接続します。");
                SetThreadExecutionState(ES_CONTINUOUS);
                uclock::loader::EyedropperTool::CancelIfActive();
                uclock::loader::HintTooltipWindow::Hide();
                needReinject = true;
                if (WaitForSingleObject(hShutdownEvent, 2000) == WAIT_OBJECT_0) {
                    uclock::loader::SettingsWindow::CloseIfOpen();
                    uclock::loader::QuickActionWindow::CloseIfOpen();
                    running = false;
                }
            } else {
                running = false;
            }
        }
        if (hExplorer) {
            CloseHandle(hExplorer);
        }
    }

    SetThreadExecutionState(ES_CONTINUOUS);
    uclock::loader::EyedropperTool::CancelIfActive();
    uclock::loader::HintTooltipWindow::Shutdown();
    uclock::loader::SettingsWindow::CloseIfOpen();
    uclock::loader::QuickActionWindow::CloseIfOpen();
    uclock::Logger::Info(L"=== UClock ローダー終了 ===");

    if (hSharedStateMap) CloseHandle(hSharedStateMap);
    CloseHandle(hShutdownRestartEvent);
    CloseHandle(hEyedropperResultEvent);
    CloseHandle(hEyedropperSlotChangedEvent);
    CloseHandle(hStartEyedropperEvent);
    CloseHandle(hSetCaffeineEvent);
    CloseHandle(hExecuteShortcutEvent);
    CloseHandle(hUpdateHintEvent);
    CloseHandle(hCancelTimerEvent);
    CloseHandle(hConfirmCancelEvent);
    CloseHandle(hTimerFinishedEvent);
    CloseHandle(hOpenQuickActionEvent);
    CloseHandle(hOpenSettingsEvent);
    CloseHandle(hReloadEvent);
    CloseHandle(hCleanupDoneEvent);
    CloseHandle(hReadyEvent);
    CloseHandle(hShutdownEvent);
    if (SUCCEEDED(coHr)) {
        CoUninitialize();
    }
    CloseHandle(hMutex);
    return 0;
}
