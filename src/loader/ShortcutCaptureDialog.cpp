#include "loader/ShortcutCaptureDialog.h"
#include "loader/ShortcutExecutor.h"

#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace uclock::loader {

namespace {

constexpr wchar_t kShortcutDialogWndClass[] = L"UClock_ShortcutCaptureDialog_v1";

constexpr int kIdPreviewCard = 3801;
constexpr int kIdResetLink = 3802;
constexpr int kIdClearLink = 3803;
constexpr int kIdStatusBanner = 3804;
constexpr int kIdSaveBtn = 3805;
constexpr int kIdCancelBtn = 3806;

constexpr wchar_t kDefaultShortcut[] = L"Win+Tab";

void AddRoundedRectPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float maxR = std::min(w, h) * 0.5f;
    const float rr = std::clamp(r, 0.0f, maxR);
    if (rr <= 0.01f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    const float d = rr * 2.0f;
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

Gdiplus::Color ToGdipColor(COLORREF c, BYTE alpha = 255) {
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

COLORREF BlendColor(COLORREF a, COLORREF b, double t) {
    const double u = std::clamp(t, 0.0, 1.0);
    const BYTE r = static_cast<BYTE>(std::lround(GetRValue(a) * (1.0 - u) + GetRValue(b) * u));
    const BYTE g = static_cast<BYTE>(std::lround(GetGValue(a) * (1.0 - u) + GetGValue(b) * u));
    const BYTE bl = static_cast<BYTE>(std::lround(GetBValue(a) * (1.0 - u) + GetBValue(b) * u));
    return RGB(r, g, bl);
}

// Windows の 4 マスロゴをベクター描画する
void DrawWindowsLogoGlyph(Gdiplus::Graphics& g, float cx, float cy, float size, COLORREF color) {
    const float gap = std::max(1.2f, size * 0.11f);
    const float cell = (size - gap) * 0.5f;
    const float x0 = cx - size * 0.5f;
    const float y0 = cy - size * 0.5f;
    Gdiplus::SolidBrush br(ToGdipColor(color));
    g.FillRectangle(&br, x0, y0, cell, cell);
    g.FillRectangle(&br, x0 + cell + gap, y0, cell, cell);
    g.FillRectangle(&br, x0, y0 + cell + gap, cell, cell);
    g.FillRectangle(&br, x0 + cell + gap, y0 + cell + gap, cell, cell);
}

// Shift の上向きアウトライン矢印をベクター描画する（PowerToys 風）
void DrawShiftArrowGlyph(Gdiplus::Graphics& g, float cx, float cy, float size, COLORREF color) {
    const float halfW = size * 0.48f;
    const float stemW = size * 0.22f;
    const float topY = cy - size * 0.48f;
    const float midY = cy + size * 0.02f;
    const float botY = cy + size * 0.44f;

    Gdiplus::PointF pts[7] = {
        { cx, topY },
        { cx + halfW, midY },
        { cx + stemW, midY },
        { cx + stemW, botY },
        { cx - stemW, botY },
        { cx - stemW, midY },
        { cx - halfW, midY },
    };
    Gdiplus::Pen pen(ToGdipColor(color), std::max(1.5f, size * 0.11f));
    pen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawPolygon(&pen, pts, 7);
}

// 表示用短縮ラベル（長すぎる名前をキートップに見やすく整える）
std::wstring DisplayLabelForToken(const std::wstring& token) {
    if (token == L"PrintScreen") return L"PrtSc";
    if (token == L"Backspace")   return L"Bksp";
    if (token == L"PageUp")      return L"PgUp";
    if (token == L"PageDown")    return L"PgDn";
    if (token == L"Delete")      return L"Del";
    if (token == L"Insert")      return L"Ins";
    if (token == L"VolumeUp")    return L"Vol+";
    if (token == L"VolumeDown")  return L"Vol-";
    if (token == L"VolumeMute")  return L"Mute";
    if (token == L"MediaPlayPause") return L"Play";
    if (token == L"MediaNext")   return L"Next";
    if (token == L"MediaPrev")   return L"Prev";
    if (token == L"Up")          return L"↑";
    if (token == L"Down")        return L"↓";
    if (token == L"Left")        return L"←";
    if (token == L"Right")       return L"→";
    if (token == L"Plus")        return L"+";
    return token;
}

bool IsSystemShortcutHint(const std::wstring& norm) {
    static constexpr const wchar_t* kKnownSys[] = {
        L"Win+Tab", L"Win+D", L"Win+E", L"Win+V", L"Win+Shift+S",
        L"Win+R", L"Win+I", L"Win+S", L"Win+A", L"Win+N",
        L"Alt+Tab", L"Alt+F4", L"Ctrl+Shift+Esc",
    };
    for (const auto* s : kKnownSys) {
        if (_wcsicmp(norm.c_str(), s) == 0) {
            return true;
        }
    }
    return false;
}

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

struct CaptureDialogState {
    HINSTANCE hInstance = nullptr;
    HWND hwnd = nullptr;
    UINT dpi = 96;
    COLORREF accentColor = RGB(0, 120, 212);

    HFONT titleFont = nullptr;
    HFONT uiFont = nullptr;
    HFONT keycapFont = nullptr;
    HFONT linkFont = nullptr;
    HFONT helpFont = nullptr;
    HFONT fluentIconFont = nullptr;
    bool ownsFonts = false;
    HBRUSH bgBrush = nullptr;

    // 確定済みショートカット文字列（空 = 未設定）
    std::wstring committedShortcut;

    // リアルタイム押下中の修飾キー状態（フックからのみ更新）
    bool heldWin = false;
    bool heldCtrl = false;
    bool heldAlt = false;
    bool heldShift = false;
    bool liveModifierOnly = false;

    // バナー状態: 0=情報(青), 1=注意(黄)
    int bannerKind = 0;
    std::wstring bannerText;

    // ホバー追跡（リンクボタン用）
    int hoverCtrlId = 0;

    bool accepted = false;
    bool finished = false;

    int Scale(int px) const {
        return MulDiv(px, static_cast<int>(dpi) * 115, 96 * 100);
    }

    ~CaptureDialogState() {
        if (ownsFonts) {
            if (titleFont) DeleteObject(titleFont);
            if (uiFont) DeleteObject(uiFont);
            if (keycapFont) DeleteObject(keycapFont);
            if (linkFont) DeleteObject(linkFont);
            if (helpFont) DeleteObject(helpFont);
            if (fluentIconFont) DeleteObject(fluentIconFont);
        }
        if (bgBrush) DeleteObject(bgBrush);
    }
};

// 低レベルフックは 1 モーダルダイアログ実行中のみ有効
HHOOK g_captureKeyHook = nullptr;
CaptureDialogState* g_activeDialogState = nullptr;

void ResetHeldModifiers(CaptureDialogState& st) {
    st.heldWin = false;
    st.heldCtrl = false;
    st.heldAlt = false;
    st.heldShift = false;
    st.liveModifierOnly = false;
}

void RefreshDialogUi(CaptureDialogState& st) {
    if (!st.hwnd || !IsWindow(st.hwnd)) return;

    if (HWND saveBtn = GetDlgItem(st.hwnd, kIdSaveBtn)) {
        EnableWindow(saveBtn, !st.committedShortcut.empty() ? TRUE : FALSE);
        InvalidateRect(saveBtn, nullptr, FALSE);
    }
    if (HWND card = GetDlgItem(st.hwnd, kIdPreviewCard)) {
        InvalidateRect(card, nullptr, FALSE);
    }
    if (HWND banner = GetDlgItem(st.hwnd, kIdStatusBanner)) {
        InvalidateRect(banner, nullptr, FALSE);
    }
}

void UpdateStatusForCommitted(CaptureDialogState& st) {
    if (st.committedShortcut.empty()) {
        st.bannerKind = 0;
        st.bannerText = L"登録したいショートカットキーを押してください。";
        return;
    }
    if (IsSystemShortcutHint(st.committedShortcut)) {
        st.bannerKind = 1;
        st.bannerText = L"システム標準のショートカット (" + st.committedShortcut + L") が設定されます。";
    } else {
        st.bannerKind = 0;
        st.bannerText = L"「" + st.committedShortcut + L"」を記録しました。「保存」で反映されます。";
    }
}

bool IsModifierVk(DWORD vk) {
    return vk == VK_LWIN || vk == VK_RWIN ||
           vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT;
}

LRESULT CALLBACK CaptureKeyboardHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && g_activeDialogState && g_activeDialogState->hwnd) {
        auto* st = g_activeDialogState;
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        // 自身がアクティブなウィンドウのときのみ横取りし、他アプリへ一切影響させない
        if (kb && (kb->flags & LLKHF_INJECTED) == 0 && GetForegroundWindow() == st->hwnd) {
            const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
            const DWORD vk = kb->vkCode;

            if (isDown || isUp) {
                if (IsModifierVk(vk)) {
                    if (vk == VK_LWIN || vk == VK_RWIN) st->heldWin = isDown;
                    else if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL) st->heldCtrl = isDown;
                    else if (vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU) st->heldAlt = isDown;
                    else if (vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT) st->heldShift = isDown;

                    const bool anyHeld = st->heldWin || st->heldCtrl || st->heldAlt || st->heldShift;
                    if (isDown && anyHeld) {
                        st->liveModifierOnly = true;
                        st->bannerKind = 0;
                        st->bannerText = L"続けて組み合わせるキーを押してください。";
                    } else if (!anyHeld && st->liveModifierOnly) {
                        st->liveModifierOnly = false;
                        UpdateStatusForCommitted(*st);
                    }
                    RefreshDialogUi(*st);
                    // OS 側へ渡さない（Win 単体でスタートメニューが開いたり Alt がメニューバーへ移るのを完全防止）
                    return 1;
                }

                if (isDown) {
                    const std::wstring formatted = ShortcutExecutor::FormatFromVirtualKeys(
                        st->heldWin,
                        st->heldCtrl,
                        st->heldAlt,
                        st->heldShift,
                        static_cast<WORD>(vk));

                    st->liveModifierOnly = false;
                    if (!formatted.empty()) {
                        st->committedShortcut = formatted;
                        UpdateStatusForCommitted(*st);
                    } else {
                        // 修飾キーなしの通常キー等
                        const std::wstring keyName = ShortcutExecutor::FormatVirtualKeyName(static_cast<WORD>(vk));
                        st->bannerKind = 1;
                        if (!keyName.empty()) {
                            st->bannerText = L"「" + keyName + L"」単体は設定できません。Win・Ctrl・Alt・Shift のいずれかと組み合わせてください。";
                        } else {
                            st->bannerText = L"このキーはショートカットとして登録できません。別のキーを押してください。";
                        }
                    }
                    RefreshDialogUi(*st);
                }
                // アクティブ中のキー操作を OS へ通さず完全横取り（Win+Tab / Alt+Tab / Alt+F4 / Win+Shift+S 等も実行されない）
                return 1;
            }
        }
    }
    return CallNextHookEx(g_captureKeyHook, nCode, wParam, lParam);
}

