#include "common/Config.h"
#include "common/ColorFormat.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <vector>

namespace uclock {

namespace {

std::wstring Trim(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    return s.substr(start, end - start);
}

std::wstring ToLower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

constexpr uint64_t kMaxIniFileBytes = 1024ull * 1024ull; // 1 MB 上限（巨大ファイルによるメモリ圧迫防止）
constexpr double kMinFontSize = 0.0;
constexpr double kMaxFontSize = 72.0;
constexpr double kMinLineHeight = 0.0;
constexpr double kMaxLineHeight = 120.0;
constexpr double kMinMarginPx = -64.0;
constexpr double kMaxMarginPx = 64.0;
constexpr size_t kMaxPatternLen = 256;
constexpr size_t kMaxIdentifierLen = 128;
constexpr size_t kMaxSnippetIconLen = 16;
constexpr size_t kMaxSnippetTextLen = 1024;

// 単一行 INI 値向けに制御文字（改行・NUL 等）を除去し、サロゲートペア境界を壊さず最大長へ丸める
std::wstring SanitizeSingleLine(const std::wstring& value, size_t maxLen) {
    std::wstring out;
    out.reserve(std::min(value.size(), maxLen));
    for (wchar_t ch : value) {
        if (ch < 0x20 || ch == 0x7F) {
            continue;
        }
        if (out.size() >= maxLen) {
            break;
        }
        out.push_back(ch);
    }
    // 末尾が単独の上位サロゲートで途切れないよう調整
    if (!out.empty() && out.back() >= 0xD800 && out.back() <= 0xDBFF) {
        out.pop_back();
    }
    return out;
}

std::wstring NormalizeLocale(const std::wstring& value) {
    if (_wcsicmp(value.c_str(), L"en") == 0) return L"en";
    return L"ja";
}

std::wstring NormalizeFontWeight(const std::wstring& value) {
    if (_wcsicmp(value.c_str(), L"Light") == 0) return L"Light";
    if (_wcsicmp(value.c_str(), L"Normal") == 0) return L"Normal";
    if (_wcsicmp(value.c_str(), L"Medium") == 0) return L"Medium";
    if (_wcsicmp(value.c_str(), L"SemiBold") == 0) return L"SemiBold";
    if (_wcsicmp(value.c_str(), L"Bold") == 0) return L"Bold";
    return L"Normal";
}

double SanitizeClampedDouble(double value, double minVal, double maxVal, double fallback) {
    if (!std::isfinite(value)) {
        return std::clamp(fallback, minVal, maxVal);
    }
    return std::clamp(value, minVal, maxVal);
}

// UTF-8（BOM有無）および UTF-16LE（BOM付）の両方に対応してテキストを読み込む
bool ReadTextFileAutoEncoding(const std::wstring& path, std::wstring& outText) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }

    const std::streampos endPos = ifs.tellg();
    if (endPos < 0 || static_cast<uint64_t>(endPos) > kMaxIniFileBytes) {
        return false;
    }
    ifs.seekg(0, std::ios::beg);

    std::vector<unsigned char> bytes(static_cast<size_t>(endPos));
    if (!bytes.empty()) {
        if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) {
            return false;
        }
    }

    if (bytes.empty()) {
        outText.clear();
        return true;
    }

    // UTF-16 LE BOM (FF FE)
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        const size_t wcharCount = (bytes.size() - 2) / 2;
        outText.resize(wcharCount);
        if (wcharCount > 0) {
            std::memcpy(outText.data(), bytes.data() + 2, wcharCount * sizeof(wchar_t));
        }
        return true;
    }

    // UTF-8 BOM (EF BB BF) をスキップ
    size_t offset = 0;
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        offset = 3;
    }

    const char* utf8Ptr = reinterpret_cast<const char*>(bytes.data() + offset);
    const int utf8Len = static_cast<int>(bytes.size() - offset);
    if (utf8Len <= 0) {
        outText.clear();
        return true;
    }

    int wideLen = MultiByteToWideChar(CP_UTF8, 0, utf8Ptr, utf8Len, nullptr, 0);
    if (wideLen <= 0) {
        // UTF-8 として解釈できない場合はシステム既定コードページにフォールバック
        wideLen = MultiByteToWideChar(CP_ACP, 0, utf8Ptr, utf8Len, nullptr, 0);
        if (wideLen <= 0) return false;
        outText.resize(static_cast<size_t>(wideLen));
        MultiByteToWideChar(CP_ACP, 0, utf8Ptr, utf8Len, outText.data(), wideLen);
        return true;
    }

    outText.resize(static_cast<size_t>(wideLen));
    MultiByteToWideChar(CP_UTF8, 0, utf8Ptr, utf8Len, outText.data(), wideLen);
    return true;
}

