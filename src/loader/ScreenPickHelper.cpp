#include "loader/ScreenPickHelper.h"

#include <dwmapi.h>

namespace uclock::loader {

namespace {

constexpr wchar_t kPickCatcherClass[] = L"UClock_ScreenPickCatcher_v1";
constexpr int kCatcherSize = 48;
constexpr UINT_PTR kCloseTimerId = 1;
constexpr UINT kMsgPickMove = WM_APP + 1;
constexpr UINT kMsgPickClick = WM_APP + 2;
constexpr UINT kMsgPickCancel = WM_APP + 3;

std::atomic<HWND> g_pickHookTarget{ nullptr };
std::atomic<bool> g_pickFinished{ false };
std::atomic<int> g_pickSwallowUp{ 0 }; // 1=LBUTTONUP, 2=RBUTTONUP, 3=MBUTTONUP
std::atomic<bool> g_pickLoopBusy{ false };

struct PickLoopState {
    const ScreenPickCallbacks* callbacks = nullptr;
    HWND catcherHwnd = nullptr;
    bool finished = false;
};

LRESULT CALLBACK PickLowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        HWND target = g_pickHookTarget.load();
        if (target) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if (g_pickFinished.load()) {
                const int expectedUp = g_pickSwallowUp.load();
                if ((expectedUp == 1 && wParam == WM_LBUTTONUP) ||
                    (expectedUp == 2 && wParam == WM_RBUTTONUP) ||
                    (expectedUp == 3 && wParam == WM_MBUTTONUP)) {
                    g_pickSwallowUp.store(0);
                    PostMessageW(target, WM_CLOSE, 0, 0);
                    return 1;
                }
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }

