#include "core/ClockVisualControllerHelpers.h"
#include "common/ClockFormatter.h"

#include <limits>
#include <unordered_set>

namespace uclock::core {

using namespace detail;

namespace {

struct UiPointSearchState {
    HANDLE hDone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ElementSearchResult result;
    ~UiPointSearchState() {
        if (hDone) {
            CloseHandle(hDone);
            hDone = nullptr;
        }
    }
};

struct TrayWindowInfo {
    RECT trayRect{};
    UINT dpi = 96;
    std::vector<RECT> bridgeRects;
};

struct BridgeEnumContext {
    std::vector<RECT>* outBridgeRects = nullptr;
};

BOOL CALLBACK EnumTrayBridgeChildProc(HWND child, LPARAM lParam) {
    auto* ctx = reinterpret_cast<BridgeEnumContext*>(lParam);
    if (!ctx || !ctx->outBridgeRects) {
        return FALSE;
    }
    wchar_t clsName[256]{};
    if (GetClassNameW(child, clsName, static_cast<int>(std::size(clsName))) > 0) {
        if (ContainsCaseInsensitive(clsName, L"DesktopWindowContentBridge")) {
            RECT rc{};
            if (GetWindowRect(child, &rc) && (rc.right > rc.left) && (rc.bottom > rc.top)) {
                ctx->outBridgeRects->push_back(rc);
            }
        }
    }
    return TRUE;
}

std::vector<TrayWindowInfo> CollectTaskbarWindowInfos() {
    std::vector<TrayWindowInfo> infos;
    auto collectOneTray = [&](HWND hTray) {
        if (!hTray || !IsWindow(hTray)) return;
        TrayWindowInfo info;
        if (!GetWindowRect(hTray, &info.trayRect)) {
            return;
        }
        info.dpi = GetDpiForWindow(hTray);
        if (info.dpi == 0) info.dpi = 96;
        BridgeEnumContext ctx{ &info.bridgeRects };
        EnumChildWindows(hTray, EnumTrayBridgeChildProc, reinterpret_cast<LPARAM>(&ctx));
        infos.push_back(std::move(info));
    };

    collectOneTray(FindWindowW(L"Shell_TrayWnd", nullptr));
    HWND secTray = nullptr;
    while ((secTray = FindWindowExW(nullptr, secTray, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr) {
        collectOneTray(secTray);
    }
    return infos;
}

bool IsGenericXamlLayoutType(const std::wstring& typeName) {
    return ContainsCaseInsensitive(typeName, L"TextBlock") ||
           ContainsCaseInsensitive(typeName, L"StackPanel") ||
           ContainsCaseInsensitive(typeName, L"Grid") ||
           ContainsCaseInsensitive(typeName, L"Border") ||
           ContainsCaseInsensitive(typeName, L"ContentPresenter") ||
           ContainsCaseInsensitive(typeName, L"Rectangle") ||
           ContainsCaseInsensitive(typeName, L"Canvas") ||
           ContainsCaseInsensitive(typeName, L"Viewbox");
}

// 現在のローカル時刻（24時間制・12時間制、および直前1分）の候補文字列と一致するか判定
bool TextLooksLikeCurrentClockTime(const std::wstring& text) {
    if (text.empty() || text.size() > 64) {
        return false;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    auto checkTime = [&](int h24, int minute) -> bool {
        const int h12 = (h24 % 12 == 0) ? 12 : (h24 % 12);
        wchar_t b1[16]{}, b2[16]{}, b3[16]{}, b4[16]{};
        swprintf_s(b1, L"%02d:%02d", h24, minute);
        swprintf_s(b2, L"%d:%02d", h24, minute);
        swprintf_s(b3, L"%02d:%02d", h12, minute);
        swprintf_s(b4, L"%d:%02d", h12, minute);
        return text.find(b1) != std::wstring::npos ||
               text.find(b2) != std::wstring::npos ||
               text.find(b3) != std::wstring::npos ||
               text.find(b4) != std::wstring::npos;
    };

    if (checkTime(st.wHour, st.wMinute)) {
        return true;
    }
    // 分切り替わり直後のレースを防ぐため直前 1 分も許容
    int prevMin = static_cast<int>(st.wMinute) - 1;
    int prevHour = static_cast<int>(st.wHour);
    if (prevMin < 0) {
        prevMin = 59;
        prevHour = (prevHour + 23) % 24;
    }
    return checkTime(prevHour, prevMin);
}

} // namespace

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

void ClockVisualController::RecordObservedSeed(const xaml::FrameworkElement& fe) {
    if (m_shuttingDown.load() || !fe) {
        return;
    }

    try {
        auto disp = fe.Dispatcher();
        if (!disp) {
            return;
        }
        void* dispKey = winrt::get_abi(disp);
        void* elemKey = winrt::get_abi(fe);

        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_observedSeeds.size() >= 24) {
            return;
        }
        for (const auto& existing : m_observedSeeds) {
            if (existing.elementKey == elemKey) {
                return;
            }
        }

        ObservedXamlSeed seed;
        seed.dispatcher = disp;
        seed.element = fe;
        seed.dispatcherKey = dispKey;
        seed.elementKey = elemKey;
        m_observedSeeds.push_back(std::move(seed));
    } catch (...) {
    }
}

void ClockVisualController::OnElementAdded(
    IXamlDiagnostics* diag,
    InstanceHandle handle,
    const wchar_t* typeName,
    const wchar_t* elementName) {
    if (m_shuttingDown.load() || m_suspended.load() || !diag) {
        return;
    }

    const std::wstring typeStr = typeName ? typeName : L"";
    const std::wstring nameStr = elementName ? elementName : L"";

    bool dumpTree = false;
    bool needSeed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dumpTree = m_config.dumpVisualTree;
        const size_t seedCount = m_observedSeeds.size();
        if (seedCount < 24) {
            needSeed =
                ContainsCaseInsensitive(typeStr, L"SystemTrayFrame") ||
                ContainsCaseInsensitive(typeStr, L"SystemTray") ||
                ContainsCaseInsensitive(typeStr, L"TaskbarFrame") ||
                ContainsCaseInsensitive(typeStr, L"Clock") ||
                ContainsCaseInsensitive(typeStr, L"DateTime") ||
                (seedCount < 4 && ContainsCaseInsensitive(typeStr, L"TextBlock"));
        }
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

    const bool isCandidate = IsCandidateClockElement(typeStr, nameStr);
    if (!isCandidate && !needSeed) {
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

    RecordObservedSeed(fe);

    if (!isCandidate) {
        return;
    }

    auto dispatcher = fe.Dispatcher();
    if (!dispatcher) {
        return;
    }

    // AdviseVisualTreeChange の初回走査が完了する前（m_adviseCompleted == false）に
    // UI スレッドで TryAttachElementOnUiThread が走り出すと、走査中の XAML ビジュアルツリーへ
    // 子要素が挿入されて Windows.UI.Xaml.dll 内部でクラッシュ (0xc000027b) する。
    // そのため走査完了までは保留キューへ積むだけにし、完了後に FlushPendingAttaches() で一括反映する。
    winrt::weak_ref<xaml::FrameworkElement> weakFe = fe;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_adviseCompleted) {
            m_pendingAttachItems.push_back(PendingAttachItem{ dispatcher, weakFe, handle });
            return;
        }
    }

    auto weakSelf = weak_from_this();
    try {
        dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, weakFe, handle]() {
            if (auto self = weakSelf.lock()) {
                if (self->m_shuttingDown.load() || self->m_suspended.load()) return;
                if (auto strongFe = weakFe.get()) {
                    self->TryAttachElementOnUiThread(strongFe, handle);
                }
            }
        });
    } catch (...) {
    }
}

