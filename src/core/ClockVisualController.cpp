#include "core/ClockVisualController.h"
#include "core/ContextMenuHandler.h"
#include "common/ClockFormatter.h"
#include "common/IpcProtocol.h"
#include "common/Logger.h"
#include "common/StartupManager.h"

#include <shellapi.h>
#include <algorithm>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <string_view>
#include <unordered_set>

namespace uclock::core {

namespace {

namespace xaml = winrt::Windows::UI::Xaml;
namespace controls = winrt::Windows::UI::Xaml::Controls;
namespace input = winrt::Windows::UI::Xaml::Input;
namespace media = winrt::Windows::UI::Xaml::Media;
namespace coreui = winrt::Windows::UI::Core;

bool ContainsCaseInsensitive(const std::wstring& haystack, const wchar_t* needle) {
    if (!needle || needle[0] == L'\0') return false;
    std::wstring h = haystack;
    std::wstring n = needle;
    std::transform(h.begin(), h.end(), h.begin(), ::towlower);
    std::transform(n.begin(), n.end(), n.begin(), ::towlower);
    return h.find(n) != std::wstring::npos;
}

winrt::Windows::UI::Text::FontWeight ParseFontWeight(const std::wstring& name) {
    using winrt::Windows::UI::Text::FontWeights;
    if (_wcsicmp(name.c_str(), L"Bold") == 0) return FontWeights::Bold();
    if (_wcsicmp(name.c_str(), L"SemiBold") == 0) return FontWeights::SemiBold();
    if (_wcsicmp(name.c_str(), L"Medium") == 0) return FontWeights::Medium();
    if (_wcsicmp(name.c_str(), L"Light") == 0) return FontWeights::Light();
    return FontWeights::Normal();
}

// 親要素のクラス名がタスクバー全体ルートに達していないか確認する安全境界
bool IsStopParentBoundary(const xaml::DependencyObject& obj) {
    const std::wstring cls = winrt::get_class_name(obj).c_str();
    if (ContainsCaseInsensitive(cls, L"TaskbarFrame") ||
        ContainsCaseInsensitive(cls, L"SystemTrayFrame") ||
        ContainsCaseInsensitive(cls, L"DesktopWindowXamlSource")) {
        return true;
    }
    return false;
}

} // namespace

ClockVisualController::ClockVisualController(HMODULE dllModule, const UClockConfig& initialConfig)
    : m_dllModule(dllModule)
    , m_iniPath(ConfigManager::GetIniPath(dllModule))
    , m_config(initialConfig) {}

ClockVisualController::~ClockVisualController() {
    ShutdownAndRestore();
}

bool ClockVisualController::IsCandidateClockElement(
    const std::wstring& typeName,
    const std::wstring& elementName) const {
    UClockConfig cfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
    }

    // uclock.ini で要素名が明示指定されている場合はそれを最優先
    if (!cfg.targetElementName.empty()) {
        return (elementName == cfg.targetElementName || ContainsCaseInsensitive(typeName, cfg.targetElementName.c_str()));
    }

    // Windows 11 (22H2〜26H2) タスクバー時計の代表的な XAML 要素名・型名
    if (elementName == L"TimeInnerTextBlock" ||
        elementName == L"DateInnerTextBlock" ||
        elementName == L"ClockButton" ||
        elementName == L"ClockSystemTrayButton") {
        return true;
    }

    if (ContainsCaseInsensitive(typeName, L"DateTimeIconContent") ||
        ContainsCaseInsensitive(typeName, L"ClockSystemTray")) {
        return true;
    }

    return false;
}

