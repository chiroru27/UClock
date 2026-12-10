#pragma once

#include <string>

namespace uclock::loader {

// "Win+Tab" や "Ctrl+Shift+S" のようなショートカット表記をパースし SendInput で送出するユーティリティ
class ShortcutExecutor {
public:
    // ショートカット文字列が有効に解釈可能か確認
    static bool IsValid(const std::wstring& shortcutText);

    // ショートカットを SendInput で実行する（失敗時は false）
    static bool Execute(const std::wstring& shortcutText);
};

} // namespace uclock::loader