void ClockVisualController::FlushPendingAttaches() {
    std::vector<PendingAttachItem> pending;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_adviseCompleted = true;
        pending.swap(m_pendingAttachItems);
    }
    if (m_shuttingDown.load() || m_suspended.load()) {
        return;
    }

    auto weakSelf = weak_from_this();
    for (const auto& item : pending) {
        if (!item.dispatcher) continue;
        try {
            item.dispatcher.RunAsync(
                coreui::CoreDispatcherPriority::Normal,
                [weakSelf, weakFe = item.element, handle = item.handle]() {
                    if (auto self = weakSelf.lock()) {
                        if (self->m_shuttingDown.load() || self->m_suspended.load()) return;
                        if (auto strongFe = weakFe.get()) {
                            self->TryAttachElementOnUiThread(strongFe, handle);
                        }
                    }
                });
        } catch (...) {
        }
    }
}

void ClockVisualController::OnElementRemoved(InstanceHandle handle) {
    if (handle == 0 || m_suspended.load()) {
        return;
    }

    std::vector<std::shared_ptr<ClockBinding>> removed;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_bindings.begin();
        while (it != m_bindings.end()) {
            if (*it && (*it)->sourceHandle == handle) {
                removed.push_back(*it);
                it = m_bindings.erase(it);
            } else {
                ++it;
            }
        }
        // 破棄された要素が保持していた WH_MOUSE フックは、同一スレッドに残存する別モニター時計へ引き継ぐ
        for (const auto& r : removed) {
            if (r && r->mouseHook && r->mouseHookThreadId != 0) {
                for (const auto& alive : m_bindings) {
                    if (alive && !alive->mouseHook && alive->mouseHookThreadId == r->mouseHookThreadId) {
                        alive->mouseHook = r->mouseHook;
                        r->mouseHook = nullptr;
                        break;
                    }
                }
            }
        }
    }

    // OnVisualTreeChange(Remove) コールバック中も同期でツリー変更しないよう常に RunAsync で復元する
    auto weakSelf = weak_from_this();
    for (const auto& b : removed) {
        if (!b || !b->dispatcher) continue;
        try {
            b->dispatcher.RunAsync(coreui::CoreDispatcherPriority::High, [weakSelf, b]() {
                if (auto self = weakSelf.lock()) {
                    self->RestoreBindingOnUiThread(*b);
                }
            });
        } catch (...) {
        }
    }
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

void ClockVisualController::ScanSubtreeByCurrentTimeOnUiThread(
    const xaml::DependencyObject& node) {
    if (m_shuttingDown.load() || !node) {
        return;
    }

    try {
        if (auto tb = node.try_as<controls::TextBlock>()) {
            const std::wstring text = tb.Text().c_str();
            if (TextLooksLikeCurrentClockTime(text)) {
                const std::wstring nameStr = tb.Name().c_str();
                Logger::Info(
                    L"時刻テキスト自動検出により時計候補を発見しました: Name=" +
                    (nameStr.empty() ? L"(無名)" : nameStr) + L", Text=" + text);
                TryAttachElementOnUiThread(tb, 0);
                return;
            }
        }

        const int32_t count = media::VisualTreeHelper::GetChildrenCount(node);
        for (int32_t i = 0; i < count; ++i) {
            auto child = media::VisualTreeHelper::GetChild(node, i);
            ScanSubtreeByCurrentTimeOnUiThread(child);
        }
    } catch (...) {
    }
}