using IniMap = std::map<std::wstring, std::map<std::wstring, std::wstring>>;

IniMap ParseIni(const std::wstring& content) {
    IniMap data;
    std::wistringstream iss(content);
    std::wstring line;
    std::wstring currentSection;

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        const std::wstring trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == L';' || trimmed[0] == L'#') {
            continue;
        }
        if (trimmed.front() == L'[' && trimmed.back() == L']') {
            currentSection = ToLower(Trim(trimmed.substr(1, trimmed.size() - 2)));
            continue;
        }
        const size_t eqPos = trimmed.find(L'=');
        if (eqPos == std::wstring::npos) {
            continue;
        }
        const std::wstring key = ToLower(Trim(trimmed.substr(0, eqPos)));
        const std::wstring val = Trim(trimmed.substr(eqPos + 1));
        if (!key.empty()) {
            data[currentSection][key] = val;
        }
    }
    return data;
}

std::wstring GetStr(const IniMap& ini, const wchar_t* section, const wchar_t* key, const std::wstring& def) {
    auto sit = ini.find(ToLower(section));
    if (sit == ini.end()) return def;
    auto kit = sit->second.find(ToLower(key));
    if (kit == sit->second.end()) return def;
    return kit->second;
}

double GetDouble(const IniMap& ini, const wchar_t* section, const wchar_t* key, double def) {
    const std::wstring s = GetStr(ini, section, key, L"");
    if (s.empty()) return def;
    try {
        const double v = std::stod(s);
        return std::isfinite(v) ? v : def;
    } catch (...) {
        return def;
    }
}

int GetInt(const IniMap& ini, const wchar_t* section, const wchar_t* key, int def) {
    const std::wstring s = GetStr(ini, section, key, L"");
    if (s.empty()) return def;
    try {
        return std::stoi(s);
    } catch (...) {
        return def;
    }
}

std::wstring NormalizeWheelAction(const std::wstring& value, const wchar_t* fallback) {
    if (_wcsicmp(value.c_str(), L"None") == 0) return L"None";
    if (_wcsicmp(value.c_str(), L"Timer") == 0) return L"Timer";
    if (_wcsicmp(value.c_str(), L"Snippet") == 0) return L"Snippet";
    if (_wcsicmp(value.c_str(), L"Shortcut") == 0) return L"Shortcut";
    if (_wcsicmp(value.c_str(), L"Caffeine") == 0) return L"Caffeine";
    if (_wcsicmp(value.c_str(), L"Eyedropper") == 0) return L"Eyedropper";
    if (_wcsicmp(value.c_str(), L"WindowPin") == 0) return L"WindowPin";
    return fallback;
}

std::wstring NormalizeDoubleClickAction(const std::wstring& value) {
    if (_wcsicmp(value.c_str(), L"None") == 0) return L"None";
    if (_wcsicmp(value.c_str(), L"OpenSettings") == 0) return L"OpenSettings";
    if (_wcsicmp(value.c_str(), L"CopySnippet") == 0) return L"CopySnippet";
    if (_wcsicmp(value.c_str(), L"StartTimer") == 0) return L"StartTimer";
    if (_wcsicmp(value.c_str(), L"ExecuteShortcut") == 0) return L"ExecuteShortcut";
    if (_wcsicmp(value.c_str(), L"ToggleCaffeine") == 0) return L"ToggleCaffeine";
    if (_wcsicmp(value.c_str(), L"StartEyedropper") == 0) return L"StartEyedropper";
    if (_wcsicmp(value.c_str(), L"StartWindowPin") == 0) return L"StartWindowPin";
    return L"OpenSettings";
}

