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

    // InitializeXamlDiagnosticsEx を呼び出して TAP DLL を注入（リトライ付き）
    static HRESULT InjectTap(
        DWORD explorerPid,
        const std::wstring& tapDllFullPath,
        int maxRetries = 15);
};

} // namespace uclock::loader
