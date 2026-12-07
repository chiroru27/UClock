#include "core/ContextMenuHandler.h"
#include "common/Logger.h"

#include <shellapi.h>
#include <cstring>

namespace uclock::core {

namespace {

constexpr UINT kCmdOpenSettings = 1000;
constexpr UINT kCmdOpenConfig = 1001;
constexpr UINT kCmdReloadConfig = 1002;
constexpr UINT kCmdCopyDateTime = 1003;
constexpr UINT kCmdTaskManager = 1004;
constexpr UINT kCmdToggleStartup = 1005;
constexpr UINT kCmdExit = 1006;

constexpr UINT_PTR kShiftWatchTimerId = 1;
constexpr wchar_t kMenuOwnerClassName[] = L"UClock_PopupMenuOwnerWindow";

struct MenuMonitorState {
    bool shiftDown = false;
    bool reopenRequested = false;
};

LRESULT CALLBACK MenuOwnerWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_TIMER && wParam == kShiftWatchTimerId) {
        auto* state = reinterpret_cast<MenuMonitorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (state && !state->reopenRequested) {
            const bool nowShift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (nowShift != state->shiftDown) {
                // Shift 状態の変化を検知したら一旦メニューを閉じて、新しい項目構成で即座に再表示
                state->shiftDown = nowShift;
                state->reopenRequested = true;
                EndMenu();
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// TrackPopupMenuEx を確実にメニュー外クリックで閉じるための不可視オーナーウィンドウ
HWND CreateMenuOwnerWindow() {
    HINSTANCE hInst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = MenuOwnerWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kMenuOwnerClassName;
    RegisterClassExW(&wc);

    return CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        kMenuOwnerClassName,
        L"",
        WS_POPUP,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInst,
        nullptr);
}

// 通常メニュー / Shift 押下中の上級者メニューを構築する
HMENU BuildPopupMenu(bool showAdvanced, bool isStartupEnabled) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return nullptr;
    }

    AppendMenuW(menu, MF_STRING, kCmdOpenSettings, L"時計書式の設定...(&S)");
    SetMenuDefaultItem(menu, kCmdOpenSettings, FALSE);

    if (showAdvanced) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdOpenConfig, L"設定ファイルを開く (uclock.ini)");
        AppendMenuW(menu, MF_STRING, kCmdReloadConfig, L"設定を再読み込み");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdCopyDateTime, L"現在日時をコピー");
    AppendMenuW(menu, MF_STRING, kCmdTaskManager, L"タスク マネージャー(&K)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const UINT startupFlags = MF_STRING | (isStartupEnabled ? MF_CHECKED : MF_UNCHECKED);
    AppendMenuW(menu, startupFlags, kCmdToggleStartup, L"Windows 起動時に自動起動(&A)");

    AppendMenuW(
        menu,
        MF_STRING,
        kCmdExit,
        showAdvanced
            ? L"UClock 終了＋エクスプローラー再起動(&X)"
            : L"UClock を終了（標準時計に戻す）(&X)");

    return menu;
}

} // namespace

void ContextMenuHandler::Show(POINT screenPt, const ContextMenuCallbacks& callbacks) {
    HWND owner = CreateMenuOwnerWindow();
    if (!owner) {
        Logger::Warn(L"コンテキストメニュー用オーナーウィンドウの作成に失敗しました。");
        return;
    }

    bool showAdvanced = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
    UINT cmd = 0;
    bool exitWithExplorerRestart = false;

    for (;;) {
        HMENU menu = BuildPopupMenu(showAdvanced, callbacks.isStartupEnabled);
        if (!menu) {
            break;
        }

        MenuMonitorState monitorState;
        monitorState.shiftDown = showAdvanced;
        monitorState.reopenRequested = false;
        SetWindowLongPtrW(owner, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&monitorState));
        SetTimer(owner, kShiftWatchTimerId, 50, nullptr);

        // メニュー外クリックで確実に閉じるための Win32 定石
        SetForegroundWindow(owner);

        cmd = TrackPopupMenuEx(
            menu,
            TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
            screenPt.x,
            screenPt.y,
            owner,
            nullptr);

        KillTimer(owner, kShiftWatchTimerId);
        SetWindowLongPtrW(owner, GWLP_USERDATA, 0);
        DestroyMenu(menu);

        // メニュー表示中の Shift 押下／解放による再構築要求なら同じ座標へ即再表示
        if (cmd == 0 && monitorState.reopenRequested) {
            showAdvanced = monitorState.shiftDown;
            continue;
        }

        exitWithExplorerRestart =
            showAdvanced || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
        break;
    }

    PostMessageW(owner, WM_NULL, 0, 0);
    DestroyWindow(owner);

    switch (cmd) {
    case kCmdOpenSettings:
        if (callbacks.onOpenSettings) callbacks.onOpenSettings();
        break;
    case kCmdOpenConfig:
        if (callbacks.onOpenConfig) callbacks.onOpenConfig();
        break;
    case kCmdReloadConfig:
        if (callbacks.onReloadConfig) callbacks.onReloadConfig();
        break;
    case kCmdCopyDateTime:
        if (callbacks.onCopyDateTime) callbacks.onCopyDateTime();
        break;
    case kCmdTaskManager:
        ShellExecuteW(nullptr, L"open", L"taskmgr.exe", nullptr, nullptr, SW_SHOWNORMAL);
        break;
    case kCmdToggleStartup:
        if (callbacks.onToggleStartup) {
            callbacks.onToggleStartup(!callbacks.isStartupEnabled);
        }
        break;
    case kCmdExit:
        if (exitWithExplorerRestart && callbacks.onExitAndRestartExplorer) {
            callbacks.onExitAndRestartExplorer();
        } else if (callbacks.onExit) {
            callbacks.onExit();
        }
        break;
    default:
        break;
    }
}

void ContextMenuHandler::CopyTextToClipboard(const std::wstring& text) {
    if (!OpenClipboard(nullptr)) {
        return;
    }
    EmptyClipboard();

    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (hMem) {
        void* dst = GlobalLock(hMem);
        if (dst) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(hMem);
            if (!SetClipboardData(CF_UNICODETEXT, hMem)) {
                GlobalFree(hMem);
            }
        } else {
            GlobalFree(hMem);
        }
    }

    CloseClipboard();
}

} // namespace uclock::core
