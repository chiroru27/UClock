#include "loader/ChargeCalibratorDialog.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace uclock::loader {

namespace {

constexpr wchar_t kCalibratorWndClass[] = L"UClock_ChargeCalibratorDialog_v1";

constexpr int kIdCalPreviewBox = 3701;
constexpr int kIdCalResetBtn = 3702;
constexpr int kIdCalOkBtn = 3703;
constexpr int kIdCalCancelBtn = 3704;

HWND CreateChild(
    HWND parent,
    HINSTANCE hInst,
    const wchar_t* cls,
    const wchar_t* text,
    DWORD style,
    DWORD exStyle,
    int x,
    int y,
    int w,
    int h,
    int id,
    HFONT font) {
    HWND ctrl = CreateWindowExW(
        exStyle,
        cls,
        text,
        WS_CHILD | WS_VISIBLE | style,
        x, y, w, h,
        parent,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        hInst,
        nullptr);
    if (ctrl && font) {
        SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    }
    return ctrl;
}

// ==============================================================================
// スクロール量（チャージしきい値）を実際に回して直感計測するミニダイアログ
// ==============================================================================
struct CalibratorState {
    HINSTANCE hInstance = nullptr;
    UINT dpi = 96;
    HFONT uiFont = nullptr;
    HFONT helpFont = nullptr;
    HFONT boldFont = nullptr;
    bool ownsFonts = false;
    HBRUSH previewBgBrush = nullptr;
    COLORREF accentColor = RGB(0, 145, 234);
    int signedDelta = 0; // -2400..+2400（中央0原点：上回転で+右、下回転で-左）
    bool accepted = false;
    bool finished = false;

    int Scale(int px) const {
        return MulDiv(px, static_cast<int>(dpi) * 115, 96 * 100);
    }

    ~CalibratorState() {
        if (ownsFonts) {
            if (uiFont) DeleteObject(uiFont);
            if (helpFont) DeleteObject(helpFont);
            if (boldFont) DeleteObject(boldFont);
        }
        if (previewBgBrush) DeleteObject(previewBgBrush);
    }
};

void UpdateCalibratorOkButton(HWND hwnd, const CalibratorState& st) {
    HWND okBtn = GetDlgItem(hwnd, kIdCalOkBtn);
    if (okBtn) {
        EnableWindow(okBtn, std::abs(st.signedDelta) >= 60 ? TRUE : FALSE);
    }
}

LRESULT CALLBACK CalibratorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<CalibratorState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<CalibratorState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

