#include "common/ClockFormatter.h"

#include <cstdio>

namespace uclock {

namespace {

std::wstring Pad2(int value) {
    wchar_t buf[8]{};
    swprintf_s(buf, L"%02d", value);
    return buf;
}

std::wstring Pad4(int value) {
    wchar_t buf[16]{};
    swprintf_s(buf, L"%04d", value);
    return buf;
}

bool StartsWithAt(const std::wstring& text, size_t index, const wchar_t* token) {
    size_t i = 0;
    while (token[i] != L'\0') {
        if (index + i >= text.size() || text[index + i] != token[i]) {
            return false;
        }
        ++i;
    }
    return true;
}

const wchar_t* GetDayOfWeekShort(WORD dow, bool isJa) {
    static constexpr const wchar_t* kJa[] = { L"日", L"月", L"火", L"水", L"木", L"金", L"土" };
    static constexpr const wchar_t* kEn[] = { L"Sun", L"Mon", L"Tue", L"Wed", L"Thu", L"Fri", L"Sat" };
    if (dow > 6) return L"";
    return isJa ? kJa[dow] : kEn[dow];
}

const wchar_t* GetDayOfWeekLong(WORD dow, bool isJa) {
    static constexpr const wchar_t* kJa[] = { L"日曜日", L"月曜日", L"火曜日", L"水曜日", L"木曜日", L"金曜日", L"土曜日" };
    static constexpr const wchar_t* kEn[] = { L"Sunday", L"Monday", L"Tuesday", L"Wednesday", L"Thursday", L"Friday", L"Saturday" };
    if (dow > 6) return L"";
    return isJa ? kJa[dow] : kEn[dow];
}

const wchar_t* GetMonthShortEn(WORD month) {
    static constexpr const wchar_t* kEn[] = {
        L"", L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun",
        L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"
    };
    return (month >= 1 && month <= 12) ? kEn[month] : L"";
}

const wchar_t* GetMonthLongEn(WORD month) {
    static constexpr const wchar_t* kEn[] = {
        L"", L"January", L"February", L"March", L"April", L"May", L"June",
        L"July", L"August", L"September", L"October", L"November", L"December"
    };
    return (month >= 1 && month <= 12) ? kEn[month] : L"";
}

} // namespace

std::wstring ClockFormatter::Format(
    const std::wstring& pattern,
    const SYSTEMTIME& st,
    const std::wstring& locale) {
    const bool isJa = (locale.empty() || locale == L"ja" || locale == L"JA");
    const int hour12 = (st.wHour % 12 == 0) ? 12 : (st.wHour % 12);

    std::wstring out;
    out.reserve(pattern.size() * 2);

    size_t i = 0;
    while (i < pattern.size()) {
        // ダブルクォートで囲まれた文字列はそのままリテラル出力
        if (pattern[i] == L'"') {
            ++i;
            while (i < pattern.size() && pattern[i] != L'"') {
                out.push_back(pattern[i++]);
            }
            if (i < pattern.size() && pattern[i] == L'"') {
                ++i;
            }
            continue;
        }

        // エスケープシーケンス（\n で改行、\\ でバックスラッシュ）
        if (pattern[i] == L'\\' && i + 1 < pattern.size()) {
            const wchar_t next = pattern[i + 1];
            if (next == L'n') {
                out.push_back(L'\n');
                i += 2;
                continue;
            }
            if (next == L'\\') {
                out.push_back(L'\\');
                i += 2;
                continue;
            }
        }

        // 年
        if (StartsWithAt(pattern, i, L"yyyy")) {
            out += Pad4(st.wYear);
            i += 4;
        } else if (StartsWithAt(pattern, i, L"yy")) {
            out += Pad2(st.wYear % 100);
            i += 2;
        }
        // 月
        else if (StartsWithAt(pattern, i, L"mmmm")) {
            out += isJa ? (std::to_wstring(st.wMonth) + L"月") : GetMonthLongEn(st.wMonth);
            i += 4;
        } else if (StartsWithAt(pattern, i, L"mmm")) {
            out += isJa ? (std::to_wstring(st.wMonth) + L"月") : GetMonthShortEn(st.wMonth);
            i += 3;
        } else if (StartsWithAt(pattern, i, L"mm")) {
            out += Pad2(st.wMonth);
            i += 2;
        } else if (pattern[i] == L'm') {
            out += std::to_wstring(st.wMonth);
            i += 1;
        }
        // 曜日・日
        else if (StartsWithAt(pattern, i, L"dddd")) {
            out += GetDayOfWeekLong(st.wDayOfWeek, isJa);
            i += 4;
        } else if (StartsWithAt(pattern, i, L"ddd")) {
            out += GetDayOfWeekShort(st.wDayOfWeek, isJa);
            i += 3;
        } else if (StartsWithAt(pattern, i, L"dd")) {
            out += Pad2(st.wDay);
            i += 2;
        } else if (pattern[i] == L'd') {
            out += std::to_wstring(st.wDay);
            i += 1;
        }
        // 時（HH/hh は24時間ゼロ埋め、Hは24時間、hは12時間）
        else if (StartsWithAt(pattern, i, L"HH") || StartsWithAt(pattern, i, L"hh")) {
            out += Pad2(st.wHour);
            i += 2;
        } else if (pattern[i] == L'H') {
            out += std::to_wstring(st.wHour);
            i += 1;
        } else if (pattern[i] == L'h') {
            out += std::to_wstring(hour12);
            i += 1;
        }
        // 分（クラシック書式互換の nn / n）
        else if (StartsWithAt(pattern, i, L"nn")) {
            out += Pad2(st.wMinute);
            i += 2;
        } else if (pattern[i] == L'n') {
            out += std::to_wstring(st.wMinute);
            i += 1;
        }
        // 秒
        else if (StartsWithAt(pattern, i, L"ss")) {
            out += Pad2(st.wSecond);
            i += 2;
        } else if (pattern[i] == L's') {
            out += std::to_wstring(st.wSecond);
            i += 1;
        }
        // 午前 / 午後
        else if (StartsWithAt(pattern, i, L"tt")) {
            if (isJa) {
                out += (st.wHour < 12) ? L"午前" : L"午後";
            } else {
                out += (st.wHour < 12) ? L"AM" : L"PM";
            }
            i += 2;
        }
        // その他の文字はそのまま出力
        else {
            out.push_back(pattern[i]);
            ++i;
        }
    }

    return out;
}

std::wstring ClockFormatter::FormatNow(
    const std::wstring& pattern,
    const std::wstring& locale) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return Format(pattern, st, locale);
}

