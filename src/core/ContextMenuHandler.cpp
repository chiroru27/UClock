#include "core/ContextMenuHandler.h"
#include "common/Logger.h"

#include <shellapi.h>
#include <cstring>

namespace uclock::core {

namespace {

constexpr UINT kCmdOpenSettings = 1000;
constexpr UINT kCmdOpenQuickAction = 1001;
constexpr UINT kCmdStopTimer = 1002;
constexpr UINT kCmdOpenConfig = 1003;
constexpr UINT kCmdReloadConfig = 1004;
constexpr UINT kCmdDisableCaffeine = 1006;
constexpr UINT kCmdToggleStartup = 1007;
constexpr UINT kCmdExit = 1008;
constexpr UINT kCmdExtractColorSlot1 = 1009;
constexpr UINT kCmdExecuteShortcut = 1010;
constexpr UINT kCmdSearchClockElement = 1011;
constexpr UINT kCmdStartWindowPin = 1012;
constexpr UINT kCmdUnpinAllWindows = 1013;

// ピン留め個別解除サブメニュー（ID = kCmdUnpinWindowBase + index）
constexpr UINT kCmdUnpinWindowBase = 1700;

// タイマー開始サブメニュー（ID = kCmdStartTimerBase + 分数）
constexpr UINT kCmdStartTimerBase = 1100;
constexpr int kPresetTimerMinutes[] = { 1, 3, 5, 10, 15, 25 };

// 定型テキストサブメニュー（ID = kCmdCopySnippetBase + index）
constexpr UINT kCmdCopySnippetBase = 1400;

// カフェイン時間指定サブメニュー（ID = kCmdCaffeineDurationBase + presetIndex）
constexpr UINT kCmdCaffeineDurationBase = 1500;
struct CaffeineMenuPreset {
    int minutes;
    const wchar_t* label;
};
constexpr CaffeineMenuPreset kCaffeineMenuPresets[] = {
    { 0,   L"無制限 (∞)" },
    { 30,  L"30分" },
    { 60,  L"1時間" },
    { 120, L"2時間" },
    { 180, L"3時間" },
    { 240, L"4時間" },
    { 300, L"5時間" },
};

// スポイト パレットコピーサブメニュー（ID = kCmdCopyPaletteBase + slotIndex）
constexpr UINT kCmdCopyPaletteBase = 1600;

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
HMENU BuildPopupMenu(bool showAdvanced, const ContextMenuCallbacks& callbacks) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return nullptr;
    }

    // 設定系 2 項目を標準書体で統一して配置
    AppendMenuW(menu, MF_STRING, kCmdOpenSettings, L"時計書式の設定...(&S)");
    AppendMenuW(menu, MF_STRING, kCmdOpenQuickAction, L"クイックアクションの設定...(&Q)");

