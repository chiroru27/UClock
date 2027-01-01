#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include "common/ClockFormatter.h"
#include "common/ColorFormat.h"
#include "common/Config.h"
#include "common/IpcProtocol.h"
#include "loader/ShortcutExecutor.h"
#include "loader/UpdateChecker.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace uclock;

struct SuiteCounters {
    int checks = 0;
    int failures = 0;
};

SuiteCounters g_suite{};
int g_totalSuites = 0;
int g_failedSuites = 0;
int g_totalChecks = 0;

void RecordFailure(const char* expr, const char* file, int line, const std::string& detail = {}) {
    ++g_suite.failures;
    if (detail.empty()) {
        std::printf("  [FAIL] %s:%d: %s\n", file, line, expr);
    } else {
        std::printf("  [FAIL] %s:%d: %s (%s)\n", file, line, expr, detail.c_str());
    }
}

#define CHECK(expr)                                                   \
    do {                                                              \
        ++g_suite.checks;                                             \
        if (!(expr)) {                                                \
            RecordFailure(#expr, __FILE__, __LINE__);                 \
        }                                                             \
    } while (false)

#define CHECK_EQ(actual, expected)                                    \
    do {                                                              \
        ++g_suite.checks;                                             \
        const auto _a = (actual);                                     \
        const auto _e = (expected);                                   \
        if (!(_a == _e)) {                                            \
            RecordFailure(#actual " == " #expected, __FILE__, __LINE__); \
        }                                                             \
    } while (false)

#define CHECK_NEAR(actual, expected, eps)                             \
    do {                                                              \
        ++g_suite.checks;                                             \
        const double _a = static_cast<double>(actual);                \
        const double _e = static_cast<double>(expected);              \
        if (!std::isfinite(_a) || std::fabs(_a - _e) > (eps)) {       \
            char _buf[128]{};                                         \
            std::snprintf(_buf, sizeof(_buf), "actual=%.4f expected=%.4f eps=%.4f", _a, _e, static_cast<double>(eps)); \
            RecordFailure(#actual " ~= " #expected, __FILE__, __LINE__, _buf); \
        }                                                             \
    } while (false)

// テスト終了時に一時 INI ファイルを必ず削除する RAII ガード
class TempIniFile {
public:
    explicit TempIniFile(const wchar_t* tag) {
        wchar_t tempDir[MAX_PATH]{};
        GetTempPathW(ARRAYSIZE(tempDir), tempDir);
        wchar_t pathBuf[MAX_PATH]{};
        static int seq = 0;
        ++seq;
        std::swprintf(
            pathBuf,
            ARRAYSIZE(pathBuf),
            L"%sUClockTest_%lu_%d_%s.ini",
            tempDir,
            static_cast<unsigned long>(GetCurrentProcessId()),
            seq,
            tag);
        path_ = pathBuf;
        DeleteFileW(path_.c_str());
    }

    ~TempIniFile() {
        if (!path_.empty()) {
            DeleteFileW(path_.c_str());
        }
    }

    const std::wstring& Path() const { return path_; }

    bool WriteRawBytes(const std::vector<unsigned char>& bytes) const {
        std::ofstream ofs(path_, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) return false;
        if (!bytes.empty()) {
            ofs.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        return ofs.good();
    }

    bool WriteUtf8(const std::string& utf8, bool withBom = false) const {
        std::vector<unsigned char> bytes;
        if (withBom) {
            bytes.push_back(0xEF);
            bytes.push_back(0xBB);
            bytes.push_back(0xBF);
        }
        bytes.insert(bytes.end(), utf8.begin(), utf8.end());
        return WriteRawBytes(bytes);
    }

    bool WriteUtf16LeBom(const std::wstring& content) const {
        std::vector<unsigned char> bytes;
        bytes.reserve(2 + content.size() * sizeof(wchar_t));
        bytes.push_back(0xFF);
        bytes.push_back(0xFE);
        const auto* raw = reinterpret_cast<const unsigned char*>(content.data());
        bytes.insert(bytes.end(), raw, raw + content.size() * sizeof(wchar_t));
        return WriteRawBytes(bytes);
    }

private:
    std::wstring path_;
};

bool IsCanonicalHexOrEmpty(const std::wstring& s) {
    if (s.empty()) return true;
    if (s.size() != 7 || s[0] != L'#') return false;
    for (size_t i = 1; i < 7; ++i) {
        const wchar_t c = s[i];
        const bool ok = (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'F');
        if (!ok) return false;
    }
    return true;
}

bool IsValidWheelAction(const std::wstring& s) {
    return s == L"None" || s == L"Timer" || s == L"Snippet" || s == L"Shortcut" ||
           s == L"Caffeine" || s == L"Eyedropper" || s == L"WindowPin";
}

bool IsValidDoubleClickAction(const std::wstring& s) {
    return s == L"None" || s == L"OpenSettings" || s == L"CopySnippet" ||
           s == L"StartTimer" || s == L"ExecuteShortcut" || s == L"ToggleCaffeine" ||
           s == L"StartEyedropper" || s == L"StartWindowPin";
}

bool IsValidEyedropperFormatName(const std::wstring& s) {
    return s == L"Hex" || s == L"HexLiteral" || s == L"Rgb" ||
           s == L"Hsl" || s == L"Hsv" || s == L"CssModernRgb";
}

bool IsValidFontWeightName(const std::wstring& s) {
    return s == L"Light" || s == L"Normal" || s == L"Medium" || s == L"SemiBold" || s == L"Bold";
}

bool HasNoControlChars(const std::wstring& s) {
    for (wchar_t ch : s) {
        if (ch < 0x20 || ch == 0x7F) return false;
    }
    return true;
}

// UClockConfig の安全性不変条件を丸ごと検証するヘルパー
void VerifyConfigInvariants(const UClockConfig& cfg) {
    CHECK(cfg.pattern.size() <= 256 && HasNoControlChars(cfg.pattern));
    CHECK(cfg.locale == L"ja" || cfg.locale == L"en");
    CHECK(cfg.updateIntervalMs >= 100 && cfg.updateIntervalMs <= 60000);
    CHECK(cfg.fontFamily.size() <= 128 && HasNoControlChars(cfg.fontFamily));
    CHECK(std::isfinite(cfg.fontSize) && cfg.fontSize >= 0.0 && cfg.fontSize <= 72.0);
    CHECK(std::isfinite(cfg.lineHeight) && cfg.lineHeight >= 0.0 && cfg.lineHeight <= 120.0);
    CHECK(IsValidFontWeightName(cfg.fontWeight));
    CHECK(std::isfinite(cfg.marginLeft) && cfg.marginLeft >= -64.0 && cfg.marginLeft <= 64.0);
    CHECK(std::isfinite(cfg.marginTop) && cfg.marginTop >= -64.0 && cfg.marginTop <= 64.0);
    CHECK(std::isfinite(cfg.marginRight) && cfg.marginRight >= -64.0 && cfg.marginRight <= 64.0);
    CHECK(std::isfinite(cfg.marginBottom) && cfg.marginBottom >= -64.0 && cfg.marginBottom <= 64.0);
    CHECK(cfg.timerMinutes >= 1 && cfg.timerMinutes <= 180);
    CHECK(cfg.wheelStepMinutes >= 1 && cfg.wheelStepMinutes <= 60);
    CHECK(IsValidDoubleClickAction(cfg.doubleClickAction));
    CHECK(IsValidWheelAction(cfg.wheelUpAction));
    CHECK(IsValidWheelAction(cfg.wheelDownAction));
    CHECK(static_cast<int>(cfg.snippetSlots.size()) >= kMinSnippetSlots &&
          static_cast<int>(cfg.snippetSlots.size()) <= kMaxSnippetSlots);
    for (const auto& slot : cfg.snippetSlots) {
        CHECK(!slot.icon.empty() && slot.icon.size() <= 16 && HasNoControlChars(slot.icon));
        CHECK(slot.text.size() <= 1024 && HasNoControlChars(slot.text));
    }
    CHECK(!cfg.shortcutKeys.empty() && cfg.shortcutKeys.size() <= 128 && HasNoControlChars(cfg.shortcutKeys));
    CHECK(cfg.chargeThreshold >= 60 && cfg.chargeThreshold <= 2400);
    CHECK(cfg.accentColorMode == L"System" || cfg.accentColorMode == L"Custom");
    CHECK(!cfg.accentColorHex.empty() && IsCanonicalHexOrEmpty(cfg.accentColorHex));
    CHECK(cfg.caffeineMaxMinutes >= 0 && cfg.caffeineMaxMinutes <= 1440);
    CHECK(IsValidEyedropperFormatName(cfg.eyedropperCopyFormat));
    for (const auto& hex : cfg.colorPalette) {
        CHECK(IsCanonicalHexOrEmpty(hex));
    }
    CHECK(cfg.targetElementName.size() <= 128 && HasNoControlChars(cfg.targetElementName));
}

// ============================================================================
// 【機能 1】時計フォーマット ＆ 定型テキスト（スニペット）展開
// ============================================================================
void TestFeature1_ClockFormatterAndSnippets() {
    // 基準時刻: 2026年12月24日 (木) 09:05:07
    SYSTEMTIME stAm{};
    stAm.wYear = 2026;
    stAm.wMonth = 12;
    stAm.wDayOfWeek = 4; // 木曜日
    stAm.wDay = 24;
    stAm.wHour = 9;
    stAm.wMinute = 5;
    stAm.wSecond = 7;

    // 1. 基本フォーマット（日本語 / 英語ロケール・2段改行・エスケープ）
    CHECK_EQ(ClockFormatter::Format(L"yyyy/mm/dd(ddd)\\nHH:nn:ss", stAm, L"ja"),
             std::wstring(L"2026/12/24(木)\n09:05:07"));
    CHECK_EQ(ClockFormatter::Format(L"yyyy/mm/dd(ddd) HH:nn:ss", stAm, L"en"),
             std::wstring(L"2026/12/24(Thu) 09:05:07"));
    CHECK_EQ(ClockFormatter::Format(L"yy-m-d dddd mmm mmmm", stAm, L"en"),
             std::wstring(L"26-12-24 Thursday Dec December"));
    CHECK_EQ(ClockFormatter::Format(L"mmmm dddd tt h:n:s", stAm, L"ja"),
             std::wstring(L"12月 木曜日 午前 9:5:7"));
    CHECK_EQ(ClockFormatter::Format(L"\"UClock\" yyyy\\\\mm\\\\dd", stAm, L"ja"),
             std::wstring(L"UClock 2026\\12\\24"));

    // 2. 0時・12時・23時の 12時間制 / 午前・午後境界
    SYSTEMTIME stMidnight = stAm;
    stMidnight.wHour = 0;
    CHECK_EQ(ClockFormatter::Format(L"HH/H/h tt", stMidnight, L"ja"), std::wstring(L"00/0/12 午前"));
    CHECK_EQ(ClockFormatter::Format(L"HH/H/h tt", stMidnight, L"en"), std::wstring(L"00/0/12 AM"));

    SYSTEMTIME stNoon = stAm;
    stNoon.wHour = 12;
    CHECK_EQ(ClockFormatter::Format(L"HH/H/h tt", stNoon, L"ja"), std::wstring(L"12/12/12 午後"));
    CHECK_EQ(ClockFormatter::Format(L"HH/H/h tt", stNoon, L"en"), std::wstring(L"12/12/12 PM"));

    SYSTEMTIME stNight = stAm;
    stNight.wHour = 23;
    CHECK_EQ(ClockFormatter::Format(L"HH/H/h tt", stNight, L"en"), std::wstring(L"23/23/11 PM"));

    // 3. 閉じ忘れダブルクォート・範囲外曜日でもクラッシュしないこと
    SYSTEMTIME stInvalidDow = stAm;
    stInvalidDow.wDayOfWeek = 99;
    CHECK_EQ(ClockFormatter::Format(L"\"unterminated yyyy", stAm, L"ja"), std::wstring(L"unterminated yyyy"));
    CHECK_EQ(ClockFormatter::Format(L"[ddd][dddd]", stInvalidDow, L"ja"), std::wstring(L"[][]"));

    // 4. スニペット展開: {...} タグ / {{}} リテラル / 純粋日時 / 一般テキスト誤変換防止
    CHECK_EQ(ClockFormatter::FormatSnippet(L"議事録 {yyyy/mm/dd(ddd)} {HH:nn}", stAm, L"ja"),
             std::wstring(L"議事録 2026/12/24(木) 09:05"));
    CHECK_EQ(ClockFormatter::FormatSnippet(L"{{tag}} = {yyyy-mm-dd}\\n\\t\\\\done", stAm, L"ja"),
             std::wstring(L"{tag} = 2026-12-24\n\t\\done"));
    // 純粋な日時書式は {...} なしでも展開される
    CHECK_EQ(ClockFormatter::FormatSnippet(L"yyyy/mm/dd(ddd) HH:nn:ss", stAm, L"ja"),
             std::wstring(L"2026/12/24(木) 09:05:07"));
    // 一般英単語・URL 内の m/d/h/n/s が日時トークンへ誤変換されないこと
    CHECK_EQ(ClockFormatter::FormatSnippet(L"Hello World\\nhttps://github.com/chiroru27/UClock", stAm, L"ja"),
             std::wstring(L"Hello World\nhttps://github.com/chiroru27/UClock"));
    CHECK_EQ(ClockFormatter::FormatSnippet(L"meeting memo\\tnotes", stAm, L"ja"),
             std::wstring(L"meeting memo\tnotes"));
    // 閉じ括弧のない '{' は一般テキスト扱いで安全に素通りすること
    CHECK_EQ(ClockFormatter::FormatSnippet(L"open { only \\n line2", stAm, L"ja"),
             std::wstring(L"open { only \n line2"));
}

// ============================================================================
// 【機能 2】画面スポイト・カラーコード変換エンジン（6 形式・境界値・ファジング）
// ============================================================================
void TestFeature2_EyedropperColorFormat() {
    // 1. 代表色 #1E90FF (30, 144, 255) の 6 書式完全一致
    constexpr uint32_t kDodgerBlue = 0x1E90FFu;
    CHECK_EQ(FormatColorValue(kDodgerBlue, EyedropperColorFormat::Hex), std::wstring(L"#1E90FF"));
    CHECK_EQ(FormatColorValue(kDodgerBlue, EyedropperColorFormat::HexLiteral), std::wstring(L"0x1E90FF"));
    CHECK_EQ(FormatColorValue(kDodgerBlue, EyedropperColorFormat::Rgb), std::wstring(L"RGB(30, 144, 255)"));
    CHECK_EQ(FormatColorValue(kDodgerBlue, EyedropperColorFormat::Hsl), std::wstring(L"hsl(210, 100%, 56%)"));
    CHECK_EQ(FormatColorValue(kDodgerBlue, EyedropperColorFormat::Hsv), std::wstring(L"hsv(210, 88%, 100%)"));
    CHECK_EQ(FormatColorValue(kDodgerBlue, EyedropperColorFormat::CssModernRgb), std::wstring(L"rgb(30 144 255)"));

    // 2. 無彩色（黒・グレー・白）は H=0, S=0% であること
    CHECK_EQ(FormatColorValue(0x000000u, EyedropperColorFormat::Hsl), std::wstring(L"hsl(0, 0%, 0%)"));
    CHECK_EQ(FormatColorValue(0x000000u, EyedropperColorFormat::Hsv), std::wstring(L"hsv(0, 0%, 0%)"));
    CHECK_EQ(FormatColorValue(0x808080u, EyedropperColorFormat::Hsl), std::wstring(L"hsl(0, 0%, 50%)"));
    CHECK_EQ(FormatColorValue(0x808080u, EyedropperColorFormat::Hsv), std::wstring(L"hsv(0, 0%, 50%)"));
    CHECK_EQ(FormatColorValue(0xFFFFFFu, EyedropperColorFormat::Hsl), std::wstring(L"hsl(0, 0%, 100%)"));
    CHECK_EQ(FormatColorValue(0xFFFFFFu, EyedropperColorFormat::Hsv), std::wstring(L"hsv(0, 0%, 100%)"));

    // 3. 原色・補色の色相角（0, 60, 120, 180, 240, 300）
    CHECK_EQ(FormatColorValue(0xFF0000u, EyedropperColorFormat::Hsl), std::wstring(L"hsl(0, 100%, 50%)"));
    CHECK_EQ(FormatColorValue(0xFFFF00u, EyedropperColorFormat::Hsl), std::wstring(L"hsl(60, 100%, 50%)"));
    CHECK_EQ(FormatColorValue(0x00FF00u, EyedropperColorFormat::Hsl), std::wstring(L"hsl(120, 100%, 50%)"));
    CHECK_EQ(FormatColorValue(0x00FFFFu, EyedropperColorFormat::Hsl), std::wstring(L"hsl(180, 100%, 50%)"));
    CHECK_EQ(FormatColorValue(0x0000FFu, EyedropperColorFormat::Hsl), std::wstring(L"hsl(240, 100%, 50%)"));
    CHECK_EQ(FormatColorValue(0xFF00FFu, EyedropperColorFormat::Hsl), std::wstring(L"hsl(300, 100%, 50%)"));

    // 4. H が 360° に丸められる境界色（RGB(255, 0, 1) -> rawH ≈ 359.76° -> 0° に正規化）
    CHECK_EQ(FormatColorValue(0xFF0001u, EyedropperColorFormat::Hsl), std::wstring(L"hsl(0, 100%, 50%)"));
    CHECK_EQ(FormatColorValue(0xFF0001u, EyedropperColorFormat::Hsv), std::wstring(L"hsv(0, 100%, 100%)"));

    // 5. TryParseHexColorRgb24 ＆ FormatColorValueFromHex
    uint32_t parsed = 0;
    CHECK(TryParseHexColorRgb24(L"#1e90ff", parsed) && parsed == 0x1E90FFu);
    CHECK(TryParseHexColorRgb24(L"  00ffaa  ", parsed) && parsed == 0x00FFAAu);
    CHECK(!TryParseHexColorRgb24(L"", parsed));
    CHECK(!TryParseHexColorRgb24(L"#12345", parsed));
    CHECK(!TryParseHexColorRgb24(L"#1234567", parsed));
    CHECK(!TryParseHexColorRgb24(L"#GGGGGG", parsed));
    CHECK_EQ(FormatColorValueFromHex(L"#1e90ff", EyedropperColorFormat::HexLiteral), std::wstring(L"0x1E90FF"));
    CHECK_EQ(FormatColorValueFromHex(L"invalid", EyedropperColorFormat::Rgb), std::wstring(L"invalid"));

    // 6. 列挙体・INI 名の正規化＆境界フォールバック
    for (int i = 0; i < kEyedropperColorFormatCount; ++i) {
        const auto fmt = EyedropperColorFormatFromInt(i);
        const std::wstring name = EyedropperColorFormatToIniName(fmt);
        CHECK_EQ(ParseEyedropperColorFormat(name), fmt);
        CHECK_EQ(NormalizeEyedropperColorFormat(name), name);
        CHECK(EyedropperColorFormatDisplayLabel(fmt)[0] != L'\0');
        CHECK(EyedropperColorFormatSampleWidthText(fmt)[0] != L'\0');
    }
    CHECK_EQ(ParseEyedropperColorFormat(L"hsl"), EyedropperColorFormat::Hsl);
    CHECK_EQ(ParseEyedropperColorFormat(L"CSSMODERNRGB"), EyedropperColorFormat::CssModernRgb);
    CHECK_EQ(ParseEyedropperColorFormat(L"UnknownFmt"), EyedropperColorFormat::Hex);
    CHECK_EQ(EyedropperColorFormatFromInt(-1), EyedropperColorFormat::Hex);
    CHECK_EQ(EyedropperColorFormatFromInt(999), EyedropperColorFormat::Hex);

    // 7. ランダム 2,000 色の往復変換・HSL/HSV 値域ファジング
    std::mt19937 rng(20261227);
    std::uniform_int_distribution<uint32_t> colorDist(0, 0xFFFFFFu);
    for (int i = 0; i < 2000; ++i) {
        const uint32_t rgb = colorDist(rng);
        const std::wstring canon = FormatCanonicalHexColor(rgb);
        uint32_t roundTrip = 0;
        CHECK(TryParseHexColorRgb24(canon, roundTrip));
        CHECK_EQ(roundTrip, rgb);

        const std::wstring hsl = FormatColorValue(rgb, EyedropperColorFormat::Hsl);
        int h = -1, s = -1, l = -1;
        CHECK_EQ(swscanf_s(hsl.c_str(), L"hsl(%d, %d%%, %d%%)", &h, &s, &l), 3);
        CHECK(h >= 0 && h <= 359);
        CHECK(s >= 0 && s <= 100);
        CHECK(l >= 0 && l <= 100);

        const std::wstring hsv = FormatColorValue(rgb, EyedropperColorFormat::Hsv);
        int vh = -1, vs = -1, vv = -1;
        CHECK_EQ(swscanf_s(hsv.c_str(), L"hsv(%d, %d%%, %d%%)", &vh, &vs, &vv), 3);
        CHECK(vh >= 0 && vh <= 359);
        CHECK(vs >= 0 && vs <= 100);
        CHECK(vv >= 0 && vv <= 100);
    }
}

// ============================================================================
// 【機能 3】ショートカットキー解析（SendInput 未実行の安全な検証）
// ============================================================================
void TestFeature3_ShortcutParser() {
    using loader::ShortcutExecutor;

    // 1. 有効な代表ショートカット
    CHECK(ShortcutExecutor::IsValid(L"Win+Tab"));
    CHECK(ShortcutExecutor::IsValid(L"Ctrl+Shift+S"));
    CHECK(ShortcutExecutor::IsValid(L"  alt + f4  "));
    CHECK(ShortcutExecutor::IsValid(L"Super+D"));
    CHECK(ShortcutExecutor::IsValid(L"Meta+Shift+PrintScreen"));
    CHECK(ShortcutExecutor::IsValid(L"Ctrl+Alt+Delete"));
    CHECK(ShortcutExecutor::IsValid(L"F1"));
    CHECK(ShortcutExecutor::IsValid(L"F24"));
    CHECK(ShortcutExecutor::IsValid(L"VolumeMute"));
    CHECK(ShortcutExecutor::IsValid(L"MediaPlayPause"));
    CHECK(ShortcutExecutor::IsValid(L"Win+1"));
    CHECK(ShortcutExecutor::IsValid(L"Ctrl+PgUp"));

    // 2. 不正・空・範囲外キーの確実な拒否
    CHECK(!ShortcutExecutor::IsValid(L""));
    CHECK(!ShortcutExecutor::IsValid(L"   "));
    CHECK(!ShortcutExecutor::IsValid(L"+++"));
    CHECK(!ShortcutExecutor::IsValid(L"F0"));
    CHECK(!ShortcutExecutor::IsValid(L"F25"));
    CHECK(!ShortcutExecutor::IsValid(L"F99"));
    CHECK(!ShortcutExecutor::IsValid(L"Win+UnknownKeyName"));
    CHECK(!ShortcutExecutor::IsValid(L"Ctrl+NotAKey+A"));

    // 3. 表記ブレの正規化（修飾キー順 Win->Ctrl->Alt->Shift、別名・全角プラス吸収）
    CHECK_EQ(ShortcutExecutor::Normalize(L"shift + control + s"), std::wstring(L"Ctrl+Shift+S"));
    CHECK_EQ(ShortcutExecutor::Normalize(L"  windows ＋ shift ＋ s  "), std::wstring(L"Win+Shift+S"));
    CHECK_EQ(ShortcutExecutor::Normalize(L"alt+ctrl+win+shift+f12"), std::wstring(L"Win+Ctrl+Alt+Shift+F12"));
    CHECK_EQ(ShortcutExecutor::Normalize(L"win+prtsc"), std::wstring(L"Win+PrintScreen"));
    CHECK_EQ(ShortcutExecutor::Normalize(L"ctrl+pgdn"), std::wstring(L"Ctrl+PageDown"));
    CHECK_EQ(ShortcutExecutor::Normalize(L"invalid+key"), std::wstring(L""));

    // 4. キートップ表示用トークン分解
    const auto toks = ShortcutExecutor::ParseDisplayTokens(L"shift+win+c");
    CHECK_EQ(toks.size(), static_cast<size_t>(3));
    if (toks.size() == 3) {
        CHECK_EQ(toks[0], std::wstring(L"Win"));
        CHECK_EQ(toks[1], std::wstring(L"Shift"));
        CHECK_EQ(toks[2], std::wstring(L"C"));
    }

    // 5. 仮想キーコードからのショートカット生成＆単体許可キー判定
    CHECK_EQ(ShortcutExecutor::FormatFromVirtualKeys(true, false, false, true, 'S'), std::wstring(L"Win+Shift+S"));
    CHECK_EQ(ShortcutExecutor::FormatFromVirtualKeys(false, true, false, true, VK_ESCAPE), std::wstring(L"Ctrl+Shift+Esc"));
    CHECK_EQ(ShortcutExecutor::FormatFromVirtualKeys(false, false, false, false, VK_F5), std::wstring(L"F5"));
    CHECK_EQ(ShortcutExecutor::FormatFromVirtualKeys(false, false, false, false, VK_VOLUME_MUTE), std::wstring(L"VolumeMute"));
    // 修飾キーなしの通常文字キーや修飾キー単体は空文字（拒否）
    CHECK_EQ(ShortcutExecutor::FormatFromVirtualKeys(false, false, false, false, 'A'), std::wstring(L""));
    CHECK_EQ(ShortcutExecutor::FormatFromVirtualKeys(true, false, false, false, VK_LWIN), std::wstring(L""));
    CHECK(ShortcutExecutor::IsStandaloneAllowedKey(VK_F1));
    CHECK(ShortcutExecutor::IsStandaloneAllowedKey(VK_SNAPSHOT));
    CHECK(!ShortcutExecutor::IsStandaloneAllowedKey('A'));
}

// ============================================================================
// 【機能 4】IPC 共有状態 ＆ コマンドリングバッファ
// ============================================================================
void TestFeature4_IpcRingBuffer() {
    using namespace uclock::ipc;

    // 1. nullptr ガード
    LoaderCommandKind out = LoaderCommandKind::TimerFinished;
    CHECK(!PopLoaderCommand(nullptr, out));
    CHECK_EQ(out, LoaderCommandKind::None);
    EnqueueCommandToView(nullptr, LoaderCommandKind::StartEyedropper);

    // 2. 空キューからの Pop と None の無視
    SharedActionState st{};
    CHECK(!PopLoaderCommand(&st, out));
    CHECK_EQ(out, LoaderCommandKind::None);

    EnqueueCommandToView(&st, LoaderCommandKind::None);
    CHECK(!PopLoaderCommand(&st, out));

    // 3. FIFO 順序の検証
    const LoaderCommandKind seq[] = {
        LoaderCommandKind::TimerFinished,
        LoaderCommandKind::ConfirmCancelTimer,
        LoaderCommandKind::ExecuteShortcut,
        LoaderCommandKind::SetCaffeineState,
        LoaderCommandKind::StartEyedropper,
        LoaderCommandKind::StartElementSearch,
        LoaderCommandKind::StartWindowPin,
        LoaderCommandKind::UnpinWindow,
    };
    for (auto kind : seq) {
        EnqueueCommandToView(&st, kind);
    }
    for (auto expected : seq) {
        CHECK(PopLoaderCommand(&st, out));
        CHECK_EQ(out, expected);
    }
    CHECK(!PopLoaderCommand(&st, out));

    // 4. 容量 (16) を大幅に超える 100 回連続周回でも破綻しないこと
    for (int round = 0; round < 100; ++round) {
        const auto kind = static_cast<LoaderCommandKind>((round % 8) + 1);
        EnqueueCommandToView(&st, kind);
        CHECK(PopLoaderCommand(&st, out));
        CHECK_EQ(out, kind);
    }
    CHECK(!PopLoaderCommand(&st, out));
    CHECK_EQ(st.loaderCmdWriteSeq, st.loaderCmdReadSeq);
}

// ============================================================================
// 【機能 5】アップデータ URL ドメイン検証・バージョン比較・キャンセル制御
// ============================================================================
void TestFeature5_UpdateCheckerSecurityAndCancel() {
    using namespace uclock::loader;

    // 1. セマンティックバージョン比較
    CHECK(IsNewerVersion(L"v1.4.0", L"1.3.2"));
    CHECK(IsNewerVersion(L"1.4.1", L"1.4.0"));
    CHECK(IsNewerVersion(L"v2.0.0", L"1.9.9"));
    CHECK(IsNewerVersion(L"v1.10.0", L"1.9.9"));
    CHECK(!IsNewerVersion(L"v1.4.0", L"1.4.0"));
    CHECK(!IsNewerVersion(L"1.4.0", L"v1.4.0"));
    CHECK(!IsNewerVersion(L"v1.3.2", L"1.4.0"));
    CHECK(!IsNewerVersion(L"v0.9.9", L"1.0.0"));
    CHECK(!IsNewerVersion(L"", L"1.4.0"));
    CHECK(IsNewerVersion(L"v1.0.0", L""));

    // 2. リリースページ URL ドメイン＆リポジトリパス検証
    CHECK(IsAllowedGitHubReleaseUrl(L"https://github.com/chiroru27/UClock"));
    CHECK(IsAllowedGitHubReleaseUrl(L"https://github.com/chiroru27/UClock/releases/tag/v1.4.0"));
    CHECK(IsAllowedGitHubReleaseUrl(L"https://GITHUB.COM/chiroru27/uclock/releases"));
    // HTTP・偽ドメイン・他リポジトリ・プレフィックス偽装はすべて拒否
    CHECK(!IsAllowedGitHubReleaseUrl(L""));
    CHECK(!IsAllowedGitHubReleaseUrl(L"http://github.com/chiroru27/UClock/releases/tag/v1.4.0"));
    CHECK(!IsAllowedGitHubReleaseUrl(L"https://evil-github.com/chiroru27/UClock/releases"));
    CHECK(!IsAllowedGitHubReleaseUrl(L"https://github.com.evil.example/chiroru27/UClock"));
    CHECK(!IsAllowedGitHubReleaseUrl(L"https://github.com/otheruser/UClock/releases"));
    CHECK(!IsAllowedGitHubReleaseUrl(L"https://github.com/chiroru27/UClockEvil/releases"));
    CHECK(!IsAllowedGitHubReleaseUrl(L"file:///C:/Windows/System32/cmd.exe"));

    // 3. ダウンロード先 URL ドメイン検証（github.com / *.githubusercontent.com のみ HTTPS 許可）
    CHECK(IsAllowedGitHubDownloadUrl(L"https://github.com/chiroru27/UClock/releases/download/v1.4.0/UClock-v1.4.0-win-x64.zip"));
    CHECK(IsAllowedGitHubDownloadUrl(L"https://objects.githubusercontent.com/github-production-release-asset/foo.zip"));
    CHECK(IsAllowedGitHubDownloadUrl(L"https://release-assets.githubusercontent.com/asset/bar.zip"));
    CHECK(!IsAllowedGitHubDownloadUrl(L""));
    CHECK(!IsAllowedGitHubDownloadUrl(L"http://github.com/chiroru27/UClock/releases/download/v1.4.0/file.zip"));
    CHECK(!IsAllowedGitHubDownloadUrl(L"https://githubusercontent.com/bare-domain.zip"));
    CHECK(!IsAllowedGitHubDownloadUrl(L"https://evilgithubusercontent.com/file.zip"));
    CHECK(!IsAllowedGitHubDownloadUrl(L"https://github.com.attacker.com/file.zip"));
    CHECK(!IsAllowedGitHubDownloadUrl(L"https://example.com/UClock.zip"));

    // 4. UpdateCancelContext の状態遷移とマルチスレッド同時 Cancel 安全性
    UpdateCancelContext ctx;
    CHECK(!ctx.IsCancelled());
    ctx.Cancel();
    CHECK(ctx.IsCancelled());
    CHECK(!ctx.AttachRequest(nullptr));
    ctx.CloseAttachedRequest(nullptr);

    ctx.Reset();
    CHECK(!ctx.IsCancelled());

    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) {
        workers.emplace_back([&ctx]() {
            for (int k = 0; k < 50; ++k) {
                ctx.Cancel();
            }
        });
    }
    for (auto& t : workers) {
        t.join();
    }
    CHECK(ctx.IsCancelled());

    // 既にキャンセル済みなら通信を行わず即座に中断結果を返すこと
    const UpdateCheckResult cancelledRes = CheckLatestReleaseSync(kAppVersion, &ctx);
    CHECK(!cancelledRes.success);
    CHECK(!cancelledRes.hasUpdate);
    CHECK_EQ(cancelledRes.releaseUrl, std::wstring(kReleasesUrl));
}

// ============================================================================
// 【機能 6】ポータブル INI 永続化・エンコーディング互換・壊れた INI ファジング
// ============================================================================
void TestFeature6_PortableIniPersistenceAndFuzz() {
    // 1. 未存在 INI の読み込みはデフォルト値を返し不変条件を満たすこと
    {
        TempIniFile missing(L"missing");
        const UClockConfig defCfg = ConfigManager::Load(missing.Path());
        VerifyConfigInvariants(defCfg);
        CHECK_EQ(defCfg.pattern, std::wstring(L"yyyy/mm/dd(ddd)\\nHH:nn:ss"));
        CHECK_EQ(defCfg.eyedropperCopyFormat, std::wstring(L"Hex"));
        CHECK(!defCfg.eyedropperShowMagnifier);
    }

    // 2. 全フィールドの保存 -> 読み込み完全ラウンドトリップ
    {
        TempIniFile ini(L"roundtrip");
        UClockConfig src;
        src.pattern = L"yyyy-mm-dd(ddd)\\nHH:nn";
        src.locale = L"en";
        src.updateIntervalMs = 250;
        src.fontFamily = L"Cascadia Mono";
        src.fontSize = 12.5;
        src.lineHeight = 14.0;
        src.fontWeight = L"SemiBold";
        src.marginLeft = 2.0;
        src.marginTop = -1.5;
        src.marginRight = 3.0;
        src.marginBottom = 1.0;
        src.relaxParentClip = false;
        src.reserveBadgeSpace = false;
        src.doubleClickAction = L"StartEyedropper";
        src.doubleClickSuppressNotification = false;
        src.timerMinutes = 45;
        src.wheelUpAction = L"Eyedropper";
        src.wheelDownAction = L"Timer";
        src.wheelStepMinutes = 5;
        src.enableTimerNotification = false;
        src.confirmTimerCancel = true;
        src.snippetLoop = true;
        src.snippetSlots = {
            { L"\uE823", L"{yyyy/mm/dd}" },
            { L"A", L"Hello\\nWorld" },
            { L"B", L"https://github.com/chiroru27/UClock" },
        };
        src.shortcutKeys = L"Ctrl+Shift+S";
        src.chargeThreshold = 720;
        src.chargePreventRepeat = false;
        src.accentColorMode = L"Custom";
        src.accentColorHex = L"#ff8800"; // 小文字入力 -> 保存/読込で #FF8800 正規化
        src.caffeineMaxMinutes = 180;
        src.eyedropperAutoCopy = false;
        src.eyedropperLoop = true;
        src.eyedropperShowMagnifier = true;
        src.eyedropperCopyFormat = L"CssModernRgb";
        src.windowPinAllowMultiple = true;
        src.colorPalette = { L"#112233", L"", L"#aabbcc", L"#FFFFFF", L"" };
        src.menuShowSnippet = true;
        src.menuShowTimer = false;
        src.menuShowShortcut = true;
        src.menuShowCaffeine = true;
        src.menuShowEyedropper = true;
        src.menuShowWindowPin = true;
        src.targetElementName = L"TimeInnerTextBlock";
        src.enableLog = true;
        src.dumpVisualTree = true;

        CHECK(ConfigManager::Save(ini.Path(), src));
        const UClockConfig dst = ConfigManager::Load(ini.Path());
        VerifyConfigInvariants(dst);

        CHECK_EQ(dst.pattern, src.pattern);
        CHECK_EQ(dst.locale, src.locale);
        CHECK_EQ(dst.updateIntervalMs, src.updateIntervalMs);
        CHECK_EQ(dst.fontFamily, src.fontFamily);
        CHECK_NEAR(dst.fontSize, src.fontSize, 1e-3);
        CHECK_NEAR(dst.lineHeight, src.lineHeight, 1e-3);
        CHECK_EQ(dst.fontWeight, src.fontWeight);
        CHECK_NEAR(dst.marginLeft, src.marginLeft, 1e-3);
        CHECK_NEAR(dst.marginTop, src.marginTop, 1e-3);
        CHECK_NEAR(dst.marginRight, src.marginRight, 1e-3);
        CHECK_NEAR(dst.marginBottom, src.marginBottom, 1e-3);
        CHECK_EQ(dst.relaxParentClip, src.relaxParentClip);
        CHECK_EQ(dst.reserveBadgeSpace, src.reserveBadgeSpace);
        CHECK_EQ(dst.doubleClickAction, src.doubleClickAction);
        CHECK_EQ(dst.doubleClickSuppressNotification, src.doubleClickSuppressNotification);
        CHECK_EQ(dst.timerMinutes, src.timerMinutes);
        CHECK_EQ(dst.wheelUpAction, src.wheelUpAction);
        CHECK_EQ(dst.wheelDownAction, src.wheelDownAction);
        CHECK_EQ(dst.wheelStepMinutes, src.wheelStepMinutes);
        CHECK_EQ(dst.enableTimerNotification, src.enableTimerNotification);
        CHECK_EQ(dst.confirmTimerCancel, src.confirmTimerCancel);
        CHECK_EQ(dst.snippetLoop, src.snippetLoop);
        CHECK_EQ(dst.snippetSlots.size(), src.snippetSlots.size());
        if (dst.snippetSlots.size() == src.snippetSlots.size()) {
            for (size_t i = 0; i < src.snippetSlots.size(); ++i) {
                CHECK_EQ(dst.snippetSlots[i].icon, src.snippetSlots[i].icon);
                CHECK_EQ(dst.snippetSlots[i].text, src.snippetSlots[i].text);
            }
        }
        CHECK_EQ(dst.shortcutKeys, src.shortcutKeys);
        CHECK_EQ(dst.chargeThreshold, src.chargeThreshold);
        CHECK_EQ(dst.chargePreventRepeat, src.chargePreventRepeat);
        CHECK_EQ(dst.accentColorMode, src.accentColorMode);
        CHECK_EQ(dst.accentColorHex, std::wstring(L"#FF8800"));
        CHECK_EQ(dst.caffeineMaxMinutes, src.caffeineMaxMinutes);
        CHECK_EQ(dst.eyedropperAutoCopy, src.eyedropperAutoCopy);
        CHECK_EQ(dst.eyedropperLoop, src.eyedropperLoop);
        CHECK_EQ(dst.eyedropperShowMagnifier, src.eyedropperShowMagnifier);
        CHECK_EQ(dst.eyedropperCopyFormat, src.eyedropperCopyFormat);
        CHECK_EQ(dst.windowPinAllowMultiple, src.windowPinAllowMultiple);
        CHECK_EQ(dst.colorPalette[0], std::wstring(L"#112233"));
        CHECK_EQ(dst.colorPalette[1], std::wstring(L""));
        CHECK_EQ(dst.colorPalette[2], std::wstring(L"#AABBCC"));
        CHECK_EQ(dst.colorPalette[3], std::wstring(L"#FFFFFF"));
        CHECK_EQ(dst.colorPalette[4], std::wstring(L""));
        CHECK_EQ(dst.menuShowSnippet, src.menuShowSnippet);
        CHECK_EQ(dst.menuShowTimer, src.menuShowTimer);
        CHECK_EQ(dst.menuShowShortcut, src.menuShowShortcut);
        CHECK_EQ(dst.menuShowCaffeine, src.menuShowCaffeine);
        CHECK_EQ(dst.menuShowEyedropper, src.menuShowEyedropper);
        CHECK_EQ(dst.menuShowWindowPin, src.menuShowWindowPin);
        CHECK_EQ(dst.targetElementName, src.targetElementName);
        CHECK_EQ(dst.enableLog, src.enableLog);
        CHECK_EQ(dst.dumpVisualTree, src.dumpVisualTree);
    }

    // 3. UTF-8 BOM あり・UTF-16LE BOM ありの読み込み互換性
    {
        TempIniFile utf8Bom(L"utf8bom");
        CHECK(utf8Bom.WriteUtf8(
            "[Format]\r\nPattern=yyyy/mm/dd\r\n[QuickAction]\r\nEyedropperCopyFormat=Hsl\r\nEyedropperShowMagnifier=1\r\n",
            true));
        const UClockConfig c1 = ConfigManager::Load(utf8Bom.Path());
        CHECK_EQ(c1.pattern, std::wstring(L"yyyy/mm/dd"));
        CHECK_EQ(c1.eyedropperCopyFormat, std::wstring(L"Hsl"));
        CHECK(c1.eyedropperShowMagnifier);

        TempIniFile utf16(L"utf16");
        CHECK(utf16.WriteUtf16LeBom(
            L"[Format]\r\nPattern=HH:nn:ss\r\n[QuickAction]\r\nEyedropperCopyFormat=Hsv\r\nTimerMinutes=999\r\n"));
        const UClockConfig c2 = ConfigManager::Load(utf16.Path());
        CHECK_EQ(c2.pattern, std::wstring(L"HH:nn:ss"));
        CHECK_EQ(c2.eyedropperCopyFormat, std::wstring(L"Hsv"));
        CHECK_EQ(c2.timerMinutes, 180); // 上限クランプ
    }

    // 4. 範囲外・不正値入力のクランプ＆フォールバック検証
    {
        TempIniFile badVals(L"badvals");
        CHECK(badVals.WriteUtf8(
            "[Format]\r\n"
            "UpdateIntervalMs=-500\r\n"
            "[QuickAction]\r\n"
            "DoubleClickAction=BogusAction\r\n"
            "WheelUpAction=InvalidWheel\r\n"
            "WheelDownAction=AlsoInvalid\r\n"
            "TimerMinutes=0\r\n"
            "WheelStepMinutes=999\r\n"
            "SnippetCount=99\r\n"
            "ShortcutKeys=\r\n"
            "ChargeThreshold=1\r\n"
            "AccentColorMode=Neon\r\n"
            "AccentColor=not_a_color\r\n"
            "CaffeineMaxMinutes=99999\r\n"
            "EyedropperCopyFormat=CMYK\r\n"
            "ColorPalette1=#12345\r\n"
            "ColorPalette2=ZZZZZZ\r\n"
            "ColorPalette3=00ff11\r\n"));
        const UClockConfig c = ConfigManager::Load(badVals.Path());
        VerifyConfigInvariants(c);
        CHECK_EQ(c.updateIntervalMs, 100);
        CHECK_EQ(c.doubleClickAction, std::wstring(L"OpenSettings"));
        CHECK_EQ(c.wheelUpAction, std::wstring(L"None"));
        CHECK_EQ(c.wheelDownAction, std::wstring(L"None"));
        CHECK_EQ(c.timerMinutes, 1);
        CHECK_EQ(c.wheelStepMinutes, 60);
        CHECK_EQ(static_cast<int>(c.snippetSlots.size()), kMaxSnippetSlots);
        CHECK_EQ(c.shortcutKeys, std::wstring(L"Win+Tab"));
        CHECK_EQ(c.chargeThreshold, 60);
        CHECK_EQ(c.accentColorMode, std::wstring(L"System"));
        CHECK_EQ(c.accentColorHex, std::wstring(L"#0078D4"));
        CHECK_EQ(c.caffeineMaxMinutes, 1440);
        CHECK_EQ(c.eyedropperCopyFormat, std::wstring(L"Hex"));
        CHECK_EQ(c.colorPalette[0], std::wstring(L""));
        CHECK_EQ(c.colorPalette[1], std::wstring(L""));
        CHECK_EQ(c.colorPalette[2], std::wstring(L"#00FF11"));
    }

    // 4.5 悪意ある手動編集 INI（NaN/Inf・極端スタイル値・超長文・1MB超・改行インジェクション）
    {
        TempIniFile malicious(L"malicious");
        const std::string hugeStr(5000, 'A');
        CHECK(malicious.WriteUtf8(
            "[Format]\r\n"
            "Pattern=" + hugeStr + "\r\n"
            "Locale=fr_FR\r\n"
            "[Style]\r\n"
            "FontFamily=" + hugeStr + "\r\n"
            "FontSize=NaN\r\n"
            "LineHeight=inf\r\n"
            "FontWeight=UltraMegaBold\r\n"
            "MarginLeft=-inf\r\n"
            "MarginTop=99999\r\n"
            "MarginRight=-99999\r\n"
            "MarginBottom=1e309\r\n"
            "[QuickAction]\r\n"
            "SnippetCount=1\r\n"
            "Snippet1Icon=" + hugeStr + "\r\n"
            "Snippet1Text=" + hugeStr + "\r\n"));
        const UClockConfig c = ConfigManager::Load(malicious.Path());
        VerifyConfigInvariants(c);
        CHECK_EQ(c.pattern.size(), static_cast<size_t>(256));
        CHECK_EQ(c.locale, std::wstring(L"ja"));
        CHECK_EQ(c.fontFamily.size(), static_cast<size_t>(128));
        CHECK_NEAR(c.fontSize, 11.0, 1e-6);      // NaN -> 既定値フォールバック
        CHECK_NEAR(c.lineHeight, 12.0, 1e-6);    // inf -> 既定値フォールバック
        CHECK_EQ(c.fontWeight, std::wstring(L"Normal"));
        CHECK_NEAR(c.marginLeft, 0.0, 1e-6);     // -inf -> 既定値フォールバック
        CHECK_NEAR(c.marginTop, 64.0, 1e-6);     // 上限クランプ
        CHECK_NEAR(c.marginRight, -64.0, 1e-6);  // 下限クランプ
        CHECK_NEAR(c.marginBottom, 0.0, 1e-6);   // オーバーフロー -> 既定値フォールバック
        CHECK_EQ(c.snippetSlots[0].icon.size(), static_cast<size_t>(16));
        CHECK_EQ(c.snippetSlots[0].text.size(), static_cast<size_t>(1024));

        // 1MB 超の巨大 INI ファイルは拒否して安全な既定値へフォールバックすること
        TempIniFile oversize(L"oversize");
        std::vector<unsigned char> hugeBytes(1024 * 1024 + 64, 'X');
        const char header[] = "[QuickAction]\r\nTimerMinutes=99\r\n";
        std::copy(header, header + sizeof(header) - 1, hugeBytes.begin());
        CHECK(oversize.WriteRawBytes(hugeBytes));
        const UClockConfig overCfg = ConfigManager::Load(oversize.Path());
        VerifyConfigInvariants(overCfg);
        CHECK_EQ(overCfg.timerMinutes, 25); // 読まれず既定値 25 のまま

        // Save 時の改行インジェクション & NaN 防御
        TempIniFile inject(L"inject");
        UClockConfig dirty;
        dirty.pattern = L"HH:nn\r\n[Advanced]\r\nEnableLog=1";
        dirty.fontSize = std::numeric_limits<double>::quiet_NaN();
        dirty.lineHeight = std::numeric_limits<double>::infinity();
        dirty.marginTop = 9999.0;
        dirty.enableLog = false;
        CHECK(ConfigManager::Save(inject.Path(), dirty));
        const UClockConfig reloaded = ConfigManager::Load(inject.Path());
        VerifyConfigInvariants(reloaded);
        CHECK(!reloaded.enableLog); // インジェクションされた EnableLog=1 が効かないこと
        CHECK_NEAR(reloaded.fontSize, 11.0, 1e-6);
        CHECK_NEAR(reloaded.lineHeight, 12.0, 1e-6);
        CHECK_NEAR(reloaded.marginTop, 64.0, 1e-6);
    }

    // 5. EnsureDefaultIniExists が既存ファイルを上書きせず、未存在時のみ生成すること
    {
        TempIniFile ensure(L"ensure");
        CHECK(ConfigManager::EnsureDefaultIniExists(ensure.Path(), nullptr, 0));
        UClockConfig loaded = ConfigManager::Load(ensure.Path());
        VerifyConfigInvariants(loaded);

        loaded.timerMinutes = 77;
        CHECK(ConfigManager::Save(ensure.Path(), loaded));
        // 既存ファイルがある状態でも保護されること
        CHECK(ConfigManager::EnsureDefaultIniExists(ensure.Path(), nullptr, 0));
        const UClockConfig preserved = ConfigManager::Load(ensure.Path());
        CHECK_EQ(preserved.timerMinutes, 77);
    }

    // 6. 壊れた INI・極端な値・ランダムバイト列の 500 回ファジング
    {
        TempIniFile fuzz(L"fuzz");
        std::mt19937 rng(20261227);
        const std::vector<std::string> keys = {
            "Pattern", "Locale", "UpdateIntervalMs", "FontSize", "LineHeight",
            "DoubleClickAction", "WheelUpAction", "WheelDownAction", "TimerMinutes",
            "WheelStepMinutes", "SnippetCount", "Snippet1Text", "ShortcutKeys",
            "ChargeThreshold", "AccentColorMode", "AccentColor", "CaffeineMaxMinutes",
            "EyedropperShowMagnifier", "EyedropperCopyFormat", "ColorPalette1",
            "ColorPalette5", "MenuShowTimer", "EnableLog"
        };
        const std::vector<std::string> sections = {
            "[Format]", "[Style]", "[QuickAction]", "[Advanced]", "[Broken", "[]"
        };
        const std::vector<std::string> weirdVals = {
            "", "-999999999", "999999999999999999999", "0", "1", "abc",
            "#123456", "#GGGGGG", "NaN", "inf", "Hsl", "HexLiteral",
            "\\n\\t\\\\{yyyy}", "日本語テスト", "Win+Tab"
        };
        std::uniform_int_distribution<size_t> secDist(0, sections.size() - 1);
        std::uniform_int_distribution<size_t> keyDist(0, keys.size() - 1);
        std::uniform_int_distribution<size_t> valDist(0, weirdVals.size() - 1);
        std::uniform_int_distribution<int> lineDist(1, 20);
        std::uniform_int_distribution<int> byteDist(0, 255);

        for (int iter = 0; iter < 500; ++iter) {
            if (iter % 5 == 0) {
                // 生のランダムバイト列（破損ファイル模擬）
                std::vector<unsigned char> raw(static_cast<size_t>(lineDist(rng) * 8));
                for (auto& b : raw) {
                    b = static_cast<unsigned char>(byteDist(rng));
                }
                CHECK(fuzz.WriteRawBytes(raw));
            } else {
                std::string body;
                const int lines = lineDist(rng);
                for (int l = 0; l < lines; ++l) {
                    if (l % 4 == 0) {
                        body += sections[secDist(rng)] + "\r\n";
                    } else {
                        body += keys[keyDist(rng)] + "=" + weirdVals[valDist(rng)] + "\r\n";
                    }
                }
                CHECK(fuzz.WriteUtf8(body, (iter % 2) == 0));
            }
            const UClockConfig cfg = ConfigManager::Load(fuzz.Path());
            VerifyConfigInvariants(cfg);
        }
    }
}

void RunSuite(const char* name, void (*fn)()) {
    g_suite = {};
    ++g_totalSuites;
    std::printf("[RUN ] %s\n", name);
    fn();
    g_totalChecks += g_suite.checks;
    if (g_suite.failures == 0) {
        std::printf("[PASS] %s (%d checks)\n", name, g_suite.checks);
    } else {
        ++g_failedSuites;
        std::printf("[FAIL] %s (%d/%d failed)\n", name, g_suite.failures, g_suite.checks);
    }
}

} // namespace

int main() {
    SetConsoleOutputCP(CP_UTF8);
    std::printf("=== UClock 自動動作チェック (UClockTests) ===\n");
    std::printf("----------------------------------------\n");

    RunSuite("1. 時計フォーマット＆スニペット展開", TestFeature1_ClockFormatterAndSnippets);
    RunSuite("2. 画面スポイト・カラー変換（6書式・境界値・2000色ファジング）", TestFeature2_EyedropperColorFormat);
    RunSuite("3. ショートカットキー解析", TestFeature3_ShortcutParser);
    RunSuite("4. IPC 共有状態＆コマンドリングバッファ", TestFeature4_IpcRingBuffer);
    RunSuite("5. アップデータ URL検証・バージョン比較・キャンセル制御", TestFeature5_UpdateCheckerSecurityAndCancel);
    RunSuite("6. ポータブル INI 永続化・互換・壊れた INI 500回ファジング", TestFeature6_PortableIniPersistenceAndFuzz);

    std::printf("----------------------------------------\n");
    std::printf("結果: %d / %d スイート合格 (合計 %d チェック)\n",
        g_totalSuites - g_failedSuites, g_totalSuites, g_totalChecks);

    return (g_failedSuites == 0) ? 0 : 1;
}