namespace {

bool IsAsciiAlpha(wchar_t ch) {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

// {...} を含まない文字列が「純粋な日時書式パターン」かを判定（一般英単語の誤爆を防止）
bool LooksLikePureDateTimePattern(const std::wstring& s) {
    bool foundToken = false;
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == L'"') {
            ++i;
            while (i < s.size() && s[i] != L'"') ++i;
            if (i < s.size()) ++i;
            continue;
        }
        if (s[i] == L'\\' && i + 1 < s.size()) {
            i += 2;
            continue;
        }
        if (StartsWithAt(s, i, L"yyyy") || StartsWithAt(s, i, L"mmmm") || StartsWithAt(s, i, L"dddd")) {
            foundToken = true;
            i += 4;
            continue;
        }
        if (StartsWithAt(s, i, L"mmm") || StartsWithAt(s, i, L"ddd")) {
            foundToken = true;
            i += 3;
            continue;
        }
        if (StartsWithAt(s, i, L"yy") || StartsWithAt(s, i, L"mm") || StartsWithAt(s, i, L"dd") ||
            StartsWithAt(s, i, L"HH") || StartsWithAt(s, i, L"hh") || StartsWithAt(s, i, L"nn") ||
            StartsWithAt(s, i, L"ss") || StartsWithAt(s, i, L"tt")) {
            foundToken = true;
            i += 2;
            continue;
        }
        if (s[i] == L'm' || s[i] == L'd' || s[i] == L'H' || s[i] == L'h' || s[i] == L'n' || s[i] == L's') {
            // 前後に別の英字が続いていなければ単体日時トークンとみなす
            const bool prevAlpha = (i > 0 && IsAsciiAlpha(s[i - 1]));
            const bool nextAlpha = (i + 1 < s.size() && IsAsciiAlpha(s[i + 1]));
            if (prevAlpha || nextAlpha) {
                return false;
            }
            foundToken = true;
            ++i;
            continue;
        }
        if (IsAsciiAlpha(s[i])) {
            // 日時トークン以外の英字が含まれていれば一般テキスト扱い
            return false;
        }
        ++i;
    }
    return foundToken;
}