    if (showAdvanced) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdOpenConfig, L"設定ファイルを開く (uclock.ini)");
        AppendMenuW(menu, MF_STRING, kCmdReloadConfig, L"設定を再読み込み");
        AppendMenuW(menu, MF_STRING, kCmdSearchClockElement, L"時計エリアの要素名を調べる");
    }

    const bool hasAnyActionItem =
        callbacks.showSnippet ||
        callbacks.showTimer ||
        callbacks.isTimerActive ||
        callbacks.showShortcut ||
        callbacks.showCaffeine ||
        callbacks.showEyedropper ||
        callbacks.showWindowPin ||
        !callbacks.pinnedWindows.empty();

    if (hasAnyActionItem) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }
    // 定型テキストサブメニュー
    if (callbacks.showSnippet) {
        HMENU snipSub = CreatePopupMenu();
        if (snipSub) {
            for (size_t i = 0; i < callbacks.snippetItems.size(); ++i) {
                AppendMenuW(
                    snipSub,
                    MF_STRING,
                    kCmdCopySnippetBase + static_cast<UINT>(i),
                    callbacks.snippetItems[i].label.c_str());
            }
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(snipSub), L"定型テキスト(&D)");
        }
    }

    // タイマーサブメニュー（稼働中は先頭に停止項目＋区切り線を表示）
    if (callbacks.showTimer || callbacks.isTimerActive) {
        HMENU timerSubMenu = CreatePopupMenu();
        if (timerSubMenu) {
            if (callbacks.isTimerActive) {
                const wchar_t* stopLabel = callbacks.timerStopLabel.empty()
                    ? L"タイマーを停止"
                    : callbacks.timerStopLabel.c_str();
                AppendMenuW(timerSubMenu, MF_STRING, kCmdStopTimer, stopLabel);
                AppendMenuW(timerSubMenu, MF_SEPARATOR, 0, nullptr);
            }
            bool defaultInPresets = false;
            for (int mins : kPresetTimerMinutes) {
                if (mins == callbacks.defaultTimerMinutes) {
                    defaultInPresets = true;
                    break;
                }
            }
            if (!defaultInPresets && callbacks.defaultTimerMinutes >= 1 && callbacks.defaultTimerMinutes <= 180) {
                const std::wstring defLabel = L"既定 (" + std::to_wstring(callbacks.defaultTimerMinutes) + L"分)";
                AppendMenuW(
                    timerSubMenu,
                    MF_STRING,
                    kCmdStartTimerBase + static_cast<UINT>(callbacks.defaultTimerMinutes),
                    defLabel.c_str());
                AppendMenuW(timerSubMenu, MF_SEPARATOR, 0, nullptr);
            }
            for (int mins : kPresetTimerMinutes) {
                const std::wstring label = std::to_wstring(mins) + L"分";
                AppendMenuW(timerSubMenu, MF_STRING, kCmdStartTimerBase + static_cast<UINT>(mins), label.c_str());
            }
            const wchar_t* timerRoot = callbacks.isTimerActive ? L"タイマー（稼働中）(&T)" : L"タイマー(&T)";
            AppendMenuW(
                menu,
                MF_POPUP,
                reinterpret_cast<UINT_PTR>(timerSubMenu),
                timerRoot);
        }
    }

    if (callbacks.showShortcut) {
        const std::wstring scLabel = callbacks.shortcutLabel.empty()
            ? L"ショートカット"
            : callbacks.shortcutLabel;
        AppendMenuW(menu, MF_STRING, kCmdExecuteShortcut, scLabel.c_str());
    }

    // カフェインサブメニュー
    if (callbacks.showCaffeine) {
        HMENU cafSub = CreatePopupMenu();
        if (cafSub) {
            if (callbacks.isCaffeineEnabled) {
                const wchar_t* disLbl = callbacks.caffeineDisableLabel.empty()
                    ? L"カフェインを解除"
                    : callbacks.caffeineDisableLabel.c_str();
                AppendMenuW(cafSub, MF_STRING, kCmdDisableCaffeine, disLbl);
                AppendMenuW(cafSub, MF_SEPARATOR, 0, nullptr);
            }
            for (size_t i = 0; i < std::size(kCaffeineMenuPresets); ++i) {
                AppendMenuW(
                    cafSub,
                    MF_STRING,
                    kCmdCaffeineDurationBase + static_cast<UINT>(i),
                    kCaffeineMenuPresets[i].label);
            }
            const wchar_t* cafRoot = callbacks.isCaffeineEnabled ? L"カフェイン（有効中）(&C)" : L"カフェイン(&C)";
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(cafSub), cafRoot);
        }
    }

    // スポイトサブメニュー（先頭: 色を抽出→パレット1上書き、以下: パレット1〜5コピー）
    if (callbacks.showEyedropper) {
        HMENU eyeSub = CreatePopupMenu();
        if (eyeSub) {
            AppendMenuW(eyeSub, MF_STRING, kCmdExtractColorSlot1, L"色を抽出（パレット1へ上書き）");
            AppendMenuW(eyeSub, MF_SEPARATOR, 0, nullptr);
            for (size_t i = 0; i < callbacks.paletteItems.size(); ++i) {
                const auto& p = callbacks.paletteItems[i];
                if (p.hasColor && !p.hexText.empty()) {
                    const std::wstring lbl = L"パレット " + std::to_wstring(i + 1) + L": " + p.hexText;
                    AppendMenuW(eyeSub, MF_STRING, kCmdCopyPaletteBase + static_cast<UINT>(i), lbl.c_str());
                } else {
                    const std::wstring lbl = L"パレット " + std::to_wstring(i + 1) + L": 未登録";
                    AppendMenuW(eyeSub, MF_STRING | MF_GRAYED, 0, lbl.c_str());
                }
            }
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(eyeSub), L"スポイト(&E)");
        }
    }

    if (callbacks.showWindowPin || !callbacks.pinnedWindows.empty()) {
        if (callbacks.pinnedWindows.empty()) {
            AppendMenuW(menu, MF_STRING, kCmdStartWindowPin, L"ピン留め(&P)");
        } else if (!callbacks.allowMultipleWindowPin && callbacks.pinnedWindows.size() == 1) {
            HMENU pinSub = CreatePopupMenu();
            if (pinSub) {
                const std::wstring lbl = callbacks.pinnedWindows[0].title + L" のピン留めを解除";
                AppendMenuW(pinSub, MF_STRING, kCmdUnpinWindowBase, lbl.c_str());
                AppendMenuW(pinSub, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(pinSub, MF_STRING, kCmdStartWindowPin, L"別のウィンドウをピン留め");
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(pinSub), L"ピン留め（有効中）(&P)");
            }
        } else {
            HMENU pinSub = CreatePopupMenu();
            if (pinSub) {
                const bool atMultiLimit = (callbacks.allowMultipleWindowPin && callbacks.pinnedWindows.size() >= 3);
                if (atMultiLimit) {
                    AppendMenuW(pinSub, MF_STRING | MF_GRAYED, 0, L"ピン留め上限（3 / 3 件）");
                } else {
                    AppendMenuW(pinSub, MF_STRING, kCmdStartWindowPin, L"ピン留めを開始");
                }
                AppendMenuW(pinSub, MF_SEPARATOR, 0, nullptr);
                for (size_t i = 0; i < callbacks.pinnedWindows.size(); ++i) {
                    const std::wstring lbl = callbacks.pinnedWindows[i].title + L" のピン留めを解除";
                    AppendMenuW(pinSub, MF_STRING, kCmdUnpinWindowBase + static_cast<UINT>(i), lbl.c_str());
                }
                if (callbacks.pinnedWindows.size() >= 2) {
                    AppendMenuW(pinSub, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(pinSub, MF_STRING, kCmdUnpinAllWindows, L"ピン留めをすべて解除");
                }
                const std::wstring rootLbl = callbacks.allowMultipleWindowPin
                    ? (L"ピン留め（" + std::to_wstring(callbacks.pinnedWindows.size()) + L" / 3 件）(&P)")
                    : (L"ピン留め（" + std::to_wstring(callbacks.pinnedWindows.size()) + L" 件）(&P)");
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(pinSub), rootLbl.c_str());
            }
        }
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const UINT startupFlags = MF_STRING | (callbacks.isStartupEnabled ? MF_CHECKED : MF_UNCHECKED);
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
        HMENU menu = BuildPopupMenu(showAdvanced, callbacks);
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
    // 新旧コア DLL が同一 explorer.exe 内に同居した際のクラス名衝突を防ぐため登録解除
    UnregisterClassW(kMenuOwnerClassName, GetModuleHandleW(nullptr));

    if (cmd >= kCmdStartTimerBase + 1 && cmd <= kCmdStartTimerBase + 180) {
        if (callbacks.onStartTimer) {
            callbacks.onStartTimer(static_cast<int>(cmd - kCmdStartTimerBase));
        }
        return;
    }
    if (cmd >= kCmdCopySnippetBase && cmd < kCmdCopySnippetBase + callbacks.snippetItems.size()) {
        if (callbacks.onCopySnippet) {
            callbacks.onCopySnippet(static_cast<int>(cmd - kCmdCopySnippetBase));
        }
        return;
    }
    if (cmd >= kCmdCaffeineDurationBase && cmd < kCmdCaffeineDurationBase + std::size(kCaffeineMenuPresets)) {
        if (callbacks.onEnableCaffeineWithMinutes) {
            callbacks.onEnableCaffeineWithMinutes(kCaffeineMenuPresets[cmd - kCmdCaffeineDurationBase].minutes);
        }
        return;
    }
    if (cmd >= kCmdCopyPaletteBase && cmd < kCmdCopyPaletteBase + callbacks.paletteItems.size()) {
        if (callbacks.onCopyPaletteColor) {
            callbacks.onCopyPaletteColor(static_cast<int>(cmd - kCmdCopyPaletteBase));
        }
        return;
    }
    if (cmd >= kCmdUnpinWindowBase && cmd < kCmdUnpinWindowBase + callbacks.pinnedWindows.size()) {
        if (callbacks.onUnpinWindow) {
            callbacks.onUnpinWindow(callbacks.pinnedWindows[cmd - kCmdUnpinWindowBase].hwndValue);
        }
        return;
    }

    switch (cmd) {
    case kCmdOpenSettings:
        if (callbacks.onOpenSettings) callbacks.onOpenSettings();
        break;
    case kCmdOpenQuickAction:
        if (callbacks.onOpenQuickAction) callbacks.onOpenQuickAction();
        break;
    case kCmdStopTimer:
        if (callbacks.onStopTimer) callbacks.onStopTimer();
        break;
    case kCmdOpenConfig:
        if (callbacks.onOpenConfig) callbacks.onOpenConfig();
        break;
    case kCmdReloadConfig:
        if (callbacks.onReloadConfig) callbacks.onReloadConfig();
        break;
    case kCmdSearchClockElement:
        if (callbacks.onSearchClockElement) callbacks.onSearchClockElement();
        break;
    case kCmdDisableCaffeine:
        if (callbacks.onDisableCaffeine) callbacks.onDisableCaffeine();
        break;
    case kCmdExecuteShortcut:
        if (callbacks.onExecuteShortcut) callbacks.onExecuteShortcut();
        break;
    case kCmdExtractColorSlot1:
        if (callbacks.onExtractColorToSlot1) callbacks.onExtractColorToSlot1();
        break;
    case kCmdStartWindowPin:
        if (callbacks.onStartWindowPin) callbacks.onStartWindowPin();
        break;
    case kCmdUnpinAllWindows:
        if (callbacks.onUnpinWindow) callbacks.onUnpinWindow(0);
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
