#pragma once

#include <string>
#include <windows.h>

namespace uclock::loader {

// explorer.exe 内に既存の UClockCore*.dll がロード済みかどうかの判定結果
enum class LoadedCoreDllState {
    None,             // 未ロード（初回起動・エクスプローラー再起動直後）
    SameVersion,      // 同一ファイル名（同一ハッシュ）の DLL が残存（通常終了後の再起動）
    DifferentVersion, // 別ファイル名（別ハッシュ）の旧 DLL が残存（アップデート適用時）
};

// InitializeXamlDiagnosticsEx を利用して explorer.exe の XAML スレッドへ
// UClockCore.dll (TAP) を注入するヘルパークラス
class XamlInjector {
public:
    // タスクバー (Shell_TrayWnd) を所有する explorer.exe の PID を取得
    static DWORD FindTaskbarExplorerPid();

    // explorer.exe がロードしている XAML ランタイム DLL パスを検出
    static std::wstring DetectXamlRuntimeDllPath(DWORD explorerPid);

    // 対象 explorer.exe に既存の UClockCore*.dll がロード済みかを判定する
    static LoadedCoreDllState DetectLoadedCoreDllState(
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