std::wstring UnescapePlainSnippet(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        if (s[i] == L'\\' && i + 1 < s.size()) {
            if (s[i + 1] == L'n') {
                out.push_back(L'\n');
                i += 2;
                continue;
            }
            if (s[i + 1] == L't') {
                out.push_back(L'\t');
                i += 2;
                continue;
            }
            if (s[i + 1] == L'\\') {
                out.push_back(L'\\');
                i += 2;
                continue;
            }
        }
        if (s[i] == L'{' && i + 1 < s.size() && s[i + 1] == L'{') {
            out.push_back(L'{');
            i += 2;
            continue;
        }
        if (s[i] == L'}' && i + 1 < s.size() && s[i + 1] == L'}') {
            out.push_back(L'}');
            i += 2;
            continue;
        }
        out.push_back(s[i++]);
    }
    return out;
}

} // namespace

std::wstring ClockFormatter::FormatSnippet(
    const std::wstring& snippet,
    const SYSTEMTIME& st,
    const std::wstring& locale) {
    // 1. {...} タグ記法を含むか確認（{{ / }} はリテラル波括弧としてエスケープ）
    bool hasBraceTag = false;
    for (size_t i = 0; i < snippet.size(); ++i) {
        if (snippet[i] == L'{') {
            if (i + 1 < snippet.size() && snippet[i + 1] == L'{') {
                ++i;
                continue;
            }
            if (snippet.find(L'}', i + 1) != std::wstring::npos) {
                hasBraceTag = true;
                break;
            }
        }
    }

    if (hasBraceTag) {
        std::wstring out;
        out.reserve(snippet.size() * 2);
        size_t i = 0;
        while (i < snippet.size()) {
            if (snippet[i] == L'{' && i + 1 < snippet.size() && snippet[i + 1] == L'{') {
                out.push_back(L'{');
                i += 2;
                continue;
            }
            if (snippet[i] == L'}' && i + 1 < snippet.size() && snippet[i + 1] == L'}') {
                out.push_back(L'}');
                i += 2;
                continue;
            }
            if (snippet[i] == L'{') {
                const size_t closePos = snippet.find(L'}', i + 1);
                if (closePos != std::wstring::npos) {
                    const std::wstring inner = snippet.substr(i + 1, closePos - (i + 1));
                    out += Format(inner, st, locale);
                    i = closePos + 1;
                    continue;
                }
            }
            if (snippet[i] == L'\\' && i + 1 < snippet.size()) {
                if (snippet[i + 1] == L'n') {
                    out.push_back(L'\n');
                    i += 2;
                    continue;
                }
                if (snippet[i + 1] == L't') {
                    out.push_back(L'\t');
                    i += 2;
                    continue;
                }
                if (snippet[i + 1] == L'\\') {
                    out.push_back(L'\\');
                    i += 2;
                    continue;
                }
            }
            out.push_back(snippet[i++]);
        }
        return out;
    }

    // 2. {...} が無く、純粋な日時書式パターン（例: yyyy/mm/dd(ddd) HH:nn:ss）ならそのまま展開
    if (LooksLikePureDateTimePattern(snippet)) {
        return Format(snippet, st, locale);
    }

    // 3. 一般テキスト（URL・英字混在・定型文等）は日時トークンを誤展開せず改行等のみ処理
    return UnescapePlainSnippet(snippet);
}

std::wstring ClockFormatter::FormatSnippetNow(
    const std::wstring& snippet,
    const std::wstring& locale) {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    return FormatSnippet(snippet, st, locale);
}

} // namespace uclock