std::wstring NormalizeAccentColorMode(const std::wstring& value) {
    if (_wcsicmp(value.c_str(), L"Custom") == 0) return L"Custom";
    return L"System";
}

std::wstring NormalizeHexColor(const std::wstring& value) {
    std::wstring s = Trim(value);
    if (!s.empty() && s.front() == L'#') {
        s.erase(s.begin());
    }
    if (s.size() != 6) {
        return L"#0078D4";
    }
    for (wchar_t& ch : s) {
        if (!std::iswxdigit(ch)) {
            return L"#0078D4";
        }
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    return L"#" + s;
}

std::wstring NormalizeOptionalHexColor(const std::wstring& value) {
    std::wstring s = Trim(value);
    if (s.empty()) return {};
    if (s.front() == L'#') {
        s.erase(s.begin());
    }
    if (s.size() != 6) {
        return {};
    }
    for (wchar_t& ch : s) {
        if (!std::iswxdigit(ch)) {
            return {};
        }
        ch = static_cast<wchar_t>(std::towupper(ch));
    }
    return L"#" + s;
}

bool HasKey(const IniMap& ini, const wchar_t* section, const wchar_t* key) {
    auto sit = ini.find(ToLower(section));
    if (sit == ini.end()) return false;
    return sit->second.find(ToLower(key)) != sit->second.end();
}

// UTF-16 -> UTF-8 変換
std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int sizeNeeded = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (sizeNeeded <= 0) return {};
    std::string utf8(static_cast<size_t>(sizeNeeded), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), sizeNeeded, nullptr, nullptr);
    return utf8;
}

// 見やすい数値表記へフォーマット（例: 11.0 / 12.5 / 0）
std::wstring FormatNumber(double value, bool alwaysDecimal) {
    if (!std::isfinite(value)) {
        value = 0.0;
    }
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

} // namespace

std::wstring ConfigManager::GetModuleDirectory(HMODULE moduleHandle) {
    std::vector<wchar_t> buffer(MAX_PATH, L'\0');
    DWORD len = GetModuleFileNameW(moduleHandle, buffer.data(), static_cast<DWORD>(buffer.size()));
    while (len == buffer.size() && buffer.size() < 32768) {
        buffer.resize(buffer.size() * 2, L'\0');
        len = GetModuleFileNameW(moduleHandle, buffer.data(), static_cast<DWORD>(buffer.size()));
    }
    std::wstring fullPath(buffer.data(), len);
    const size_t pos = fullPath.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L".";
    }
    return fullPath.substr(0, pos);
}

std::wstring ConfigManager::GetIniPath(HMODULE moduleHandle) {
    return GetModuleDirectory(moduleHandle) + L"\\uclock.ini";
}