void ClockVisualController::OnElementAdded(
    IXamlDiagnostics* diag,
    InstanceHandle handle,
    const wchar_t* typeName,
    const wchar_t* elementName) {
    if (m_shuttingDown.load() || !diag) {
        return;
    }

    const std::wstring typeStr = typeName ? typeName : L"";
    const std::wstring nameStr = elementName ? elementName : L"";

    bool dumpTree = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dumpTree = m_config.dumpVisualTree;
    }

    if (dumpTree) {
        // 26H2 要素調査用ダンプ（時計・トレイ・TextBlock 関連を抽出ログ出力）
        if (ContainsCaseInsensitive(typeStr, L"Clock") ||
            ContainsCaseInsensitive(typeStr, L"DateTime") ||
            ContainsCaseInsensitive(typeStr, L"SystemTray") ||
            ContainsCaseInsensitive(typeStr, L"TextBlock") ||
            ContainsCaseInsensitive(nameStr, L"Clock") ||
            ContainsCaseInsensitive(nameStr, L"Time") ||
            ContainsCaseInsensitive(nameStr, L"Date")) {
            Logger::Info(L"[VisualTree] Type=" + typeStr + L" Name=" + nameStr);
        }
    }

    if (!IsCandidateClockElement(typeStr, nameStr)) {
        return;
    }

    winrt::com_ptr<IInspectable> rawObj;
    if (FAILED(diag->GetIInspectableFromHandle(handle, rawObj.put())) || !rawObj) {
        return;
    }

    auto fe = rawObj.try_as<xaml::FrameworkElement>();
    if (!fe) {
        return;
    }

    auto dispatcher = fe.Dispatcher();
    if (!dispatcher) {
        return;
    }

    auto weakSelf = weak_from_this();
    if (dispatcher.HasThreadAccess()) {
        TryAttachElementOnUiThread(fe, handle);
    } else {
        // UI スレッド上で安全にアタッチ処理を行う
        winrt::weak_ref<xaml::FrameworkElement> weakFe = fe;
        dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, weakFe, handle]() {
            if (auto self = weakSelf.lock()) {
                if (auto strongFe = weakFe.get()) {
                    self->TryAttachElementOnUiThread(strongFe, handle);
                }
            }
        });
    }
}

void ClockVisualController::OnElementRemoved(InstanceHandle handle) {
    if (handle == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    m_bindings.erase(
        std::remove_if(m_bindings.begin(), m_bindings.end(), [handle](const std::shared_ptr<ClockBinding>& b) {
            return b && b->sourceHandle == handle;
        }),
        m_bindings.end());
}

bool ClockVisualController::HasBindings() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return !m_bindings.empty();
}

void ClockVisualController::ScanSubtreeForClockOnUiThread(
    const xaml::DependencyObject& node,
    bool dumpTree) {
    if (m_shuttingDown.load() || !node) {
        return;
    }

    try {
        const std::wstring typeStr = winrt::get_class_name(node).c_str();
        std::wstring nameStr;
        auto fe = node.try_as<xaml::FrameworkElement>();
        if (fe) {
            nameStr = fe.Name().c_str();
        }

        if (dumpTree) {
            if (ContainsCaseInsensitive(typeStr, L"Clock") ||
                ContainsCaseInsensitive(typeStr, L"DateTime") ||
                ContainsCaseInsensitive(typeStr, L"SystemTray") ||
                ContainsCaseInsensitive(typeStr, L"TextBlock") ||
                ContainsCaseInsensitive(nameStr, L"Clock") ||
                ContainsCaseInsensitive(nameStr, L"Time") ||
                ContainsCaseInsensitive(nameStr, L"Date")) {
                Logger::Info(L"[FallbackTree] Type=" + typeStr + L" Name=" + nameStr);
            }
        }

        if (fe && IsCandidateClockElement(typeStr, nameStr)) {
            TryAttachElementOnUiThread(fe, 0);
        }

        const int32_t count = media::VisualTreeHelper::GetChildrenCount(node);
        for (int32_t i = 0; i < count; ++i) {
            auto child = media::VisualTreeHelper::GetChild(node, i);
            ScanSubtreeForClockOnUiThread(child, dumpTree);
        }
    } catch (...) {
    }
}

