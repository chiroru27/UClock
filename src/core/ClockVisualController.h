#pragma once

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <unknwn.h>
#include <xamlom.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Input.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.ViewManagement.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.h>
#include <winrt/Windows.UI.Xaml.Shapes.h>

#include "common/Config.h"

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace uclock::core {

// XAML タスクバー時計の検出・書式描画・クリップ解除・イベント管理・原状回復を担うコントローラ
class ClockVisualController : public std::enable_shared_from_this<ClockVisualController> {
public:
    ClockVisualController(HMODULE dllModule, const UClockConfig& initialConfig);
    ~ClockVisualController();

    // IVisualTreeServiceCallback2::OnVisualTreeChange (Add) から呼ばれる
    void OnElementAdded(
        IXamlDiagnostics* diag,
        InstanceHandle handle,
        const wchar_t* typeName,
        const wchar_t* elementName);

    // IVisualTreeServiceCallback2::OnVisualTreeChange (Remove) から呼ばれる
    void OnElementRemoved(InstanceHandle handle);

    // AdviseVisualTreeChange が他ツール (TranslucentTB 等) と競合した際の直接探索フォールバック
    bool AttachViaDiagnosticsFallback(IXamlDiagnostics* diag);

    // 1 つ以上の時計要素へアタッチ済みか確認
    bool HasBindings() const;

    // uclock.ini の再読み込みを XAML UI スレッド上で反映
    void RequestReloadConfig();

    // ローダー側確認ダイアログ承認後に実行中ポモドーロを停止
    void RequestCancelTimer();

    // ローダー側画面スポイト実行中のパレット切替を受信してタスクバー表示を同期
    void NotifyEyedropperSlotChanged(int slotIndex);

    // ローダー側画面スポイトの結果を受信してパレット更新＆フィードバック表示
    void NotifyEyedropperResult(int resultMode, int slotIndex, uint32_t rgb24, const std::wstring& hexText);

    // 終了シグナル (IPC) を発行して安全終了をトリガー
    void RequestShutdown();

    // 全ての変更を XAML UI スレッド上で元に戻してタイマー・イベントを停止
    void ShutdownAndRestore();

private:
    // 親コンテナの元スタイル保存用（終了時に原状回復する）
    struct SavedContainerStyle {
        winrt::weak_ref<winrt::Windows::UI::Xaml::FrameworkElement> element;
        double maxHeight = 0.0;
        double minHeight = 0.0;
        winrt::Windows::UI::Xaml::Thickness margin{};
        winrt::Windows::UI::Xaml::VerticalAlignment verticalAlignment{};
        bool hasControlPadding = false;
        winrt::Windows::UI::Xaml::Thickness padding{};
    };

    // 非表示化した補助 TextBlock（DateInnerTextBlock 等）の元状態
    struct HiddenSecondaryBlock {
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::TextBlock> textBlock;
        winrt::Windows::UI::Xaml::Visibility originalVisibility = winrt::Windows::UI::Xaml::Visibility::Visible;
    };

    // 時計上のスクロールダイヤル状態
    enum class DialMode {
        Origin,           // 原点：通常の時計表示（ポモドーロ/カフェインインジケーター付き）
        SelectTimer,      // ポモドーロ分数調整
        InspectRemaining, // ポモドーロ稼働中の残り時間確認・ダブルクリックで中止
        SelectSnippet,    // 定型テキストスロット選択（2段：上段アイコン / 下段ドット）
        ChargeAction,     // 共通チャージ式アクション（ショートカット実行 / カフェイン・モード切替）
        SelectEyedropper, // 画面スポイト待機（クリックで色取得開始）
    };

    enum class ChargeKind {
        None,
        Shortcut,
        Caffeine,
    };

    // ポモドーロ・カフェイン・スポイトおよびスクロールクイックアクションの共有状態
    struct QuickActionRuntime {
        DialMode dialMode = DialMode::Origin;
        int dialDirection = 0;      // 現在のモードに入ったスクロール方向 (+1=上 / -1=下)
        int wheelDeltaAccum = 0;    // 高精細ホイール・タッチパッド用 delta 累積値
        int dialMinutes = 0;

        // 定型テキストスロット状態
        int snippetIndex = 0;
        std::chrono::steady_clock::time_point snippetFlashUntil{};
        std::chrono::steady_clock::time_point snippetCopiedHintUntil{};

        // 画面スポイト（絵の具パレット 5 スロット）選択インデックスとオーバーレイ稼働状態
        int paletteIndex = 0;
        bool eyedropperOverlayActive = false;

        // 共通チャージ状態（ショートカット実行・カフェイン切替で共用）
        ChargeKind activeChargeKind = ChargeKind::None;
        int chargeDelta = 0;
        bool chargeLockedUntilExit = false; // 発火後、PointerExited まで連続誤爆を防止
        bool chargeBurstActive = false;
        ChargeKind burstChargeKind = ChargeKind::None;
        bool burstCaffeineTurnedOn = false;
        std::chrono::steady_clock::time_point chargeBurstStartTime{};

        // カフェイン・モード（スリープ／画面消灯抑止）状態
        bool caffeineEnabled = false;
        bool caffeineHasDeadline = false;
        std::chrono::steady_clock::time_point caffeineEndTime{};
        std::chrono::steady_clock::time_point hoverStartTime{};

        bool timerRunning = false;
        int timerTotalMinutes = 0;
        std::chrono::steady_clock::time_point timerEndTime{};

        bool timerFinishedBlink = false;
        std::chrono::steady_clock::time_point blinkStartTime{};

        std::wstring feedbackText;
        bool feedbackHasColorDot = false;
        uint32_t feedbackColorRgb = 0;
        std::chrono::steady_clock::time_point feedbackUntil{};

        ULONGLONG lastInspectClickTick = 0;
        bool pointerOverClock = false;
        bool suppressNextLeftUp = false;
        std::wstring lastSentHintText;
    };

    // 監視対象となる時計インスタンス（マルチモニターの複数タスクバーにも対応）
    struct ClockBinding {
        InstanceHandle sourceHandle = 0;
        void* primaryAbiKey = nullptr;

        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::TextBlock> primaryTextBlock;
        winrt::weak_ref<winrt::Windows::UI::Xaml::UIElement> eventTarget;
        winrt::Windows::UI::Core::CoreDispatcher dispatcher{ nullptr };

        // タイマー稼働中に左へ縦中央配置する ⏱ バッジとその親 StackPanel・固定幅スロット
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::StackPanel> hostStackPanel;
        winrt::Windows::UI::Xaml::Controls::Orientation origPanelOrientation =
            winrt::Windows::UI::Xaml::Controls::Orientation::Vertical;
        winrt::Windows::UI::Xaml::HorizontalAlignment origPanelHorizontalAlignment =
            winrt::Windows::UI::Xaml::HorizontalAlignment::Stretch;
        bool changedPanelOrientation = false;
        winrt::weak_ref<winrt::Windows::UI::Xaml::FrameworkElement> slotWidthContainer;
        double origSlotMinWidth = 0.0;
        double fixedSlotWidth = 0.0;
        // 左側既存スペース内でポモドーロアイコン・カフェインドット・スポイト色見本を共存させるホスト Grid
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::Grid> leftBadgeHost;
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::TextBlock> timerBadgeBlock;
        winrt::weak_ref<winrt::Windows::UI::Xaml::Shapes::Ellipse> caffeineDot;
        winrt::weak_ref<winrt::Windows::UI::Xaml::Shapes::Ellipse> pickedColorDot;

        // 定型テキストスロット／絵の具パレット共用の 2 段 XAML レイアウト
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::Grid> snippetPanel;
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::TextBlock> snippetIconBlock;
        winrt::weak_ref<winrt::Windows::UI::Xaml::Shapes::Ellipse> paletteColorOrb;
        std::array<winrt::weak_ref<winrt::Windows::UI::Xaml::Shapes::Ellipse>, kMaxSnippetSlots> snippetDots;

        // 共通チャージ用のモノクロアイコン（ScaleTransform は強参照で確実に 60fps 駆動）
        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::TextBlock> chargeIconBlock;
        winrt::Windows::UI::Xaml::Media::ScaleTransform chargeIconScaleTransform{ nullptr };
        double normalTaskbarHeight = 32.0;
        std::chrono::steady_clock::time_point lastTaskbarHeightCheck{};
        double displayedChargeScale = 0.38;
        bool chargeOverlayWasVisible = false;

        // スクロール操作中に一時退避する Windows 標準ツールチップ
        struct SuppressedNativeToolTip {
            winrt::weak_ref<winrt::Windows::UI::Xaml::DependencyObject> element;
            winrt::Windows::Foundation::IInspectable originalToolTip{ nullptr };
        };
        std::vector<SuppressedNativeToolTip> suppressedNativeToolTips;
        bool nativeToolTipsSuppressed = false;

        // 原状回復用のオリジナルプロパティ
        winrt::hstring origText;
        winrt::Windows::UI::Xaml::Media::FontFamily origFontFamily{ nullptr };
        double origFontSize = 12.0;
        double origLineHeight = 0.0;
        double origMinWidth = 0.0;
        double origOpacity = 1.0;
        double normalClockWidth = 0.0;
        bool wasSteadyNormalClock = false;
        winrt::Windows::UI::Xaml::LineStackingStrategy origLineStacking =
            winrt::Windows::UI::Xaml::LineStackingStrategy::MaxHeight;
        winrt::Windows::UI::Text::FontWeight origFontWeight{};
        winrt::Windows::UI::Xaml::TextTrimming origTextTrimming =
            winrt::Windows::UI::Xaml::TextTrimming::None;
        winrt::Windows::UI::Xaml::TextWrapping origTextWrapping =
            winrt::Windows::UI::Xaml::TextWrapping::NoWrap;
        winrt::Windows::UI::Xaml::TextAlignment origTextAlignment =
            winrt::Windows::UI::Xaml::TextAlignment::Start;
        winrt::Windows::UI::Xaml::VerticalAlignment origVerticalAlignment =
            winrt::Windows::UI::Xaml::VerticalAlignment::Stretch;
        winrt::Windows::UI::Xaml::Thickness origMargin{};

        std::vector<SavedContainerStyle> relaxedContainers;
        bool parentClipApplied = false;
        std::vector<HiddenSecondaryBlock> hiddenSecondaryBlocks;

        // 同一スレッド限定マウスフック（ダイヤル操作中の通知センター誤起動を完全抑止）
        HHOOK mouseHook = nullptr;

        // タイマー・イベントハンドル
        winrt::Windows::UI::Xaml::DispatcherTimer timer{ nullptr };
        winrt::event_token timerTickToken{};
        winrt::Windows::UI::Xaml::Controls::MenuFlyout activeMenuFlyout{ nullptr };
        winrt::Windows::UI::Xaml::DispatcherTimer menuShiftWatchTimer{ nullptr };
        int currentTickIntervalMs = 0;
        bool largeTimerFontActive = false;
        int64_t textChangedCallbackToken = 0;
        winrt::Windows::UI::Xaml::Input::RightTappedEventHandler rightTappedHandler{ nullptr };
        winrt::Windows::UI::Xaml::Input::PointerEventHandler pointerWheelHandler{ nullptr };
        winrt::Windows::UI::Xaml::Input::PointerEventHandler pointerEnteredHandler{ nullptr };
        winrt::Windows::UI::Xaml::Input::PointerEventHandler pointerExitedHandler{ nullptr };
        winrt::Windows::UI::Xaml::Input::DoubleTappedEventHandler doubleTappedHandler{ nullptr };
        bool isApplyingText = false;
    };

    bool IsCandidateClockElement(const std::wstring& typeName, const std::wstring& elementName) const;
    void TryAttachElementOnUiThread(
        const winrt::Windows::UI::Xaml::FrameworkElement& element,
        InstanceHandle handle);
    void CollectTextBlocks(
        const winrt::Windows::UI::Xaml::DependencyObject& root,
        std::vector<winrt::Windows::UI::Xaml::Controls::TextBlock>& outBlocks) const;
    void ScanSubtreeForClockOnUiThread(
        const winrt::Windows::UI::Xaml::DependencyObject& node,
        bool dumpTree);
    void ApplyStyleAndText(ClockBinding& binding, const UClockConfig& cfg);
    void UpdateClockTextOnly(ClockBinding& binding, const UClockConfig& cfg);
    void RefreshAllBindingsOnUiThread();
    void PerformCopySnippet(const UClockConfig& cfg, int slotIndex, bool showClockFeedback = false);
    void StartPomodoroTimer(int minutes);
    void CancelPomodoroTimer(bool showFeedback);
    void SetCaffeineEnabled(bool enabled);
    void SetCaffeineEnabledWithDuration(bool enabled, int overrideMaxMinutes);
    void CopyPaletteColor(int slotIndex);
    void RequestStartEyedropper(int slotIndex, bool hasClockException, int wheelEnterDir);
    void RequestConfirmOrCancelTimer(const UClockConfig& cfg);
    void HandleWheelInput(int delta, const UClockConfig& cfg);
    void HandlePointerEntered();
    void HandlePointerExited();
    static LRESULT CALLBACK UiThreadMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
    bool TryConsumeLeftMouseDown();
    bool TryConsumeLeftMouseUp();
    void HandleDoubleTapped(const UClockConfig& cfg);
    void SetNativeToolTipsSuppressed(ClockBinding& binding, bool suppress);
    void SyncHintTooltip(const std::wstring& hintText);
    void RestoreBindingOnUiThread(ClockBinding& binding);
    void ShowContextMenuOnUiThread(
        const std::shared_ptr<ClockBinding>& binding,
        POINT cursorPt,
        winrt::Windows::Foundation::Point localPos,
        bool hasLocalPos);

    HMODULE m_dllModule = nullptr;
    std::wstring m_iniPath;

    mutable std::mutex m_mutex;
    UClockConfig m_config;
    QuickActionRuntime m_qa;
    std::vector<std::shared_ptr<ClockBinding>> m_bindings;
    std::atomic<bool> m_shuttingDown{ false };
};

} // namespace uclock::core