bool ClockVisualController::AttachViaDiagnosticsFallback(IXamlDiagnostics* diag) {
    if (m_shuttingDown.load() || m_suspended.load()) {
        return false;
    }

    struct DispatcherGroup {
        coreui::CoreDispatcher dispatcher{ nullptr };
        void* dispatcherKey = nullptr;
        std::vector<winrt::weak_ref<xaml::FrameworkElement>> weakFes;
        std::vector<winrt::weak_ref<controls::TextBlock>> weakTbs;
    };

    std::vector<DispatcherGroup> groups;
    auto getOrAddGroup = [&](const coreui::CoreDispatcher& disp) -> DispatcherGroup* {
        if (!disp) return nullptr;
        void* dispKey = winrt::get_abi(disp);
        for (auto& g : groups) {
            if (g.dispatcherKey == dispKey) {
                return &g;
            }
        }
        DispatcherGroup g;
        g.dispatcher = disp;
        g.dispatcherKey = dispKey;
        groups.push_back(std::move(g));
        return &groups.back();
    };

    // 1. まず既に観測済みの XAML シードおよびバインディングから安全に Dispatcher・ルート候補を収集
    bool dumpTree = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dumpTree = m_config.dumpVisualTree;
        for (const auto& seed : m_observedSeeds) {
            if (seed.dispatcher && seed.element) {
                if (auto* grp = getOrAddGroup(seed.dispatcher)) {
                    grp->weakFes.push_back(seed.element);
                }
            }
        }
        for (const auto& b : m_bindings) {
            if (b && b->dispatcher) {
                if (auto* grp = getOrAddGroup(b->dispatcher)) {
                    if (b->primaryTextBlock) {
                        grp->weakTbs.push_back(b->primaryTextBlock);
                    }
                }
            }
        }
    }

    // 2. 観測済みグループが空のときのみ、最後の補助として GetDispatcher を試行（GetUiLayer / HitTest は使用しない）
    if (groups.empty() && diag) {
        try {
            winrt::com_ptr<IInspectable> dispObj;
            if (SUCCEEDED(diag->GetDispatcher(dispObj.put())) && dispObj) {
                if (auto diagDispatcher = dispObj.try_as<coreui::CoreDispatcher>()) {
                    getOrAddGroup(diagDispatcher);
                }
            }
        } catch (...) {
        }
    }

    if (groups.empty()) {
        Logger::Warn(L"フォールバック探索: CoreDispatcher を取得できませんでした。");
        return false;
    }

    for (const auto& group : groups) {
        if (m_shuttingDown.load() || !group.dispatcher) {
            continue;
        }

        auto weakFes = group.weakFes;
        auto weakTbs = group.weakTbs;
        auto runScan = [this, weakFes, weakTbs, dumpTree]() {
            try {
                auto scanSeedsWith = [&](auto&& scanFn) {
                    std::unordered_set<void*> scannedRoots;
                    auto climbAndScan = [&](const xaml::DependencyObject& startObj) {
                        if (!startObj) return;
                        try {
                            if (auto fe = startObj.try_as<xaml::FrameworkElement>()) {
                                if (auto xr = fe.XamlRoot()) {
                                    if (auto content = xr.Content()) {
                                        void* xrKey = winrt::get_abi(content);
                                        if (scannedRoots.insert(xrKey).second) {
                                            scanFn(content);
                                        }
                                        return;
                                    }
                                }
                            }
                        } catch (...) {
                        }

                        xaml::DependencyObject root = startObj;
                        for (int guard = 0; guard < 64; ++guard) {
                            auto parent = media::VisualTreeHelper::GetParent(root);
                            if (!parent) break;
                            root = parent;
                        }
                        void* rootKey = winrt::get_abi(root);
                        if (scannedRoots.insert(rootKey).second) {
                            scanFn(root);
                        }
                    };

                    for (const auto& w : weakFes) {
                        if (w) {
                            if (auto s = w.get()) climbAndScan(s);
                        }
                    }
                    for (const auto& w : weakTbs) {
                        if (w) {
                            if (auto s = w.get()) climbAndScan(s);
                        }
                    }
                };

                // 第 1 パス: 既知要素名・TargetElementName で探索
                scanSeedsWith([this, dumpTree](const xaml::DependencyObject& root) {
                    ScanSubtreeForClockOnUiThread(root, dumpTree);
                });

                // 第 2 パス: OS アップデート等で要素名が変わり 1 件もヒットしなかった場合、
                // 現在時刻文字列を表示している TextBlock を自動検出する
                if (!HasBindings()) {
                    Logger::Info(L"既知の要素名で時計が見つからなかったため、現在時刻テキスト一致による自動検出を実行します。");
                    scanSeedsWith([this](const xaml::DependencyObject& root) {
                        ScanSubtreeByCurrentTimeOnUiThread(root);
                    });
                }
            } catch (const winrt::hresult_error& e) {
                Logger::Warn(L"フォールバック探索中に WinRT 例外: " + std::wstring(e.message().c_str()));
            } catch (...) {
            }
        };

        if (group.dispatcher.HasThreadAccess()) {
            runScan();
        } else {
            auto sync = std::make_shared<UiSyncState>();
            if (!sync->hDone) {
                continue;
            }
            try {
                auto selfStrong = shared_from_this();
                group.dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [selfStrong, runScan, sync]() {
                    runScan();
                    if (sync->hDone) {
                        SetEvent(sync->hDone);
                    }
                });
                WaitForSingleObject(sync->hDone, 4000);
            } catch (...) {
            }
        }
    }

    return HasBindings();
}