std::vector<std::wstring> BuildPreviewTokens(const CaptureDialogState& st) {
    if (st.liveModifierOnly) {
        std::vector<std::wstring> live;
        if (st.heldWin)   live.push_back(L"Win");
        if (st.heldCtrl)  live.push_back(L"Ctrl");
        if (st.heldAlt)   live.push_back(L"Alt");
        if (st.heldShift) live.push_back(L"Shift");
        if (!live.empty()) {
            return live;
        }
    }
    return ShortcutExecutor::ParseDisplayTokens(st.committedShortcut);
}

void DrawOwnerButton(const DRAWITEMSTRUCT* dis, const CaptureDialogState& st) {
    const int w = dis->rcItem.right - dis->rcItem.left;
    const int h = dis->rcItem.bottom - dis->rcItem.top;
    if (w <= 0 || h <= 0) return;

    HDC memDc = CreateCompatibleDC(dis->hDC);
    HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
    if (!memDc || !memBmp) {
        if (memBmp) DeleteObject(memBmp);
        if (memDc) DeleteDC(memDc);
        return;
    }

    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
    RECT localRc{ 0, 0, w, h };
    FillRect(memDc, &localRc, st.bgBrush);

    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    const bool hovered = (st.hoverCtrlId == static_cast<int>(dis->CtlID));

    Gdiplus::Graphics g(memDc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    const bool isPrimary = (dis->CtlID == kIdSaveBtn);
    const bool isLink = (dis->CtlID == kIdResetLink || dis->CtlID == kIdClearLink);

    if (isLink) {
        if (hovered || pressed) {
            Gdiplus::GraphicsPath hoverPath;
            AddRoundedRectPath(
                hoverPath, 0.5f, 0.5f,
                static_cast<float>(w) - 1.0f, static_cast<float>(h) - 1.0f,
                static_cast<float>(st.Scale(4)));
            Gdiplus::SolidBrush hbr(ToGdipColor(pressed ? RGB(230, 234, 240) : RGB(240, 243, 248)));
            g.FillPath(&hbr, &hoverPath);
        }

        const wchar_t* glyph = (dis->CtlID == kIdResetLink) ? L"\uE72C" : L"\uE711";
        const wchar_t* label = (dis->CtlID == kIdResetLink) ? L"リセット" : L"クリア";
        const COLORREF textCol = BlendColor(st.accentColor, RGB(0, 0, 0), 0.18);

        SetBkMode(memDc, TRANSPARENT);
        SetTextColor(memDc, textCol);

        SIZE iconSz{};
        HGDIOBJ oldF = SelectObject(memDc, st.fluentIconFont ? st.fluentIconFont : st.uiFont);
        GetTextExtentPoint32W(memDc, glyph, 1, &iconSz);
        SelectObject(memDc, st.linkFont ? st.linkFont : st.uiFont);
        SIZE lblSz{};
        GetTextExtentPoint32W(memDc, label, static_cast<int>(wcslen(label)), &lblSz);

        const int gap = st.Scale(5);
        const int totalW = iconSz.cx + gap + lblSz.cx;
        const int startX = (w - totalW) / 2;

        RECT iconRc{ startX, 0, startX + iconSz.cx, h };
        SelectObject(memDc, st.fluentIconFont ? st.fluentIconFont : st.uiFont);
        DrawTextW(memDc, glyph, 1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        RECT lblRc{ startX + iconSz.cx + gap, 0, startX + totalW, h };
        SelectObject(memDc, st.linkFont ? st.linkFont : st.uiFont);
        DrawTextW(memDc, label, -1, &lblRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(memDc, oldF);
    } else {
        COLORREF fillCol = RGB(255, 255, 255);
        COLORREF borderCol = RGB(212, 212, 212);
        COLORREF textCol = RGB(32, 32, 32);

        if (isPrimary) {
            if (disabled) {
                fillCol = RGB(204, 204, 204);
                borderCol = RGB(204, 204, 204);
                textCol = RGB(248, 248, 248);
            } else if (pressed) {
                fillCol = BlendColor(st.accentColor, RGB(0, 0, 0), 0.16);
                borderCol = fillCol;
                textCol = RGB(255, 255, 255);
            } else if (hovered) {
                fillCol = BlendColor(st.accentColor, RGB(255, 255, 255), 0.08);
                borderCol = fillCol;
                textCol = RGB(255, 255, 255);
            } else {
                fillCol = st.accentColor;
                borderCol = st.accentColor;
                textCol = RGB(255, 255, 255);
            }
        } else {
            if (pressed) {
                fillCol = RGB(240, 240, 240);
                borderCol = RGB(196, 196, 196);
            } else if (hovered) {
                fillCol = RGB(246, 246, 246);
                borderCol = RGB(204, 204, 204);
            }
        }

        Gdiplus::GraphicsPath btnPath;
        AddRoundedRectPath(
            btnPath, 0.5f, 0.5f,
            static_cast<float>(w) - 1.0f, static_cast<float>(h) - 1.0f,
            static_cast<float>(st.Scale(5)));
        Gdiplus::SolidBrush fillBr(ToGdipColor(fillCol));
        g.FillPath(&fillBr, &btnPath);
        Gdiplus::Pen borderPen(ToGdipColor(borderCol), 1.0f);
        g.DrawPath(&borderPen, &btnPath);

        const wchar_t* label = isPrimary ? L"保存" : L"キャンセル";
        SetBkMode(memDc, TRANSPARENT);
        SetTextColor(memDc, textCol);
        HGDIOBJ oldF = SelectObject(memDc, st.uiFont);
        DrawTextW(memDc, label, -1, &localRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(memDc, oldF);
    }

    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
}

LRESULT CALLBACK CaptureDialogWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<CaptureDialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        st = reinterpret_cast<CaptureDialogState*>(cs->lpCreateParams);
        st->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

        st->dpi = GetDpiForWindow(hwnd);
        if (st->dpi == 0) st->dpi = 96;
        auto S = [&](int px) { return st->Scale(px); };

        // Windows 11 の角丸ダイアログとライトテーマタイトルバーを適用
        const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

        NONCLIENTMETRICSW ncm{};
        ncm.cbSize = sizeof(ncm);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
            ncm.lfMessageFont.lfHeight = -MulDiv(20, static_cast<int>(st->dpi), 144);
            st->uiFont = CreateFontIndirectW(&ncm.lfMessageFont);

            LOGFONTW titleLf = ncm.lfMessageFont;
            titleLf.lfHeight = -MulDiv(27, static_cast<int>(st->dpi), 144);
            titleLf.lfWeight = FW_SEMIBOLD;
            st->titleFont = CreateFontIndirectW(&titleLf);

            LOGFONTW keyLf = ncm.lfMessageFont;
            keyLf.lfHeight = -MulDiv(24, static_cast<int>(st->dpi), 144);
            keyLf.lfWeight = FW_SEMIBOLD;
            st->keycapFont = CreateFontIndirectW(&keyLf);

            LOGFONTW linkLf = ncm.lfMessageFont;
            linkLf.lfHeight = -MulDiv(19, static_cast<int>(st->dpi), 144);
            st->linkFont = CreateFontIndirectW(&linkLf);

            LOGFONTW helpLf = ncm.lfMessageFont;
            helpLf.lfHeight = -MulDiv(18, static_cast<int>(st->dpi), 144);
            st->helpFont = CreateFontIndirectW(&helpLf);

            st->fluentIconFont = CreateFontW(
                -MulDiv(19, static_cast<int>(st->dpi), 144),
                0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                L"Segoe Fluent Icons");
            st->ownsFonts = true;
        } else {
            st->uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
            st->titleFont = st->uiFont;
            st->keycapFont = st->uiFont;
            st->linkFont = st->uiFont;
            st->helpFont = st->uiFont;
        }
        st->bgBrush = CreateSolidBrush(RGB(255, 255, 255));

        const int margin = S(20);
        const int contentW = S(396);
        int y = S(16);

        CreateChild(
            hwnd, st->hInstance, L"STATIC",
            L"ショートカットキーの設定",
            SS_LEFT, 0, margin, y, contentW, S(26), 0, st->titleFont);
        y += S(30);

        CreateChild(
            hwnd, st->hInstance, L"STATIC",
            L"登録したいショートカットキーをそのまま押してください。\r\nWin・Ctrl・Alt・Shift の組み合わせ、または F1〜F24 等に対応しています。",
            SS_LEFT, 0, margin, y, contentW, S(34), 0, st->helpFont);
        y += S(44);

        // 中央の大きなキートッププレビューカード
        CreateChild(
            hwnd, st->hInstance, L"STATIC", L"",
            SS_OWNERDRAW, 0, margin, y, contentW, S(86), kIdPreviewCard, st->keycapFont);
        y += S(94);

        // リセット / クリア アクションリンク（中央揃え）
        const int linkW = S(84);
        const int linkGap = S(18);
        const int linkStartX = margin + (contentW - (linkW * 2 + linkGap)) / 2;
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"リセット",
            BS_OWNERDRAW | WS_TABSTOP, 0,
            linkStartX, y, linkW, S(24), kIdResetLink, st->linkFont);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"クリア",
            BS_OWNERDRAW | WS_TABSTOP, 0,
            linkStartX + linkW + linkGap, y, linkW, S(24), kIdClearLink, st->linkFont);
        y += S(34);

        // 状態・注意バナー
        CreateChild(
            hwnd, st->hInstance, L"STATIC", L"",
            SS_OWNERDRAW, 0, margin, y, contentW, S(34), kIdStatusBanner, st->helpFont);
        y += S(48);

        // 下部 2 分割ボタン（保存 / キャンセル）
        const int btnGap = S(10);
        const int btnW = (contentW - btnGap) / 2;
        const int btnH = S(32);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"保存",
            BS_OWNERDRAW | WS_TABSTOP, 0,
            margin, y, btnW, btnH, kIdSaveBtn, st->uiFont);
        CreateChild(
            hwnd, st->hInstance, L"BUTTON", L"キャンセル",
            BS_OWNERDRAW | WS_TABSTOP, 0,
            margin + btnW + btnGap, y, btnW, btnH, kIdCancelBtn, st->uiFont);

        UpdateStatusForCommitted(*st);
        RefreshDialogUi(*st);
        return 0;
    }

    case WM_ACTIVATE: {
        if (st && LOWORD(wParam) == WA_INACTIVE) {
            ResetHeldModifiers(*st);
            UpdateStatusForCommitted(*st);
            RefreshDialogUi(*st);
        }
        return 0;
    }

    case WM_SETCURSOR: {
        if (st) {
            const HWND target = reinterpret_cast<HWND>(wParam);
            const int cid = (target && IsWindow(target)) ? GetDlgCtrlID(target) : 0;
            const bool isInteractive =
                (cid == kIdResetLink || cid == kIdClearLink || cid == kIdSaveBtn || cid == kIdCancelBtn);
            const int nextHover = isInteractive ? cid : 0;
            if (nextHover != st->hoverCtrlId) {
                const int prevHover = st->hoverCtrlId;
                st->hoverCtrlId = nextHover;
                if (prevHover != 0) {
                    if (HWND prevH = GetDlgItem(hwnd, prevHover)) InvalidateRect(prevH, nullptr, FALSE);
                }
                if (nextHover != 0) {
                    if (HWND nextH = GetDlgItem(hwnd, nextHover)) InvalidateRect(nextH, nullptr, FALSE);
                }
            }
            if (isInteractive && IsWindowEnabled(target)) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    }

    case WM_CTLCOLORSTATIC: {
        if (st && st->bgBrush) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkColor(hdc, RGB(255, 255, 255));
            SetTextColor(hdc, RGB(40, 40, 40));
            return reinterpret_cast<INT_PTR>(st->bgBrush);
        }
        break;
    }

    case WM_ERASEBKGND: {
        if (st && st->bgBrush) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(reinterpret_cast<HDC>(wParam), &rc, st->bgBrush);
            return 1;
        }
        break;
    }

    case WM_DRAWITEM: {
        if (!st) break;
        const auto* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
        if (!dis) break;

        if (dis->CtlID == kIdSaveBtn || dis->CtlID == kIdCancelBtn ||
            dis->CtlID == kIdResetLink || dis->CtlID == kIdClearLink) {
            DrawOwnerButton(dis, *st);
            return TRUE;
        }

        if (dis->CtlID == kIdPreviewCard) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w <= 0 || h <= 0) return TRUE;

            HDC memDc = CreateCompatibleDC(dis->hDC);
            HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
            if (memDc && memBmp) {
                HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                RECT localRc{ 0, 0, w, h };
                FillRect(memDc, &localRc, st->bgBrush);

                Gdiplus::Graphics g(memDc);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

                Gdiplus::GraphicsPath cardPath;
                AddRoundedRectPath(
                    cardPath, 0.5f, 0.5f,
                    static_cast<float>(w) - 1.0f, static_cast<float>(h) - 1.0f,
                    static_cast<float>(st->Scale(8)));
                Gdiplus::SolidBrush cardBr(ToGdipColor(RGB(246, 246, 248)));
                g.FillPath(&cardBr, &cardPath);
                Gdiplus::Pen cardPen(ToGdipColor(RGB(234, 234, 238)), 1.0f);
                g.DrawPath(&cardPen, &cardPath);

                const std::vector<std::wstring> tokens = BuildPreviewTokens(*st);
                if (!tokens.empty()) {
                    ShortcutKeycapStyle capStyle;
                    capStyle.bgColor = st->liveModifierOnly
                        ? BlendColor(st->accentColor, RGB(255, 255, 255), 0.20)
                        : st->accentColor;
                    capStyle.borderColor = capStyle.bgColor;
                    capStyle.textColor = RGB(255, 255, 255);
                    capStyle.heightPx = st->Scale(48);
                    capStyle.minWidthPx = st->Scale(48);
                    capStyle.padXPx = st->Scale(14);
                    capStyle.gapPx = st->Scale(10);
                    capStyle.radiusPx = st->Scale(8);
                    capStyle.borderWidthPx = 0.0f;
                    capStyle.centerHorizontally = true;

                    DrawShortcutKeycaps(memDc, localRc, tokens, st->keycapFont, capStyle);
                } else {
                    SetBkMode(memDc, TRANSPARENT);
                    SetTextColor(memDc, RGB(130, 134, 142));
                    HGDIOBJ oldF = SelectObject(memDc, st->uiFont);
                    DrawTextW(memDc, L"キーを押して入力...", -1, &localRc,
                        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(memDc, oldF);
                }

                BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                SelectObject(memDc, oldBmp);
            }
            if (memBmp) DeleteObject(memBmp);
            if (memDc) DeleteDC(memDc);
            return TRUE;
        }

        if (dis->CtlID == kIdStatusBanner) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w <= 0 || h <= 0) return TRUE;

            HDC memDc = CreateCompatibleDC(dis->hDC);
            HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
            if (memDc && memBmp) {
                HGDIOBJ oldBmp = SelectObject(memDc, memBmp);
                RECT localRc{ 0, 0, w, h };
                FillRect(memDc, &localRc, st->bgBrush);

                const bool isWarn = (st->bannerKind == 1);
                const COLORREF fillCol = isWarn ? RGB(255, 244, 206) : RGB(240, 246, 255);
                const COLORREF borderCol = isWarn ? RGB(240, 220, 155) : RGB(214, 229, 248);
                const COLORREF badgeCol = isWarn ? RGB(157, 93, 0) : st->accentColor;

                Gdiplus::Graphics g(memDc);
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

                Gdiplus::GraphicsPath bPath;
                AddRoundedRectPath(
                    bPath, 0.5f, 0.5f,
                    static_cast<float>(w) - 1.0f, static_cast<float>(h) - 1.0f,
                    static_cast<float>(st->Scale(6)));
                Gdiplus::SolidBrush fillBr(ToGdipColor(fillCol));
                g.FillPath(&fillBr, &bPath);
                Gdiplus::Pen borderPen(ToGdipColor(borderCol), 1.0f);
                g.DrawPath(&borderPen, &bPath);

                // 左側の丸アイコン（! または i）
                const float iconD = static_cast<float>(st->Scale(15));
                const float iconX = static_cast<float>(st->Scale(10));
                const float iconY = (static_cast<float>(h) - iconD) * 0.5f;
                Gdiplus::SolidBrush badgeBr(ToGdipColor(badgeCol));
                g.FillEllipse(&badgeBr, iconX, iconY, iconD, iconD);

                SetBkMode(memDc, TRANSPARENT);
                SetTextColor(memDc, RGB(255, 255, 255));
                RECT iconRc{
                    static_cast<int>(iconX), static_cast<int>(iconY),
                    static_cast<int>(iconX + iconD), static_cast<int>(iconY + iconD)
                };
                HGDIOBJ oldF = SelectObject(memDc, st->helpFont);
                DrawTextW(memDc, isWarn ? L"!" : L"i", 1, &iconRc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

                SetTextColor(memDc, RGB(44, 44, 44));
                RECT textRc{
                    static_cast<int>(iconX + iconD) + st->Scale(8), 0,
                    w - st->Scale(10), h
                };
                DrawTextW(
                    memDc,
                    st->bannerText.c_str(),
                    static_cast<int>(st->bannerText.size()),
                    &textRc,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                SelectObject(memDc, oldF);

                BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                SelectObject(memDc, oldBmp);
            }
            if (memBmp) DeleteObject(memBmp);
            if (memDc) DeleteDC(memDc);
            return TRUE;
        }
        break;
    }

    case WM_COMMAND: {
        if (!st) break;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code == BN_CLICKED) {
            if (id == kIdResetLink) {
                ResetHeldModifiers(*st);
                st->committedShortcut = kDefaultShortcut;
                UpdateStatusForCommitted(*st);
                RefreshDialogUi(*st);
                return 0;
            }
            if (id == kIdClearLink) {
                ResetHeldModifiers(*st);
                st->committedShortcut.clear();
                UpdateStatusForCommitted(*st);
                RefreshDialogUi(*st);
                return 0;
            }
            if (id == kIdSaveBtn) {
                if (!st->committedShortcut.empty()) {
                    st->accepted = true;
                    st->finished = true;
                    DestroyWindow(hwnd);
                }
                return 0;
            }
            if (id == kIdCancelBtn) {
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

    case WM_DESTROY:
        if (st) {
            st->finished = true;
            st->hwnd = nullptr;
        }
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

void DrawShortcutKeycaps(
    HDC hdc,
    const RECT& bounds,
    const std::vector<std::wstring>& tokens,
    HFONT font,
    const ShortcutKeycapStyle& style) {
    if (!hdc || tokens.empty()) {
        return;
    }

    const int availW = bounds.right - bounds.left;
    const int availH = bounds.bottom - bounds.top;
    if (availW <= 0 || availH <= 0) {
        return;
    }

    HGDIOBJ oldFont = font ? SelectObject(hdc, font) : nullptr;
    SetBkMode(hdc, TRANSPARENT);

    // 各キートップの幅を事前計測する
    std::vector<int> widths;
    widths.reserve(tokens.size());
    int totalW = 0;
    for (size_t i = 0; i < tokens.size(); ++i) {
        const std::wstring& tok = tokens[i];
        int capW = style.minWidthPx;
        if (tok != L"Win" && tok != L"Shift") {
            const std::wstring disp = DisplayLabelForToken(tok);
            SIZE sz{};
            GetTextExtentPoint32W(hdc, disp.c_str(), static_cast<int>(disp.size()), &sz);
            capW = std::max(style.minWidthPx, static_cast<int>(sz.cx) + style.padXPx * 2);
        }
        widths.push_back(capW);
        totalW += capW;
        if (i + 1 < tokens.size()) {
            totalW += style.gapPx;
        }
    }

    int curX = style.centerHorizontally
        ? (bounds.left + std::max(0, (availW - totalW) / 2))
        : bounds.left;
    const int topY = bounds.top + std::max(0, (availH - style.heightPx) / 2);

    Gdiplus::Graphics g(hdc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    for (size_t i = 0; i < tokens.size(); ++i) {
        const int capW = widths[i];
        if (curX >= bounds.right) {
            break;
        }

        const float fx = static_cast<float>(curX) + 0.5f;
        const float fy = static_cast<float>(topY) + 0.5f;
        const float fw = static_cast<float>(capW) - 1.0f;
        const float fh = static_cast<float>(style.heightPx) - 1.0f;

        Gdiplus::GraphicsPath capPath;
        AddRoundedRectPath(capPath, fx, fy, fw, fh, static_cast<float>(style.radiusPx));

        Gdiplus::SolidBrush fillBr(ToGdipColor(style.bgColor));
        g.FillPath(&fillBr, &capPath);

        if (style.borderWidthPx > 0.0f) {
            Gdiplus::Pen borderPen(ToGdipColor(style.borderColor), style.borderWidthPx);
            g.DrawPath(&borderPen, &capPath);
        }

        const std::wstring& tok = tokens[i];
        const float cx = static_cast<float>(curX) + static_cast<float>(capW) * 0.5f;
        const float cy = static_cast<float>(topY) + static_cast<float>(style.heightPx) * 0.5f;

        if (tok == L"Win") {
            DrawWindowsLogoGlyph(g, cx, cy, static_cast<float>(style.heightPx) * 0.42f, style.textColor);
        } else if (tok == L"Shift") {
            DrawShiftArrowGlyph(g, cx, cy, static_cast<float>(style.heightPx) * 0.42f, style.textColor);
        } else {
            const std::wstring disp = DisplayLabelForToken(tok);
            SetTextColor(hdc, style.textColor);
            RECT txtRc{ curX, topY, curX + capW, topY + style.heightPx };
            DrawTextW(hdc, disp.c_str(), static_cast<int>(disp.size()), &txtRc,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        curX += capW + style.gapPx;
    }

    if (oldFont) {
        SelectObject(hdc, oldFont);
    }
}

bool ShowShortcutCaptureDialog(
    HWND ownerHwnd,
    HINSTANCE hInstance,
    COLORREF accentColor,
    const std::wstring& initialShortcut,
    std::wstring& outShortcut) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = CaptureDialogWndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wc.lpszClassName = kShortcutDialogWndClass;
    RegisterClassExW(&wc);

    CaptureDialogState st;
    st.hInstance = hInstance;
    st.accentColor = accentColor;
    st.committedShortcut = ShortcutExecutor::Normalize(initialShortcut);
    if (st.committedShortcut.empty()) {
        st.committedShortcut = kDefaultShortcut;
    }

    UINT dpi = ownerHwnd ? GetDpiForWindow(ownerHwnd) : 96;
    if (dpi == 0) dpi = 96;
    st.dpi = dpi;

    const int clientW = st.Scale(436);
    const int clientH = st.Scale(322);
    RECT wr{ 0, 0, clientW, clientH };
    const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN;
    const DWORD exStyle = WS_EX_DLGMODALFRAME;
    AdjustWindowRectExForDpi(&wr, style, FALSE, exStyle, dpi);

    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;
    int posX = CW_USEDEFAULT;
    int posY = CW_USEDEFAULT;
    if (ownerHwnd && IsWindow(ownerHwnd)) {
        RECT orc{};
        if (GetWindowRect(ownerHwnd, &orc)) {
            posX = orc.left + ((orc.right - orc.left) - winW) / 2;
            posY = orc.top + ((orc.bottom - orc.top) - winH) / 2;
        }
    }

    HWND dlg = CreateWindowExW(
        exStyle,
        kShortcutDialogWndClass,
        L"ショートカットキーの設定",
        style,
        posX, posY, winW, winH,
        ownerHwnd,
        nullptr,
        hInstance,
        &st);
    if (!dlg) {
        return false;
    }

    // ダイアログ生存中のみ低レベルキーボードフックを張る RAII ガード
    struct HookGuard {
        HookGuard(HINSTANCE inst, CaptureDialogState* state) {
            g_activeDialogState = state;
            g_captureKeyHook = SetWindowsHookExW(WH_KEYBOARD_LL, CaptureKeyboardHookProc, inst, 0);
        }
        ~HookGuard() {
            if (g_captureKeyHook) {
                UnhookWindowsHookEx(g_captureKeyHook);
                g_captureKeyHook = nullptr;
            }
            g_activeDialogState = nullptr;
        }
    } hookGuard(hInstance, &st);

    if (ownerHwnd && IsWindow(ownerHwnd)) {
        EnableWindow(ownerHwnd, FALSE);
    }

    ShowWindow(dlg, SW_SHOWNORMAL);
    UpdateWindow(dlg);
    SetForegroundWindow(dlg);

    MSG msg{};
    while (!st.finished && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (ownerHwnd && IsWindow(ownerHwnd)) {
        EnableWindow(ownerHwnd, TRUE);
        SetForegroundWindow(ownerHwnd);
    }

    if (st.accepted && !st.committedShortcut.empty()) {
        outShortcut = st.committedShortcut;
        return true;
    }
    return false;
}

} // namespace uclock::loader
