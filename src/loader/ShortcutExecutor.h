#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace uclock::loader {

// "Win+Tab" や "Ctrl+Shift+S" のようなショートカット表記をパース・正規化し SendInput で送出するユーティリティ
class ShortcutExecutor {
public:
    // ショートカット文字列が有効に解釈可能か確認
    static bool IsValid(const std::wstring& shortcutText);

    // 任意の有効なショートカット文字列を統一形式（例: "Win+Shift+S"）へ正規化する（無効時は空文字）
    static std::wstring Normalize(const std::wstring& shortcutText);

    // キートップ表示用に正規化されたトークン列（例: {"Win", "Shift", "S"}）へ分解する
    static std::vector<std::wstring> ParseDisplayTokens(const std::wstring& shortcutText);

    // 修飾キーなしで単体登録を許可する特殊キー（F1〜F24・PrintScreen・音量/メディアキー）か判定する
    static bool IsStandaloneAllowedKey(WORD vk);

    // 仮想キーコードから正規トークン名（例: VK_TAB -> "Tab"）へ変換する（未対応時は空文字）
    static std::wstring FormatVirtualKeyName(WORD vk);

    // 押下中の修飾キーとメインキーから正規ショートカット文字列を組み立てる（無効時は空文字）
    static std::wstring FormatFromVirtualKeys(
        bool win,
        bool ctrl,
        bool alt,
        bool shift,
        WORD mainVk);

    // ショートカットを SendInput で実行する（失敗時は false）
    static bool Execute(const std::wstring& shortcutText);
};

} // namespace uclock::loader
