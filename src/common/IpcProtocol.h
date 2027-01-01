#pragma once

#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <string>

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

// 完全終了要求（Shift 終了＋エクスプローラー再起動時など、休止させず完全解除する時にセット）
constexpr wchar_t kFullShutdownEventName[] = L"Local\\UClock_FullShutdown_Event_v1";

// 休止中のコア DLL を即再開させるイベント（ローダー -> コアDLL）
constexpr wchar_t kResumeEventName[] = L"Local\\UClock_Resume_Event_v1";

// コア DLL が休止待機中であることを示す存在確認用イベント（コアDLL が休止中のみ保持）
constexpr wchar_t kCoreStandbyEventName[] = L"Local\\UClock_CoreStandby_Event_v1";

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

// クイックアクション設定 GUI 表示要求イベント
constexpr wchar_t kOpenQuickActionEventName[] = L"Local\\UClock_OpenQuickAction_Event_v1";

// ローダー汎用コマンド通知イベント（コアDLL / サブコマンド -> ローダー）
constexpr wchar_t kLoaderCommandEventName[] = L"Local\\UClock_LoaderCommand_Event_v1";

// タイマーキャンセル確定通知イベント（ローダー -> コアDLL）
constexpr wchar_t kCancelTimerEventName[] = L"Local\\UClock_CancelTimer_Event_v1";

// 操作ヒントツールチップ更新イベント（コアDLL -> ローダー）
constexpr wchar_t kUpdateHintEventName[] = L"Local\\UClock_UpdateHint_Event_v1";

// 画面スポイト中のパレットスロット変更通知イベント（ローダー -> コアDLL）
constexpr wchar_t kEyedropperSlotChangedEventName[] = L"Local\\UClock_EyedropperSlotChanged_Event_v1";

// 画面スポイト取得完了通知イベント（ローダー -> コアDLL）
constexpr wchar_t kEyedropperResultEventName[] = L"Local\\UClock_EyedropperResult_Event_v1";

// クリック座標の XAML 要素検査要求イベント（ローダー -> コアDLL）
constexpr wchar_t kSearchElementAtPointEventName[] = L"Local\\UClock_SearchElementAtPoint_Event_v1";

// クリック座標の XAML 要素検査結果通知イベント（コアDLL -> ローダー）
constexpr wchar_t kSearchElementResultEventName[] = L"Local\\UClock_SearchElementResult_Event_v1";

// 高精度タッチパッドの 2 本指スクロール通知イベント（ローダー -> コアDLL）
constexpr wchar_t kTouchpadWheelEventName[] = L"Local\\UClock_TouchpadWheel_Event_v1";

// ウィンドウ最前面ピン留め結果通知イベント（ローダー -> コアDLL）
constexpr wchar_t kWindowPinResultEventName[] = L"Local\\UClock_WindowPinResult_Event_v1";

// コアDLL ⇔ ローダー間の軽量状態受け渡し用共有メモリ
constexpr wchar_t kSharedActionStateMapName[] = L"Local\\UClock_SharedActionState_v14";

enum class LoaderCommandKind : int32_t {
    None = 0,
    TimerFinished = 1,
    ConfirmCancelTimer = 2,
    ExecuteShortcut = 3,
    SetCaffeineState = 4,
    StartEyedropper = 5,
    StartElementSearch = 6,
    StartWindowPin = 7,
    UnpinWindow = 8,
};

constexpr int kLoaderCommandQueueCapacity = 16;
constexpr int kMaxTrackedPinnedWindows = 8;

struct SharedActionState {
    int32_t finishedMinutes;
    int32_t remainingSeconds;
    int32_t hintAnchorX;
    int32_t hintAnchorY;
    int32_t hintPlaceBelow;    // 1=時計の下（上配置タスクバー）, 0=時計の上（下配置）
    int32_t caffeineEnabled;   // 1=カフェイン有効, 0=解除

    // スポイト開始リクエスト情報（時計領域の例外判定＋全 5 パレット情報）
    int32_t eyedropperSlotIndex;     // 0..4（初期選択中のパレット番号）
    int32_t eyedropperAutoCopy;      // 1=取得時に自動コピー, 0=パレット保存のみ
    int32_t eyedropperLoop;          // 1=末尾から先頭へループ, 0=末尾で停止
    int32_t eyedropperShowMagnifier; // 1=標準で拡大鏡を表示, 0=Shift 押下中のみ表示
    int32_t eyedropperCopyFormat;    // EyedropperColorFormat (0..5)
    int32_t eyedropperWheelEnterDir; // +1=上スクロール開始, -1=下スクロール開始, 0=その他
    int32_t clockRectLeft;
    int32_t clockRectTop;
    int32_t clockRectRight;
    int32_t clockRectBottom;
    int32_t paletteHasColor[5];      // 各パレットスロットに既存色があるか (0/1)
    uint32_t paletteRgb[5];          // 各パレットスロットの 0x00RRGGBB
    wchar_t paletteHex[5][16];       // 各パレットスロットの "#RRGGBB"

    // スポイト実行中のスロット切替同期（ローダー -> コアDLL）
    int32_t eyedropperActiveSlot;    // 0..4

    // スポイト取得結果情報
    int32_t eyedropperResultMode;    // 0=キャンセル, 1=新規取得してスロットへ保存, 2=時計クリックで既存パレットをコピー
    int32_t eyedropperResultSlot;    // 0..4
    uint32_t pickedColorRgb;         // 0x00RRGGBB（取得色またはコピー色）
    wchar_t pickedColorHex[16];      // "#RRGGBB"（空ならキャンセル）