bool ClockVisualController::AttachViaDiagnosticsFallback(IXamlDiagnostics* diag) {
    if (m_shuttingDown.load() || !diag) {
        return false;
    }

    std::vector<xaml::DependencyObject> seedObjects;
    coreui::CoreDispatcher dispatcher{ nullptr };

    // 1. IXamlDiagnostics::GetDispatcher から UI スレッドディスパッチャを取得
    try {
        winrt::com_ptr<IInspectable> dispObj;
        if (SUCCEEDED(diag->GetDispatcher(dispObj.put())) && dispObj) {
            dispatcher = dispObj.try_as<coreui::CoreDispatcher>();
        }
    } catch (...) {
    }

    // 2. IXamlDiagnostics::GetUiLayer から UI レイヤーを取得
    try {
        winrt::com_ptr<IInspectable> layerObj;
        if (SUCCEEDED(diag->GetUiLayer(layerObj.put())) && layerObj) {
            if (auto dep = layerObj.try_as<xaml::DependencyObject>()) {
                seedObjects.push_back(dep);
                if (!dispatcher) {
                    dispatcher = dep.Dispatcher();
                }
            }
        }
    } catch (...) {
    }

    // 3. タスクバーウィンドウ群（メイン＋サブモニター）の矩形で HitTest を実行して要素を取得
    std::vector<RECT> probeRects;
    auto addTrayRects = [&](HWND hwnd) {
        if (!hwnd) return;
        RECT screenRc{};
        if (GetWindowRect(hwnd, &screenRc)) {
            probeRects.push_back(screenRc);
        }
        RECT clientRc{};
        if (GetClientRect(hwnd, &clientRc) && (clientRc.right > clientRc.left) && (clientRc.bottom > clientRc.top)) {
            probeRects.push_back(clientRc);
        }
    };

    addTrayRects(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        addTrayRects(secTray);
    }

    std::unordered_set<InstanceHandle> seenHandles;
    for (const RECT& rc : probeRects) {
        unsigned int hitCount = 0;
        InstanceHandle* handles = nullptr;
        if (SUCCEEDED(diag->HitTest(rc, &hitCount, &handles)) && handles) {
            for (unsigned int i = 0; i < hitCount; ++i) {
                if (!seenHandles.insert(handles[i]).second) {
                    continue;
                }
                winrt::com_ptr<IInspectable> rawObj;
                if (SUCCEEDED(diag->GetIInspectableFromHandle(handles[i], rawObj.put())) && rawObj) {
                    if (auto dep = rawObj.try_as<xaml::DependencyObject>()) {
                        seedObjects.push_back(dep);
                        if (!dispatcher) {
                            try {
                                dispatcher = dep.Dispatcher();
                            } catch (...) {
                            }
                        }
                    }
                }
            }
            CoTaskMemFree(handles);
        }
    }

    if (!dispatcher) {
        Logger::Warn(L"フォールバック探索: CoreDispatcher を取得できませんでした。");
        return false;
    }

    bool dumpTree = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dumpTree = m_config.dumpVisualTree;
    }

    auto runScan = [this, seedObjects, dumpTree]() {
        try {
            std::unordered_set<void*> scannedRoots;
            auto climbAndScan = [&](const xaml::DependencyObject& startObj) {
                if (!startObj) return;
                xaml::DependencyObject root = startObj;
                for (int guard = 0; guard < 64; ++guard) {
                    auto parent = media::VisualTreeHelper::GetParent(root);
                    if (!parent) break;
                    root = parent;
                }
                void* rootKey = winrt::get_abi(root);
                if (scannedRoots.insert(rootKey).second) {
                    ScanSubtreeForClockOnUiThread(root, dumpTree);
                }
            };

            for (const auto& seed : seedObjects) {
                climbAndScan(seed);
            }

            // 念のため現在の XAML Window ルートからも走査
            try {
                if (auto win = xaml::Window::Current()) {
                    if (auto content = win.Content()) {
                        climbAndScan(content);
                    }
                }
            } catch (...) {
            }
        } catch (const winrt::hresult_error& e) {
            Logger::Warn(L"フォールバック探索中に WinRT 例外: " + std::wstring(e.message().c_str()));
        } catch (...) {
        }
    };

    if (dispatcher.HasThreadAccess()) {
        runScan();
    } else {
        HANDLE hDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        try {
            auto selfStrong = shared_from_this();
            dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [selfStrong, runScan, hDone]() {
                runScan();
                if (hDone) SetEvent(hDone);
            });
            if (hDone) {
                WaitForSingleObject(hDone, 4000);
            }
        } catch (...) {
        }
        if (hDone) {
            CloseHandle(hDone);
        }
    }

    return HasBindings();
}

