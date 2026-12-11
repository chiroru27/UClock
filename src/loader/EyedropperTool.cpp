#include "loader/EyedropperTool.h"
#include "common/Logger.h"

#include <dwmapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#ifndef WM_POINTERWHEEL
#define WM_POINTERWHEEL 0x024E
#endif

namespace uclock::loader {

namespace {

constexpr wchar_t kOverlayWndClass[] = L"UClock_EyedropperCursorCatcher_v2";
constexpr wchar_t kPreviewWndClass[] = L"UClock_EyedropperPreview_v1";
constexpr int kCursorCatcherSize = 48;
constexpr UINT_PTR kCloseDelayTimerId = 1;
constexpr UINT kMsgEyedropperMove = WM_APP + 1;
constexpr UINT kMsgEyedropperWheel = WM_APP + 2;
constexpr UINT kMsgEyedropperLeftClick = WM_APP + 3;
constexpr UINT kMsgEyedropperCancel = WM_APP + 4;
constexpr UINT kMsgEyedropperTouchpadWheel = WM_APP + 5;

std::mutex g_eyeMutex;
std::atomic<bool> g_eyeActive{ false };
std::atomic<bool> g_eyeCancelRequested{ false };
std::atomic<HWND> g_eyeHookTargetHwnd{ nullptr };
std::atomic<bool> g_eyeHookFinished{ false };
std::atomic<int> g_eyeSwallowButtonUp{ 0 }; // 1=LBUTTONUP, 2=RBUTTONUP, 3=MBUTTONUP
HWND g_eyeOverlayHwnd = nullptr;
std::thread g_eyeThread;

LRESULT CALLBACK EyedropperLowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        HWND target = g_eyeHookTargetHwnd.load();
        if (target) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if (g_eyeHookFinished.load()) {
                // クリック確定直後の対応する BUTTONUP だけ 1 回飲み込んで裏アプリへの誤爆を防ぐ
                const int expectedUp = g_eyeSwallowButtonUp.load();
                if ((expectedUp == 1 && wParam == WM_LBUTTONUP) ||
                    (expectedUp == 2 && wParam == WM_RBUTTONUP) ||
                    (expectedUp == 3 && wParam == WM_MBUTTONUP)) {
                    g_eyeSwallowButtonUp.store(0);
                    PostMessageW(target, WM_CLOSE, 0, 0);
                    return 1;
                }
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }

            if (wParam == WM_MOUSEMOVE) {
                PostMessageW(
                    target,
                    kMsgEyedropperMove,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
            } else if (wParam == WM_MOUSEWHEEL) {
                const int delta = static_cast<short>(HIWORD(ms->mouseData));
                if (delta != 0) {
                    PostMessageW(target, kMsgEyedropperWheel, static_cast<WPARAM>(static_cast<intptr_t>(delta)), 0);
                }
                return 1;
            } else if (wParam == WM_LBUTTONDOWN) {
                g_eyeHookFinished.store(true);
                g_eyeSwallowButtonUp.store(1);
                PostMessageW(
                    target,
                    kMsgEyedropperLeftClick,
                    static_cast<WPARAM>(static_cast<intptr_t>(ms->pt.x)),
                    static_cast<LPARAM>(static_cast<intptr_t>(ms->pt.y)));
                return 1;
            } else if (wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
                g_eyeHookFinished.store(true);
                g_eyeSwallowButtonUp.store((wParam == WM_RBUTTONDOWN) ? 2 : 3);
                PostMessageW(target, kMsgEyedropperCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

LRESULT CALLBACK EyedropperLowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && kb->vkCode == VK_ESCAPE) {
            HWND target = g_eyeHookTargetHwnd.load();
            if (target && !g_eyeHookFinished.exchange(true)) {
                PostMessageW(target, kMsgEyedropperCancel, 0, 0);
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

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

bool CopyUnicodeToClipboard(const std::wstring& text) {
    if (!OpenClipboard(nullptr)) {
        return false;
    }
    EmptyClipboard();
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem) {
        CloseClipboard();
        return false;
    }
    void* dst = GlobalLock(hMem);
    if (dst) {
        std::memcpy(dst, text.c_str(), bytes);
        GlobalUnlock(hMem);
    }
    SetClipboardData(CF_UNICODETEXT, hMem);
    CloseClipboard();
    return true;
}

std::wstring FormatHexColor(uint32_t rgb24) {
    wchar_t buf[16]{};
    swprintf_s(
        buf,
        L"#%02X%02X%02X",
        static_cast<unsigned>((rgb24 >> 16) & 0xFF),
        static_cast<unsigned>((rgb24 >> 8) & 0xFF),
        static_cast<unsigned>(rgb24 & 0xFF));
    return buf;
}

struct EyedropperSession {
    HINSTANCE hInstance = nullptr;
    EyedropperStartParams params;
    EyedropperTool::SlotChangedCallback onSlotChanged;
    int wheelDeltaAccum = 0;
    ULONGLONG lastDirectWheelTick = 0;

    int vx = 0;
    int vy = 0;
    int vw = 0;
    int vh = 0;
    HDC snapDc = nullptr;
    HBITMAP snapBmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    const uint32_t* pixels = nullptr;

    HWND overlayHwnd = nullptr;
    HWND previewHwnd = nullptr;
    HFONT previewFont = nullptr;
    UINT previewDpi = 96;

    bool cursorInClockRect = false;
    bool previewHasColor = true;
    uint32_t currentRgb = 0;
    std::wstring currentHex = L"#000000";
    std::wstring previewLabel = L"#000000";

    EyedropperOutcome outcome = EyedropperOutcome::Cancelled;
    bool finished = false;

    ~EyedropperSession() {
        if (previewFont) DeleteObject(previewFont);
        if (snapDc && oldBmp) SelectObject(snapDc, oldBmp);
        if (snapBmp) DeleteObject(snapBmp);
        if (snapDc) DeleteDC(snapDc);
    }

    int CurrentSlot() const {
        return std::clamp(params.slotIndex, 0, kEyedropperPaletteCount - 1);
    }

    bool CurrentSlotHasColor() const {
        const size_t idx = static_cast<size_t>(CurrentSlot());
        return params.paletteHasColor[idx] && !params.paletteHex[idx].empty();
    }

    uint32_t CurrentSlotRgb() const {
        return params.paletteRgb[static_cast<size_t>(CurrentSlot())];
    }

    const std::wstring& CurrentSlotHex() const {
        return params.paletteHex[static_cast<size_t>(CurrentSlot())];
    }

    bool IsPointInClockException(POINT pt) const {
        if (!params.hasClockRect) return false;
        return PtInRect(&params.clockRect, pt) != FALSE;
    }

    bool CaptureDesktopSnapshot() {
        vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw <= 0 || vh <= 0) {
            return false;
        }

        HDC screenDc = GetDC(nullptr);
        if (!screenDc) {
            return false;
        }

        snapDc = CreateCompatibleDC(screenDc);
        if (!snapDc) {
            ReleaseDC(nullptr, screenDc);
            return false;
        }

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = vw;
        bmi.bmiHeader.biHeight = -vh;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* rawBits = nullptr;
        snapBmp = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
        if (!snapBmp || !rawBits) {
            ReleaseDC(nullptr, screenDc);
            return false;
        }

        oldBmp = SelectObject(snapDc, snapBmp);
        BitBlt(snapDc, 0, 0, vw, vh, screenDc, vx, vy, SRCCOPY | CAPTUREBLT);
        ReleaseDC(nullptr, screenDc);

        pixels = static_cast<const uint32_t*>(rawBits);
        return true;
    }

    uint32_t SamplePixelAtScreen(int sx, int sy) const {
        if (pixels && vw > 0 && vh > 0) {
            const int x = std::clamp(sx - vx, 0, vw - 1);
            const int y = std::clamp(sy - vy, 0, vh - 1);
            return pixels[static_cast<size_t>(y) * static_cast<size_t>(vw) + static_cast<size_t>(x)] & 0x00FFFFFFu;
        }
        HDC dc = GetDC(nullptr);
        if (!dc) return 0;
        const COLORREF cr = GetPixel(dc, sx, sy);
        ReleaseDC(nullptr, dc);
        return (static_cast<uint32_t>(GetRValue(cr)) << 16) |
               (static_cast<uint32_t>(GetGValue(cr)) << 8) |
               static_cast<uint32_t>(GetBValue(cr));
    }

    void EnsurePreviewFont(UINT dpi) {
        if (dpi == 0) dpi = 96;
        if (previewFont && previewDpi == dpi) return;
        if (previewFont) {
            DeleteObject(previewFont);
            previewFont = nullptr;
        }
        previewDpi = dpi;
        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -MulDiv(9, static_cast<int>(dpi), 72);
            ncm.lfMessageFont.lfWeight = FW_SEMIBOLD;
            previewFont = CreateFontIndirectW(&ncm.lfMessageFont);
        } else {
            previewFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        }
    }

    void UpdateCursorShape() const {
        if (cursorInClockRect) {
            SetCursor(LoadCursorW(nullptr, CurrentSlotHasColor() ? IDC_HAND : IDC_ARROW));
        } else {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        }
    }

    void UpdatePreviewAtPoint(POINT pt) {
        cursorInClockRect = IsPointInClockException(pt);

        // 48x48px の極小カーソル追従窓をカーソル中心へ移動（全画面判定を完全に回避しつつ十字/指カーソルを維持）
        if (overlayHwnd && IsWindow(overlayHwnd) && !finished) {
            SetWindowPos(
                overlayHwnd,
                HWND_TOPMOST,
                pt.x - kCursorCatcherSize / 2,
                pt.y - kCursorCatcherSize / 2,
                kCursorCatcherSize,
                kCursorCatcherSize,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        UpdateCursorShape();

        const int slotNo = CurrentSlot() + 1;
        if (cursorInClockRect) {
            if (CurrentSlotHasColor()) {
                previewHasColor = true;
                currentRgb = CurrentSlotRgb();
                currentHex = CurrentSlotHex();
                previewLabel = L"パレット" + std::to_wstring(slotNo) + L": " + currentHex + L" (クリックでコピー)";
            } else {
                previewHasColor = false;
                currentRgb = 0;
                currentHex.clear();
                previewLabel = L"パレット" + std::to_wstring(slotNo) + L" (空) — 画面の色をクリック";
            }
        } else {
            previewHasColor = true;
            currentRgb = SamplePixelAtScreen(pt.x, pt.y);
            currentHex = FormatHexColor(currentRgb);
            previewLabel = currentHex + L" → パレット" + std::to_wstring(slotNo);
        }

        if (!previewHwnd || !IsWindow(previewHwnd)) return;

        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);

        UINT dpi = GetDpiForWindow(previewHwnd);
        if (dpi == 0) dpi = 96;
        EnsurePreviewFont(dpi);

        const int pad = MulDiv(8, static_cast<int>(dpi), 96);
        const int h = MulDiv(34, static_cast<int>(dpi), 96);
        const int swW = previewHasColor ? (h - pad * 2 + MulDiv(6, static_cast<int>(dpi), 96)) : 0;

        int textW = MulDiv(72, static_cast<int>(dpi), 96);
        HDC hdc = GetDC(previewHwnd);
        if (hdc) {
            HGDIOBJ oldF = SelectObject(hdc, previewFont);
            RECT trc{ 0, 0, 0, 0 };
            DrawTextW(hdc, previewLabel.c_str(), static_cast<int>(previewLabel.size()), &trc,
                DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
            textW = trc.right - trc.left;
            SelectObject(hdc, oldF);
            ReleaseDC(previewHwnd, hdc);
        }

        const int w = pad * 2 + swW + textW + MulDiv(4, static_cast<int>(dpi), 96);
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

        SetWindowPos(
            previewHwnd,
            HWND_TOPMOST,
            px, py, w, h,
            SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(previewHwnd, nullptr, FALSE);
        UpdateWindow(previewHwnd);
    }

    void UpdatePreviewAtCursor() {
        POINT pt{};
        if (GetCursorPos(&pt)) {
            UpdatePreviewAtPoint(pt);
        }
    }
};

LRESULT CALLBACK PreviewWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<EyedropperSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<EyedropperSession*>(cs->lpCreateParams);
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
            const int w = rc.right - rc.left;
            const int h = rc.bottom - rc.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(hdc);
                HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
                HDC drawDc = (memDc && memBmp) ? memDc : hdc;
                HGDIOBJ oldBmp = (memDc && memBmp) ? SelectObject(memDc, memBmp) : nullptr;

                const bool isLight = IsSystemLightTheme();
                const COLORREF bgCol = isLight ? RGB(249, 249, 249) : RGB(38, 38, 38);
                const COLORREF borderCol = isLight ? RGB(200, 200, 200) : RGB(84, 84, 84);
                const COLORREF textCol = isLight ? RGB(26, 26, 26) : RGB(245, 245, 245);

                HBRUSH bgBr = CreateSolidBrush(bgCol);
                FillRect(drawDc, &rc, bgBr);
                DeleteObject(bgBr);

                HBRUSH bdBr = CreateSolidBrush(borderCol);
                FrameRect(drawDc, &rc, bdBr);
                DeleteObject(bdBr);

                const int dpi = static_cast<int>(sess->previewDpi ? sess->previewDpi : 96);
                const int pad = MulDiv(8, dpi, 96);
                int textLeft = pad;

                if (sess->previewHasColor) {
                    const int swSz = h - pad * 2;
                    RECT swRc{ pad, pad, pad + swSz, pad + swSz };
                    const COLORREF pickedCr = RGB(
                        (sess->currentRgb >> 16) & 0xFF,
                        (sess->currentRgb >> 8) & 0xFF,
                        sess->currentRgb & 0xFF);
                    HBRUSH swBr = CreateSolidBrush(pickedCr);
                    FillRect(drawDc, &swRc, swBr);
                    DeleteObject(swBr);
                    HBRUSH swBd = CreateSolidBrush(isLight ? RGB(110, 110, 110) : RGB(220, 220, 220));
                    FrameRect(drawDc, &swRc, swBd);
                    DeleteObject(swBd);
                    textLeft = swRc.right + MulDiv(6, dpi, 96);
                }

                RECT txRc{ textLeft, 0, w - pad, h };
                HGDIOBJ oldF = SelectObject(drawDc, sess->previewFont);
                SetTextColor(drawDc, textCol);
                SetBkMode(drawDc, TRANSPARENT);
                DrawTextW(
                    drawDc,
                    sess->previewLabel.c_str(),
                    static_cast<int>(sess->previewLabel.size()),
                    &txRc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                SelectObject(drawDc, oldF);

                if (memDc && memBmp) {
                    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void HandleEyedropperWheel(HWND hwnd, EyedropperSession* sess, int delta) {
    if (!sess || sess->finished || delta == 0) {
        return;
    }

    // スポイトに入った方向を進行方向とする（メニュー等から起動した場合は下スクロールを進行方向）
    const int forwardDir = (sess->params.wheelEnterDir != 0) ? sess->params.wheelEnterDir : -1;
    const int dir = (delta > 0) ? 1 : -1;
    const bool sameDir = (dir == forwardDir);
    const int signedDelta = sameDir ? std::abs(delta) : -std::abs(delta);
    // 高精度タッチパッドでスクロール方向を反転させた場合は前の累積をリセットする
    if ((sess->wheelDeltaAccum > 0 && signedDelta < 0) ||
        (sess->wheelDeltaAccum < 0 && signedDelta > 0)) {
        sess->wheelDeltaAccum = 0;
    }
    sess->wheelDeltaAccum += signedDelta;

    int slot = sess->CurrentSlot();
    bool slotChanged = false;
    bool shouldCancel = false;

    while (sess->wheelDeltaAccum >= 120) {
        sess->wheelDeltaAccum -= 120;
        if (slot + 1 < kEyedropperPaletteCount) {
            ++slot;
            slotChanged = true;
        } else if (sess->params.loopPalette) {
            slot = 0;
            slotChanged = true;
        }
    }
    while (sess->wheelDeltaAccum <= -120) {
        sess->wheelDeltaAccum += 120;
        if (slot > 0) {
            --slot;
            slotChanged = true;
        } else {
            // パレット1からさらに逆スクロールされたらキャンセルして通常時計へ戻る
            shouldCancel = true;
            sess->wheelDeltaAccum = 0;
            break;
        }
    }

    if (shouldCancel) {
        g_eyeHookFinished.store(true);
        sess->outcome = EyedropperOutcome::Cancelled;
        sess->finished = true;
        DestroyWindow(hwnd);
        return;
    }

    if (slotChanged) {
        sess->params.slotIndex = slot;
        if (sess->onSlotChanged) {
            sess->onSlotChanged(slot);
        }
        sess->UpdatePreviewAtCursor();
    }
}

LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<EyedropperSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<EyedropperSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        return 0;
    }
    case WM_MOUSEACTIVATE:
        // アクティブ化を完全に抑止し、Windows 11 の全画面「応答不可 (🔔Z)」自動発動を防ぐ
        return MA_NOACTIVATE;

    case WM_SETCURSOR:
        if (sess) {
            sess->UpdateCursorShape();
        } else {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        }
        return TRUE;

    case WM_MOUSEMOVE:
        if (sess && !sess->finished) {
            sess->UpdatePreviewAtCursor();
        }
        return 0;

    case kMsgEyedropperMove:
        if (sess && !sess->finished) {
            POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            sess->UpdatePreviewAtPoint(pt);
        }
        return 0;

    case kMsgEyedropperWheel:
        if (sess) sess->lastDirectWheelTick = GetTickCount64();
        HandleEyedropperWheel(hwnd, sess, static_cast<int>(static_cast<intptr_t>(wParam)));
        return 0;

    case WM_MOUSEWHEEL:
    case WM_POINTERWHEEL:
        if (sess) sess->lastDirectWheelTick = GetTickCount64();
        HandleEyedropperWheel(hwnd, sess, GET_WHEEL_DELTA_WPARAM(wParam));
        return 0;

    case kMsgEyedropperTouchpadWheel:
        if (sess && !sess->finished) {
            const ULONGLONG nowTick = GetTickCount64();
            if (sess->lastDirectWheelTick == 0 || (nowTick - sess->lastDirectWheelTick) >= 100) {
                HandleEyedropperWheel(hwnd, sess, static_cast<int>(static_cast<intptr_t>(wParam)));
            }
        }
        return 0;

    case kMsgEyedropperLeftClick:
        if (sess && !sess->finished) {
            POINT pt{
                static_cast<LONG>(static_cast<intptr_t>(wParam)),
                static_cast<LONG>(static_cast<intptr_t>(lParam))
            };
            if (sess->IsPointInClockException(pt)) {
                // 時計領域をクリック -> 選択中パレットに既存色があればそのままコピー（空なら中止）
                if (sess->CurrentSlotHasColor()) {
                    sess->currentRgb = sess->CurrentSlotRgb();
                    sess->currentHex = sess->CurrentSlotHex();
                    sess->outcome = EyedropperOutcome::CopiedExistingSlot;
                } else {
                    sess->outcome = EyedropperOutcome::Cancelled;
                }
            } else {
                // 時計以外をクリック -> 新規ピクセル色を取得して選択パレットへ上書き
                sess->currentRgb = sess->SamplePixelAtScreen(pt.x, pt.y);
                sess->currentHex = FormatHexColor(sess->currentRgb);
                sess->outcome = EyedropperOutcome::PickedNewColor;
            }
            sess->finished = true;
            // 見た目は即座に消し、直後の LBUTTONUP を飲み込んでから安全に終了（最大 180ms 保険）
            ShowWindow(hwnd, SW_HIDE);
            if (sess->previewHwnd && IsWindow(sess->previewHwnd)) {
                ShowWindow(sess->previewHwnd, SW_HIDE);
            }
            SetTimer(hwnd, kCloseDelayTimerId, 180, nullptr);
        }
        return 0;

    case kMsgEyedropperCancel:
        if (sess && !sess->finished) {
            sess->outcome = EyedropperOutcome::Cancelled;
            sess->finished = true;
            ShowWindow(hwnd, SW_HIDE);
            if (sess->previewHwnd && IsWindow(sess->previewHwnd)) {
                ShowWindow(sess->previewHwnd, SW_HIDE);
            }
            if (g_eyeSwallowButtonUp.load() != 0) {
                SetTimer(hwnd, kCloseDelayTimerId, 180, nullptr);
            } else {
                DestroyWindow(hwnd);
            }
        }
        return 0;

    case WM_TIMER:
        if (wParam == kCloseDelayTimerId) {
            KillTimer(hwnd, kCloseDelayTimerId);
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN:
        // 通常は低レベルマウスフック側で処理済み（念のため消費）
        return 0;

    case WM_CLOSE:
        KillTimer(hwnd, kCloseDelayTimerId);
        if (sess) {
            sess->finished = true;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (sess && sess->previewHwnd && IsWindow(sess->previewHwnd)) {
            DestroyWindow(sess->previewHwnd);
            sess->previewHwnd = nullptr;
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunEyedropperThread(
    HINSTANCE hInstance,
    EyedropperStartParams params,
    EyedropperTool::SlotChangedCallback onSlotChanged,
    EyedropperTool::ResultCallback onFinished) {
    WNDCLASSEXW ovWc{};
    ovWc.cbSize = sizeof(ovWc);
    ovWc.lpfnWndProc = OverlayWndProc;
    ovWc.hInstance = hInstance;
    ovWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    ovWc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    ovWc.lpszClassName = kOverlayWndClass;
    RegisterClassExW(&ovWc);

    WNDCLASSEXW prWc{};
    prWc.cbSize = sizeof(prWc);
    prWc.lpfnWndProc = PreviewWndProc;
    prWc.hInstance = hInstance;
    prWc.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    prWc.lpszClassName = kPreviewWndClass;
    RegisterClassExW(&prWc);

    EyedropperSession sess;
    sess.hInstance = hInstance;
    sess.params = std::move(params);
    sess.onSlotChanged = std::move(onSlotChanged);
    sess.CaptureDesktopSnapshot();

    POINT initPt{};
    GetCursorPos(&initPt);

    // 全画面オーバーレイを作らず、カーソル直下にだけ追従する 48x48px の極小透明ウィンドウを使うことで
    // Windows 11 のフルスクリーン自動「応答不可 (🔔Z)」発動を構造上 100% 回避する
    HWND overlay = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE,
        kOverlayWndClass,
        L"",
        WS_POPUP,
        initPt.x - kCursorCatcherSize / 2,
        initPt.y - kCursorCatcherSize / 2,
        kCursorCatcherSize,
        kCursorCatcherSize,
        nullptr,
        nullptr,
        hInstance,
        &sess);

    if (overlay) {
        sess.overlayHwnd = overlay;
        SetLayeredWindowAttributes(overlay, 0, 1, LWA_ALPHA);

        sess.previewHwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
            kPreviewWndClass,
            L"",
            WS_POPUP,
            0, 0, 110, 34,
            nullptr,
            nullptr,
            hInstance,
            &sess);

        {
            std::lock_guard<std::mutex> lock(g_eyeMutex);
            g_eyeOverlayHwnd = overlay;
        }
        if (g_eyeCancelRequested.load()) {
            // 起動直後にキャンセルが要求された場合はフックやメッセージループに入らず破棄する
            DestroyWindow(overlay);
        } else {
            g_eyeHookFinished.store(false);
            g_eyeSwallowButtonUp.store(0);
            g_eyeHookTargetHwnd.store(overlay);

            HHOOK mouseHook = SetWindowsHookExW(WH_MOUSE_LL, EyedropperLowLevelMouseProc, hInstance, 0);
            HHOOK keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, EyedropperLowLevelKeyboardProc, hInstance, 0);

            ShowWindow(overlay, SW_SHOWNOACTIVATE);
            sess.UpdatePreviewAtPoint(initPt);

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            g_eyeHookTargetHwnd.store(nullptr);
            g_eyeHookFinished.store(false);
            g_eyeSwallowButtonUp.store(0);
            if (keyHook) UnhookWindowsHookEx(keyHook);
            if (mouseHook) UnhookWindowsHookEx(mouseHook);
        }

        {
            std::lock_guard<std::mutex> lock(g_eyeMutex);
            if (g_eyeOverlayHwnd == overlay) {
                g_eyeOverlayHwnd = nullptr;
            }
        }
    }

    if (sess.outcome == EyedropperOutcome::CopiedExistingSlot) {
        CopyUnicodeToClipboard(sess.currentHex);
        Logger::Info(L"パレットからカラーコードをコピーしました: " + sess.currentHex);
    } else if (sess.outcome == EyedropperOutcome::PickedNewColor) {
        if (sess.params.autoCopyOnPick) {
            CopyUnicodeToClipboard(sess.currentHex);
        }
        Logger::Info(L"画面スポイトで色を取得しパレットへ格納しました: " + sess.currentHex);
    }

    g_eyeActive.store(false);
    if (onFinished) {
        onFinished(
            sess.outcome,
            sess.params.slotIndex,
            (sess.outcome != EyedropperOutcome::Cancelled) ? sess.currentRgb : 0,
            (sess.outcome != EyedropperOutcome::Cancelled) ? sess.currentHex : L"");
    }
}

} // namespace

bool EyedropperTool::StartAsync(
    HINSTANCE hInstance,
    const EyedropperStartParams& params,
    SlotChangedCallback onSlotChanged,
    ResultCallback onFinished) {
    bool expected = false;
    if (!g_eyeActive.compare_exchange_strong(expected, true)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_eyeMutex);
    if (g_eyeThread.joinable()) {
        g_eyeThread.join();
    }
    g_eyeCancelRequested.store(false);
    g_eyeThread = std::thread(
        RunEyedropperThread,
        hInstance,
        params,
        std::move(onSlotChanged),
        std::move(onFinished));
    return true;
}

void EyedropperTool::CancelIfActive() {
    g_eyeCancelRequested.store(true);
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_eyeMutex);
        target = g_eyeOverlayHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_eyeMutex);
        if (g_eyeThread.joinable()) {
            th = std::move(g_eyeThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
    g_eyeActive.store(false);
}

void EyedropperTool::PostTouchpadWheel(int delta) {
    if (delta == 0 || !g_eyeActive.load() || g_eyeHookFinished.load()) {
        return;
    }
    HWND target = g_eyeHookTargetHwnd.load();
    if (target && IsWindow(target)) {
        PostMessageW(
            target,
            kMsgEyedropperTouchpadWheel,
            static_cast<WPARAM>(static_cast<intptr_t>(delta)),
            0);
    }
}

} // namespace uclock::loader
