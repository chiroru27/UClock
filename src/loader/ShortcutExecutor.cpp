#include "loader/ShortcutExecutor.h"
#include "common/Logger.h"

#include <windows.h>
#include <algorithm>
#include <cwctype>
#include <vector>

namespace uclock::loader {

namespace {

std::wstring TrimAndUpper(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) ++start;
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) --end;
    std::wstring out = s.substr(start, end - start);
    std::transform(out.begin(), out.end(), out.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towupper(ch));
    });
    return out;
}

bool IsExtendedVirtualKey(WORD vk) {
    switch (vk) {
    case VK_LWIN:
    case VK_RWIN:
    case VK_APPS:
    case VK_RCONTROL:
    case VK_RMENU:
    case VK_INSERT:
    case VK_DELETE:
    case VK_HOME:
    case VK_END:
    case VK_PRIOR:
    case VK_NEXT:
    case VK_LEFT:
    case VK_RIGHT:
    case VK_UP:
    case VK_DOWN:
    case VK_SNAPSHOT:
    case VK_DIVIDE:
    case VK_NUMLOCK:
        return true;
    default:
        return false;
    }
}

bool IsModifierKey(WORD vk) {
    return vk == VK_LWIN || vk == VK_RWIN || vk == VK_CONTROL || vk == VK_LCONTROL ||
           vk == VK_RCONTROL || vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT;
}

WORD CanonicalizeModifierVk(WORD vk) {
    switch (vk) {
    case VK_LWIN:
    case VK_RWIN:
        return VK_LWIN;
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
        return VK_CONTROL;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        return VK_MENU;
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
        return VK_SHIFT;
    default:
        return vk;
    }
}

WORD ParseTokenToVk(const std::wstring& token) {
    if (token.empty()) return 0;

    if (token == L"WIN" || token == L"LWIN" || token == L"WINDOWS" || token == L"SUPER" || token == L"META") return VK_LWIN;
    if (token == L"RWIN") return VK_RWIN;
    if (token == L"CTRL" || token == L"CONTROL" || token == L"LCTRL") return VK_CONTROL;
    if (token == L"RCTRL") return VK_RCONTROL;
    if (token == L"ALT" || token == L"LALT") return VK_MENU;
    if (token == L"RALT") return VK_RMENU;
    if (token == L"SHIFT" || token == L"LSHIFT") return VK_SHIFT;
    if (token == L"RSHIFT") return VK_RSHIFT;

    if (token == L"TAB") return VK_TAB;
    if (token == L"ENTER" || token == L"RETURN") return VK_RETURN;
    if (token == L"ESC" || token == L"ESCAPE") return VK_ESCAPE;
    if (token == L"SPACE") return VK_SPACE;
    if (token == L"BACKSPACE" || token == L"BS" || token == L"BACK") return VK_BACK;
    if (token == L"DELETE" || token == L"DEL") return VK_DELETE;
    if (token == L"INSERT" || token == L"INS") return VK_INSERT;
    if (token == L"HOME") return VK_HOME;
    if (token == L"END") return VK_END;
    if (token == L"PAGEUP" || token == L"PGUP") return VK_PRIOR;
    if (token == L"PAGEDOWN" || token == L"PGDN") return VK_NEXT;
    if (token == L"UP") return VK_UP;
    if (token == L"DOWN") return VK_DOWN;
    if (token == L"LEFT") return VK_LEFT;
    if (token == L"RIGHT") return VK_RIGHT;
    if (token == L"PRINTSCREEN" || token == L"PRTSC" || token == L"PRTSCR" || token == L"SNAPSHOT") return VK_SNAPSHOT;
    if (token == L"PAUSE") return VK_PAUSE;
    if (token == L"APPS" || token == L"MENU") return VK_APPS;
    if (token == L"VOLUMEUP" || token == L"VOLUP") return VK_VOLUME_UP;
    if (token == L"VOLUMEDOWN" || token == L"VOLDOWN") return VK_VOLUME_DOWN;
    if (token == L"VOLUMEMUTE" || token == L"MUTE") return VK_VOLUME_MUTE;
    if (token == L"MEDIAPLAYPAUSE" || token == L"PLAYPAUSE") return VK_MEDIA_PLAY_PAUSE;
    if (token == L"MEDIANEXT" || token == L"NEXTTRACK") return VK_MEDIA_NEXT_TRACK;
    if (token == L"MEDIAPREV" || token == L"PREVTRACK") return VK_MEDIA_PREV_TRACK;
    if (token == L"PLUS") return VK_OEM_PLUS;

    // F1 〜 F24
    if (token.size() >= 2 && token[0] == L'F') {
        try {
            size_t pos = 0;
            const int fn = std::stoi(token.substr(1), &pos);
            if (pos == token.size() - 1 && fn >= 1 && fn <= 24) {
                return static_cast<WORD>(VK_F1 + (fn - 1));
            }
        } catch (...) {
        }
    }

    // 単一文字（A-Z, 0-9, 記号）
    if (token.size() == 1) {
        const wchar_t ch = token[0];
        if ((ch >= L'A' && ch <= L'Z') || (ch >= L'0' && ch <= L'9')) {
            return static_cast<WORD>(ch);
        }
        const SHORT vkScan = VkKeyScanW(ch);
        if (vkScan != -1) {
            return static_cast<WORD>(vkScan & 0xFF);
        }
    }

    return 0;
}