UClockConfig ConfigManager::Load(const std::wstring& iniPath) {
    UClockConfig cfg;

    std::wstring content;
    if (!ReadTextFileAutoEncoding(iniPath, content)) {
        return cfg;
    }

    const IniMap ini = ParseIni(content);

    // [Format]
    cfg.pattern = SanitizeSingleLine(GetStr(ini, L"Format", L"Pattern", cfg.pattern), kMaxPatternLen);
    cfg.locale = NormalizeLocale(GetStr(ini, L"Format", L"Locale", cfg.locale));
    cfg.updateIntervalMs = std::clamp(GetInt(ini, L"Format", L"UpdateIntervalMs", cfg.updateIntervalMs), 100, 60000);

    // [Style]
    cfg.fontFamily = SanitizeSingleLine(GetStr(ini, L"Style", L"FontFamily", cfg.fontFamily), kMaxIdentifierLen);
    cfg.fontSize = SanitizeClampedDouble(GetDouble(ini, L"Style", L"FontSize", cfg.fontSize), kMinFontSize, kMaxFontSize, cfg.fontSize);
    cfg.lineHeight = SanitizeClampedDouble(GetDouble(ini, L"Style", L"LineHeight", cfg.lineHeight), kMinLineHeight, kMaxLineHeight, cfg.lineHeight);
    cfg.fontWeight = NormalizeFontWeight(GetStr(ini, L"Style", L"FontWeight", cfg.fontWeight));
    cfg.marginLeft = SanitizeClampedDouble(GetDouble(ini, L"Style", L"MarginLeft", cfg.marginLeft), kMinMarginPx, kMaxMarginPx, cfg.marginLeft);
    cfg.marginTop = SanitizeClampedDouble(GetDouble(ini, L"Style", L"MarginTop", cfg.marginTop), kMinMarginPx, kMaxMarginPx, cfg.marginTop);
    cfg.marginRight = SanitizeClampedDouble(GetDouble(ini, L"Style", L"MarginRight", cfg.marginRight), kMinMarginPx, kMaxMarginPx, cfg.marginRight);
    cfg.marginBottom = SanitizeClampedDouble(GetDouble(ini, L"Style", L"MarginBottom", cfg.marginBottom), kMinMarginPx, kMaxMarginPx, cfg.marginBottom);
    cfg.relaxParentClip = (GetInt(ini, L"Style", L"RelaxParentClip", 1) != 0);
    cfg.reserveBadgeSpace = (GetInt(ini, L"Style", L"ReserveBadgeSpace", 1) != 0);

    // [QuickAction]
    cfg.doubleClickAction = NormalizeDoubleClickAction(
        GetStr(ini, L"QuickAction", L"DoubleClickAction", cfg.doubleClickAction));
    cfg.doubleClickSuppressNotification =
        (GetInt(ini, L"QuickAction", L"DoubleClickSuppressNotification", 1) != 0);
    cfg.timerMinutes = std::clamp(GetInt(ini, L"QuickAction", L"TimerMinutes", cfg.timerMinutes), 1, 180);
    cfg.wheelUpAction = NormalizeWheelAction(GetStr(ini, L"QuickAction", L"WheelUpAction", L"None"), L"None");
    cfg.wheelDownAction = NormalizeWheelAction(GetStr(ini, L"QuickAction", L"WheelDownAction", L"None"), L"None");
    cfg.wheelStepMinutes = std::clamp(GetInt(ini, L"QuickAction", L"WheelStepMinutes", cfg.wheelStepMinutes), 1, 60);
    cfg.enableTimerNotification = (GetInt(ini, L"QuickAction", L"EnableTimerNotification", 1) != 0);
    cfg.confirmTimerCancel = (GetInt(ini, L"QuickAction", L"ConfirmTimerCancel", 0) != 0);
    cfg.snippetLoop = (GetInt(ini, L"QuickAction", L"SnippetLoop", 0) != 0);

    // 定型テキスト（1〜5パターン）読み込み
    if (HasKey(ini, L"QuickAction", L"SnippetCount") ||
        HasKey(ini, L"QuickAction", L"Snippet1Text") ||
        HasKey(ini, L"QuickAction", L"Snippet1Icon")) {
        const int count = std::clamp(
            GetInt(ini, L"QuickAction", L"SnippetCount", 1),
            kMinSnippetSlots,
            kMaxSnippetSlots);
        cfg.snippetSlots.clear();
        for (int i = 1; i <= count; ++i) {
            const std::wstring iconKey = L"Snippet" + std::to_wstring(i) + L"Icon";
            const std::wstring textKey = L"Snippet" + std::to_wstring(i) + L"Text";
            SnippetSlot slot;
            const std::wstring rawIcon = SanitizeSingleLine(
                GetStr(ini, L"QuickAction", iconKey.c_str(), L""), kMaxSnippetIconLen);
            slot.icon = rawIcon.empty() ? ((i == 1) ? L"\uE823" : L"\uE8C8") : rawIcon;
            slot.text = SanitizeSingleLine(
                GetStr(ini, L"QuickAction", textKey.c_str(), (i == 1) ? L"yyyy/mm/dd(ddd) HH:nn:ss" : L""),
                kMaxSnippetTextLen);
            cfg.snippetSlots.push_back(std::move(slot));
        }
    }

    cfg.shortcutKeys = SanitizeSingleLine(
        GetStr(ini, L"QuickAction", L"ShortcutKeys", cfg.shortcutKeys), kMaxIdentifierLen);
    if (cfg.shortcutKeys.empty()) {
        cfg.shortcutKeys = L"Win+Tab";
    }
    cfg.chargeThreshold = std::clamp(
        GetInt(ini, L"QuickAction", L"ChargeThreshold", cfg.chargeThreshold),
        60,
        2400);
    cfg.chargePreventRepeat = (GetInt(ini, L"QuickAction", L"ChargePreventRepeat", 1) != 0);
    cfg.accentColorMode = NormalizeAccentColorMode(
        GetStr(ini, L"QuickAction", L"AccentColorMode", cfg.accentColorMode));
    cfg.accentColorHex = NormalizeHexColor(
        GetStr(ini, L"QuickAction", L"AccentColor", cfg.accentColorHex));
    cfg.caffeineMaxMinutes = std::clamp(
        GetInt(ini, L"QuickAction", L"CaffeineMaxMinutes", cfg.caffeineMaxMinutes),
        0,
        1440);
    cfg.eyedropperAutoCopy = (GetInt(ini, L"QuickAction", L"EyedropperAutoCopy", 1) != 0);
    cfg.eyedropperLoop = (GetInt(ini, L"QuickAction", L"EyedropperLoop", 0) != 0);
    cfg.eyedropperShowMagnifier = (GetInt(ini, L"QuickAction", L"EyedropperShowMagnifier", 0) != 0);
    cfg.eyedropperCopyFormat = NormalizeEyedropperColorFormat(
        GetStr(ini, L"QuickAction", L"EyedropperCopyFormat", cfg.eyedropperCopyFormat));
    for (int i = 0; i < kColorPaletteSlots; ++i) {
        const std::wstring key = L"ColorPalette" + std::to_wstring(i + 1);
        cfg.colorPalette[static_cast<size_t>(i)] =
            NormalizeOptionalHexColor(GetStr(ini, L"QuickAction", key.c_str(), L""));
    }

    cfg.menuShowSnippet = (GetInt(ini, L"QuickAction", L"MenuShowSnippet", 0) != 0);
    cfg.menuShowTimer = (GetInt(ini, L"QuickAction", L"MenuShowTimer", 1) != 0);
    cfg.menuShowShortcut = (GetInt(ini, L"QuickAction", L"MenuShowShortcut", 0) != 0);
    cfg.menuShowCaffeine = (GetInt(ini, L"QuickAction", L"MenuShowCaffeine", 0) != 0);
    cfg.menuShowEyedropper = (GetInt(ini, L"QuickAction", L"MenuShowEyedropper", 0) != 0);
    cfg.menuShowWindowPin = (GetInt(ini, L"QuickAction", L"MenuShowWindowPin", 0) != 0);
    cfg.windowPinAllowMultiple = (GetInt(ini, L"QuickAction", L"WindowPinAllowMultiple", 0) != 0);

    // [Advanced]
    cfg.targetElementName = SanitizeSingleLine(
        GetStr(ini, L"Advanced", L"TargetElementName", L""), kMaxIdentifierLen);
    cfg.enableLog = (GetInt(ini, L"Advanced", L"EnableLog", 0) != 0);
    cfg.dumpVisualTree = (GetInt(ini, L"Advanced", L"DumpVisualTree", 0) != 0);

    return cfg;
}

