#pragma once

#include <windows.h>

namespace uclock::ipc {

// UClockCore.dll の COM TAP クラス ID (CLSID)
// {8E4A7C91-3D25-4B6A-9F12-6C5E8A1D4B70}
constexpr CLSID kTapClsid = {
    0x8e4a7c91, 0x3d25, 0x4b6a,
    { 0x9f, 0x12, 0x6c, 0x5e, 0x8a, 0x1d, 0x4b, 0x70 }
};

// InitializeXamlDiagnosticsEx のエンドポイント名
constexpr wchar_t kXamlDiagEndpoint[] = L"VisualDiagConnection1";

// 多重起動防止用ミューテックス名（ローカルセッション内）
constexpr wchar_t kLoaderMutexName[] = L"Local\\UClock_Loader_Mutex_v1";

// ローダー ⇔ コアDLL 間で共有する名前付きイベント
// 終了要求（ローダー --unload または右クリック「終了」からセット）
constexpr wchar_t kShutdownEventName[] = L"Local\\UClock_Shutdown_Event_v1";

// コアDLL が XAML への接続（SetSite）に成功した通知イベント
constexpr wchar_t kReadyEventName[] = L"Local\\UClock_Ready_Event_v1";

// コアDLL のクリーンアップ（原状回復・フック解除）が完了した通知イベント
constexpr wchar_t kCleanupDoneEventName[] = L"Local\\UClock_CleanupDone_Event_v1";

// 設定ファイル再読み込み要求イベント
constexpr wchar_t kReloadConfigEventName[] = L"Local\\UClock_ReloadConfig_Event_v1";

// 設定 GUI ウィンドウ表示要求イベント（右クリックメニュー「時計書式の設定...」等からセット）
constexpr wchar_t kOpenSettingsEventName[] = L"Local\\UClock_OpenSettings_Event_v1";

// 終了＋エクスプローラー再起動要求イベント（Shift 押下中の終了選択等からセット）
constexpr wchar_t kShutdownRestartExplorerEventName[] = L"Local\\UClock_ShutdownRestartExplorer_Event_v1";

} // namespace uclock::ipc
