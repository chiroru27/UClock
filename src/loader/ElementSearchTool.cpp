#include "loader/ElementSearchTool.h"

#include <dwmapi.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>

namespace uclock::loader {

namespace {

constexpr wchar_t kSearchCatcherClass[] = L"UClock_ElementSearchCatcher_v1";
constexpr wchar_t kSearchTipClass[] = L"UClock_ElementSearchTip_v1";
constexpr int kCatcherSize = 48;
constexpr UINT_PTR kCloseTimerId = 1;
constexpr UINT kMsgSearchMove = WM_APP + 1;
constexpr UINT kMsgSearchClick = WM_APP + 2;
constexpr UINT kMsgSearchCancel = WM_APP + 3;

std::mutex g_searchMutex;
std::atomic<bool> g_searchActive{ false };
std::atomic<bool> g_searchCancelRequested{ false };
std::atomic<HWND> g_searchHookTarget{ nullptr };
std::atomic<bool> g_searchFinished{ false };
std::atomic<int> g_searchSwallowUp{ 0 }; // 1=LBUTTONUP, 2=RBUTTONUP, 3=MBUTTONUP
HWND g_searchHwnd = nullptr;
std::thread g_searchThread;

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

LRESULT CALLBACK SearchLowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        HWND target = g_searchHookTarget.load();
        if (target) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if (g_searchFinished.load()) {
                const int expectedUp = g_searchSwallowUp.load();
                if ((expectedUp == 1 && wParam == WM_LBUTTONUP) ||
                    (expectedUp == 2 && wParam == WM_RBUTTONUP) ||
                    (expectedUp == 3 && wParam == WM_MBUTTONUP)) {
                    g_searchSwallowUp.store(0);
                    PostMessageW(target, WM_CLOSE, 0, 0);
                    return 1;
                }
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }

