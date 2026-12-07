#pragma once

#include <string>

namespace uclock {

// ユーザーのスタートアップフォルダ (shell:startup) に UClock.lnk を作成・削除して
// レジストリを汚さずに Windows 起動時の自動起動を管理するクラス
class StartupManager {
public:
    // スタートアップショートカット (UClock.lnk) のフルパスを取得
    static std::wstring GetShortcutPath();

    // 現在スタートアップに登録されているか確認
    // expectedExePath を指定した場合はショートカットのリンク先が一致するかも検証する
    static bool IsEnabled(const std::wstring& expectedExePath = {});

    // スタートアップ登録を有効化（ショートカット作成）または無効化（削除）
    static bool SetEnabled(const std::wstring& exeFullPath, bool enable);
};

} // namespace uclock
