#include "loader/SettingsWindow.h"
#include "loader/ResourceIds.h"
#include "common/ClockFormatter.h"
#include "common/Config.h"
#include "common/Logger.h"
#include "common/StartupManager.h"

#include <commctrl.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwctype>
#include <iterator>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace uclock::loader {

namespace {

constexpr wchar_t kSettingsWndClass[] = L"UClock_SettingsWindow_v1";
constexpr UINT_PTR kPreviewTimerId = 1;
constexpr UINT kPreviewTimerIntervalMs = 500;

// コントロール ID 定義
constexpr int kIdPreviewText = 2001;
constexpr int kIdPresetCombo = 2002;
constexpr int kIdPatternEdit = 2003;
constexpr int kIdLocaleCombo = 2004;
constexpr int kIdIntervalEdit = 2005;
constexpr int kIdFontFamilyCombo = 2006;
constexpr int kIdFontSizeEdit = 2007;
constexpr int kIdLineHeightEdit = 2008;
constexpr int kIdFontWeightCombo = 2009;
constexpr int kIdMarginLeftEdit = 2010;
constexpr int kIdMarginTopEdit = 2011;
constexpr int kIdMarginRightEdit = 2012;
constexpr int kIdMarginBottomEdit = 2013;
constexpr int kIdRelaxClipCheck = 2014;
constexpr int kIdResetBtn = 2015;
constexpr int kIdApplyBtn = 2016;
constexpr int kIdStartupCheck = 2017;
constexpr int kIdCopyrightText = 2018;

struct PresetItem {
    const wchar_t* label;
    const wchar_t* pattern;
    const wchar_t* locale;
};

constexpr PresetItem kPresets[] = {
    { L"（プリセットを選択して反映）", L"", L"" },
    { L"標準 2行・秒付き  (2026/12/07(月) / 19:57:14)", L"yyyy/mm/dd(ddd)\\nHH:nn:ss", L"ja" },
    { L"コンパクト 2行・秒付き  (12/07(月) / 19:57:14)", L"mm/dd(ddd)\\nHH:nn:ss", L"ja" },
    { L"標準 2行・秒なし  (2026/12/07(月) / 19:57)", L"yyyy/mm/dd(ddd)\\nHH:nn", L"ja" },
    { L"1行表示・秒付き  (2026/12/07(月) 19:57:14)", L"yyyy/mm/dd(ddd) HH:nn:ss", L"ja" },
    { L"12時間表記  (12/7(月) / 午後 7:57:14)", L"m/d(ddd)\\ntt h:nn:ss", L"ja" },
    { L"英語表記 2行  (Dec 7 (Mon) / 19:57:14)", L"mmm d (ddd)\\nHH:nn:ss", L"en" },
};

constexpr const wchar_t* kFontWeights[] = {
    L"Light",
    L"Normal",
    L"Medium",
    L"SemiBold",
    L"Bold",
};

std::mutex g_windowMutex;
HWND g_activeHwnd = nullptr;
std::thread g_uiThread;

std::wstring GetControlText(HWND hwnd, int controlId) {
    HWND ctrl = GetDlgItem(hwnd, controlId);
    if (!ctrl) return {};
    const int len = GetWindowTextLengthW(ctrl);
    if (len <= 0) return {};
    std::wstring text(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(ctrl, text.data(), len + 1);
    text.resize(static_cast<size_t>((copied > 0) ? copied : 0));
    return text;
}

std::wstring Trim(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

std::wstring FormatDoubleForEdit(double value, bool alwaysDecimal) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%.2f", value);
    std::wstring s(buf);
    while (!s.empty() && s.back() == L'0') {
        s.pop_back();
    }
    if (!s.empty() && s.back() == L'.') {
        if (alwaysDecimal) {
            s.push_back(L'0');
        } else {
            s.pop_back();
        }
    }
    return s.empty() ? L"0" : s;
}

bool ParseDoubleOrFallback(const std::wstring& text, double fallback, double& outValue) {
    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) {
        outValue = fallback;
        return true;
    }
    try {
        size_t pos = 0;
        const double val = std::stod(trimmed, &pos);
        if (pos != trimmed.size()) {
            return false;
        }
        outValue = val;
        return true;
    } catch (...) {
        return false;
    }
}

bool ParseIntOrFallback(const std::wstring& text, int fallback, int& outValue) {
    const std::wstring trimmed = Trim(text);
    if (trimmed.empty()) {
        outValue = fallback;
        return true;
    }
    try {
        size_t pos = 0;
        const int val = std::stoi(trimmed, &pos);
        if (pos != trimmed.size()) {
            return false;
        }
        outValue = val;
        return true;
    } catch (...) {
        return false;
    }
}

int ParseWeightToGdi(const std::wstring& name) {
    if (_wcsicmp(name.c_str(), L"Bold") == 0) return FW_BOLD;
    if (_wcsicmp(name.c_str(), L"SemiBold") == 0) return FW_SEMIBOLD;
    if (_wcsicmp(name.c_str(), L"Medium") == 0) return FW_MEDIUM;
    if (_wcsicmp(name.c_str(), L"Light") == 0) return FW_LIGHT;
    return FW_NORMAL;
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

struct FontEntry {
    std::wstring name;   // 空文字列は「標準フォントを維持」を表す
    bool isSymbol = false;
};

struct FontEnumContext {
    std::vector<FontEntry> entries;
    std::unordered_set<std::wstring> seenLower;
};

int CALLBACK EnumFontFamiliesProc(
    const LOGFONTW* lpelfe,
    const TEXTMETRICW* /*lpntme*/,
    DWORD /*fontType*/,
    LPARAM lParam) {
    auto* ctx = reinterpret_cast<FontEnumContext*>(lParam);
    if (!ctx || !lpelfe) return 1;

    const std::wstring name(lpelfe->lfFaceName);
    // 縦書き専用フォント（@始まり）はタスクバー時計では使用しないため除外
    if (name.empty() || name[0] == L'@') {
        return 1;
    }

    const std::wstring lower = ToLower(name);
    if (ctx->seenLower.insert(lower).second) {
        FontEntry entry;
        entry.name = name;
        entry.isSymbol = (lpelfe->lfCharSet == SYMBOL_CHARSET);
        ctx->entries.push_back(std::move(entry));
    }
    return 1;
}

std::vector<FontEntry> CollectInstalledFonts(HWND hwnd) {
    FontEnumContext ctx;
    HDC hdc = GetDC(hwnd);
    if (hdc) {
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        EnumFontFamiliesExW(hdc, &lf, EnumFontFamiliesProc, reinterpret_cast<LPARAM>(&ctx), 0);
        ReleaseDC(hwnd, hdc);
    }

    std::sort(ctx.entries.begin(), ctx.entries.end(), [](const FontEntry& a, const FontEntry& b) {
        return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0;
    });

    // 先頭に「標準フォントを維持」項目を配置
    ctx.entries.insert(ctx.entries.begin(), FontEntry{ L"", false });
    return ctx.entries;
}

// ウィンドウごとの状態管理構造体
struct SettingsWindowState {
    HINSTANCE hInstance = nullptr;
    std::wstring iniPath;
    std::function<void()> onConfigSaved;
    UClockConfig baseConfig; // [Advanced] 項目の保持用

    UINT dpi = 96;
    HFONT uiFont = nullptr;
    HFONT helpFont = nullptr;
    HFONT previewFont = nullptr;
    HBRUSH previewBgBrush = nullptr;
    std::wstring previewText;
    bool suppressChangeEvents = false;

    std::vector<FontEntry> fontEntries;
    std::unordered_map<std::wstring, HFONT> comboFontCache;

    int Scale(int px) const {
        return MulDiv(px, static_cast<int>(dpi) * 115, 96 * 100);
    }

    ~SettingsWindowState() {
        for (auto& kv : comboFontCache) {
            if (kv.second) DeleteObject(kv.second);
        }
        comboFontCache.clear();
        if (uiFont) DeleteObject(uiFont);
        if (helpFont) DeleteObject(helpFont);
        if (previewFont) DeleteObject(previewFont);
        if (previewBgBrush) DeleteObject(previewBgBrush);
    }
};

std::wstring GetSelectedFontFamily(HWND hwnd, const SettingsWindowState& state) {
    HWND fontCombo = GetDlgItem(hwnd, kIdFontFamilyCombo);
    if (!fontCombo) return {};
    const LRESULT sel = SendMessageW(fontCombo, CB_GETCURSEL, 0, 0);
    if (sel >= 0 && static_cast<size_t>(sel) < state.fontEntries.size()) {
        return state.fontEntries[static_cast<size_t>(sel)].name;
    }
    return {};
}

HFONT GetOrCreateComboItemFont(SettingsWindowState& state, const std::wstring& fontName) {
    if (fontName.empty()) {
        return state.uiFont;
    }

    auto it = state.comboFontCache.find(fontName);
    if (it != state.comboFontCache.end()) {
        return it->second ? it->second : state.uiFont;
    }

    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(21, static_cast<int>(state.dpi), 144);
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcsncpy_s(lf.lfFaceName, fontName.c_str(), _TRUNCATE);

    HFONT created = CreateFontIndirectW(&lf);
    state.comboFontCache.emplace(fontName, created);
    return created ? created : state.uiFont;
}

void RebuildPreviewFont(HWND hwnd, SettingsWindowState& state) {
    if (state.previewFont) {
        DeleteObject(state.previewFont);
        state.previewFont = nullptr;
    }

    const std::wstring fontFamily = Trim(GetSelectedFontFamily(hwnd, state));
    double fontSize = 11.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdFontSizeEdit), 11.0, fontSize) || fontSize <= 0.0) {
        fontSize = 11.0;
    }
    fontSize = std::clamp(fontSize, 7.0, 28.0);

    std::wstring weightName = L"Normal";
    HWND weightCombo = GetDlgItem(hwnd, kIdFontWeightCombo);
    if (weightCombo) {
        const LRESULT sel = SendMessageW(weightCombo, CB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < static_cast<LRESULT>(std::size(kFontWeights))) {
            weightName = kFontWeights[sel];
        }
    }

    LOGFONTW lf{};
    lf.lfHeight = -MulDiv(static_cast<int>(fontSize * 10.0), static_cast<int>(state.dpi), 720);
    lf.lfWeight = ParseWeightToGdi(weightName);
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    const std::wstring face = fontFamily.empty() ? L"Segoe UI Variable Small" : fontFamily;
    wcsncpy_s(lf.lfFaceName, face.c_str(), _TRUNCATE);

    state.previewFont = CreateFontIndirectW(&lf);
}

