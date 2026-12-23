#pragma once

#include <cstdint>
#include <string>

namespace uclock {

// スポイトで取得・保存した色をクリップボードへコピー／表示する際の書式
enum class EyedropperColorFormat : int32_t {
    Hex = 0,          // #RRGGBB (既定、例: #1E90FF)
    HexLiteral = 1,   // 0xRRGGBB (例: 0x1E90FF)
    Rgb = 2,          // RGB(R, G, B) (例: RGB(30, 144, 255))
    Hsl = 3,          // hsl(H, S%, L%) (例: hsl(210, 100%, 56%))
    Hsv = 4,          // hsv(H, S%, V%) (例: hsv(210, 88%, 100%))
    CssModernRgb = 5, // rgb(R G B) (例: rgb(30 144 255))
};

constexpr int kEyedropperColorFormatCount = 6;

// 文字列を正規化された INI 保存名へ変換する（不正値は L"Hex"）
std::wstring NormalizeEyedropperColorFormat(const std::wstring& value);

// INI 保存名から列挙値へ変換する（不正値は EyedropperColorFormat::Hex）
EyedropperColorFormat ParseEyedropperColorFormat(const std::wstring& value);

// 整数値 (0..5) から列挙値へ安全に変換する
EyedropperColorFormat EyedropperColorFormatFromInt(int32_t value);

// 列挙値から INI 保存名へ変換する
const wchar_t* EyedropperColorFormatToIniName(EyedropperColorFormat fmt);

// 列挙値から設定画面ドロップダウン用の表示名を取得する
const wchar_t* EyedropperColorFormatDisplayLabel(EyedropperColorFormat fmt);

// カーソル追従カードの幅計算用（書式ごとの代表最大幅文字列）を取得する
const wchar_t* EyedropperColorFormatSampleWidthText(EyedropperColorFormat fmt);

// "#RRGGBB" 文字列を 0x00RRGGBB へ変換する
bool TryParseHexColorRgb24(const std::wstring& hex, uint32_t& outRgb24);

// 0x00RRGGBB を正規の "#RRGGBB"（大文字）へ変換する
std::wstring FormatCanonicalHexColor(uint32_t rgb24);

// 0x00RRGGBB を指定されたコピー書式文字列へ変換する
std::wstring FormatColorValue(uint32_t rgb24, EyedropperColorFormat fmt);

// "#RRGGBB" 文字列を指定されたコピー書式文字列へ変換する（解析失敗時は元の文字列を返す）
std::wstring FormatColorValueFromHex(const std::wstring& hex, EyedropperColorFormat fmt);

} // namespace uclock