void ClockVisualController::CollectTextBlocks(
    const xaml::DependencyObject& root,
    std::vector<controls::TextBlock>& outBlocks) const {
    if (!root) return;

    if (auto tb = root.try_as<controls::TextBlock>()) {
        outBlocks.push_back(tb);
        return;
    }

    const int32_t count = media::VisualTreeHelper::GetChildrenCount(root);
    for (int32_t i = 0; i < count; ++i) {
        auto child = media::VisualTreeHelper::GetChild(root, i);
        CollectTextBlocks(child, outBlocks);
    }
}

void ClockVisualController::TryAttachElementOnUiThread(
    const xaml::FrameworkElement& element,
    InstanceHandle handle) {
    if (m_shuttingDown.load() || !element) {
        return;
    }

    try {
        // 1. 検出要素（またはその親の DateTimeIconContent）から時計用 TextBlock 群を収集
        xaml::DependencyObject searchRoot = element;
        if (element.try_as<controls::TextBlock>()) {
            // TextBlock 単体でヒットした場合は1〜2階層上の親コンテナを探し、
            // 時刻と日付の2つの TextBlock をまとめて扱えるようにする
            auto parent1 = media::VisualTreeHelper::GetParent(element);
            if (parent1 && !IsStopParentBoundary(parent1)) {
                searchRoot = parent1;
                auto parent2 = media::VisualTreeHelper::GetParent(parent1);
                if (parent2 && !IsStopParentBoundary(parent2)) {
                    const std::wstring p2Cls = winrt::get_class_name(parent2).c_str();
                    if (ContainsCaseInsensitive(p2Cls, L"DateTimeIconContent") ||
                        ContainsCaseInsensitive(p2Cls, L"StackPanel") ||
                        ContainsCaseInsensitive(p2Cls, L"Grid")) {
                        searchRoot = parent2;
                    }
                }
            }
        }

        std::vector<controls::TextBlock> blocks;
        CollectTextBlocks(searchRoot, blocks);
        if (blocks.empty()) {
            return;
        }

        // メイン描画に使う TextBlock を決定（TimeInnerTextBlock があれば優先）
        controls::TextBlock primary = blocks.front();
        for (const auto& tb : blocks) {
            if (tb.Name() == L"TimeInnerTextBlock") {
                primary = tb;
                break;
            }
        }

        void* primaryKey = winrt::get_abi(primary);
        UClockConfig cfg;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& existing : m_bindings) {
                if (existing && existing->primaryAbiKey == primaryKey) {
                    return; // すでにアタッチ済み
                }
            }
            cfg = m_config;
        }

        auto binding = std::make_shared<ClockBinding>();
        binding->sourceHandle = handle;
        binding->primaryAbiKey = primaryKey;
        binding->primaryTextBlock = primary;
        binding->dispatcher = primary.Dispatcher();

        // 元のプロパティを退避（終了時の原状回復用）
        binding->origText = primary.Text();
        binding->origFontFamily = primary.FontFamily();
        binding->origFontSize = primary.FontSize();
        binding->origLineHeight = primary.LineHeight();
        binding->origLineStacking = primary.LineStackingStrategy();
        binding->origFontWeight = primary.FontWeight();
        binding->origTextTrimming = primary.TextTrimming();
        binding->origTextWrapping = primary.TextWrapping();
        binding->origTextAlignment = primary.TextAlignment();
        binding->origVerticalAlignment = primary.VerticalAlignment();
        binding->origMargin = primary.Margin();

        // 日付専用の2つ目 TextBlock（DateInnerTextBlock 等）があれば一時非表示にして元状態を保存
        for (const auto& tb : blocks) {
            if (winrt::get_abi(tb) == primaryKey) continue;
            HiddenSecondaryBlock sec;
            sec.textBlock = tb;
            sec.originalVisibility = tb.Visibility();
            tb.Visibility(xaml::Visibility::Collapsed);
            binding->hiddenSecondaryBlocks.push_back(std::move(sec));
        }

        // 細いタスクバーでの見切れ防止: 親コンテナの最大高さ・上下余白制限を最大4階層まで緩和
        xaml::UIElement clickTarget = primary;
        if (auto rootUi = searchRoot.try_as<xaml::UIElement>()) {
            clickTarget = rootUi;
        }

        xaml::DependencyObject cur = media::VisualTreeHelper::GetParent(primary);
        for (int depth = 0; depth < 4 && cur; ++depth) {
            if (IsStopParentBoundary(cur)) {
                break;
            }

            if (auto fe = cur.try_as<xaml::FrameworkElement>()) {
                // 右クリックの当たり判定を広くするため、時計領域のボタン/コンテナをイベントターゲットにする
                const std::wstring clsName = winrt::get_class_name(fe).c_str();
                if (ContainsCaseInsensitive(clsName, L"DateTimeIconContent") ||
                    ContainsCaseInsensitive(clsName, L"Button")) {
                    clickTarget = fe;
                }

                // 親コンテナの元スタイルは常に退避しておき、設定変更時に即時 ON/OFF 切替できるようにする
                SavedContainerStyle saved;
                saved.element = fe;
                saved.maxHeight = fe.MaxHeight();
                saved.minHeight = fe.MinHeight();
                saved.margin = fe.Margin();
                saved.verticalAlignment = fe.VerticalAlignment();
                if (auto ctrl = cur.try_as<controls::Control>()) {
                    saved.hasControlPadding = true;
                    saved.padding = ctrl.Padding();
                }
                binding->relaxedContainers.push_back(std::move(saved));
            }
            cur = media::VisualTreeHelper::GetParent(cur);
        }

        binding->eventTarget = clickTarget;

        // スタイルとカスタム書式を初回適用
        ApplyStyleAndText(*binding, cfg);

        // OS 側が毎分テキストを上書きした際も即座にカスタム書式へ戻すプロパティ変更監視
        auto weakSelf = weak_from_this();
        std::weak_ptr<ClockBinding> weakBinding = binding;
        binding->textChangedCallbackToken = primary.RegisterPropertyChangedCallback(
            controls::TextBlock::TextProperty(),
            [weakSelf, weakBinding](const xaml::DependencyObject&, const xaml::DependencyProperty&) {
                auto self = weakSelf.lock();
                auto b = weakBinding.lock();
                if (!self || !b || self->m_shuttingDown.load() || b->isApplyingText) {
                    return;
                }
                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                self->UpdateClockTextOnly(*b, latestCfg);
            });

        // 右クリックイベントをフック（handledEventsToo=true で確実に取得し純正メニューを抑制）
        binding->rightTappedHandler = input::RightTappedEventHandler(
            [weakSelf, weakBinding](
                const winrt::Windows::Foundation::IInspectable&,
                const input::RightTappedRoutedEventArgs& args) {
                auto self = weakSelf.lock();
                auto b = weakBinding.lock();
                if (!self || !b || self->m_shuttingDown.load()) {
                    return;
                }
                args.Handled(true);

                POINT cursorPt{};
                GetCursorPos(&cursorPt);

                // RightTapped 完了直後にポップアップメニューを表示
                auto disp = b->dispatcher;
                if (disp) {
                    disp.RunAsync(coreui::CoreDispatcherPriority::Low, [weakSelf, cursorPt, disp]() {
                        if (auto s = weakSelf.lock()) {
                            s->ShowContextMenuOnUiThread(cursorPt, disp);
                        }
                    });
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::RightTappedEvent(),
            winrt::box_value(binding->rightTappedHandler),
            true);

        // 秒単位更新用の DispatcherTimer を開始
        xaml::DispatcherTimer timer;
        timer.Interval(std::chrono::milliseconds(cfg.updateIntervalMs));
        binding->timerTickToken = timer.Tick(
            [weakSelf, weakBinding](
                const winrt::Windows::Foundation::IInspectable&,
                const winrt::Windows::Foundation::IInspectable&) {
                auto self = weakSelf.lock();
                auto b = weakBinding.lock();
                if (!self || !b || self->m_shuttingDown.load()) {
                    return;
                }
                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                self->UpdateClockTextOnly(*b, latestCfg);
            });
        timer.Start();
        binding->timer = timer;

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_bindings.push_back(binding);
        }

        Logger::Info(
            L"タスクバー時計へアタッチ完了: TextBlockName=" +
            std::wstring(primary.Name().c_str()) +
            L" (補助ブロック数=" + std::to_wstring(binding->hiddenSecondaryBlocks.size()) +
            L", クリップ緩和親数=" + std::to_wstring(binding->relaxedContainers.size()) + L")");
    } catch (const winrt::hresult_error& e) {
        Logger::Error(L"時計アタッチ中に WinRT 例外: " + std::wstring(e.message().c_str()));
    } catch (...) {
        Logger::Error(L"時計アタッチ中に不明な例外が発生しました。");
    }
}

