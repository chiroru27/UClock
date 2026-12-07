#include "common/Config.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"
#include "loader/ResourceIds.h"
#include "loader/SettingsWindow.h"
#include "loader/XamlInjector.h"

#include <windows.h>
#include <objbase.h>
#include <shellapi.h>
#include <string>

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
    HANDLE hShutdownRestartEvent = CreateEventW(nullptr, TRUE, FALSE, uclock::ipc::kShutdownRestartExplorerEventName);

    if (!hShutdownEvent || !hReadyEvent || !hCleanupDoneEvent || !hReloadEvent ||
        !hOpenSettingsEvent || !hShutdownRestartEvent) {
        uclock::Logger::Error(L"IPC イベントの作成に失敗しました。");
        if (hShutdownRestartEvent) CloseHandle(hShutdownRestartEvent);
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

        // explorer.exe プロセス終了・設定GUI表示要求・終了イベントを低負荷待機
        HANDLE hExplorer = OpenProcess(SYNCHRONIZE, FALSE, explorerPid);
        bool needReinject = false;
        while (running && !needReinject) {
            if (hExplorer) {
                HANDLE waitHandles[4] = {
                    hShutdownEvent,
                    hShutdownRestartEvent,
                    hOpenSettingsEvent,
                    hExplorer
                };
                const DWORD waitResult = WaitForMultipleObjects(4, waitHandles, FALSE, INFINITE);

                if (waitResult == WAIT_OBJECT_0) {
                    // 通常終了イベントを受信（右クリック「終了」または --unload）
                    uclock::Logger::Info(L"終了シグナルを受信しました。コアDLLのクリーンアップ完了を待機します。");
                    uclock::loader::SettingsWindow::CloseIfOpen();
                    WaitForSingleObject(hCleanupDoneEvent, 5000);
                    running = false;
                } else if (waitResult == WAIT_OBJECT_0 + 1) {
                    // 終了＋エクスプローラー再起動イベントを受信（Shift 押下中の終了）
                    uclock::Logger::Info(L"終了＋エクスプローラー再起動シグナルを受信しました。");
                    uclock::loader::SettingsWindow::CloseIfOpen();
                    SetEvent(hShutdownEvent);
                    WaitForSingleObject(hCleanupDoneEvent, 5000);
                    CloseHandle(hExplorer);
                    hExplorer = nullptr;
                    RestartExplorerProcess(explorerPid);
                    running = false;
                } else if (waitResult == WAIT_OBJECT_0 + 2) {
                    // 設定 GUI 表示要求を受信（右クリック「時計書式の設定...」または二重起動）
                    uclock::loader::SettingsWindow::OpenOrActivate(
                        hInstance,
                        iniPath,
                        [hReloadEvent]() { SetEvent(hReloadEvent); });
                } else if (waitResult == WAIT_OBJECT_0 + 3) {
                    // explorer.exe が再起動された -> 新しい explorer.exe へ自動再接続
                    uclock::Logger::Warn(L"explorer.exe の終了を検知しました。再起動後に自動再接続します。");
                    needReinject = true;
                    if (WaitForSingleObject(hShutdownEvent, 2000) == WAIT_OBJECT_0) {
                        uclock::loader::SettingsWindow::CloseIfOpen();
                        running = false;
                    }
                } else {
                    running = false;
                }
            } else {
                // プロセスハンドル取得不可時は終了・再起動・設定表示イベントのみ待機
                HANDLE waitHandles[3] = { hShutdownEvent, hShutdownRestartEvent, hOpenSettingsEvent };
                const DWORD waitResult = WaitForMultipleObjects(3, waitHandles, FALSE, INFINITE);
                if (waitResult == WAIT_OBJECT_0 + 1) {
                    uclock::loader::SettingsWindow::CloseIfOpen();
                    SetEvent(hShutdownEvent);
                    WaitForSingleObject(hCleanupDoneEvent, 5000);
                    RestartExplorerProcess(explorerPid);
                    running = false;
                } else if (waitResult == WAIT_OBJECT_0 + 2) {
                    uclock::loader::SettingsWindow::OpenOrActivate(
                        hInstance,
                        iniPath,
                        [hReloadEvent]() { SetEvent(hReloadEvent); });
                } else {
                    uclock::loader::SettingsWindow::CloseIfOpen();
                    WaitForSingleObject(hCleanupDoneEvent, 5000);
                    running = false;
                }
            }
        }
        if (hExplorer) {
            CloseHandle(hExplorer);
        }
    }

    uclock::loader::SettingsWindow::CloseIfOpen();
    uclock::Logger::Info(L"=== UClock ローダー終了 ===");

    CloseHandle(hShutdownRestartEvent);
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