            if (wParam == WM_MOUSEMOVE) {
                PostMessageW(
                    target,
                    kMsgSearchMove,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
            } else if (wParam == WM_LBUTTONDOWN) {
                g_searchFinished.store(true);
                g_searchSwallowUp.store(1);
                PostMessageW(
                    target,
                    kMsgSearchClick,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
                return 1;
            } else if (wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
                g_searchFinished.store(true);
                g_searchSwallowUp.store((wParam == WM_RBUTTONDOWN) ? 2 : 3);
                PostMessageW(target, kMsgSearchCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK SearchLowLevelKeyProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && kb->vkCode == VK_ESCAPE) {
            HWND target = g_searchHookTarget.load();
            if (target && !g_searchFinished.exchange(true)) {
                PostMessageW(target, kMsgSearchCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

struct SearchSession {
    HWND catcherHwnd = nullptr;
    HWND tipHwnd = nullptr;
    HFONT tipFont = nullptr;
    bool ownsTipFont = false;
    UINT tipDpi = 96;
    int cachedTextW = 0;
    UINT cachedMeasureDpi = 0;
    bool cachedIsLightTheme = false;
    bool themeInitialized = false;
    bool picked = false;
    POINT pickedPt{};
    bool finished = false;
    std::wstring label = L"時計エリアをクリックして要素名を調べる（右クリック / Esc で中止）";

    ~SearchSession() {
        if (tipFont && ownsTipFont) {
            DeleteObject(tipFont);
        }
    }

    void EnsureThemeCached() {
        if (!themeInitialized) {
            cachedIsLightTheme = IsSystemLightTheme();
            themeInitialized = true;
        }
    }

    void EnsureTipFont(UINT dpi) {
        if (dpi == 0) dpi = 96;
        if (tipFont && tipDpi == dpi) return;
        if (tipFont && ownsTipFont) {
            DeleteObject(tipFont);
        }
        tipFont = nullptr;
        ownsTipFont = false;
        tipDpi = dpi;
        cachedMeasureDpi = 0;
        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -MulDiv(9, static_cast<int>(dpi), 72);
            ncm.lfMessageFont.lfWeight = FW_SEMIBOLD;
            HFONT created = CreateFontIndirectW(&ncm.lfMessageFont);
            if (created) {
                tipFont = created;
                ownsTipFont = true;
            }
        }
        if (!tipFont) {
            tipFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            ownsTipFont = false;
        }
    }

    void MoveToPoint(POINT pt) {
        if (catcherHwnd && IsWindow(catcherHwnd) && !finished) {
            SetWindowPos(
                catcherHwnd,
                HWND_TOPMOST,
                pt.x - kCatcherSize / 2,
                pt.y - kCatcherSize / 2,
                kCatcherSize,
                kCatcherSize,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }

        if (!tipHwnd || !IsWindow(tipHwnd) || finished) return;

        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);

        UINT dpi = GetDpiForWindow(tipHwnd);
        if (dpi == 0) dpi = 96;
        EnsureTipFont(dpi);

        const int pad = MulDiv(10, static_cast<int>(dpi), 96);
        const int h = MulDiv(34, static_cast<int>(dpi), 96);
        const bool dpiChanged = (cachedMeasureDpi != dpi || cachedTextW <= 0);
        if (dpiChanged) {
            int measuredW = MulDiv(260, static_cast<int>(dpi), 96);
            HDC hdc = GetDC(tipHwnd);
            if (hdc) {
                HGDIOBJ oldF = SelectObject(hdc, tipFont);
                RECT trc{ 0, 0, 0, 0 };
                DrawTextW(hdc, label.c_str(), static_cast<int>(label.size()), &trc,
                    DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
                measuredW = trc.right - trc.left;
                SelectObject(hdc, oldF);
                ReleaseDC(tipHwnd, hdc);
            }
            cachedTextW = measuredW;
            cachedMeasureDpi = dpi;
        }

        const int w = cachedTextW + pad * 2;
        const int offset = MulDiv(18, static_cast<int>(dpi), 96);
        const int edge = MulDiv(6, static_cast<int>(dpi), 96);

        int px = pt.x + offset;
        int py = pt.y + offset;
        if (px + w > mi.rcMonitor.right - edge) {
            px = pt.x - w - offset;
        }
        if (py + h > mi.rcMonitor.bottom - edge) {
            py = pt.y - h - offset;
        }
        if (px < mi.rcMonitor.left + edge) px = mi.rcMonitor.left + edge;
        if (py < mi.rcMonitor.top + edge) py = mi.rcMonitor.top + edge;

        SetWindowPos(tipHwnd, HWND_TOPMOST, px, py, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        if (dpiChanged) {
            InvalidateRect(tipHwnd, nullptr, FALSE);
            UpdateWindow(tipHwnd);
        }
    }
};

LRESULT CALLBACK SearchTipWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<SearchSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<SearchSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        const DWORD cornerPref = 3; // DWMWCP_ROUNDSMALL
        DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &cornerPref, sizeof(cornerPref));
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        if (sess && hdc) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            sess->EnsureThemeCached();
            const bool isLight = sess->cachedIsLightTheme;
            const COLORREF bgCol = isLight ? RGB(249, 249, 249) : RGB(38, 38, 38);
            const COLORREF borderCol = isLight ? RGB(190, 190, 190) : RGB(90, 90, 90);
            const COLORREF textCol = isLight ? RGB(26, 26, 26) : RGB(245, 245, 245);

            HBRUSH bgBr = CreateSolidBrush(bgCol);
            FillRect(hdc, &rc, bgBr);
            DeleteObject(bgBr);

            HBRUSH bdBr = CreateSolidBrush(borderCol);
            FrameRect(hdc, &rc, bdBr);
            DeleteObject(bdBr);

            HGDIOBJ oldF = SelectObject(hdc, sess->tipFont);
            SetTextColor(hdc, textCol);
            SetBkMode(hdc, TRANSPARENT);
            DrawTextW(hdc, sess->label.c_str(), static_cast<int>(sess->label.size()), &rc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(hdc, oldF);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK SearchCatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<SearchSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<SearchSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return TRUE;
    case kMsgSearchMove:
        if (sess && !sess->finished) {
            POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            sess->MoveToPoint(pt);
        }
        return 0;
    case kMsgSearchClick:
        if (sess && !sess->finished) {
            sess->picked = true;
            sess->pickedPt = POINT{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            sess->finished = true;
            ShowWindow(hwnd, SW_HIDE);
            if (sess->tipHwnd && IsWindow(sess->tipHwnd)) {
                ShowWindow(sess->tipHwnd, SW_HIDE);
            }
            SetTimer(hwnd, kCloseTimerId, 180, nullptr);
        }
        return 0;
    case kMsgSearchCancel:
        if (sess && !sess->finished) {
            sess->picked = false;
            sess->finished = true;
            ShowWindow(hwnd, SW_HIDE);
            if (sess->tipHwnd && IsWindow(sess->tipHwnd)) {
                ShowWindow(sess->tipHwnd, SW_HIDE);
            }
            if (g_searchSwallowUp.load() != 0) {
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
        if (sess) sess->finished = true;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        if (sess && sess->tipHwnd && IsWindow(sess->tipHwnd)) {
            DestroyWindow(sess->tipHwnd);
            sess->tipHwnd = nullptr;
        }
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunSearchThread(HINSTANCE hInstance, ElementSearchTool::PickCallback onFinished) {
    WNDCLASSEXW cWc{};
    cWc.cbSize = sizeof(cWc);
    cWc.lpfnWndProc = SearchCatcherWndProc;
    cWc.hInstance = hInstance;
    cWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    cWc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    cWc.lpszClassName = kSearchCatcherClass;
    RegisterClassExW(&cWc);

    WNDCLASSEXW tWc{};
    tWc.cbSize = sizeof(tWc);
    tWc.lpfnWndProc = SearchTipWndProc;
    tWc.hInstance = hInstance;
    tWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    tWc.lpszClassName = kSearchTipClass;
    RegisterClassExW(&tWc);

    SearchSession sess;
    POINT initPt{};
    GetCursorPos(&initPt);

    HWND catcher = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kSearchCatcherClass,
        L"",
        WS_POPUP,
        initPt.x - kCatcherSize / 2,
        initPt.y - kCatcherSize / 2,
        kCatcherSize,
        kCatcherSize,
        nullptr,
        nullptr,
        hInstance,
        &sess);

    if (catcher) {
        sess.catcherHwnd = catcher;
        SetLayeredWindowAttributes(catcher, 0, 1, LWA_ALPHA);

        sess.tipHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kSearchTipClass,
            L"",
            WS_POPUP,
            0, 0, 260, 34,
            nullptr,
            nullptr,
            hInstance,
            &sess);

        {
            std::lock_guard<std::mutex> lock(g_searchMutex);
            g_searchHwnd = catcher;
        }
        if (g_searchCancelRequested.load()) {
            // 起動直後にキャンセルが要求された場合はフックやメッセージループに入らず破棄する
            DestroyWindow(catcher);
        } else {
            g_searchFinished.store(false);
            g_searchSwallowUp.store(0);
            g_searchHookTarget.store(catcher);

            HHOOK mHook = SetWindowsHookExW(WH_MOUSE_LL, SearchLowLevelMouseProc, hInstance, 0);
            HHOOK kHook = SetWindowsHookExW(WH_KEYBOARD_LL, SearchLowLevelKeyProc, hInstance, 0);

            ShowWindow(catcher, SW_SHOWNOACTIVATE);
            sess.MoveToPoint(initPt);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            g_searchHookTarget.store(nullptr);
            g_searchFinished.store(false);
            g_searchSwallowUp.store(0);
            if (kHook) UnhookWindowsHookEx(kHook);
            if (mHook) UnhookWindowsHookEx(mHook);
        }

        {
            std::lock_guard<std::mutex> lock(g_searchMutex);
            if (g_searchHwnd == catcher) {
                g_searchHwnd = nullptr;
            }
        }
    }

    g_searchActive.store(false);
    if (onFinished) {
        onFinished(sess.picked, sess.pickedPt);
    }
}

} // namespace

void ElementSearchTool::StartAsync(HINSTANCE hInstance, PickCallback onFinished) {
    bool expected = false;
    if (!g_searchActive.compare_exchange_strong(expected, true)) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_searchMutex);
    if (g_searchThread.joinable()) {
        g_searchThread.join();
    }
    g_searchCancelRequested.store(false);
    g_searchThread = std::thread(RunSearchThread, hInstance, std::move(onFinished));
}

void ElementSearchTool::CancelIfActive() {
    g_searchCancelRequested.store(true);
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_searchMutex);
        target = g_searchHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_searchMutex);
        if (g_searchThread.joinable()) {
            th = std::move(g_searchThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
    g_searchActive.store(false);
}

} // namespace uclock::loader