void UpdatePreviewText(HWND hwnd, SettingsWindowState& state, bool forceRedraw = false) {
    const std::wstring pattern = GetControlText(hwnd, kIdPatternEdit);

    std::wstring locale = L"ja";
    HWND localeCombo = GetDlgItem(hwnd, kIdLocaleCombo);
    if (localeCombo && SendMessageW(localeCombo, CB_GETCURSEL, 0, 0) == 1) {
        locale = L"en";
    }

    const std::wstring formatted = ClockFormatter::FormatNow(pattern, locale);
    if (!forceRedraw && state.previewText == formatted) {
        return;
    }

    state.previewText = formatted;
    HWND previewCtrl = GetDlgItem(hwnd, kIdPreviewText);
    if (previewCtrl) {
        // ダブルバッファリング描画のため背景消去なし (FALSE) で再描画し、ちらつきを完全に防ぐ
        InvalidateRect(previewCtrl, nullptr, FALSE);
    }
}

void PopulateControlsFromConfig(HWND hwnd, SettingsWindowState& state, const UClockConfig& cfg) {
    state.suppressChangeEvents = true;

    SetWindowTextW(GetDlgItem(hwnd, kIdPatternEdit), cfg.pattern.c_str());

    HWND localeCombo = GetDlgItem(hwnd, kIdLocaleCombo);
    if (localeCombo) {
        const bool isEn = (_wcsicmp(cfg.locale.c_str(), L"en") == 0);
        SendMessageW(localeCombo, CB_SETCURSEL, isEn ? 1 : 0, 0);
    }

    SetWindowTextW(GetDlgItem(hwnd, kIdIntervalEdit), std::to_wstring(cfg.updateIntervalMs).c_str());

    // フォントコンボボックスの選択を復元（未登録フォントが ini にある場合は末尾追加）
    HWND fontCombo = GetDlgItem(hwnd, kIdFontFamilyCombo);
    if (fontCombo) {
        int selIdx = 0;
        const std::wstring targetFont = Trim(cfg.fontFamily);
        if (!targetFont.empty()) {
            bool found = false;
            for (size_t i = 1; i < state.fontEntries.size(); ++i) {
                if (_wcsicmp(state.fontEntries[i].name.c_str(), targetFont.c_str()) == 0) {
                    selIdx = static_cast<int>(i);
                    found = true;
                    break;
                }
            }
            if (!found) {
                state.fontEntries.push_back(FontEntry{ targetFont, false });
                SendMessageW(fontCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(targetFont.c_str()));
                selIdx = static_cast<int>(state.fontEntries.size() - 1);
            }
        }
        SendMessageW(fontCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
    }

    SetWindowTextW(GetDlgItem(hwnd, kIdFontSizeEdit), FormatDoubleForEdit(cfg.fontSize, true).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdLineHeightEdit), FormatDoubleForEdit(cfg.lineHeight, true).c_str());

    HWND weightCombo = GetDlgItem(hwnd, kIdFontWeightCombo);
    if (weightCombo) {
        int selIdx = 1; // Normal
        for (size_t i = 0; i < std::size(kFontWeights); ++i) {
            if (_wcsicmp(cfg.fontWeight.c_str(), kFontWeights[i]) == 0) {
                selIdx = static_cast<int>(i);
                break;
            }
        }
        SendMessageW(weightCombo, CB_SETCURSEL, static_cast<WPARAM>(selIdx), 0);
    }

    SetWindowTextW(GetDlgItem(hwnd, kIdMarginLeftEdit), FormatDoubleForEdit(cfg.marginLeft, false).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdMarginTopEdit), FormatDoubleForEdit(cfg.marginTop, false).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdMarginRightEdit), FormatDoubleForEdit(cfg.marginRight, false).c_str());
    SetWindowTextW(GetDlgItem(hwnd, kIdMarginBottomEdit), FormatDoubleForEdit(cfg.marginBottom, false).c_str());

    SendMessageW(
        GetDlgItem(hwnd, kIdRelaxClipCheck),
        BM_SETCHECK,
        cfg.relaxParentClip ? BST_CHECKED : BST_UNCHECKED,
        0);

    HWND presetCombo = GetDlgItem(hwnd, kIdPresetCombo);
    if (presetCombo) {
        SendMessageW(presetCombo, CB_SETCURSEL, 0, 0);
    }

    state.suppressChangeEvents = false;
    RebuildPreviewFont(hwnd, state);
    UpdatePreviewText(hwnd, state, true);
}