    // 時計エリア要素名調査（クリック座標 -> 検出結果）
    int32_t searchClickX;
    int32_t searchClickY;
    int32_t searchFound;             // 1=検出成功, 0=見つからず
    wchar_t searchTargetValue[128];  // uclock.ini の TargetElementName に保存する識別子
    wchar_t searchElementName[128];  // 検出された XAML 要素名 (Name)
    wchar_t searchElementType[128];  // 検出された XAML 型名
    wchar_t searchSampleText[128];   // 検出要素（または配下 TextBlock）の現在テキスト

    wchar_t hintText[1024];   // 空文字なら非表示（複数行・長文スニペットプレビュー対応）
    wchar_t shortcutKeys[64]; // 実行するショートカットキー文字列（例: "Win+Tab"）

    // 時計ホバー状態およびタッチパッド 2 本指スクロール累積 delta
    int32_t clockHoverActive;   // 1=時計上ホバー中, 0=それ以外（コアDLL -> ローダー）
    int32_t touchpadWheelDelta; // InterlockedExchangeAdd / InterlockedExchange で受け渡す delta
    int32_t hoverClockLeft;
    int32_t hoverClockTop;
    int32_t hoverClockRight;
    int32_t hoverClockBottom;
    int32_t eyedropperRunning;  // 1=スポイト稼働中（タッチパッド監視の干渉防止）

    // ウィンドウ最前面ピン留め結果・稼働状態（ローダー -> コアDLL）
    int32_t windowPinResultMode; // -1=静かに同期, 0=キャンセル, 1=ピン留めON, 2=ピン留めOFF, 3=権限不足, 4=上限到達
    volatile LONG pinnedWindowCount; // 現在 UClock が最前面固定している生存ウィンドウ数
    uint64_t pinnedHwnds[kMaxTrackedPinnedWindows];
    wchar_t pinnedTitles[kMaxTrackedPinnedWindows][64];

    // ウィンドウピン留め解除リクエスト（コアDLL -> ローダー: 0=すべて解除, 非0=指定 HWND を解除）
    uint64_t unpinTargetHwnd;

    // UClock 本体フォルダパス（ローダー -> コアDLL: シャドウコピー注入時も本体フォルダの ini/exe を参照するため）
    wchar_t appBaseDir[520];

    // コアDLL / 外部コマンド -> ローダー汎用コマンドリングバッファ
    volatile LONG loaderCmdWriteSeq;
    volatile LONG loaderCmdReadSeq;
    volatile LONG loaderCmdQueue[kLoaderCommandQueueCapacity];
};

inline void EnqueueCommandToView(SharedActionState* st, LoaderCommandKind kind) {
    if (!st || kind == LoaderCommandKind::None) return;
    const ULONG seq = static_cast<ULONG>(InterlockedIncrement(&st->loaderCmdWriteSeq) - 1);
    const ULONG idx = seq & static_cast<ULONG>(kLoaderCommandQueueCapacity - 1);
    InterlockedExchange(&st->loaderCmdQueue[idx], static_cast<LONG>(kind));
}

inline bool SignalLoaderCommandEvent() {
    HANDLE hEvt = OpenEventW(EVENT_MODIFY_STATE, FALSE, kLoaderCommandEventName);
    if (!hEvt) {
        return false;
    }
    SetEvent(hEvt);
    CloseHandle(hEvt);
    return true;
}

inline bool SendLoaderCommand(LoaderCommandKind kind) {
    if (kind == LoaderCommandKind::None) return false;
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, kSharedActionStateMapName);
    if (!hMap) {
        return false;
    }
    bool enqueued = false;
    void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(SharedActionState));
    if (view) {
        EnqueueCommandToView(reinterpret_cast<SharedActionState*>(view), kind);
        UnmapViewOfFile(view);
        enqueued = true;
    }
    CloseHandle(hMap);
    return enqueued && SignalLoaderCommandEvent();
}

// 指定ウィンドウ（0 で全件）のピン留め解除をローダーへ要求
inline bool SendUnpinWindowCommand(uint64_t hwndValue) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_WRITE, FALSE, kSharedActionStateMapName);
    if (!hMap) {
        return false;
    }
    bool enqueued = false;
    void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(SharedActionState));
    if (view) {
        auto* st = reinterpret_cast<SharedActionState*>(view);
        st->unpinTargetHwnd = hwndValue;
        EnqueueCommandToView(st, LoaderCommandKind::UnpinWindow);
        UnmapViewOfFile(view);
        enqueued = true;
    }
    CloseHandle(hMap);
    return enqueued && SignalLoaderCommandEvent();
}

inline bool PopLoaderCommand(SharedActionState* st, LoaderCommandKind& outKind) {
    outKind = LoaderCommandKind::None;
    if (!st) return false;
    const LONG readSeq = st->loaderCmdReadSeq;
    const ULONG idx = static_cast<ULONG>(readSeq) & static_cast<ULONG>(kLoaderCommandQueueCapacity - 1);
    const LONG raw = InterlockedExchange(&st->loaderCmdQueue[idx], 0);
    if (raw <= 0) {
        return false;
    }
    st->loaderCmdReadSeq = readSeq + 1;
    outKind = static_cast<LoaderCommandKind>(raw);
    return true;
}

// 共有メモリからローダーの本体フォルダパスを取得する（未設定・取得不可時は空文字）
inline std::wstring ReadAppBaseDirFromSharedState() {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, kSharedActionStateMapName);
    if (!hMap) {
        return {};
    }
    std::wstring result;
    void* view = MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, sizeof(SharedActionState));
    if (view) {
        const auto* st = reinterpret_cast<const SharedActionState*>(view);
        const size_t len = wcsnlen(st->appBaseDir, 520);
        if (len > 0) {
            result.assign(st->appBaseDir, len);
        }
        UnmapViewOfFile(view);
    }
    CloseHandle(hMap);
    return result;
}

} // namespace uclock::ipc