bool ConfigManager::Save(const std::wstring& iniPath, const UClockConfig& cfg) {
    const std::wstring normUp = NormalizeWheelAction(cfg.wheelUpAction, L"None");
    const std::wstring normDown = NormalizeWheelAction(cfg.wheelDownAction, L"None");

    std::vector<SnippetSlot> slotsToSave = cfg.snippetSlots;
    if (slotsToSave.empty()) {
        slotsToSave.push_back({ L"\uE823", L"yyyy/mm/dd(ddd) HH:nn:ss" });
    }
    if (static_cast<int>(slotsToSave.size()) > kMaxSnippetSlots) {
        slotsToSave.resize(static_cast<size_t>(kMaxSnippetSlots));
    }

    const std::wstring safePattern = SanitizeSingleLine(cfg.pattern, kMaxPatternLen);
    const std::wstring safeLocale = NormalizeLocale(cfg.locale);
    const std::wstring safeFontFamily = SanitizeSingleLine(cfg.fontFamily, kMaxIdentifierLen);
    const double safeFontSize = SanitizeClampedDouble(cfg.fontSize, kMinFontSize, kMaxFontSize, 11.0);
    const double safeLineHeight = SanitizeClampedDouble(cfg.lineHeight, kMinLineHeight, kMaxLineHeight, 12.0);
    const std::wstring safeFontWeight = NormalizeFontWeight(cfg.fontWeight);
    const double safeMarginLeft = SanitizeClampedDouble(cfg.marginLeft, kMinMarginPx, kMaxMarginPx, 0.0);
    const double safeMarginTop = SanitizeClampedDouble(cfg.marginTop, kMinMarginPx, kMaxMarginPx, 0.0);
    const double safeMarginRight = SanitizeClampedDouble(cfg.marginRight, kMinMarginPx, kMaxMarginPx, 0.0);
    const double safeMarginBottom = SanitizeClampedDouble(cfg.marginBottom, kMinMarginPx, kMaxMarginPx, 0.0);
    const std::wstring safeShortcut = SanitizeSingleLine(cfg.shortcutKeys, kMaxIdentifierLen);
    const std::wstring safeTargetElem = SanitizeSingleLine(cfg.targetElementName, kMaxIdentifierLen);

    std::wostringstream oss;
    oss << L"; ==============================================================================\r\n"
        << L"; UClock ポータブル設定ファイル (UTF-8)\r\n"
        << L"; 右クリックメニュー「時計書式の設定...」または手動編集→「設定を再読み込み」で反映されます。\r\n"
        << L"; ==============================================================================\r\n\r\n"
        << L"[Format]\r\n"
        << L"; 表示書式（改行は \\n を使用）\r\n"
        << L"Pattern=" << safePattern << L"\r\n"
        << L"; 曜日の表記言語 (ja = 日〜土 / en = Sun〜Sat)\r\n"
        << L"Locale=" << safeLocale << L"\r\n"
        << L"; 更新間隔（ミリ秒: 100〜60000）\r\n"
        << L"UpdateIntervalMs=" << std::clamp(cfg.updateIntervalMs, 100, 60000) << L"\r\n\r\n"
        << L"[Style]\r\n"
        << L"; フォント名（空欄の場合は Windows 標準フォントを維持）\r\n"
        << L"FontFamily=" << safeFontFamily << L"\r\n"
        << L"; フォントサイズ（pt相当、0以下で変更しない）\r\n"
        << L"FontSize=" << FormatNumber(safeFontSize, true) << L"\r\n"
        << L"; 行間（px単位、0以下で自動）\r\n"
        << L"LineHeight=" << FormatNumber(safeLineHeight, true) << L"\r\n"
        << L"; 文字の太さ (Light / Normal / Medium / SemiBold / Bold)\r\n"
        << L"FontWeight=" << safeFontWeight << L"\r\n"
        << L"; テキストの上下左右マージン（px）\r\n"
        << L"MarginLeft=" << FormatNumber(safeMarginLeft, false) << L"\r\n"
        << L"MarginTop=" << FormatNumber(safeMarginTop, false) << L"\r\n"
        << L"MarginRight=" << FormatNumber(safeMarginRight, false) << L"\r\n"
        << L"MarginBottom=" << FormatNumber(safeMarginBottom, false) << L"\r\n"
        << L"; 親コンテナの最大高さ・余白制限を自動緩和する (1=有効 / 0=無効)\r\n"
        << L"RelaxParentClip=" << (cfg.relaxParentClip ? 1 : 0) << L"\r\n"
        << L"; ステータスバッジ用の余白を常に確保する (1=横揺れ防止 / 0=自然幅＋開閉アニメーション)\r\n"
        << L"ReserveBadgeSpace=" << (cfg.reserveBadgeSpace ? 1 : 0) << L"\r\n\r\n"
        << L"[QuickAction]\r\n"
        << L"; ダブルクリック時の動作 (None / OpenSettings / CopySnippet / StartTimer / ExecuteShortcut / ToggleCaffeine / StartEyedropper / StartWindowPin)\r\n"
        << L"DoubleClickAction=" << NormalizeDoubleClickAction(cfg.doubleClickAction) << L"\r\n"
        << L"; ダブルクリック時の操作を優先させる (1=有効 / 0=無効)\r\n"
        << L"DoubleClickSuppressNotification=" << (cfg.doubleClickSuppressNotification ? 1 : 0) << L"\r\n"
        << L"; 上／下スクロール時の割り当て (None / Timer / Snippet / Shortcut / Caffeine / Eyedropper / WindowPin)\r\n"
        << L"WheelUpAction=" << normUp << L"\r\n"
        << L"WheelDownAction=" << normDown << L"\r\n"
        << L"; タイマー既定時間（分: 1〜180）\r\n"
        << L"TimerMinutes=" << std::clamp(cfg.timerMinutes, 1, 180) << L"\r\n"
        << L"; ホイール 1 目盛りあたりの時間増減（分: 1〜60）\r\n"
        << L"WheelStepMinutes=" << std::clamp(cfg.wheelStepMinutes, 1, 60) << L"\r\n"
        << L"; タイマー終了時に Windows 通知センターへ通知する (1=有効 / 0=無効)\r\n"
        << L"EnableTimerNotification=" << (cfg.enableTimerNotification ? 1 : 0) << L"\r\n"
        << L"; タイマー停止時に確認ダイアログを表示する (1=有効 / 0=無効)\r\n"
        << L"ConfirmTimerCancel=" << (cfg.confirmTimerCancel ? 1 : 0) << L"\r\n"
        << L"; 定型テキストの末尾から先頭へループする (1=ループ / 0=末尾で停止)\r\n"
        << L"SnippetLoop=" << (cfg.snippetLoop ? 1 : 0) << L"\r\n"
        << L"; 定型テキスト件数（1〜5）および各アイコン・本文（改行は \\n）\r\n"
        << L"SnippetCount=" << slotsToSave.size() << L"\r\n";

    for (size_t i = 0; i < slotsToSave.size(); ++i) {
        const size_t num = i + 1;
        const std::wstring cleanIcon = SanitizeSingleLine(slotsToSave[i].icon, kMaxSnippetIconLen);
        const std::wstring icon = cleanIcon.empty() ? ((num == 1) ? L"\uE823" : L"\uE8C8") : cleanIcon;
        const std::wstring cleanText = SanitizeSingleLine(slotsToSave[i].text, kMaxSnippetTextLen);
        oss << L"Snippet" << num << L"Icon=" << icon << L"\r\n"
            << L"Snippet" << num << L"Text=" << cleanText << L"\r\n";
    }

    oss << L"; ショートカットキー割り当て（例: Win+Tab, Win+Shift+S）\r\n"
        << L"ShortcutKeys=" << (safeShortcut.empty() ? L"Win+Tab" : safeShortcut) << L"\r\n"
        << L"; チャージしきい値（delta累積値: 60〜2400、既定480=4ノッチ相当、ショートカット・カフェイン共通）\r\n"
        << L"ChargeThreshold=" << std::clamp(cfg.chargeThreshold, 60, 2400) << L"\r\n"
        << L"; チャージ発火後にカーソルを外すまで連続発動を防止する (1=有効 / 0=無効)\r\n"
        << L"ChargePreventRepeat=" << (cfg.chargePreventRepeat ? 1 : 0) << L"\r\n"
        << L"; アクセントカラー設定 (System=Windows標準 / Custom=カスタム色)\r\n"
        << L"AccentColorMode=" << NormalizeAccentColorMode(cfg.accentColorMode) << L"\r\n"
        << L"; カスタムアクセントカラー (#RRGGBB)\r\n"
        << L"AccentColor=" << NormalizeHexColor(cfg.accentColorHex) << L"\r\n"
        << L"; カフェイン（スリープ抑止）最大有効時間（分: 0=無制限, 30〜300、既定60=1時間）\r\n"
        << L"CaffeineMaxMinutes=" << std::clamp(cfg.caffeineMaxMinutes, 0, 1440) << L"\r\n"
        << L"; スポイトで色を取得したときに自動でクリップボードへコピーする (1=有効 / 0=無効)\r\n"
        << L"EyedropperAutoCopy=" << (cfg.eyedropperAutoCopy ? 1 : 0) << L"\r\n"
        << L"; スポイトのパレット末尾から先頭へループする (1=ループ / 0=末尾で停止)\r\n"
        << L"EyedropperLoop=" << (cfg.eyedropperLoop ? 1 : 0) << L"\r\n"
        << L"; スポイト時に標準で拡大鏡を表示する (0=Shift押下中のみ表示 / 1=常時表示)\r\n"
        << L"EyedropperShowMagnifier=" << (cfg.eyedropperShowMagnifier ? 1 : 0) << L"\r\n"
        << L"; スポイトのコピー書式 (Hex / HexLiteral / Rgb / Hsl / Hsv / CssModernRgb)\r\n"
        << L"EyedropperCopyFormat=" << NormalizeEyedropperColorFormat(cfg.eyedropperCopyFormat) << L"\r\n"
        << L"; スポイトのカラーパレット（5色: #RRGGBB または空欄）\r\n";

    for (int i = 0; i < kColorPaletteSlots; ++i) {
        const std::wstring normHex = NormalizeOptionalHexColor(cfg.colorPalette[static_cast<size_t>(i)]);
        oss << L"ColorPalette" << (i + 1) << L"=" << normHex << L"\r\n";
    }

    oss << L"; コンテキストメニューへの各機能表示 (1=表示 / 0=非表示)\r\n"
        << L"MenuShowSnippet=" << (cfg.menuShowSnippet ? 1 : 0) << L"\r\n"
        << L"MenuShowTimer=" << (cfg.menuShowTimer ? 1 : 0) << L"\r\n"
        << L"MenuShowShortcut=" << (cfg.menuShowShortcut ? 1 : 0) << L"\r\n"
        << L"MenuShowCaffeine=" << (cfg.menuShowCaffeine ? 1 : 0) << L"\r\n"
        << L"MenuShowEyedropper=" << (cfg.menuShowEyedropper ? 1 : 0) << L"\r\n"
        << L"MenuShowWindowPin=" << (cfg.menuShowWindowPin ? 1 : 0) << L"\r\n"
        << L"; 複数ウィンドウの同時ピン留めを許可する (0=1件まで / 1=最大3件)\r\n"
        << L"WindowPinAllowMultiple=" << (cfg.windowPinAllowMultiple ? 1 : 0) << L"\r\n\r\n"
        << L"[Advanced]\r\n"
        << L"; 特定の XAML 要素名を手動指定する場合に設定（通常は空欄）\r\n"
        << L"TargetElementName=" << safeTargetElem << L"\r\n"
        << L"; デバッグログを uclock.log へ出力する (1=有効 / 0=無効)\r\n"
        << L"EnableLog=" << (cfg.enableLog ? 1 : 0) << L"\r\n"
        << L"; XAML ビジュアルツリー要素名をログへダンプする (1=有効 / 0=無効)\r\n"
        << L"DumpVisualTree=" << (cfg.dumpVisualTree ? 1 : 0) << L"\r\n";

    const std::string utf8 = WideToUtf8(oss.str());
    std::ofstream ofs(iniPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return false;
    }
    ofs.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
    return ofs.good();
}

bool ConfigManager::EnsureDefaultIniExists(
    const std::wstring& iniPath,
    HMODULE moduleHandle,
    int resourceId) {
    // すでに設定ファイルが存在する場合は既存設定を保護して何もしない
    if (GetFileAttributesW(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return true;
    }

    // 埋め込み RCDATA リソースからデフォルト uclock.ini を書き出す
    if (moduleHandle && resourceId > 0) {
        HRSRC hRes = FindResourceW(moduleHandle, MAKEINTRESOURCEW(resourceId), RT_RCDATA);
        if (hRes) {
            HGLOBAL hData = LoadResource(moduleHandle, hRes);
            const DWORD size = SizeofResource(moduleHandle, hRes);
            if (hData && size > 0) {
                const void* ptr = LockResource(hData);
                if (ptr) {
                    std::ofstream ofs(iniPath, std::ios::binary | std::ios::trunc);
                    if (ofs.is_open()) {
                        ofs.write(static_cast<const char*>(ptr), static_cast<std::streamsize>(size));
                        if (ofs.good()) {
                            return true;
                        }
                    }
                }
            }
        }
    }

    // リソース取得不可時は構造体のデフォルト値から生成する
    return Save(iniPath, UClockConfig{});
}

} // namespace uclock
