#pragma once

#include <string>
#include <windows.h>

namespace uclock {

// クラシック時計互換の書式フォーマット文字列パーサ
// 対応トークン:
//   yyyy, yy, mmmm, mmm, mm, m, dddd, ddd, dd, d,
//   HH, H, hh, h, nn, n, ss, s, tt, \n, "..." リテラル
class ClockFormatter {
public:
    static std::wstring Format(
        const std::wstring& pattern,
        const SYSTEMTIME& st,
        const std::wstring& locale = L"ja");

    static std::wstring FormatNow(
        const std::wstring& pattern,
        const std::wstring& locale = L"ja");
};

} // namespace uclock
