#pragma once

#include <string>
#include <windows.h>

namespace uclock::loader {

// InitializeXamlDiagnosticsEx を利用して explorer.exe の XAML スレッドへ
// UClockCore.dll (TAP) を注入するヘルパークラス
class XamlInjector {
public:
    // タスクバー (Shell_TrayWnd) を所有する explorer.exe の PID を取得
    static DWORD FindTaskbarExplorerPid();

    // explorer.exe がロードしている XAML ランタイム DLL パスを検出
    static std::wstring DetectXamlRuntimeDllPath(DWORD explorerPid);

    // 対象 explorer.exe に、今回注入する DLL とは別ファイル名（別ハッシュ）の
    // 旧 UClockCore*.dll がロード済みかどうかを判定する
    static bool HasConflictingCoreDllLoaded(
        DWORD explorerPid,
        const std::wstring& targetCoreDllPath);

    // InitializeXamlDiagnosticsEx を呼び出して TAP DLL を注入（リトライ付き）
    // リトライ中に explorer.exe の PID が変化した場合は explorerPid を最新値へ更新して返す
    static HRESULT InjectTap(
        DWORD& explorerPid,
        const std::wstring& tapDllFullPath,
        int maxRetries = 15);
};

} // namespace uclock::loader