void ClockVisualController::ApplyStyleAndText(ClockBinding& binding, const UClockConfig& cfg) {
    auto tb = binding.primaryTextBlock.get();
    if (!tb) return;

    if (!cfg.fontFamily.empty()) {
        tb.FontFamily(media::FontFamily(winrt::hstring(cfg.fontFamily)));
    } else if (binding.origFontFamily) {
        tb.FontFamily(binding.origFontFamily);
    }
    if (cfg.fontSize > 0.0) {
        tb.FontSize(cfg.fontSize);
    } else {
        tb.FontSize(binding.origFontSize);
    }
    if (cfg.lineHeight > 0.0) {
        tb.LineStackingStrategy(xaml::LineStackingStrategy::BlockLineHeight);
        tb.LineHeight(cfg.lineHeight);
    } else {
        tb.LineStackingStrategy(binding.origLineStacking);
        tb.LineHeight(binding.origLineHeight);
    }
    tb.FontWeight(ParseFontWeight(cfg.fontWeight));
    tb.TextTrimming(xaml::TextTrimming::None);
    tb.TextWrapping(xaml::TextWrapping::NoWrap);
    tb.TextAlignment(xaml::TextAlignment::Center);
    tb.VerticalAlignment(xaml::VerticalAlignment::Center);
    tb.Margin(xaml::Thickness{ cfg.marginLeft, cfg.marginTop, cfg.marginRight, cfg.marginBottom });

    // 親コンテナのクリップ緩和を設定値に応じて即時適用または原状回復
    if (cfg.relaxParentClip && !binding.parentClipApplied) {
        for (const auto& saved : binding.relaxedContainers) {
            if (auto fe = saved.element.get()) {
                fe.MaxHeight(std::numeric_limits<double>::infinity());
                fe.MinHeight(0.0);
                auto newMargin = saved.margin;
                newMargin.Top = 0.0;
                newMargin.Bottom = 0.0;
                fe.Margin(newMargin);
                fe.VerticalAlignment(xaml::VerticalAlignment::Center);
                if (saved.hasControlPadding) {
                    if (auto ctrl = fe.try_as<controls::Control>()) {
                        auto newPad = saved.padding;
                        newPad.Top = 0.0;
                        newPad.Bottom = 0.0;
                        ctrl.Padding(newPad);
                    }
                }
            }
        }
        binding.parentClipApplied = true;
    } else if (!cfg.relaxParentClip && binding.parentClipApplied) {
        for (auto it = binding.relaxedContainers.rbegin(); it != binding.relaxedContainers.rend(); ++it) {
            if (auto fe = it->element.get()) {
                fe.MaxHeight(it->maxHeight);
                fe.MinHeight(it->minHeight);
                fe.Margin(it->margin);
                fe.VerticalAlignment(it->verticalAlignment);
                if (it->hasControlPadding) {
                    if (auto ctrl = fe.try_as<controls::Control>()) {
                        ctrl.Padding(it->padding);
                    }
                }
            }
        }
        binding.parentClipApplied = false;
    }

    UpdateClockTextOnly(binding, cfg);
}

