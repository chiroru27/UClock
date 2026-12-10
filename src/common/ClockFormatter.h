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

    // 定型テキスト（スニペット）内の日時タグを安全に展開する
    // - {yyyy/mm/dd HH:nn} のように {...} タグを含む場合は {...} 内のみ日時展開
    // - {...} を含まない純粋な日時書式は従来どおり展開、一般テキストは \n 改行のみ展開
    static std::wstring FormatSnippet(
        const std::wstring& snippet,
        const SYSTEMTIME& st,
        const std::wstring& locale = L"ja");

    static std::wstring FormatSnippetNow(
        const std::wstring& snippet,
        const std::wstring& locale = L"ja");
};

} // namespace uclock
