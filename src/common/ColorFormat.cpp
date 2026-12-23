#include "common/ColorFormat.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <cwctype>

namespace uclock {

namespace {

int NormalizeHueDegrees(double hueDeg) {
    int h = static_cast<int>(std::lround(hueDeg));
    h %= 360;
    if (h < 0) {
        h += 360;
    }
    if (h == 360) {
        h = 0;
    }
    return h;
}

int HexDigitValue(wchar_t ch) {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
    if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
    return -1;
}

} // namespace

std::wstring NormalizeEyedropperColorFormat(const std::wstring& value) {
    return EyedropperColorFormatToIniName(ParseEyedropperColorFormat(value));
}

EyedropperColorFormat ParseEyedropperColorFormat(const std::wstring& value) {
    if (_wcsicmp(value.c_str(), L"Hex") == 0) return EyedropperColorFormat::Hex;
    if (_wcsicmp(value.c_str(), L"HexLiteral") == 0) return EyedropperColorFormat::HexLiteral;
    if (_wcsicmp(value.c_str(), L"Rgb") == 0) return EyedropperColorFormat::Rgb;
    if (_wcsicmp(value.c_str(), L"Hsl") == 0) return EyedropperColorFormat::Hsl;
    if (_wcsicmp(value.c_str(), L"Hsv") == 0) return EyedropperColorFormat::Hsv;
    if (_wcsicmp(value.c_str(), L"CssModernRgb") == 0) return EyedropperColorFormat::CssModernRgb;
    return EyedropperColorFormat::Hex;
}

EyedropperColorFormat EyedropperColorFormatFromInt(int32_t value) {
    if (value < 0 || value >= kEyedropperColorFormatCount) {
        return EyedropperColorFormat::Hex;
    }
    return static_cast<EyedropperColorFormat>(value);
}

const wchar_t* EyedropperColorFormatToIniName(EyedropperColorFormat fmt) {
    switch (fmt) {
    case EyedropperColorFormat::Hex:          return L"Hex";
    case EyedropperColorFormat::HexLiteral:   return L"HexLiteral";
    case EyedropperColorFormat::Rgb:          return L"Rgb";
    case EyedropperColorFormat::Hsl:          return L"Hsl";
    case EyedropperColorFormat::Hsv:          return L"Hsv";
    case EyedropperColorFormat::CssModernRgb: return L"CssModernRgb";
    default:                                  return L"Hex";
    }
}

const wchar_t* EyedropperColorFormatDisplayLabel(EyedropperColorFormat fmt) {
    switch (fmt) {
    case EyedropperColorFormat::Hex:          return L"HEX (#RRGGBB)";
    case EyedropperColorFormat::HexLiteral:   return L"Hex Literal (0xRRGGBB)";
    case EyedropperColorFormat::Rgb:          return L"RGB (RGB(R, G, B))";
    case EyedropperColorFormat::Hsl:          return L"HSL (hsl(H, S%, L%))";
    case EyedropperColorFormat::Hsv:          return L"HSV / HSB (hsv(H, S%, V%))";
    case EyedropperColorFormat::CssModernRgb: return L"CSS Modern RGB (rgb(R G B))";
    default:                                  return L"HEX (#RRGGBB)";
    }
}

const wchar_t* EyedropperColorFormatSampleWidthText(EyedropperColorFormat fmt) {
    switch (fmt) {
    case EyedropperColorFormat::Hex:          return L"#FFFFFF";
    case EyedropperColorFormat::HexLiteral:   return L"0xFFFFFF";
    case EyedropperColorFormat::Rgb:          return L"RGB(255, 255, 255)";
    case EyedropperColorFormat::Hsl:          return L"hsl(360, 100%, 100%)";
    case EyedropperColorFormat::Hsv:          return L"hsv(360, 100%, 100%)";
    case EyedropperColorFormat::CssModernRgb: return L"rgb(255 255 255)";
    default:                                  return L"#FFFFFF";
    }
}

bool TryParseHexColorRgb24(const std::wstring& hex, uint32_t& outRgb24) {
    size_t start = 0;
    while (start < hex.size() && std::iswspace(hex[start])) ++start;
    if (start < hex.size() && hex[start] == L'#') ++start;
    if (start + 6 > hex.size()) return false;

    uint32_t value = 0;
    for (size_t i = 0; i < 6; ++i) {
        const int d = HexDigitValue(hex[start + i]);
        if (d < 0) return false;
        value = (value << 4) | static_cast<uint32_t>(d);
    }
    for (size_t i = start + 6; i < hex.size(); ++i) {
        if (!std::iswspace(hex[i])) return false;
    }
    outRgb24 = value;
    return true;
}

std::wstring FormatCanonicalHexColor(uint32_t rgb24) {
    wchar_t buf[16]{};
    swprintf_s(
        buf,
        L"#%02X%02X%02X",
        static_cast<unsigned>((rgb24 >> 16) & 0xFFu),
        static_cast<unsigned>((rgb24 >> 8) & 0xFFu),
        static_cast<unsigned>(rgb24 & 0xFFu));
    return buf;
}

std::wstring FormatColorValue(uint32_t rgb24, EyedropperColorFormat fmt) {
    const unsigned rInt = static_cast<unsigned>((rgb24 >> 16) & 0xFFu);
    const unsigned gInt = static_cast<unsigned>((rgb24 >> 8) & 0xFFu);
    const unsigned bInt = static_cast<unsigned>(rgb24 & 0xFFu);

    wchar_t buf[64]{};
    switch (fmt) {
    case EyedropperColorFormat::Hex:
        swprintf_s(buf, L"#%02X%02X%02X", rInt, gInt, bInt);
        return buf;

    case EyedropperColorFormat::HexLiteral:
        swprintf_s(buf, L"0x%02X%02X%02X", rInt, gInt, bInt);
        return buf;

    case EyedropperColorFormat::Rgb:
        swprintf_s(buf, L"RGB(%u, %u, %u)", rInt, gInt, bInt);
        return buf;

    case EyedropperColorFormat::CssModernRgb:
        swprintf_s(buf, L"rgb(%u %u %u)", rInt, gInt, bInt);
        return buf;

    case EyedropperColorFormat::Hsl: {
        const double r = static_cast<double>(rInt) / 255.0;
        const double g = static_cast<double>(gInt) / 255.0;
        const double b = static_cast<double>(bInt) / 255.0;
        const double maxC = std::max({ r, g, b });
        const double minC = std::min({ r, g, b });
        const double delta = maxC - minC;
        const double l = (maxC + minC) * 0.5;

        int hDeg = 0;
        int sPct = 0;
        if (rInt != gInt || gInt != bInt) {
            double rawH = 0.0;
            if (maxC == r) {
                rawH = 60.0 * std::fmod(((g - b) / delta), 6.0);
            } else if (maxC == g) {
                rawH = 60.0 * (((b - r) / delta) + 2.0);
            } else {
                rawH = 60.0 * (((r - g) / delta) + 4.0);
            }
            hDeg = NormalizeHueDegrees(rawH);

            const double denom = 1.0 - std::abs(2.0 * l - 1.0);
            const double s = (denom > 0.0) ? (delta / denom) : 0.0;
            sPct = std::clamp(static_cast<int>(std::lround(s * 100.0)), 0, 100);
        }
        const int lPct = std::clamp(static_cast<int>(std::lround(l * 100.0)), 0, 100);
        swprintf_s(buf, L"hsl(%d, %d%%, %d%%)", hDeg, sPct, lPct);
        return buf;
    }

    case EyedropperColorFormat::Hsv: {
        const double r = static_cast<double>(rInt) / 255.0;
        const double g = static_cast<double>(gInt) / 255.0;
        const double b = static_cast<double>(bInt) / 255.0;
        const double maxC = std::max({ r, g, b });
        const double minC = std::min({ r, g, b });
        const double delta = maxC - minC;

        int hDeg = 0;
        int sPct = 0;
        if (rInt != gInt || gInt != bInt) {
            double rawH = 0.0;
            if (maxC == r) {
                rawH = 60.0 * std::fmod(((g - b) / delta), 6.0);
            } else if (maxC == g) {
                rawH = 60.0 * (((b - r) / delta) + 2.0);
            } else {
                rawH = 60.0 * (((r - g) / delta) + 4.0);
            }
            hDeg = NormalizeHueDegrees(rawH);

            const double s = (maxC > 0.0) ? (delta / maxC) : 0.0;
            sPct = std::clamp(static_cast<int>(std::lround(s * 100.0)), 0, 100);
        }
        const int vPct = std::clamp(static_cast<int>(std::lround(maxC * 100.0)), 0, 100);
        swprintf_s(buf, L"hsv(%d, %d%%, %d%%)", hDeg, sPct, vPct);
        return buf;
    }

    default:
        return FormatCanonicalHexColor(rgb24);
    }
}

std::wstring FormatColorValueFromHex(const std::wstring& hex, EyedropperColorFormat fmt) {
    uint32_t rgb24 = 0;
    if (!TryParseHexColorRgb24(hex, rgb24)) {
        return hex;
    }
    return FormatColorValue(rgb24, fmt);
}

} // namespace uclock