void ClockVisualController::UpdateClockTextOnly(ClockBinding& binding, const UClockConfig& cfg) {
    auto tb = binding.primaryTextBlock.get();
    if (!tb) return;

    const std::wstring formatted = ClockFormatter::FormatNow(cfg.pattern, cfg.locale);
    if (std::wstring_view(tb.Text()) == formatted) {
        return;
    }

    binding.isApplyingText = true;
    tb.Text(winrt::hstring(formatted));
    binding.isApplyingText = false;
}

void ClockVisualController::ShowContextMenuOnUiThread(
    POINT cursorPt,
    const coreui::CoreDispatcher& /*dispatcher*/) {
    const std::wstring loaderExePath = ConfigManager::GetModuleDirectory(m_dllModule) + L"\\UClock.exe";

    ContextMenuCallbacks cbs;
    cbs.isStartupEnabled = StartupManager::IsEnabled(loaderExePath);
    cbs.onOpenSettings = [iniPath = m_iniPath]() {
        // 常駐ローダー (UClock.exe) 側で安全に設定 GUI ウィンドウを開く
        HANDLE hOpenSettings = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kOpenSettingsEventName);
        if (hOpenSettings) {
            SetEvent(hOpenSettings);
            CloseHandle(hOpenSettings);
        } else {
            // ローダー不在時はフォールバックとして uclock.ini を開く
            ShellExecuteW(nullptr, L"open", iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    };
    cbs.onOpenConfig = [iniPath = m_iniPath]() {
        ShellExecuteW(nullptr, L"open", iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    };
    cbs.onReloadConfig = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->RequestReloadConfig();
        }
    };
    cbs.onCopyDateTime = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            UClockConfig cfg;
            {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                cfg = self->m_config;
            }
            const std::wstring text = ClockFormatter::FormatNow(cfg.pattern, cfg.locale);
            ContextMenuHandler::CopyTextToClipboard(text);
        }
    };
    cbs.onToggleStartup = [loaderExePath](bool enable) {
        StartupManager::SetEnabled(loaderExePath, enable);
    };
    cbs.onExit = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->RequestShutdown();
        }
    };
    cbs.onExitAndRestartExplorer = [weakSelf = weak_from_this()]() {
        // ローダー側へ「終了＋エクスプローラー再起動」を通知
        HANDLE hRestart = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kShutdownRestartExplorerEventName);
        if (hRestart) {
            SetEvent(hRestart);
            CloseHandle(hRestart);
        } else if (auto self = weakSelf.lock()) {
            // ローダー不在時は通常終了へフォールバック
            self->RequestShutdown();
        }
    };

    ContextMenuHandler::Show(cursorPt, cbs);
}