bool ReadControlsIntoConfig(HWND hwnd, const SettingsWindowState& state, UClockConfig& outCfg, std::wstring& outError) {
    // [Advanced] 等の未編集項目を引き継ぐためベース設定をコピー
    outCfg = state.baseConfig;

    outCfg.pattern = GetControlText(hwnd, kIdPatternEdit);
    if (outCfg.pattern.empty()) {
        outError = L"表示書式パターンを入力してください。";
        return false;
    }

    HWND localeCombo = GetDlgItem(hwnd, kIdLocaleCombo);
    outCfg.locale = (localeCombo && SendMessageW(localeCombo, CB_GETCURSEL, 0, 0) == 1) ? L"en" : L"ja";

    int intervalMs = 500;
    if (!ParseIntOrFallback(GetControlText(hwnd, kIdIntervalEdit), 500, intervalMs) ||
        intervalMs < 100 || intervalMs > 60000) {
        outError = L"更新間隔は 100〜60000 の整数（ミリ秒）で入力してください。";
        return false;
    }
    outCfg.updateIntervalMs = intervalMs;

    outCfg.fontFamily = Trim(GetSelectedFontFamily(hwnd, state));

    double fontSize = 11.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdFontSizeEdit), 0.0, fontSize) || fontSize < 0.0 || fontSize > 72.0) {
        outError = L"フォントサイズは 0〜72 の数値で入力してください（0 で標準維持）。";
        return false;
    }
    outCfg.fontSize = fontSize;

    double lineHeight = 12.0;
    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdLineHeightEdit), 0.0, lineHeight) || lineHeight < 0.0 || lineHeight > 100.0) {
        outError = L"行間は 0〜100 の数値で入力してください（0 で自動）。";
        return false;
    }
    outCfg.lineHeight = lineHeight;

    HWND weightCombo = GetDlgItem(hwnd, kIdFontWeightCombo);
    outCfg.fontWeight = L"Normal";
    if (weightCombo) {
        const LRESULT sel = SendMessageW(weightCombo, CB_GETCURSEL, 0, 0);
        if (sel >= 0 && sel < static_cast<LRESULT>(std::size(kFontWeights))) {
            outCfg.fontWeight = kFontWeights[sel];
        }
    }

    if (!ParseDoubleOrFallback(GetControlText(hwnd, kIdMarginLeftEdit), 0.0, outCfg.marginLeft) ||
        !ParseDoubleOrFallback(GetControlText(hwnd, kIdMarginTopEdit), 0.0, outCfg.marginTop) ||
        !ParseDoubleOrFallback(GetControlText(hwnd, kIdMarginRightEdit), 0.0, outCfg.marginRight) ||
        !ParseDoubleOrFallback(GetControlText(hwnd, kIdMarginBottomEdit), 0.0, outCfg.marginBottom)) {
        outError = L"マージン（左・上・右・下）には数値を入力してください。";
        return false;
    }

    outCfg.relaxParentClip =
        (SendMessageW(GetDlgItem(hwnd, kIdRelaxClipCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);

    return true;
}

bool SaveAndApply(HWND hwnd, SettingsWindowState& state) {
    // 別の設定画面（クイックアクション等）で更新された項目を消さないよう最新値を再読み込み
    state.baseConfig = ConfigManager::Load(state.iniPath);

    UClockConfig cfg;
    std::wstring err;
    if (!ReadControlsIntoConfig(hwnd, state, cfg, err)) {
        MessageBoxW(hwnd, err.c_str(), L"UClock 設定エラー", MB_OK | MB_ICONWARNING);
        return false;
    }

    if (!ConfigManager::Save(state.iniPath, cfg)) {
        MessageBoxW(
            hwnd,
            L"uclock.ini の保存に失敗しました。\nフォルダに書き込み権限があるか確認してください。",
            L"UClock 保存エラー",
            MB_OK | MB_ICONERROR);
        return false;
    }

    // スタートアップ登録のショートカット作成／削除を反映
    const bool wantStartup =
        (SendMessageW(GetDlgItem(hwnd, kIdStartupCheck), BM_GETCHECK, 0, 0) == BST_CHECKED);
    const std::wstring exePath = ConfigManager::GetModuleDirectory(state.hInstance) + L"\\UClock.exe";
    if (!StartupManager::SetEnabled(exePath, wantStartup)) {
        MessageBoxW(
            hwnd,
            L"スタートアップ登録の更新に失敗しました。",
            L"UClock 警告",
            MB_OK | MB_ICONWARNING);
    }

    state.baseConfig = cfg;
    if (state.onConfigSaved) {
        state.onConfigSaved();
    }
    return true;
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

void BuildChildControls(HWND hwnd, SettingsWindowState& state) {
    auto S = [&](int px) { return state.Scale(px); };

    // システム標準の UI フォントを取得（日本語環境では Yu Gothic UI 等）
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        ncm.lfMessageFont.lfHeight = -MulDiv(21, static_cast<int>(state.dpi), 144);
        state.uiFont = CreateFontIndirectW(&ncm.lfMessageFont);

        LOGFONTW helpLf = ncm.lfMessageFont;
        helpLf.lfHeight = -MulDiv(9, static_cast<int>(state.dpi), 72);
        state.helpFont = CreateFontIndirectW(&helpLf);
    } else {
        state.uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        state.helpFont = state.uiFont;
    }

    state.previewBgBrush = CreateSolidBrush(RGB(32, 32, 32));

    const int margin = S(14);
    const int contentW = S(492);
    int y = S(12);

    // 1. リアルタイムプレビュー枠
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"表示プレビュー",
        BS_GROUPBOX, 0, margin, y, contentW, S(78), 0, state.uiFont);

    CreateChild(
        hwnd, state.hInstance, L"STATIC", L"",
        SS_OWNERDRAW, WS_EX_STATICEDGE,
        margin + S(14), y + S(22), contentW - S(28), S(44), kIdPreviewText, state.uiFont);

    y += S(88);

    // 2. 書式設定グループ
    const int fmtGroupY = y;
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"表示書式設定",
        BS_GROUPBOX, 0, margin, fmtGroupY, contentW, S(162), 0, state.uiFont);

    int innerY = fmtGroupY + S(24);
    const int labelX = margin + S(14);
    const int labelW = S(100);
    const int fieldX = labelX + labelW + S(6);
    const int fieldW = contentW - S(28) - labelW - S(6);

    // プリセット
    CreateChild(hwnd, state.hInstance, L"STATIC", L"プリセット:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    HWND presetCombo = CreateChild(
        hwnd, state.hInstance, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 0,
        fieldX, innerY, fieldW, S(200), kIdPresetCombo, state.uiFont);
    for (const auto& preset : kPresets) {
        SendMessageW(presetCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(preset.label));
    }
    innerY += S(30);

    // 書式パターン
    CreateChild(hwnd, state.hInstance, L"STATIC", L"書式パターン:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"EDIT", L"",
        ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
        fieldX, innerY, fieldW, S(24), kIdPatternEdit, state.uiFont);
    innerY += S(28);

    // 書式トークン早見表
    CreateChild(
        hwnd, state.hInstance, L"STATIC",
        L"トークン: yyyy/yy=年  mm/m=月  dd/d=日  ddd/dddd=曜日  HH/h=時  nn=分  ss=秒  tt=午前/午後  \\n=改行",
        SS_LEFT, 0, labelX, innerY, contentW - S(28), S(32), 0, state.helpFont);
    innerY += S(38);

    // 曜日言語 & 更新間隔
    CreateChild(hwnd, state.hInstance, L"STATIC", L"曜日・月の言語:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    HWND localeCombo = CreateChild(
        hwnd, state.hInstance, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 0,
        fieldX, innerY, S(130), S(100), kIdLocaleCombo, state.uiFont);
    SendMessageW(localeCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"日本語 (ja)"));
    SendMessageW(localeCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"英語 (en)"));

    CreateChild(hwnd, state.hInstance, L"STATIC", L"更新間隔(ms):", SS_LEFT, 0, fieldX + S(148), innerY + S(3), S(90), S(20), 0, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"EDIT", L"",
        ES_AUTOHSCROLL | ES_NUMBER | WS_TABSTOP, WS_EX_CLIENTEDGE,
        fieldX + S(242), innerY, fieldW - S(242), S(24), kIdIntervalEdit, state.uiFont);

    y += S(172);

    // 3. スタイル設定グループ
    const int styleGroupY = y;
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"見た目・スタイル設定",
        BS_GROUPBOX, 0, margin, styleGroupY, contentW, S(186), 0, state.uiFont);

    innerY = styleGroupY + S(24);

    // フォント選択（インストール済みフォントを各書体でオーナードロー表示）
    CreateChild(hwnd, state.hInstance, L"STATIC", L"フォント:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    HWND fontCombo = CreateChild(
        hwnd, state.hInstance, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_VSCROLL | WS_TABSTOP, 0,
        fieldX, innerY, fieldW, S(280), kIdFontFamilyCombo, state.uiFont);
    SendMessageW(fontCombo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), S(18));
    SendMessageW(fontCombo, CB_SETITEMHEIGHT, 0, S(24));

    state.fontEntries = CollectInstalledFonts(hwnd);
    for (const auto& entry : state.fontEntries) {
        const wchar_t* label = entry.name.empty() ? L"（標準フォントを維持）" : entry.name.c_str();
        SendMessageW(fontCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label));
    }
    innerY += S(30);

    // フォントサイズ & 行間
    CreateChild(hwnd, state.hInstance, L"STATIC", L"サイズ (0=標準):", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"EDIT", L"",
        ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
        fieldX, innerY, S(90), S(24), kIdFontSizeEdit, state.uiFont);

    CreateChild(hwnd, state.hInstance, L"STATIC", L"行間 px (0=自動):", SS_LEFT, 0, fieldX + S(112), innerY + S(3), S(105), S(20), 0, state.uiFont);
    CreateChild(
        hwnd, state.hInstance, L"EDIT", L"",
        ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
        fieldX + S(222), innerY, fieldW - S(222), S(24), kIdLineHeightEdit, state.uiFont);
    innerY += S(30);

    // 文字の太さ
    CreateChild(hwnd, state.hInstance, L"STATIC", L"文字の太さ:", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    HWND weightCombo = CreateChild(
        hwnd, state.hInstance, L"COMBOBOX", L"",
        CBS_DROPDOWNLIST | WS_TABSTOP, 0,
        fieldX, innerY, S(140), S(140), kIdFontWeightCombo, state.uiFont);
    for (const auto* wName : kFontWeights) {
        SendMessageW(weightCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wName));
    }
    innerY += S(30);

    // マージン (左 / 上 / 右 / 下)
    CreateChild(hwnd, state.hInstance, L"STATIC", L"余白 (左/上/右/下):", SS_LEFT, 0, labelX, innerY + S(3), labelW, S(20), 0, state.uiFont);
    const int mBoxW = S(68);
    const int mGap = S(10);
    CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 0, innerY, mBoxW, S(24), kIdMarginLeftEdit, state.uiFont);
    CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 1, innerY, mBoxW, S(24), kIdMarginTopEdit, state.uiFont);
    CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 2, innerY, mBoxW, S(24), kIdMarginRightEdit, state.uiFont);
    CreateChild(hwnd, state.hInstance, L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE, fieldX + (mBoxW + mGap) * 3, innerY, mBoxW, S(24), kIdMarginBottomEdit, state.uiFont);
    innerY += S(32);

    // 親コンテナのクリップ緩和
    CreateChild(
        hwnd, state.hInstance, L"BUTTON",
        L"親コンテナの高さ・余白制限を緩和する（細いタスクバーでの見切れ防止）",
        BS_AUTOCHECKBOX | WS_TABSTOP, 0,
        labelX, innerY, contentW - S(28), S(22), kIdRelaxClipCheck, state.uiFont);

    y += S(196);

    // スタートアップ自動起動チェックボックス（右クリックメニューと連動）
    CreateChild(
        hwnd, state.hInstance, L"BUTTON",
        L"Windows 起動時に UClock を自動起動する（スタートアップにショートカットを作成）",
        BS_AUTOCHECKBOX | WS_TABSTOP, 0,
        margin + S(4), y, contentW - S(8), S(22), kIdStartupCheck, state.uiFont);

    y += S(32);

    // 4. 下部ボタン行
    const int btnH = S(30);
    const int btnW = S(88);
    const int btnGap = S(8);

    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"既定に戻す",
        BS_PUSHBUTTON | WS_TABSTOP, 0,
        margin, y, S(100), btnH, kIdResetBtn, state.uiFont);

    const int rightEnd = margin + contentW;
    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"適用",
        BS_PUSHBUTTON | WS_TABSTOP, 0,
        rightEnd - btnW, y, btnW, btnH, kIdApplyBtn, state.uiFont);

    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"キャンセル",
        BS_PUSHBUTTON | WS_TABSTOP, 0,
        rightEnd - btnW * 2 - btnGap, y, btnW, btnH, IDCANCEL, state.uiFont);

    CreateChild(
        hwnd, state.hInstance, L"BUTTON", L"OK",
        BS_DEFPUSHBUTTON | WS_TABSTOP, 0,
        rightEnd - btnW * 3 - btnGap * 2, y, btnW, btnH, IDOK, state.uiFont);

    // 最下部の控えめなバージョン＆コピーライト表記
    y += btnH + S(10);
    CreateChild(
        hwnd, state.hInstance, L"STATIC", L"UClock v1.2.1  \u00A9 2026 chiroru",
        SS_RIGHT | SS_NOPREFIX, 0,
        margin, y, contentW, S(18), kIdCopyrightText, state.helpFont);
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<SettingsWindowState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        state = reinterpret_cast<SettingsWindowState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));

        // DPI 取得（Windows 10 1607+）
        state->dpi = GetDpiForWindow(hwnd);
        if (state->dpi == 0) {
            state->dpi = 96;
        }

        // クライアント領域を指定サイズに調整して画面中央へ配置
        RECT rc{ 0, 0, state->Scale(520), state->Scale(566) };
        const DWORD style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
        const DWORD exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
        AdjustWindowRectExForDpi(&rc, style, FALSE, exStyle, state->dpi);

        const int winW = rc.right - rc.left;
        const int winH = rc.bottom - rc.top;
        RECT workArea{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &workArea, 0);
        const int posX = workArea.left + ((workArea.right - workArea.left) - winW) / 2;
        const int posY = workArea.top + ((workArea.bottom - workArea.top) - winH) / 2;
        SetWindowPos(hwnd, HWND_TOP, posX, posY, winW, winH, SWP_NOACTIVATE);

        BuildChildControls(hwnd, *state);
        state->baseConfig = ConfigManager::Load(state->iniPath);
        PopulateControlsFromConfig(hwnd, *state, state->baseConfig);
        const std::wstring exePath = ConfigManager::GetModuleDirectory(state->hInstance) + L"\\UClock.exe";
        SendMessageW(
            GetDlgItem(hwnd, kIdStartupCheck),
            BM_SETCHECK,
            StartupManager::IsEnabled(exePath) ? BST_CHECKED : BST_UNCHECKED,
            0);

        SetTimer(hwnd, kPreviewTimerId, kPreviewTimerIntervalMs, nullptr);
        return 0;
    }

    case WM_TIMER:
        if (state && wParam == kPreviewTimerId) {
            UpdatePreviewText(hwnd, *state);
            return 0;
        }
        break;

    case WM_MEASUREITEM: {
        auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (mis && mis->CtlID == kIdFontFamilyCombo) {
            UINT dpi = state ? state->dpi : GetDpiForWindow(hwnd);
            if (dpi == 0) dpi = 96;
            mis->itemHeight = state
                ? static_cast<UINT>(state->Scale(24))
                : static_cast<UINT>(MulDiv(24, static_cast<int>(dpi) * 115, 96 * 100));
            return TRUE;
        }
        break;
    }

    case WM_DRAWITEM: {
        auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (state && dis && dis->CtlID == kIdPreviewText) {
            const int w = dis->rcItem.right - dis->rcItem.left;
            const int h = dis->rcItem.bottom - dis->rcItem.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dis->hDC);
                HBITMAP memBmp = CreateCompatibleBitmap(dis->hDC, w, h);
                if (memDc && memBmp) {
                    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

                    RECT localRc{ 0, 0, w, h };
                    FillRect(memDc, &localRc, state->previewBgBrush);

                    HFONT font = state->previewFont ? state->previewFont : state->uiFont;
                    HGDIOBJ oldFont = SelectObject(memDc, font);
                    SetTextColor(memDc, RGB(255, 255, 255));
                    SetBkMode(memDc, TRANSPARENT);

                    // 複数行でも縦方向がちょうど中央に収まるよう高さを事前計測
                    RECT calcRc = localRc;
                    const int textH = DrawTextW(
                        memDc,
                        state->previewText.c_str(),
                        static_cast<int>(state->previewText.size()),
                        &calcRc,
                        DT_CENTER | DT_NOPREFIX | DT_CALCRECT);

                    RECT drawRc = localRc;
                    drawRc.top = (h - textH) / 2;
                    drawRc.bottom = drawRc.top + textH;
                    DrawTextW(
                        memDc,
                        state->previewText.c_str(),
                        static_cast<int>(state->previewText.size()),
                        &drawRc,
                        DT_CENTER | DT_NOPREFIX);

                    SelectObject(memDc, oldFont);
                    BitBlt(dis->hDC, dis->rcItem.left, dis->rcItem.top, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                }
                if (memBmp) DeleteObject(memBmp);
                if (memDc) DeleteDC(memDc);
            }
            return TRUE;
        }
        if (state && dis && dis->CtlID == kIdFontFamilyCombo) {
            if (dis->itemID == static_cast<UINT>(-1)) {
                return TRUE;
            }

            const bool isSelected = (dis->itemState & ODS_SELECTED) != 0;
            const COLORREF bgColor = GetSysColor(isSelected ? COLOR_HIGHLIGHT : COLOR_WINDOW);
            const COLORREF textColor = GetSysColor(isSelected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);

            HBRUSH bgBrush = CreateSolidBrush(bgColor);
            FillRect(dis->hDC, &dis->rcItem, bgBrush);
            DeleteObject(bgBrush);

            if (dis->itemID < state->fontEntries.size()) {
                const FontEntry& entry = state->fontEntries[dis->itemID];
                const std::wstring displayText =
                    entry.name.empty() ? L"（標準フォントを維持）" : entry.name;
                HFONT itemFont = (entry.name.empty() || entry.isSymbol)
                    ? state->uiFont
                    : GetOrCreateComboItemFont(*state, entry.name);

                HGDIOBJ oldFont = SelectObject(dis->hDC, itemFont);
                SetTextColor(dis->hDC, textColor);
                SetBkMode(dis->hDC, TRANSPARENT);

                RECT textRect = dis->rcItem;
                textRect.left += state->Scale(5);
                textRect.right -= state->Scale(4);
                DrawTextW(
                    dis->hDC,
                    displayText.c_str(),
                    static_cast<int>(displayText.size()),
                    &textRect,
                    DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

                SelectObject(dis->hDC, oldFont);
            }

            if ((dis->itemState & ODS_FOCUS) != 0) {
                DrawFocusRect(dis->hDC, &dis->rcItem);
            }
            return TRUE;
        }
        break;
    }

    case WM_CTLCOLORSTATIC: {
        if (state && reinterpret_cast<HWND>(lParam) == GetDlgItem(hwnd, kIdCopyrightText)) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, RGB(115, 115, 115));
            SetBkMode(hdc, TRANSPARENT);
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
        }
        break;
    }

    case WM_COMMAND: {
        if (!state) break;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);

        if (id == IDOK && code == BN_CLICKED) {
            if (SaveAndApply(hwnd, *state)) {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        if (id == IDCANCEL && code == BN_CLICKED) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == kIdApplyBtn && code == BN_CLICKED) {
            SaveAndApply(hwnd, *state);
            return 0;
        }
        if (id == kIdResetBtn && code == BN_CLICKED) {
            UClockConfig defCfg;
            // [Advanced] は現状を維持しつつ書式・スタイルを既定値に戻す
            defCfg.targetElementName = state->baseConfig.targetElementName;
            defCfg.enableLog = state->baseConfig.enableLog;
            defCfg.dumpVisualTree = state->baseConfig.dumpVisualTree;
            PopulateControlsFromConfig(hwnd, *state, defCfg);
            return 0;
        }

        if (state->suppressChangeEvents) {
            return 0;
        }

        if (id == kIdPresetCombo && code == CBN_SELCHANGE) {
            HWND presetCombo = GetDlgItem(hwnd, kIdPresetCombo);
            const LRESULT sel = SendMessageW(presetCombo, CB_GETCURSEL, 0, 0);
            if (sel > 0 && sel < static_cast<LRESULT>(std::size(kPresets))) {
                state->suppressChangeEvents = true;
                SetWindowTextW(GetDlgItem(hwnd, kIdPatternEdit), kPresets[sel].pattern);
                const bool isEn = (_wcsicmp(kPresets[sel].locale, L"en") == 0);
                SendMessageW(GetDlgItem(hwnd, kIdLocaleCombo), CB_SETCURSEL, isEn ? 1 : 0, 0);
                state->suppressChangeEvents = false;
                UpdatePreviewText(hwnd, *state);
            }
            return 0;
        }

        if ((id == kIdPatternEdit && code == EN_CHANGE) ||
            (id == kIdLocaleCombo && code == CBN_SELCHANGE)) {
            UpdatePreviewText(hwnd, *state);
            return 0;
        }

        if ((id == kIdFontFamilyCombo && code == CBN_SELCHANGE) ||
            (id == kIdFontSizeEdit && code == EN_CHANGE) ||
            (id == kIdFontWeightCombo && code == CBN_SELCHANGE)) {
            RebuildPreviewFont(hwnd, *state);
            UpdatePreviewText(hwnd, *state, true);
            return 0;
        }
        break;
    }

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kPreviewTimerId);
        {
            std::lock_guard<std::mutex> lock(g_windowMutex);
            if (g_activeHwnd == hwnd) {
                g_activeHwnd = nullptr;
            }
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunSettingsUiThread(
    HINSTANCE hInstance,
    std::wstring iniPath,
    std::function<void()> onConfigSaved) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icc);

    HICON hBigIcon = static_cast<HICON>(LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXICON),
        GetSystemMetrics(SM_CYICON),
        LR_DEFAULTCOLOR));
    HICON hSmallIcon = static_cast<HICON>(LoadImageW(
        hInstance,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON),
        GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = hInstance;
    wc.hIcon = hBigIcon;
    wc.hIconSm = hSmallIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kSettingsWndClass;
    RegisterClassExW(&wc);

    auto state = std::make_unique<SettingsWindowState>();
    state->hInstance = hInstance;
    state->iniPath = std::move(iniPath);
    state->onConfigSaved = std::move(onConfigSaved);

    HWND hwnd = CreateWindowExW(
        WS_EX_DLGMODALFRAME,
        kSettingsWndClass,
        L"UClock - 時計書式の設定",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 520, 520,
        nullptr,
        nullptr,
        hInstance,
        state.get());

    if (!hwnd) {
        Logger::Error(L"設定ウィンドウの作成に失敗しました。");
        if (hBigIcon) DestroyIcon(hBigIcon);
        if (hSmallIcon) DestroyIcon(hSmallIcon);
        return;
    }

    if (hBigIcon) SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hBigIcon));
    if (hSmallIcon) SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hSmallIcon));

    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        g_activeHwnd = hwnd;
    }

    ShowWindow(hwnd, SW_SHOWNORMAL);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (hBigIcon) DestroyIcon(hBigIcon);
    if (hSmallIcon) DestroyIcon(hSmallIcon);
}

} // namespace