bool ClockVisualController::SearchClockElementAtPoint(
    IXamlDiagnostics* /*diag*/,
    POINT screenPt,
    ElementSearchResult& outResult) {
    outResult = {};
    if (m_shuttingDown.load()) {
        return false;
    }

    Logger::Info(
        L"時計エリア要素調査を開始: pt=(" +
        std::to_wstring(screenPt.x) + L", " + std::to_wstring(screenPt.y) + L")");

    // 1. Win32 API でタスクバーと各 DesktopWindowContentBridge のスクリーン矩形を収集（スレッドセーフ）
    const std::vector<TrayWindowInfo> trayInfos = CollectTaskbarWindowInfos();

    // 2. XAML UI スレッド用の CoreDispatcher とシード要素群を収集（IXamlDiagnostics の各APIは一切呼ばない）
    struct DispatcherGroup {
        coreui::CoreDispatcher dispatcher{ nullptr };
        void* dispatcherKey = nullptr;
        std::vector<winrt::weak_ref<xaml::FrameworkElement>> weakFes;
        std::vector<winrt::weak_ref<controls::TextBlock>> weakTbs;
    };

    std::vector<DispatcherGroup> groups;
    auto getOrAddGroup = [&](const coreui::CoreDispatcher& disp) -> DispatcherGroup* {
        if (!disp) return nullptr;
        void* dispKey = winrt::get_abi(disp);
        for (auto& g : groups) {
            if (g.dispatcherKey == dispKey) {
                return &g;
            }
        }
        DispatcherGroup g;
        g.dispatcher = disp;
        g.dispatcherKey = dispKey;
        groups.push_back(std::move(g));
        return &groups.back();
    };

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& b : m_bindings) {
            if (b && b->dispatcher) {
                if (auto* grp = getOrAddGroup(b->dispatcher)) {
                    if (b->primaryTextBlock) {
                        grp->weakTbs.push_back(b->primaryTextBlock);
                    }
                }
            }
        }
        for (const auto& seed : m_observedSeeds) {
            if (seed.dispatcher && seed.element) {
                if (auto* grp = getOrAddGroup(seed.dispatcher)) {
                    grp->weakFes.push_back(seed.element);
                }
            }
        }
    }

    if (groups.empty()) {
        Logger::Warn(L"時計エリア要素調査: 観測済み Dispatcher が見つかりませんでした。");
        return false;
    }

    struct HitCandidate {
        xaml::FrameworkElement fe{ nullptr };
        double area = 0.0;
        int depth = 0;
    };

    // 3. 各 CoreDispatcher の UI スレッド上で安全にビジュアルツリーを走査してクリック位置を特定する
    for (const auto& group : groups) {
        if (m_shuttingDown.load() || !group.dispatcher) {
            continue;
        }

        auto state = std::make_shared<UiPointSearchState>();
        if (!state->hDone) {
            continue;
        }

        auto weakFes = group.weakFes;
        auto weakTbs = group.weakTbs;
        auto selfStrong = shared_from_this();

        auto inspectOnUi = [selfStrong, state, weakFes, weakTbs, trayInfos, screenPt]() {
            try {
                // 3-1. シード要素群から公式の XamlRoot コンテンツ（不可時のみ親ルート）を重複排除して集める
                std::vector<xaml::FrameworkElement> roots;
                std::unordered_set<void*> seenRoots;
                auto addRootCandidate = [&](const xaml::DependencyObject& obj) {
                    if (!obj) return;
                    try {
                        if (auto fe = obj.try_as<xaml::FrameworkElement>()) {
                            if (auto xr = fe.XamlRoot()) {
                                if (auto content = xr.Content()) {
                                    if (auto xrFe = content.try_as<xaml::FrameworkElement>()) {
                                        void* key = winrt::get_abi(xrFe);
                                        if (seenRoots.insert(key).second) {
                                            roots.push_back(xrFe);
                                        }
                                        return;
                                    }
                                }
                            }
                        }
                    } catch (...) {
                    }

                    xaml::DependencyObject cur = obj;
                    for (int guard = 0; guard < 64; ++guard) {
                        auto p = media::VisualTreeHelper::GetParent(cur);
                        if (!p) break;
                        cur = p;
                    }
                    if (auto rootFe = cur.try_as<xaml::FrameworkElement>()) {
                        void* key = winrt::get_abi(rootFe);
                        if (seenRoots.insert(key).second) {
                            roots.push_back(rootFe);
                        }
                    }
                };

                for (const auto& w : weakFes) {
                    if (w) {
                        if (auto s = w.get()) addRootCandidate(s);
                    }
                }
                for (const auto& w : weakTbs) {
                    if (w) {
                        if (auto s = w.get()) addRootCandidate(s);
                    }
                }

                // 3-2. 各ルートを物理矩形 (DesktopWindowContentBridge) と対応付けてクリック位置の要素を収集
                std::vector<HitCandidate> allHits;
                for (const auto& rootFe : roots) {
                    if (!rootFe) continue;

                    double scale = 1.0;
                    double rootW = rootFe.ActualWidth();
                    double rootH = rootFe.ActualHeight();
                    try {
                        if (auto xr = rootFe.XamlRoot()) {
                            const double xrScale = xr.RasterizationScale();
                            if (xrScale > 0.1) scale = xrScale;
                            const auto sz = xr.Size();
                            if (sz.Width > 0.0f && sz.Height > 0.0f) {
                                rootW = sz.Width;
                                rootH = sz.Height;
                            }
                        }
                    } catch (...) {
                    }

                    const int expectedPxW = static_cast<int>(std::round(rootW * scale));
                    const int expectedPxH = static_cast<int>(std::round(rootH * scale));

                    bool hasOrigin = false;
                    RECT matchedRect{};
                    int bestSizeDiff = (std::numeric_limits<int>::max)();
                    UINT fallbackDpi = 96;

                    // まず DesktopWindowContentBridge の子矩形から、クリック点を含みかつサイズが一致するものを優先
                    for (const auto& info : trayInfos) {
                        for (const RECT& brc : info.bridgeRects) {
                            if (!PtInRect(&brc, screenPt)) continue;
                            const int bw = brc.right - brc.left;
                            const int bh = brc.bottom - brc.top;
                            const int diff = std::abs(bw - expectedPxW) + std::abs(bh - expectedPxH);
                            if (expectedPxW > 0 && expectedPxH > 0) {
                                if (!hasOrigin || diff < bestSizeDiff) {
                                    hasOrigin = true;
                                    matchedRect = brc;
                                    bestSizeDiff = diff;
                                    fallbackDpi = info.dpi;
                                }
                            } else if (!hasOrigin) {
                                hasOrigin = true;
                                matchedRect = brc;
                                fallbackDpi = info.dpi;
                            }
                        }
                    }

                    // DesktopWindowContentBridge が見つからなければタスクバー本体の矩形でフォールバック
                    if (!hasOrigin) {
                        for (const auto& info : trayInfos) {
                            if (PtInRect(&info.trayRect, screenPt)) {
                                hasOrigin = true;
                                matchedRect = info.trayRect;
                                fallbackDpi = info.dpi;
                                break;
                            }
                        }
                    }

                    if (!hasOrigin) {
                        continue;
                    }

                    if (scale == 1.0 && fallbackDpi != 96 && fallbackDpi > 0) {
                        try {
                            if (!rootFe.XamlRoot()) {
                                scale = static_cast<double>(fallbackDpi) / 96.0;
                            }
                        } catch (...) {
                        }
                    }

                    const double dipX = static_cast<double>(screenPt.x - matchedRect.left) / scale;
                    const double dipY = static_cast<double>(screenPt.y - matchedRect.top) / scale;

                    auto collectHits = [&](auto&& selfRef, const xaml::DependencyObject& node, int depth) -> void {
                        if (!node) return;
                        try {
                            if (auto fe = node.try_as<xaml::FrameworkElement>()) {
                                if (fe.Visibility() != xaml::Visibility::Visible) {
                                    return;
                                }
                                const double w = fe.ActualWidth();
                                const double h = fe.ActualHeight();
                                if (w > 0.0 && h > 0.0) {
                                    auto gt = fe.TransformToVisual(nullptr);
                                    if (gt) {
                                        const auto tl = gt.TransformPoint(winrt::Windows::Foundation::Point{ 0.0f, 0.0f });
                                        if (dipX >= tl.X - 2.0 && dipX <= tl.X + w + 2.0 &&
                                            dipY >= tl.Y - 2.0 && dipY <= tl.Y + h + 2.0) {
                                            allHits.push_back(HitCandidate{ fe, w * h, depth });
                                        }
                                    }
                                }
                            }

                            const int32_t count = media::VisualTreeHelper::GetChildrenCount(node);
                            for (int32_t i = 0; i < count; ++i) {
                                auto child = media::VisualTreeHelper::GetChild(node, i);
                                selfRef(selfRef, child, depth + 1);
                            }
                        } catch (...) {
                        }
                    };

                    collectHits(collectHits, rootFe, 0);
                }

                if (allHits.empty()) {
                    return;
                }

                // 3-3. 最も時計として適切な要素を選出（UClock 接続済み・未接続の両方に対応）
                controls::TextBlock bestTb{ nullptr };
                double bestTbArea = (std::numeric_limits<double>::max)();
                bool bestTbIsTime = false;

                auto considerNamedTb = [&](const controls::TextBlock& tb, double area) {
                    if (!tb) return;
                    const std::wstring nm = tb.Name().c_str();
                    if (nm.empty()) return;
                    const std::wstring txt = tb.Text().c_str();
                    const bool isTime = TextLooksLikeCurrentClockTime(txt);
                    if (!bestTb ||
                        (isTime && !bestTbIsTime) ||
                        (isTime == bestTbIsTime && area < bestTbArea)) {
                        bestTb = tb;
                        bestTbArea = area;
                        bestTbIsTime = isTime;
                    }
                };

                // (a) 直接ヒットした名前付き TextBlock を最優先
                for (const auto& hc : allHits) {
                    if (auto tb = hc.fe.try_as<controls::TextBlock>()) {
                        considerNamedTb(tb, hc.area);
                    }
                }

                // (b) UClock が挿入した無名アイコン/TextBlock 等の上をクリックした場合は親コンテナ内の名前付き TextBlock を探す
                if (!bestTb) {
                    for (const auto& hc : allHits) {
                        if (!hc.fe.try_as<controls::TextBlock>()) continue;
                        xaml::DependencyObject cur = media::VisualTreeHelper::GetParent(hc.fe);
                        for (int up = 0; up < 4 && cur; ++up) {
                            if (IsStopParentBoundary(cur)) break;
                            std::vector<controls::TextBlock> siblingTbs;
                            selfStrong->CollectTextBlocks(cur, siblingTbs);
                            for (const auto& stb : siblingTbs) {
                                const double sArea = stb.ActualWidth() * stb.ActualHeight();
                                considerNamedTb(stb, sArea > 0.0 ? sArea : 1e9);
                            }
                            if (bestTb) break;
                            cur = media::VisualTreeHelper::GetParent(cur);
                        }
                        if (bestTb) break;
                    }
                }

                // (c) 名前付き TextBlock が見つからなかった場合、無名 TextBlock または最小面積の FrameworkElement 配下から探す
                xaml::FrameworkElement bestFe{ nullptr };
                if (!bestTb) {
                    double minFeArea = (std::numeric_limits<double>::max)();
                    for (const auto& hc : allHits) {
                        if (auto tb = hc.fe.try_as<controls::TextBlock>()) {
                            const std::wstring txt = tb.Text().c_str();
                            const bool isTime = TextLooksLikeCurrentClockTime(txt);
                            if (!bestTb ||
                                (isTime && !bestTbIsTime) ||
                                (isTime == bestTbIsTime && !txt.empty() && std::wstring(bestTb.Text().c_str()).empty()) ||
                                (isTime == bestTbIsTime && hc.area < bestTbArea)) {
                                bestTb = tb;
                                bestTbArea = hc.area;
                                bestTbIsTime = isTime;
                            }
                        }
                        if (hc.area < minFeArea) {
                            minFeArea = hc.area;
                            bestFe = hc.fe;
                        }
                    }

                    if (!bestTb && bestFe) {
                        std::vector<controls::TextBlock> childrenTbs;
                        selfStrong->CollectTextBlocks(bestFe, childrenTbs);
                        for (const auto& ctb : childrenTbs) {
                            const std::wstring nm = ctb.Name().c_str();
                            const std::wstring txt = ctb.Text().c_str();
                            const bool isTime = TextLooksLikeCurrentClockTime(txt);
                            const bool hasName = !nm.empty();
                            const bool curHasName = bestTb && !std::wstring(bestTb.Name().c_str()).empty();
                            if (!bestTb ||
                                (hasName && !curHasName) ||
                                (hasName == curHasName && isTime && !bestTbIsTime) ||
                                (hasName == curHasName && isTime == bestTbIsTime && !txt.empty() && std::wstring(bestTb.Text().c_str()).empty())) {
                                bestTb = ctb;
                                bestTbIsTime = isTime;
                            }
                        }
                    }
                }

                if (!bestTb && !bestFe) {
                    return;
                }

                ElementSearchResult localRes;
                xaml::DependencyObject baseNode = bestTb
                    ? bestTb.as<xaml::DependencyObject>()
                    : bestFe.as<xaml::DependencyObject>();
                if (bestTb) {
                    localRes.sampleText = bestTb.Text().c_str();
                    localRes.elementName = bestTb.Name().c_str();
                    localRes.elementType = winrt::get_class_name(bestTb).c_str();
                } else if (bestFe) {
                    localRes.elementName = bestFe.Name().c_str();
                    localRes.elementType = winrt::get_class_name(bestFe).c_str();
                }

                // TargetElementName に最適な識別子を選出（要素名優先 -> 親の要素名 -> 親の固有型名）
                if (!localRes.elementName.empty()) {
                    localRes.targetValue = localRes.elementName;
                } else {
                    xaml::DependencyObject cur = baseNode;
                    std::wstring fallbackUniqueType;
                    for (int depth = 0; depth < 8 && cur; ++depth) {
                        if (IsStopParentBoundary(cur)) break;
                        if (auto fe = cur.try_as<xaml::FrameworkElement>()) {
                            const std::wstring nm = fe.Name().c_str();
                            if (!nm.empty()) {
                                localRes.targetValue = nm;
                                if (localRes.elementName.empty()) {
                                    localRes.elementName = nm;
                                }
                                break;
                            }
                        }
                        const std::wstring ty = winrt::get_class_name(cur).c_str();
                        if (fallbackUniqueType.empty() && !ty.empty() && !IsGenericXamlLayoutType(ty)) {
                            fallbackUniqueType = ty;
                        }
                        cur = media::VisualTreeHelper::GetParent(cur);
                    }
                    if (localRes.targetValue.empty() && !fallbackUniqueType.empty()) {
                        const size_t dotPos = fallbackUniqueType.find_last_of(L'.');
                        localRes.targetValue = (dotPos != std::wstring::npos)
                            ? fallbackUniqueType.substr(dotPos + 1)
                            : fallbackUniqueType;
                    }
                }

                localRes.found = !localRes.targetValue.empty();
                state->result = std::move(localRes);
            } catch (...) {
            }
        };

        if (group.dispatcher.HasThreadAccess()) {
            inspectOnUi();
        } else {
            try {
                group.dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [inspectOnUi, state]() {
                    inspectOnUi();
                    if (state->hDone) {
                        SetEvent(state->hDone);
                    }
                });
                WaitForSingleObject(state->hDone, 3000);
            } catch (...) {
            }
        }

        if (state->result.found) {
            Logger::Info(
                L"時計エリア要素調査完了: target=" + state->result.targetValue +
                L", type=" + state->result.elementType);
            outResult = std::move(state->result);
            return true;
        }
    }

    Logger::Info(L"時計エリア要素調査: 該当する要素が見つかりませんでした。");
    return false;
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
    if (m_shuttingDown.load() || m_suspended.load() || !element) {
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
        binding->origMinWidth = primary.MinWidth();
        binding->origOpacity = primary.Opacity();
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

        // タイマー稼働・調整中に左へ縦中央配置するシンプル線画ストップウォッチアイコンを構築
        // （Windows 11 標準 Segoe Fluent Icons の \uE916 でタスクバー純正アイコンと統一）
        if (auto parentObj = media::VisualTreeHelper::GetParent(primary)) {
            if (auto hostPanel = parentObj.try_as<controls::StackPanel>()) {
                try {
                    binding->hostStackPanel = hostPanel;
                    binding->origPanelOrientation = hostPanel.Orientation();
                    binding->origPanelHorizontalAlignment = hostPanel.HorizontalAlignment();
                    binding->origPanelBackground = hostPanel.Background();
                    hostPanel.Orientation(controls::Orientation::Horizontal);
                    hostPanel.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    // 左バッジ周囲の隙間がタスクバーへ右クリック貫通しないよう透明ブラシで当たり判定を確保
                    hostPanel.Background(media::SolidColorBrush(winrt::Windows::UI::Colors::Transparent()));
                    binding->changedPanelOrientation = true;

                    // StackPanel の直上コンテナを固定幅スロットとして使い、
                    // 中の StackPanel を中央配置することで全状態の横揺れを 0px に抑える
                    if (auto slotParent = media::VisualTreeHelper::GetParent(hostPanel)) {
                        if (!IsStopParentBoundary(slotParent)) {
                            if (auto slotFe = slotParent.try_as<xaml::FrameworkElement>()) {
                                binding->slotWidthContainer = slotFe;
                                binding->origSlotMinWidth = slotFe.MinWidth();
                            }
                        }
                    }

                    // 左側既存スペースにポモドーロアイコン・カフェインドット・スポイト色ドットを共存させる Grid
                    controls::Grid leftBadgeHost;
                    leftBadgeHost.VerticalAlignment(xaml::VerticalAlignment::Center);
                    leftBadgeHost.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    leftBadgeHost.Margin(xaml::Thickness{ 0.0, 0.0, 5.0, 0.0 });
                    leftBadgeHost.Background(media::SolidColorBrush(winrt::Windows::UI::Colors::Transparent()));
                    leftBadgeHost.Visibility(xaml::Visibility::Collapsed);

                    controls::TextBlock badge;
                    badge.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    badge.IsColorFontEnabled(false);
                    badge.Text(L"\uE916");
                    badge.VerticalAlignment(xaml::VerticalAlignment::Center);
                    badge.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    badge.Visibility(xaml::Visibility::Collapsed);
                    if (auto fg = primary.Foreground()) {
                        badge.Foreground(fg);
                    }
                    const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
                    badge.FontSize(badgeSize);
                    leftBadgeHost.Children().Append(badge);

                    // カフェイン常時インジケーター（#FF8C00 の直径 5.5px 円形ドット＋視認性用の極細白枠）
                    shapes::Ellipse cafDot;
                    cafDot.Width(5.5);
                    cafDot.Height(5.5);
                    cafDot.Fill(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, 255, 140, 0 }));
                    cafDot.Stroke(media::SolidColorBrush(winrt::Windows::UI::Color{ 220, 255, 255, 255 }));
                    cafDot.StrokeThickness(0.8);
                    cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    cafDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    cafDot.Visibility(xaml::Visibility::Collapsed);
                    leftBadgeHost.Children().Append(cafDot);

                    // ウィンドウ最前面ピン留め常時インジケーター（#EB3364 の直径 5.5px ピンク系ドット＋極細白枠）
                    shapes::Ellipse pinDot;
                    pinDot.Width(5.5);
                    pinDot.Height(5.5);
                    pinDot.Fill(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, 235, 51, 100 }));
                    pinDot.Stroke(media::SolidColorBrush(winrt::Windows::UI::Color{ 220, 255, 255, 255 }));
                    pinDot.StrokeThickness(0.8);
                    pinDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    pinDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    pinDot.Visibility(xaml::Visibility::Collapsed);
                    leftBadgeHost.Children().Append(pinDot);

                    // スポイト取得色プレビュードット
                    shapes::Ellipse eyeDot;
                    eyeDot.Width(10.0);
                    eyeDot.Height(10.0);
                    eyeDot.Stroke(media::SolidColorBrush(winrt::Windows::UI::Colors::White()));
                    eyeDot.StrokeThickness(1.1);
                    eyeDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    eyeDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    eyeDot.Visibility(xaml::Visibility::Collapsed);
                    leftBadgeHost.Children().Append(eyeDot);

                    hostPanel.Children().InsertAt(0, leftBadgeHost);
                    binding->leftBadgeHost = leftBadgeHost;
                    binding->timerBadgeBlock = badge;
                    binding->caffeineDot = cafDot;
                    binding->pinDot = pinDot;
                    binding->pickedColorDot = eyeDot;

                    // 定型テキストスロット用の 2 段 XAML コンテナ（上段60%: モノクロアイコン / 下段40%: ドット）
                    controls::Grid snippetGrid;
                    snippetGrid.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    snippetGrid.VerticalAlignment(xaml::VerticalAlignment::Center);
                    snippetGrid.Visibility(xaml::Visibility::Collapsed);

                    controls::RowDefinition rowTop;
                    rowTop.Height(xaml::GridLength{ 60.0, xaml::GridUnitType::Star });
                    controls::RowDefinition rowBottom;
                    rowBottom.Height(xaml::GridLength{ 40.0, xaml::GridUnitType::Star });
                    snippetGrid.RowDefinitions().Append(rowTop);
                    snippetGrid.RowDefinitions().Append(rowBottom);

                    controls::TextBlock snippetIcon;
                    snippetIcon.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    snippetIcon.VerticalAlignment(xaml::VerticalAlignment::Center);
                    snippetIcon.TextAlignment(xaml::TextAlignment::Center);
                    snippetIcon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    snippetIcon.IsColorFontEnabled(false);
                    snippetIcon.FontSize(14.0);
                    snippetIcon.LineStackingStrategy(xaml::LineStackingStrategy::MaxHeight);
                    snippetIcon.LineHeight(0.0);
                    if (auto fg = primary.Foreground()) {
                        snippetIcon.Foreground(fg);
                    }
                    controls::Grid::SetRow(snippetIcon, 0);
                    snippetGrid.Children().Append(snippetIcon);

                    // 絵の具パレット選択時に上段へ大きく表示する色玉（白枠付き）
                    shapes::Ellipse paletteOrb;
                    paletteOrb.Width(13.0);
                    paletteOrb.Height(13.0);
                    paletteOrb.Stroke(media::SolidColorBrush(winrt::Windows::UI::Colors::White()));
                    paletteOrb.StrokeThickness(1.3);
                    paletteOrb.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    paletteOrb.VerticalAlignment(xaml::VerticalAlignment::Center);
                    paletteOrb.Visibility(xaml::Visibility::Collapsed);
                    controls::Grid::SetRow(paletteOrb, 0);
                    snippetGrid.Children().Append(paletteOrb);
                    binding->paletteColorOrb = paletteOrb;

                    controls::StackPanel dotsPanel;
                    dotsPanel.Orientation(controls::Orientation::Horizontal);
                    dotsPanel.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    dotsPanel.VerticalAlignment(xaml::VerticalAlignment::Center);
                    dotsPanel.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 1.0 });
                    for (int di = 0; di < kMaxSnippetSlots; ++di) {
                        shapes::Ellipse dot;
                        dot.Width(5.5);
                        dot.Height(5.5);
                        dot.Margin(xaml::Thickness{ 2.0, 0.0, 2.0, 0.0 });
                        dot.StrokeThickness(1.1);
                        dot.Visibility(xaml::Visibility::Collapsed);
                        dotsPanel.Children().Append(dot);
                        binding->snippetDots[static_cast<size_t>(di)] = dot;
                    }
                    controls::Grid::SetRow(dotsPanel, 1);
                    snippetGrid.Children().Append(dotsPanel);

                    hostPanel.Children().Append(snippetGrid);
                    binding->snippetPanel = snippetGrid;
                    binding->snippetIconBlock = snippetIcon;

                    // 共通チャージ／スポイト待機用のモノクロアイコン（ScaleTransform を強参照保持して 60fps 駆動）
                    binding->normalTaskbarHeight = MeasureTaskbarHeightDips();
                    controls::TextBlock chargeIcon;
                    chargeIcon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    chargeIcon.IsColorFontEnabled(false);
                    chargeIcon.Text(L"\uE945"); // LightningBolt（ショートカット用既定）
                    chargeIcon.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    chargeIcon.VerticalAlignment(xaml::VerticalAlignment::Center);
                    chargeIcon.TextAlignment(xaml::TextAlignment::Center);
                    chargeIcon.LineStackingStrategy(xaml::LineStackingStrategy::MaxHeight);
                    chargeIcon.LineHeight(0.0);
                    chargeIcon.FontSize(std::clamp(binding->normalTaskbarHeight * 0.86, 20.0, 40.0));
                    chargeIcon.RenderTransformOrigin(winrt::Windows::Foundation::Point{ 0.5f, 0.5f });
                    media::ScaleTransform chargeScale;
                    chargeScale.ScaleX(0.38);
                    chargeScale.ScaleY(0.38);
                    chargeIcon.RenderTransform(chargeScale);
                    chargeIcon.Visibility(xaml::Visibility::Collapsed);
                    if (auto fg = primary.Foreground()) {
                        chargeIcon.Foreground(fg);
                    }
                    hostPanel.Children().Append(chargeIcon);
                    binding->chargeIconBlock = chargeIcon;
                    binding->chargeIconScaleTransform = chargeScale;
                } catch (...) {
                    binding->changedPanelOrientation = false;
                }
            }
        }

        // スタイルとカスタム書式を初回適用（OS アニメーション ON 時は標準時計幅から滑らかに移行）
        ApplyStyleAndText(*binding, cfg, true);

        // OS 側が毎分テキストを上書きした際も即座にカスタム書式へ戻すプロパティ変更監視
        auto weakSelf = weak_from_this();
        std::weak_ptr<ClockBinding> weakBinding = binding;
        binding->textChangedCallbackToken = primary.RegisterPropertyChangedCallback(
            controls::TextBlock::TextProperty(),
            [weakSelf, weakBinding](const xaml::DependencyObject&, const xaml::DependencyProperty&) {
                try {
                    auto self = weakSelf.lock();
                    auto b = weakBinding.lock();
                    if (!self || !b || self->m_shuttingDown.load() || self->m_suspended.load() || b->isApplyingText) {
                        return;
                    }
                    UClockConfig latestCfg;
                    {
                        std::lock_guard<std::mutex> lock(self->m_mutex);
                        latestCfg = self->m_config;
                    }
                    self->UpdateClockTextOnly(*b, latestCfg);
                } catch (...) {
                }
            });

        // 右クリックイベントをフック（handledEventsToo=true で確実に取得し純正メニューを抑制）
        binding->rightTappedHandler = input::RightTappedEventHandler(
            [weakSelf, weakBinding](
                const winrt::Windows::Foundation::IInspectable&,
                const input::RightTappedRoutedEventArgs& args) {
                try {
                    auto self = weakSelf.lock();
                    auto b = weakBinding.lock();
                    if (!self || !b || self->m_shuttingDown.load() || self->m_suspended.load()) {
                        return;
                    }
                    args.Handled(true);

                    POINT cursorPt{};
                    GetCursorPos(&cursorPt);

                    winrt::Windows::Foundation::Point localPos{};
                    bool hasLocalPos = false;
                    if (auto targetEl = b->eventTarget.get()) {
                        try {
                            localPos = args.GetPosition(targetEl);
                            hasLocalPos = true;
                        } catch (...) {
                        }
                    }

                    // RightTapped 完了直後に Windows 11 純正 XAML MenuFlyout を表示
                    auto disp = b->dispatcher;
                    if (disp) {
                        disp.RunAsync(coreui::CoreDispatcherPriority::Low, [weakSelf, weakBinding, cursorPt, localPos, hasLocalPos]() {
                            try {
                                auto s = weakSelf.lock();
                                auto bindingObj = weakBinding.lock();
                                if (s && bindingObj) {
                                    s->ShowContextMenuOnUiThread(bindingObj, cursorPt, localPos, hasLocalPos);
                                }
                            } catch (...) {
                            }
                        });
                    }
                } catch (...) {
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::RightTappedEvent(),
            winrt::box_value(binding->rightTappedHandler),
            true);

        // Windows 11 標準の ContextRequested（システムメニュー要求）も抑止し、UClock メニューとの競合を防ぐ
        binding->contextRequestedToken = clickTarget.ContextRequested(
            [weakSelf](const xaml::UIElement&, const input::ContextRequestedEventArgs& args) {
                try {
                    auto self = weakSelf.lock();
                    if (self && !self->m_shuttingDown.load() && !self->m_suspended.load()) {
                        args.Handled(true);
                    }
                } catch (...) {
                }
            });

        // ホイールスクロール（上：タイマー調整／残り時間、下：時刻コピー）
        binding->pointerWheelHandler = input::PointerEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::PointerRoutedEventArgs& args) {
                auto self = weakSelf.lock();
                if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;

                UClockConfig latestCfg;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    latestCfg = self->m_config;
                }
                const bool upEnabled = ParseWheelActionKind(latestCfg.wheelUpAction) != WheelActionKind::None;
                const bool downEnabled = ParseWheelActionKind(latestCfg.wheelDownAction) != WheelActionKind::None;
                if (!upEnabled && !downEnabled) return;

                try {
                    const int delta = args.GetCurrentPoint(nullptr).Properties().MouseWheelDelta();
                    if (delta != 0) {
                        args.Handled(true);
                        {
                            std::lock_guard<std::mutex> lock(self->m_mutex);
                            self->m_qa.lastXamlWheelTime = std::chrono::steady_clock::now();
                        }
                        self->HandleWheelInput(delta, latestCfg);
                    }
                } catch (...) {
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::PointerWheelChangedEvent(),
            winrt::box_value(binding->pointerWheelHandler),
            true);

        // カーソルが時計上に入ったことを記録（終了点滅中のクリック対象を時計のみに限定するため）
        binding->pointerEnteredHandler = input::PointerEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::PointerRoutedEventArgs&) {
                try {
                    auto self = weakSelf.lock();
                    if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;
                    self->HandlePointerEntered();
                } catch (...) {
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::PointerEnteredEvent(),
            winrt::box_value(binding->pointerEnteredHandler),
            true);

        // カーソルが時計から離れたら調整・選択モードをキャンセルして原点へ戻す
        binding->pointerExitedHandler = input::PointerEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::PointerRoutedEventArgs&) {
                try {
                    auto self = weakSelf.lock();
                    if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;
                    self->HandlePointerExited();
                } catch (...) {
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::PointerExitedEvent(),
            winrt::box_value(binding->pointerExitedHandler),
            true);

        // ダイヤル操作中・残り時間確認中・終了点滅中の左クリックを Win32 レベルで遮断するため
        // この UI スレッド限定の軽量 WH_MOUSE フックを 1 スレッドにつき 1 本だけ登録する
        const DWORD curTid = GetCurrentThreadId();
        binding->mouseHookThreadId = curTid;
        bool threadAlreadyHooked = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& existing : m_bindings) {
                if (existing && existing->mouseHook && existing->mouseHookThreadId == curTid) {
                    threadAlreadyHooked = true;
                    break;
                }
            }
        }
        {
            std::lock_guard<std::mutex> hookLock(g_mouseHookSlotMutex);
            g_mouseHookController = weak_from_this();
        }
        if (!threadAlreadyHooked) {
            binding->mouseHook = SetWindowsHookExW(
                WH_MOUSE,
                &ClockVisualController::UiThreadMouseHookProc,
                nullptr,
                curTid);
        }

        // 通常表示時のダブルクリック既定アクション
        binding->doubleTappedHandler = input::DoubleTappedEventHandler(
            [weakSelf](
                const winrt::Windows::Foundation::IInspectable&,
                const input::DoubleTappedRoutedEventArgs& args) {
                try {
                    auto self = weakSelf.lock();
                    if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;

                    UClockConfig latestCfg;
                    {
                        std::lock_guard<std::mutex> lock(self->m_mutex);
                        latestCfg = self->m_config;
                    }
                    self->HandleDoubleTapped(latestCfg);
                    (void)args;
                } catch (...) {
                }
            });

        clickTarget.AddHandler(
            xaml::UIElement::DoubleTappedEvent(),
            winrt::box_value(binding->doubleTappedHandler),
            true);

        // 秒単位更新＆タイマー・点滅監視用の DispatcherTimer を開始（起動直後アニメ中は 60fps で即駆動）
        xaml::DispatcherTimer timer;
        const int initialTickMs = binding->slotWidthAnim.IsAnimating()
            ? 16
            : std::clamp(cfg.updateIntervalMs, 100, 1000);
        binding->currentTickIntervalMs = initialTickMs;
        timer.Interval(std::chrono::milliseconds(initialTickMs));
        binding->timerTickToken = timer.Tick(
            [weakSelf, weakBinding](
                const winrt::Windows::Foundation::IInspectable&,
                const winrt::Windows::Foundation::IInspectable&) {
                try {
                    auto self = weakSelf.lock();
                    auto b = weakBinding.lock();
                    if (!self || !b || self->m_shuttingDown.load() || self->m_suspended.load()) {
                        return;
                    }
                    if (!b->primaryTextBlock.get()) {
                        // モニター切断等で時計要素が破棄されていた場合はタイマー・フックを自動後始末する
                        self->DetachExpiredBindingOnUiThread(b);
                        return;
                    }
                    UClockConfig latestCfg;
                    {
                        std::lock_guard<std::mutex> lock(self->m_mutex);
                        latestCfg = self->m_config;
                    }
                    self->UpdateClockTextOnly(*b, latestCfg);
                } catch (...) {
                }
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

} // namespace uclock::core