bool ParseShortcut(const std::wstring& shortcutText, std::vector<WORD>& outModifiers, std::vector<WORD>& outKeys) {
    outModifiers.clear();
    outKeys.clear();

    // 全角プラス（＋）も区切り文字として許容する
    std::wstring normalizedSep = shortcutText;
    for (wchar_t& ch : normalizedSep) {
        if (ch == L'＋') {
            ch = L'+';
        }
    }

    size_t pos = 0;
    while (pos <= normalizedSep.size()) {
        size_t plus = normalizedSep.find(L'+', pos);
        const std::wstring rawTok = (plus == std::wstring::npos)
            ? normalizedSep.substr(pos)
            : normalizedSep.substr(pos, plus - pos);
        const std::wstring tok = TrimAndUpper(rawTok);
        if (!tok.empty()) {
            const WORD vk = ParseTokenToVk(tok);
            if (vk == 0) {
                return false;
            }
            if (IsModifierKey(vk)) {
                if (std::find(outModifiers.begin(), outModifiers.end(), vk) == outModifiers.end()) {
                    outModifiers.push_back(vk);
                }
            } else {
                outKeys.push_back(vk);
            }
        }
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }

    return !outKeys.empty() || !outModifiers.empty();
}

INPUT MakeKeyInput(WORD vk, bool keyUp) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    DWORD flags = 0;
    if (IsExtendedVirtualKey(vk)) {
        flags |= KEYEVENTF_EXTENDEDKEY;
    }
    if (keyUp) {
        flags |= KEYEVENTF_KEYUP;
    }
    in.ki.dwFlags = flags;
    return in;
}

} // namespace

bool ShortcutExecutor::IsStandaloneAllowedKey(WORD vk) {
    if (vk >= VK_F1 && vk <= VK_F24) {
        return true;
    }
    switch (vk) {
    case VK_SNAPSHOT:
    case VK_PAUSE:
    case VK_VOLUME_UP:
    case VK_VOLUME_DOWN:
    case VK_VOLUME_MUTE:
    case VK_MEDIA_PLAY_PAUSE:
    case VK_MEDIA_NEXT_TRACK:
    case VK_MEDIA_PREV_TRACK:
        return true;
    default:
        return false;
    }
}

std::wstring ShortcutExecutor::FormatVirtualKeyName(WORD vk) {
    switch (vk) {
    case VK_LWIN:
    case VK_RWIN:
        return L"Win";
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
        return L"Ctrl";
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        return L"Alt";
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
        return L"Shift";
    case VK_TAB:              return L"Tab";
    case VK_RETURN:           return L"Enter";
    case VK_ESCAPE:           return L"Esc";
    case VK_SPACE:            return L"Space";
    case VK_BACK:             return L"Backspace";
    case VK_DELETE:           return L"Delete";
    case VK_INSERT:           return L"Insert";
    case VK_HOME:             return L"Home";
    case VK_END:              return L"End";
    case VK_PRIOR:            return L"PageUp";
    case VK_NEXT:             return L"PageDown";
    case VK_UP:               return L"Up";
    case VK_DOWN:             return L"Down";
    case VK_LEFT:             return L"Left";
    case VK_RIGHT:            return L"Right";
    case VK_SNAPSHOT:         return L"PrintScreen";
    case VK_PAUSE:            return L"Pause";
    case VK_APPS:             return L"Menu";
    case VK_VOLUME_UP:        return L"VolumeUp";
    case VK_VOLUME_DOWN:      return L"VolumeDown";
    case VK_VOLUME_MUTE:      return L"VolumeMute";
    case VK_MEDIA_PLAY_PAUSE: return L"MediaPlayPause";
    case VK_MEDIA_NEXT_TRACK: return L"MediaNext";
    case VK_MEDIA_PREV_TRACK: return L"MediaPrev";
    default:
        break;
    }

    if (vk >= VK_F1 && vk <= VK_F24) {
        return L"F" + std::to_wstring(static_cast<int>(vk - VK_F1) + 1);
    }

    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }

    // キーボード配列依存の記号キー（+, 空白, 制御文字は除外して安全な 1 文字記号のみ許可）
    if (vk == VK_OEM_PLUS) {
        return L"Plus";
    }
    const UINT ch = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0xFFFFu;
    if (ch >= 0x21 && ch <= 0x7E && ch != '+') {
        const wchar_t wch = static_cast<wchar_t>(std::towupper(static_cast<wint_t>(ch)));
        // 往復解析で同じ仮想キーへ戻る文字のみ採用する
        const SHORT scan = VkKeyScanW(wch);
        if (scan != -1 && static_cast<WORD>(scan & 0xFF) == vk) {
            return std::wstring(1, wch);
        }
    }

    return {};
}

