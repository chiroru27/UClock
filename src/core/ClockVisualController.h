#pragma once

#include <windows.h>
#ifdef GetCurrentTime
#undef GetCurrentTime
#endif
#include <unknwn.h>
#include <xamlom.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.Text.h>
#include <winrt/Windows.UI.Xaml.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Input.h>
#include <winrt/Windows.UI.Xaml.Media.h>

#include "common/Config.h"

#include <atomic>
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

    // 監視対象となる時計インスタンス（マルチモニターの複数タスクバーにも対応）
    struct ClockBinding {
        InstanceHandle sourceHandle = 0;
        void* primaryAbiKey = nullptr;

        winrt::weak_ref<winrt::Windows::UI::Xaml::Controls::TextBlock> primaryTextBlock;
        winrt::weak_ref<winrt::Windows::UI::Xaml::UIElement> eventTarget;
        winrt::Windows::UI::Core::CoreDispatcher dispatcher{ nullptr };

        // 原状回復用のオリジナルプロパティ
        winrt::hstring origText;
        winrt::Windows::UI::Xaml::Media::FontFamily origFontFamily{ nullptr };
        double origFontSize = 12.0;
        double origLineHeight = 0.0;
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

        // タイマー・イベントハンドル
        winrt::Windows::UI::Xaml::DispatcherTimer timer{ nullptr };
        winrt::event_token timerTickToken{};
        int64_t textChangedCallbackToken = 0;
        winrt::Windows::UI::Xaml::Input::RightTappedEventHandler rightTappedHandler{ nullptr };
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
    void RestoreBindingOnUiThread(ClockBinding& binding);
    void ShowContextMenuOnUiThread(POINT cursorPt, const winrt::Windows::UI::Core::CoreDispatcher& dispatcher);

    HMODULE m_dllModule = nullptr;
    std::wstring m_iniPath;

    mutable std::mutex m_mutex;
    UClockConfig m_config;
    std::vector<std::shared_ptr<ClockBinding>> m_bindings;
    std::atomic<bool> m_shuttingDown{ false };
};

} // namespace uclock::core