        st->dpi = GetDpiForWindow(hwnd);
        if (st->dpi == 0) st->dpi = 96;
        auto S = [&](int px) { return st->Scale(px); };

        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -MulDiv(21, static_cast<int>(st->dpi), 144);
            st->uiFont = CreateFontIndirectW(&ncm.lfMessageFont);
            LOGFONTW helpLf = ncm.lfMessageFont;
            helpLf.lfHeight = -MulDiv(9, static_cast<int>(st->dpi), 72);
            st->helpFont = CreateFontIndirectW(&helpLf);
            LOGFONTW boldLf = ncm.lfMessageFont;
            boldLf.lfHeight = -MulDiv(25, static_cast<int>(st->dpi), 144);
            boldLf.lfWeight = FW_SEMIBOLD;
            st->boldFont = CreateFontIndirectW(&boldLf);
            st->ownsFonts = true;
        } else {
            st->uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            st->helpFont = st->uiFont;
            st->boldFont = st->uiFont;
        }
        st->previewBgBrush = CreateSolidBrush(RGB(32, 32, 32));

        const int margin = S(14);
        const int contentW = S(372);
        int y = S(12);

        CreateChild(
            hwnd, st->hInstance, L"STATIC",
            L"このウィンドウ上でホイールまたはタッチパッドを上下どちらかに回して、\r\nちょうど良いチャージ量を決めてください（中央 0 から左右へ伸びます）。",
            SS_LEFT, 0, margin, y, contentW, S(34), 0, st->uiFont);
        y += S(40);

        CreateChild(
            hwnd, st->hInstance, L"STATIC", L"",
            SS_OWNERDRAW, WS_EX_STATICEDGE,
            margin, y, contentW, S(104), kIdCalPreviewBox, st->uiFont);
        y += S(116);

        const int btnH = S(30);
        const int btnW = S(106);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"リセット (0)",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            margin, y, S(96), btnH, kIdCalResetBtn, st->uiFont);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"この量に決定",
            BS_DEFPUSHBUTTON | WS_TABSTOP, 0,
            margin + contentW - btnW * 2 - S(8), y, btnW, btnH, kIdCalOkBtn, st->uiFont);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"キャンセル",
            BS_PUSHBUTTON | WS_TABSTOP, 0,
            margin + contentW - btnW, y, btnW, btnH, kIdCalCancelBtn, st->uiFont);

        UpdateCalibratorOkButton(hwnd, *st);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (st) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (delta != 0) {
                st->signedDelta = std::clamp(st->signedDelta + delta, -2400, 2400);
                UpdateCalibratorOkButton(hwnd, *st);
                HWND preview = GetDlgItem(hwnd, kIdCalPreviewBox);
                if (preview) {
                    InvalidateRect(preview, nullptr, FALSE);
                }
            }
        }
        return 0;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (st && dis && dis->CtlID == kIdCalPreviewBox) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, st->previewBgBrush);

                    const int absDelta = std::abs(st->signedDelta);
                    const double ratio = std::clamp(static_cast<double>(absDelta) / 2400.0, 0.0, 1.0);
                    const int leftBoxW = st->Scale(92);

                    const int minFontPx = st->Scale(16);
                    const int maxFontPx = st->Scale(48);
                    const int iconPx = minFontPx + static_cast<int>(std::round((maxFontPx - minFontPx) * ratio));
                    HFONT iconFont = CreateFontW(
                        -iconPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe Fluent Icons");
                    HGDIOBJ oldF = SelectObject(memDc, iconFont ? iconFont : st->boldFont);
                    SetBkMode(memDc, TRANSPARENT);
                    SetTextColor(memDc, (absDelta >= 60) ? st->accentColor : RGB(150, 150, 150));
                    RECT iconRc{ st->Scale(8), 0, leftBoxW, h };
                    const wchar_t* glyph = L"\uE945"; // LightningBolt（ショートカットアイコンと統一）
                    DrawTextW(memDc, glyph, -1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldF);
                    if (iconFont) DeleteObject(iconFont);

                    const int rightX = leftBoxW + st->Scale(8);
                    const int rightW = w - rightX - st->Scale(14);

                    wchar_t numBuf[96]{};
                    const double notches = static_cast<double>(absDelta) / 120.0;
                    const wchar_t* dirMark = (st->signedDelta > 0) ? L" \u2191" : ((st->signedDelta < 0) ? L" \u2193" : L"");
                    swprintf_s(numBuf, L"チャージ量: %d  (約 %.1f ノッチ%s)", absDelta, notches, dirMark);
                    HGDIOBJ oldB = SelectObject(memDc, st->boldFont);
                    SetTextColor(memDc, RGB(245, 245, 245));
                    RECT numRc{ rightX, st->Scale(16), rightX + rightW, st->Scale(44) };
                    DrawTextW(memDc, numBuf, -1, &numRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldB);

                    const int barTop = st->Scale(50);
                    const int barBottom = st->Scale(66);
                    RECT barBg{ rightX, barTop, rightX + rightW, barBottom };
                    HBRUSH trackBr = CreateSolidBrush(RGB(68, 68, 68));
                    FillRect(memDc, &barBg, trackBr);
                    DeleteObject(trackBr);

                    const int centerX = rightX + rightW / 2;
                    const int halfW = rightW / 2;
                    const int fillSpan = static_cast<int>(std::round(halfW * ratio));
                    if (fillSpan > 0) {
                        RECT barFill = (st->signedDelta > 0)
                            ? RECT{ centerX, barTop, centerX + fillSpan, barBottom }
                            : RECT{ centerX - fillSpan, barTop, centerX, barBottom };
                        HBRUSH fillBr = CreateSolidBrush((absDelta >= 60) ? st->accentColor : RGB(180, 90, 90));
                        FillRect(memDc, &barFill, fillBr);
                        DeleteObject(fillBr);
                    }

                    RECT zeroTick{ centerX - 1, barTop - st->Scale(2), centerX + 1, barBottom + st->Scale(2) };
                    HBRUSH tickBr = CreateSolidBrush(RGB(220, 220, 220));
                    FillRect(memDc, &zeroTick, tickBr);
                    DeleteObject(tickBr);

                    HGDIOBJ oldH = SelectObject(memDc, st->helpFont);
                    SetTextColor(memDc, RGB(185, 185, 185));
                    RECT noteRc{ rightX, st->Scale(72), rightX + rightW, st->Scale(94) };
                    const wchar_t* note = (absDelta < 60)
                        ? L"※ 上下どちらかに 60 以上回すと決定できます。"
                        : L"※ 推奨目安: 360〜600（3〜5ノッチ相当）";
                    DrawTextW(memDc, note, -1, &noteRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldH);

                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }
        break;
    }

    case WM_COMMAND: {
        if (!st) break;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code == BN_CLICKED) {
            if (id == kIdCalResetBtn) {
                st->signedDelta = 0;
                UpdateCalibratorOkButton(hwnd, *st);
                InvalidateRect(GetDlgItem(hwnd, kIdCalPreviewBox), nullptr, FALSE);
                return 0;
            }
            if (id == kIdCalOkBtn) {
                const int absDelta = std::abs(st->signedDelta);
                if (absDelta >= 60) {
                    st->signedDelta = std::clamp(absDelta, 60, 2400);
                    st->accepted = true;
                    st->finished = true;
                    DestroyWindow(hwnd);
                }
                return 0;
            }
            if (id == kIdCalCancelBtn || id == IDCANCEL) {
                st->accepted = false;
                st->finished = true;
                DestroyWindow(hwnd);
                return 0;
            }
        }
        break;
    }

    case WM_CLOSE:
        if (st) {
            st->accepted = false;
            st->finished = true;
        }
        DestroyWindow(hwnd);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool ShowChargeCalibratorDialog(
    HWND parentHwnd,
    HINSTANCE hInstance,
    COLORREF accentColor,
    int& outDelta) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = CalibratorWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kCalibratorWndClass;
    RegisterClassExW(&wc);

    CalibratorState st;
    st.hInstance = hInstance;
    st.accentColor = accentColor;
    st.signedDelta = 0;

    const UINT dpi = GetDpiForWindow(parentHwnd);
    const UINT effDpi = (dpi > 0) ? dpi : 96;
    RECT rc{
        0,
        0,
        MulDiv(400, static_cast<int>(effDpi) * 115, 96 * 100),
        MulDiv(208, static_cast<int>(effDpi) * 115, 96 * 100)
    };
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, effDpi);

    const int winW = rc.right - rc.left;
    const int winH = rc.bottom - rc.top;
    RECT parentRc{};
    GetWindowRect(parentHwnd, &parentRc);
    const int posX = parentRc.left + ((parentRc.right - parentRc.left) - winW) / 2;
    const int posY = parentRc.top + ((parentRc.bottom - parentRc.top) - winH) / 2;

    HWND dlg = CreateWindowExW(
        exStyle,
        kCalibratorWndClass,
        L"チャージ量のスクロール計測",
        style,
        posX, posY, winW, winH,
        parentHwnd,
        nullptr,
        hInstance,
        &st);
    if (!dlg) {
        return false;
    }

    EnableWindow(parentHwnd, FALSE);
    ShowWindow(dlg, SW_SHOWNORMAL);
    UpdateWindow(dlg);
    SetForegroundWindow(dlg);

    MSG msg{};
    BOOL gm = 0;
    while (!st.finished && (gm = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        if (msg.message == WM_MOUSEWHEEL) {
            SendMessageW(dlg, WM_MOUSEWHEEL, msg.wParam, msg.lParam);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (gm == 0) {
        // 終了要求 (WM_QUIT) を親ウィンドウのメッセージループへ引き継ぐ
        PostQuitMessage(static_cast<int>(msg.wParam));
    }

    if (IsWindow(dlg)) {
        DestroyWindow(dlg);
    }
    if (IsWindow(parentHwnd)) {
        EnableWindow(parentHwnd, TRUE);
        SetForegroundWindow(parentHwnd);
    }

    if (st.accepted) {
        outDelta = std::clamp(std::abs(st.signedDelta), 60, 2400);
        return true;
    }
    return false;
}

} // namespace uclock::loader