void ClockVisualController::RequestReloadConfig() {
    UClockConfig newCfg = ConfigManager::Load(m_iniPath);
    Logger::SetEnabled(newCfg.enableLog);
    Logger::Info(L"uclock.ini を再読み込みしました。");

    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = newCfg;
        snapshot = m_bindings;
    }

    auto weakSelf = weak_from_this();
    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;
        binding->dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, binding, newCfg]() {
            auto self = weakSelf.lock();
            if (!self || self->m_shuttingDown.load()) return;
            try {
                if (binding->timer) {
                    binding->timer.Interval(std::chrono::milliseconds(newCfg.updateIntervalMs));
                }
                self->ApplyStyleAndText(*binding, newCfg);
            } catch (...) {
            }
        });
    }
}

void ClockVisualController::RequestShutdown() {
    HANDLE hShutdown = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kShutdownEventName);
    if (hShutdown) {
        SetEvent(hShutdown);
        CloseHandle(hShutdown);
    } else {
        // ローダー不在時でも直接復元して終了できるようにする
        ShutdownAndRestore();
    }
}

void ClockVisualController::RestoreBindingOnUiThread(ClockBinding& binding) {
    try {
        // 1. タイマー停止
        if (binding.timer) {
            binding.timer.Stop();
            binding.timer.Tick(binding.timerTickToken);
            binding.timer = nullptr;
        }

        // 2. 右クリックハンドラ解除
        if (auto target = binding.eventTarget.get()) {
            if (binding.rightTappedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::RightTappedEvent(),
                    winrt::box_value(binding.rightTappedHandler));
            }
        }
        binding.rightTappedHandler = nullptr;

        // 3. メイン TextBlock のプロパティ監視解除＆原状回復
        if (auto tb = binding.primaryTextBlock.get()) {
            if (binding.textChangedCallbackToken != 0) {
                tb.UnregisterPropertyChangedCallback(
                    controls::TextBlock::TextProperty(),
                    binding.textChangedCallbackToken);
                binding.textChangedCallbackToken = 0;
            }

            binding.isApplyingText = true;
            if (binding.origFontFamily) {
                tb.FontFamily(binding.origFontFamily);
            }
            tb.FontSize(binding.origFontSize);
            tb.LineStackingStrategy(binding.origLineStacking);
            tb.LineHeight(binding.origLineHeight);
            tb.FontWeight(binding.origFontWeight);
            tb.TextTrimming(binding.origTextTrimming);
            tb.TextWrapping(binding.origTextWrapping);
            tb.TextAlignment(binding.origTextAlignment);
            tb.VerticalAlignment(binding.origVerticalAlignment);
            tb.Margin(binding.origMargin);
            tb.Text(binding.origText);
            binding.isApplyingText = false;
        }

        // 4. 非表示にしていた補助 TextBlock を復元
        for (const auto& sec : binding.hiddenSecondaryBlocks) {
            if (auto tb = sec.textBlock.get()) {
                tb.Visibility(sec.originalVisibility);
            }
        }
        binding.hiddenSecondaryBlocks.clear();

        // 5. 親コンテナのスタイルを適用済みの場合のみ逆順に復元
        if (binding.parentClipApplied) {
            for (auto it = binding.relaxedContainers.rbegin(); it != binding.relaxedContainers.rend(); ++it) {
                if (auto fe = it->element.get()) {
                    fe.MaxHeight(it->maxHeight);
                    fe.MinHeight(it->minHeight);
                    fe.Margin(it->margin);
                    fe.VerticalAlignment(it->verticalAlignment);
                    if (it->hasControlPadding) {
                        if (auto ctrl = fe.try_as<controls::Control>()) {
                            ctrl.Padding(it->padding);
                        }
                    }
                }
            }
            binding.parentClipApplied = false;
        }
        binding.relaxedContainers.clear();
    } catch (...) {
        // 復元中の例外は飲み込み explorer.exe の安定性を最優先
    }
}

void ClockVisualController::ShutdownAndRestore() {
    bool expected = false;
    if (!m_shuttingDown.compare_exchange_strong(expected, true)) {
        return;
    }

    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot.swap(m_bindings);
    }

    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;

        if (binding->dispatcher.HasThreadAccess()) {
            RestoreBindingOnUiThread(*binding);
        } else {
            HANDLE hDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            try {
                binding->dispatcher.RunAsync(
                    coreui::CoreDispatcherPriority::High,
                    [this, binding, hDone]() {
                        RestoreBindingOnUiThread(*binding);
                        if (hDone) SetEvent(hDone);
                    });
                if (hDone) {
                    WaitForSingleObject(hDone, 3000);
                }
            } catch (...) {
            }
            if (hDone) {
                CloseHandle(hDone);
            }
        }
    }
}

} // namespace uclock::core
