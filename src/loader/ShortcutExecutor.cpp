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

WORD ParseTokenToVk(const std::wstring& token) {
    if (token.empty()) return 0;

    if (token == L"WIN" || token == L"LWIN" || token == L"SUPER" || token == L"META") return VK_LWIN;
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
    if (token == L"PRINTSCREEN" || token == L"PRTSC" || token == L"SNAPSHOT") return VK_SNAPSHOT;
    if (token == L"PAUSE") return VK_PAUSE;
    if (token == L"APPS" || token == L"MENU") return VK_APPS;
    if (token == L"VOLUMEUP" || token == L"VOLUP") return VK_VOLUME_UP;
    if (token == L"VOLUMEDOWN" || token == L"VOLDOWN") return VK_VOLUME_DOWN;
    if (token == L"VOLUMEMUTE" || token == L"MUTE") return VK_VOLUME_MUTE;
    if (token == L"MEDIAPLAYPAUSE" || token == L"PLAYPAUSE") return VK_MEDIA_PLAY_PAUSE;
    if (token == L"MEDIANEXT" || token == L"NEXTTRACK") return VK_MEDIA_NEXT_TRACK;
    if (token == L"MEDIAPREV" || token == L"PREVTRACK") return VK_MEDIA_PREV_TRACK;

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

    size_t pos = 0;
    while (pos <= shortcutText.size()) {
        size_t plus = shortcutText.find(L'+', pos);
        const std::wstring rawTok = (plus == std::wstring::npos)
            ? shortcutText.substr(pos)
            : shortcutText.substr(pos, plus - pos);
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

bool ShortcutExecutor::IsValid(const std::wstring& shortcutText) {
    std::vector<WORD> mods;
    std::vector<WORD> keys;
    return ParseShortcut(shortcutText, mods, keys);
}

bool ShortcutExecutor::Execute(const std::wstring& shortcutText) {
    std::vector<WORD> mods;
    std::vector<WORD> keys;
    if (!ParseShortcut(shortcutText, mods, keys)) {
        Logger::Warn(L"ショートカットキーの解釈に失敗しました: " + shortcutText);
        return false;
    }

    std::vector<INPUT> inputs;
    inputs.reserve((mods.size() + keys.size()) * 2);

    // 1. 修飾キーを押下
    for (WORD vk : mods) {
        inputs.push_back(MakeKeyInput(vk, false));
    }
    // 2. メインキーを押下
    for (WORD vk : keys) {
        inputs.push_back(MakeKeyInput(vk, false));
    }
    // 3. メインキーを解放（逆順）
    for (auto it = keys.rbegin(); it != keys.rend(); ++it) {
        inputs.push_back(MakeKeyInput(*it, true));
    }
    // 4. 修飾キーを解放（逆順）
    for (auto it = mods.rbegin(); it != mods.rend(); ++it) {
        inputs.push_back(MakeKeyInput(*it, true));
    }

    if (inputs.empty()) {
        return false;
    }

    const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    Logger::Info(L"ショートカットキーを実行しました: " + shortcutText);
    return sent == inputs.size();
}

} // namespace uclock::loader