            if (wParam == WM_MOUSEMOVE) {
                PostMessageW(
                    target,
                    kMsgPickMove,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
            } else if (wParam == WM_LBUTTONDOWN) {
                g_pickFinished.store(true);
                g_pickSwallowUp.store(1);
                PostMessageW(
                    target,
                    kMsgPickClick,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
                return 1;
            } else if (wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
                g_pickFinished.store(true);
                g_pickSwallowUp.store((wParam == WM_RBUTTONDOWN) ? 2 : 3);
                PostMessageW(target, kMsgPickCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK PickLowLevelKeyProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && kb->vkCode == VK_ESCAPE) {
            HWND target = g_pickHookTarget.load();
            if (target && !g_pickFinished.exchange(true)) {
                PostMessageW(target, kMsgPickCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK PickCatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<PickLoopState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<PickLoopState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return TRUE;
    case kMsgPickMove:
        if (st && !st->finished) {
            const POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            SetWindowPos(
                hwnd,
                HWND_TOPMOST,
                pt.x - kCatcherSize / 2,
                pt.y - kCatcherSize / 2,
                kCatcherSize,
                kCatcherSize,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (st->callbacks && st->callbacks->onMove) {
                st->callbacks->onMove(pt);
            }
        }
        return 0;
    case kMsgPickClick:
        if (st && !st->finished) {
            st->finished = true;
            ShowWindow(hwnd, SW_HIDE);
            const POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            if (st->callbacks && st->callbacks->onLeftClick) {
                st->callbacks->onLeftClick(pt);
            }
            SetTimer(hwnd, kCloseTimerId, 180, nullptr);
        }
        return 0;
    case kMsgPickCancel:
        if (st && !st->finished) {
            st->finished = true;
            ShowWindow(hwnd, SW_HIDE);
            if (st->callbacks && st->callbacks->onCancel) {
                st->callbacks->onCancel();
            }
            if (g_pickSwallowUp.load() != 0) {
                SetTimer(hwnd, kCloseTimerId, 180, nullptr);
            } else {
                DestroyWindow(hwnd);
            }
        }
        return 0;
    case WM_TIMER:
        if (wParam == kCloseTimerId) {
            KillTimer(hwnd, kCloseTimerId);
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        KillTimer(hwnd, kCloseTimerId);
        if (st && !st->finished) {
            st->finished = true;
            if (st->callbacks && st->callbacks->onCancel) {
                st->callbacks->onCancel();
            }
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool IsSystemLightTheme() {
    DWORD value = 0;
    DWORD size = sizeof(value);
    const LSTATUS st = RegGetValueW(
        HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
        L"SystemUsesLightTheme",
        RRF_RT_REG_DWORD,
        nullptr,
        &value,
        &size);
    return (st == ERROR_SUCCESS && value != 0);
}

HFONT CreatePickTipFont(UINT dpi, bool semiBold, bool& outOwnsFont) {
    if (dpi == 0) dpi = 96;
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        ncm.lfMessageFont.lfHeight = -MulDiv(9, static_cast<int>(dpi), 72);
        if (semiBold) {
            ncm.lfMessageFont.lfWeight = FW_SEMIBOLD;
        }
        HFONT created = CreateFontIndirectW(&ncm.lfMessageFont);
        if (created) {
            outOwnsFont = true;
            return created;
        }
    }
    outOwnsFont = false;
    return static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
}

void ApplyRoundedTipCorners(HWND hwnd) {
    if (!hwnd) return;
    const DWORD cornerPref = 3; // DWMWCP_ROUNDSMALL
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));
}

void PositionFloatingTipNearPoint(HWND tipHwnd, POINT pt, int width, int height, UINT dpi) {
    if (!tipHwnd || !IsWindow(tipHwnd)) return;
    if (dpi == 0) dpi = 96;

    HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hMon, &mi);

    const int offset = MulDiv(18, static_cast<int>(dpi), 96);
    const int edge = MulDiv(6, static_cast<int>(dpi), 96);

    int px = pt.x + offset;
    int py = pt.y + offset;
    if (px + width > mi.rcMonitor.right - edge) {
        px = pt.x - width - offset;
    }
    if (py + height > mi.rcMonitor.bottom - edge) {
        py = pt.y - height - offset;
    }
    if (px < mi.rcMonitor.left + edge) px = mi.rcMonitor.left + edge;
    if (py < mi.rcMonitor.top + edge) py = mi.rcMonitor.top + edge;

    SetWindowPos(tipHwnd, HWND_TOPMOST, px, py, width, height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

bool RunScreenPickLoop(
    HINSTANCE hInstance,
    const ScreenPickCallbacks& callbacks,
    std::atomic<bool>& cancelRequested,
    std::mutex& hwndMutex,
    HWND& activeCatcherHwnd) {
    // グローバルフックの転送先を共有するため、別ピッカーとの同時実行を排他制御する
    bool expected = false;
    if (!g_pickLoopBusy.compare_exchange_strong(expected, true)) {
        if (callbacks.onCleanup) callbacks.onCleanup();
        return false;
    }
    struct BusyGuard {
        ~BusyGuard() { g_pickLoopBusy.store(false); }
    } busyGuard;

    WNDCLASSEXW cWc{};
    cWc.cbSize = sizeof(cWc);
    cWc.lpfnWndProc = PickCatcherWndProc;
    cWc.hInstance = hInstance;
    cWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    cWc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    cWc.lpszClassName = kPickCatcherClass;
    RegisterClassExW(&cWc);

    PickLoopState loopState;
    loopState.callbacks = &callbacks;

    POINT initPt{};
    GetCursorPos(&initPt);

    HWND catcher = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kPickCatcherClass,
        L"",
        WS_POPUP,
        initPt.x - kCatcherSize / 2,
        initPt.y - kCatcherSize / 2,
        kCatcherSize,
        kCatcherSize,
        nullptr,
        nullptr,
        hInstance,
        &loopState);
    if (!catcher) {
        if (callbacks.onCleanup) callbacks.onCleanup();
        return false;
    }

    loopState.catcherHwnd = catcher;
    SetLayeredWindowAttributes(catcher, 0, 1, LWA_ALPHA);

    {
        std::lock_guard<std::mutex> lock(hwndMutex);
        activeCatcherHwnd = catcher;
    }

    if (cancelRequested.load()) {
        // 起動直後にキャンセルが要求された場合はフックやメッセージループに入らず破棄する
        DestroyWindow(catcher);
    } else {
        g_pickFinished.store(false);
        g_pickSwallowUp.store(0);
        g_pickHookTarget.store(catcher);

        HHOOK mHook = SetWindowsHookExW(WH_MOUSE_LL, PickLowLevelMouseProc, hInstance, 0);
        HHOOK kHook = SetWindowsHookExW(WH_KEYBOARD_LL, PickLowLevelKeyProc, hInstance, 0);

        ShowWindow(catcher, SW_SHOWNOACTIVATE);
        if (callbacks.onStart) {
            callbacks.onStart(initPt);
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        g_pickHookTarget.store(nullptr);
        g_pickFinished.store(false);
        g_pickSwallowUp.store(0);
        if (kHook) UnhookWindowsHookEx(kHook);
        if (mHook) UnhookWindowsHookEx(mHook);
    }

    {
        std::lock_guard<std::mutex> lock(hwndMutex);
        if (activeCatcherHwnd == catcher) {
            activeCatcherHwnd = nullptr;
        }
    }
    if (callbacks.onCleanup) {
        callbacks.onCleanup();
    }
    return true;
}

} // namespace uclock::loader