void SettingsWindow::OpenOrActivate(
    HINSTANCE hInstance,
    const std::wstring& iniPath,
    std::function<void()> onConfigSaved) {
    std::lock_guard<std::mutex> lock(g_windowMutex);

    // すでに開いている場合は前面にアクティブ化
    if (g_activeHwnd && IsWindow(g_activeHwnd)) {
        ShowWindow(g_activeHwnd, SW_RESTORE);
        SetForegroundWindow(g_activeHwnd);
        return;
    }

    if (g_uiThread.joinable()) {
        g_uiThread.join();
    }

    g_uiThread = std::thread(
        RunSettingsUiThread,
        hInstance,
        iniPath,
        std::move(onConfigSaved));
}

void SettingsWindow::CloseIfOpen() {
    HWND hwndToClose = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        hwndToClose = g_activeHwnd;
    }

    if (hwndToClose && IsWindow(hwndToClose)) {
        PostMessageW(hwndToClose, WM_CLOSE, 0, 0);
    }

    std::thread threadToJoin;
    {
        std::lock_guard<std::mutex> lock(g_windowMutex);
        if (g_uiThread.joinable()) {
            threadToJoin = std::move(g_uiThread);
        }
    }

    if (threadToJoin.joinable()) {
        threadToJoin.join();
    }
}

} // namespace uclock::loader