std::wstring ShortcutExecutor::FormatFromVirtualKeys(
    bool win,
    bool ctrl,
    bool alt,
    bool shift,
    WORD mainVk) {
    if (mainVk == 0 || IsModifierKey(mainVk)) {
        return {};
    }

    const bool hasModifier = win || ctrl || alt || shift;
    if (!hasModifier && !IsStandaloneAllowedKey(mainVk)) {
        return {};
    }

    const std::wstring mainName = FormatVirtualKeyName(mainVk);
    if (mainName.empty()) {
        return {};
    }

    std::wstring result;
    auto appendToken = [&](const std::wstring& tok) {
        if (!result.empty()) result += L"+";
        result += tok;
    };
    if (win)   appendToken(L"Win");
    if (ctrl)  appendToken(L"Ctrl");
    if (alt)   appendToken(L"Alt");
    if (shift) appendToken(L"Shift");
    appendToken(mainName);
    return result;
}

bool ShortcutExecutor::IsValid(const std::wstring& shortcutText) {
    std::vector<WORD> mods;
    std::vector<WORD> keys;
    return ParseShortcut(shortcutText, mods, keys);
}

std::wstring ShortcutExecutor::Normalize(const std::wstring& shortcutText) {
    std::vector<WORD> mods;
    std::vector<WORD> keys;
    if (!ParseShortcut(shortcutText, mods, keys)) {
        return {};
    }

    bool win = false;
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    for (WORD m : mods) {
        switch (CanonicalizeModifierVk(m)) {
        case VK_LWIN:    win = true;   break;
        case VK_CONTROL: ctrl = true;  break;
        case VK_MENU:    alt = true;   break;
        case VK_SHIFT:   shift = true; break;
        default: break;
        }
    }

    std::wstring result;
    auto appendToken = [&](const std::wstring& tok) {
        if (tok.empty()) return;
        if (!result.empty()) result += L"+";
        result += tok;
    };

    if (win)   appendToken(L"Win");
    if (ctrl)  appendToken(L"Ctrl");
    if (alt)   appendToken(L"Alt");
    if (shift) appendToken(L"Shift");

    for (WORD k : keys) {
        const std::wstring name = FormatVirtualKeyName(k);
        if (name.empty()) {
            return {};
        }
        appendToken(name);
    }

    return result;
}

std::vector<std::wstring> ShortcutExecutor::ParseDisplayTokens(const std::wstring& shortcutText) {
    std::vector<std::wstring> tokens;
    const std::wstring norm = Normalize(shortcutText);
    if (norm.empty()) {
        return tokens;
    }

    size_t pos = 0;
    while (pos <= norm.size()) {
        const size_t plus = norm.find(L'+', pos);
        const std::wstring tok = (plus == std::wstring::npos)
            ? norm.substr(pos)
            : norm.substr(pos, plus - pos);
        if (!tok.empty()) {
            tokens.push_back(tok);
        }
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }
    return tokens;
}

bool ShortcutExecutor::Execute(const std::wstring& shortcutText) {
    std::vector<WORD> mods;
    std::vector<WORD> keys;
    if (!ParseShortcut(shortcutText, mods, keys)) {
        Logger::Warn(L"無効なショートカット指定のため実行を中止しました: " + shortcutText);
        return false;
    }

    std::vector<INPUT> inputs;
    inputs.reserve((mods.size() + keys.size()) * 2);

    // 1. 修飾キーを押下
    for (WORD vk : mods) {
        inputs.push_back(MakeKeyInput(vk, false));
    }
    // 2. 通常キーを押下・解放
    for (WORD vk : keys) {
        inputs.push_back(MakeKeyInput(vk, false));
        inputs.push_back(MakeKeyInput(vk, true));
    }
    // 3. 修飾キーを逆順で解放
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) {
        inputs.push_back(MakeKeyInput(*it, true));
    }

    if (inputs.empty()) {
        return false;
    }

    const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    if (sent != inputs.size()) {
        Logger::Warn(L"SendInput の送出数が一致しませんでした: " + shortcutText);
        return false;
    }

    Logger::Info(L"ショートカットを実行しました: " + shortcutText);
    return true;
}

} // namespace uclock::loader
