#include "core/ClockVisualControllerHelpers.h"
#include "core/ContextMenuHandler.h"
#include "common/ClockFormatter.h"
#include "common/ColorFormat.h"
#include "common/StartupManager.h"

#include <shellapi.h>

namespace uclock::core {

using namespace detail;

namespace {

controls::FontIcon MakeFluentMenuIcon(const wchar_t* glyph) {
    controls::FontIcon icon;
    icon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
    icon.Glyph(glyph);
    return icon;
}

controls::FontIcon MakeColoredDotMenuIcon(uint32_t rgb24) {
    controls::FontIcon icon;
    icon.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
    icon.Glyph(L"\uEA3B"); // StatusCircleInner（登録色で塗った丸ドット）
    const uint8_t r = static_cast<uint8_t>((rgb24 >> 16) & 0xFF);
    const uint8_t g = static_cast<uint8_t>((rgb24 >> 8) & 0xFF);
    const uint8_t b = static_cast<uint8_t>(rgb24 & 0xFF);
    icon.Foreground(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, r, g, b }));
    return icon;
}

std::wstring FormatSnippetMenuLabel(int index, const std::wstring& expanded) {
    std::wstring singleLine;
    singleLine.reserve(expanded.size());
    for (wchar_t ch : expanded) {
        if (ch == L'\r') continue;
        if (ch == L'\n' || ch == L'\t') {
            if (!singleLine.empty() && singleLine.back() != L' ') {
                singleLine.push_back(L' ');
            }
        } else {
            singleLine.push_back(ch);
        }
    }
    if (singleLine.empty()) {
        singleLine = L"（空）";
    } else if (singleLine.size() > 28) {
        singleLine = singleLine.substr(0, 28) + L"\u2026";
    }
    return std::to_wstring(index + 1) + L". " + singleLine;
}

} // namespace

void ClockVisualController::ShowContextMenuOnUiThread(
    const std::shared_ptr<ClockBinding>& binding,
    POINT cursorPt,
    winrt::Windows::Foundation::Point localPos,
    bool hasLocalPos) {
    if (!binding || m_shuttingDown.load() || m_suspended.load()) {
        return;
    }

    // ダイヤル選択中やヒント表示中・シングルクリック保留中に右クリックされた場合は解除して通常表示へ戻す
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = false;
        m_qa.pendingSingleClick = false;
        m_qa.pendingSingleClickTick = 0;
        if (m_qa.dialMode != DialMode::Origin) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.lastInspectClickTick = 0;
        }
    }
    StopDeferredSingleClickTimerOnUiThread();
    SyncHintTooltip(L"");

    const std::wstring loaderExePath = m_baseDir + L"\\UClock.exe";

    UClockConfig cfgSnap;
    bool timerActive = false;
    bool caffeineActive = false;
    int defaultPomMinutes = 25;
    std::wstring stopLabel;
    std::wstring caffeineDisableLabel = L"カフェインを解除";
    std::vector<PinnedWindowInfo> pinnedWindowsSnap;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfgSnap = m_config;
        defaultPomMinutes = m_config.timerMinutes;
        caffeineActive = m_qa.caffeineEnabled;
        pinnedWindowsSnap = m_qa.pinnedWindows;
        const auto nowTp = std::chrono::steady_clock::now();
        if (caffeineActive && m_qa.caffeineHasDeadline) {
            const int remainSec = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(m_qa.caffeineEndTime - nowTp).count());
            caffeineDisableLabel = L"カフェインを解除（残り " + FormatCaffeineRemaining(remainSec) + L"）";
        }
        if (m_qa.timerRunning) {
            timerActive = true;
            const int remainSec = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(m_qa.timerEndTime - nowTp).count()) + 1;
            stopLabel = L"タイマーを停止（残り " + FormatRemainingMmSs(remainSec) + L"）";
        } else if (m_qa.timerFinishedBlink) {
            timerActive = true;
            stopLabel = L"タイマー通知を停止";
        }
    }

    ContextMenuCallbacks cbs;
    cbs.isStartupEnabled = StartupManager::IsEnabled(loaderExePath);
    cbs.isTimerActive = timerActive;
    cbs.isCaffeineEnabled = caffeineActive;
    cbs.showSnippet = cfgSnap.menuShowSnippet;
    cbs.showTimer = cfgSnap.menuShowTimer;
    cbs.showShortcut = cfgSnap.menuShowShortcut;
    cbs.showCaffeine = cfgSnap.menuShowCaffeine;
    cbs.showEyedropper = cfgSnap.menuShowEyedropper;
    cbs.showWindowPin = cfgSnap.menuShowWindowPin;
    cbs.allowMultipleWindowPin = cfgSnap.windowPinAllowMultiple;
    cbs.pinnedWindows.reserve(pinnedWindowsSnap.size());
    for (const auto& pw : pinnedWindowsSnap) {
        cbs.pinnedWindows.push_back(ContextMenuPinnedWindowEntry{ pw.hwndValue, pw.title });
    }
    cbs.defaultTimerMinutes = defaultPomMinutes;
    cbs.timerStopLabel = std::move(stopLabel);
    cbs.shortcutLabel = L"ショートカット (" + cfgSnap.shortcutKeys + L")";
    cbs.caffeineDisableLabel = std::move(caffeineDisableLabel);

    // 定型テキストサブメニュー項目を構築（1〜5パターン）
    {
        const int snipCount = std::clamp(
            static_cast<int>(cfgSnap.snippetSlots.size()),
            kMinSnippetSlots,
            kMaxSnippetSlots);
        cbs.snippetItems.reserve(static_cast<size_t>(snipCount));
        for (int i = 0; i < snipCount; ++i) {
            const auto& slot = cfgSnap.snippetSlots[static_cast<size_t>(i)];
            const std::wstring raw = slot.text.empty() ? cfgSnap.pattern : slot.text;
            const std::wstring expanded = ClockFormatter::FormatSnippetNow(raw, cfgSnap.locale);
            ContextMenuSnippetEntry entry;
            entry.iconGlyph = IsFluentIconGlyphString(slot.icon) ? slot.icon : L"\uE8C8";
            entry.label = FormatSnippetMenuLabel(i, expanded);
            cbs.snippetItems.push_back(std::move(entry));
        }
    }

    // スポイトサブメニュー用のカラーパレット 5 色を構築（表示は選択中のコピー書式に合わせる）
    const EyedropperColorFormat copyFmt = ParseEyedropperColorFormat(cfgSnap.eyedropperCopyFormat);
    for (int i = 0; i < kColorPaletteSlots; ++i) {
        ContextMenuPaletteEntry pe;
        uint32_t rgb = 0;
        const std::wstring& hex = cfgSnap.colorPalette[static_cast<size_t>(i)];
        if (TryParseHexColorRgb(hex, rgb)) {
            pe.hasColor = true;
            pe.rgb24 = rgb;
            pe.hexText = FormatColorValue(rgb, copyFmt);
        }
        cbs.paletteItems[static_cast<size_t>(i)] = std::move(pe);
    }

    cbs.onStartTimer = [weakSelf = weak_from_this()](int minutes) {
        if (auto self = weakSelf.lock()) {
            self->StartPomodoroTimer(minutes);
        }
    };
    cbs.onExecuteShortcut = [keys = cfgSnap.shortcutKeys]() {
        SendExecuteShortcutToLoader(keys);
    };
    cbs.onEnableCaffeineWithMinutes = [weakSelf = weak_from_this()](int mins) {
        if (auto self = weakSelf.lock()) {
            self->SetCaffeineEnabledWithDuration(true, mins);
        }
    };
    cbs.onDisableCaffeine = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->SetCaffeineEnabledWithDuration(false, 0);
        }
    };
    cbs.onExtractColorToSlot1 = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            // メニュー先頭の「色を抽出」は常にパレット 1 (index 0) へ上書き
            self->RequestStartEyedropper(0, false, 0);
        }
    };
    cbs.onCopyPaletteColor = [weakSelf = weak_from_this()](int slotIdx) {
        if (auto self = weakSelf.lock()) {
            self->CopyPaletteColor(slotIdx);
        }
    };
    cbs.onStartWindowPin = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->RequestStartWindowPin();
        }
    };
    cbs.onUnpinWindow = [weakSelf = weak_from_this()](uint64_t hwndVal) {
        if (auto self = weakSelf.lock()) {
            self->RequestUnpinWindow(hwndVal);
        }
    };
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
    cbs.onOpenQuickAction = [iniPath = m_iniPath]() {
        HANDLE hOpenQuick = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kOpenQuickActionEventName);
        if (hOpenQuick) {
            SetEvent(hOpenQuick);
            CloseHandle(hOpenQuick);
        } else {
            ShellExecuteW(nullptr, L"open", iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    };
    cbs.onStopTimer = [weakSelf = weak_from_this()]() {
        if (auto self = weakSelf.lock()) {
            self->CancelPomodoroTimer(true);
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
    cbs.onSearchClockElement = []() {
        SendStartElementSearchToLoader();
    };
    cbs.onCopySnippet = [weakSelf = weak_from_this()](int slotIdx) {
        if (auto self = weakSelf.lock()) {
            UClockConfig cfg;
            {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                cfg = self->m_config;
            }
            self->PerformCopySnippet(cfg, slotIdx, true);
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

    // Windows 11 純正の XAML MenuFlyout を構築して表示（万一失敗時は Win32 メニューへフォールバック）
    try {
        xaml::DependencyObject placementTarget = binding->eventTarget.get();
        if (!placementTarget) {
            placementTarget = binding->primaryTextBlock.get();
        }
        if (!placementTarget) {
            ContextMenuHandler::Show(cursorPt, cbs);
            return;
        }

        // 既存メニューが開いていれば閉じる
        if (binding->menuShiftWatchTimer) {
            binding->menuShiftWatchTimer.Stop();
            binding->menuShiftWatchTimer = nullptr;
        }
        if (binding->activeMenuFlyout) {
            binding->activeMenuFlyout.Hide();
            binding->activeMenuFlyout = nullptr;
        }

        controls::MenuFlyout flyout;
        flyout.ShouldConstrainToRootBounds(false);

        auto items = flyout.Items();

        // 1. 時計書式の設定...
        controls::MenuFlyoutItem settingsItem;
        settingsItem.Text(L"時計書式の設定...");
        settingsItem.Icon(MakeFluentMenuIcon(L"\uE823")); // Clock
        settingsItem.Click([cb = cbs.onOpenSettings](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(settingsItem);

        // 2. クイックアクションの設定...
        controls::MenuFlyoutItem quickActionItem;
        quickActionItem.Text(L"クイックアクションの設定...");
        quickActionItem.Icon(MakeFluentMenuIcon(L"\uE713")); // Settings (歯車)
        quickActionItem.Click([cb = cbs.onOpenQuickAction](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(quickActionItem);

        // 3. Shift キー押下中のみ表示する上級者向け項目
        const bool initialShift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        const auto initialAdvVis = initialShift ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;

        controls::MenuFlyoutSeparator advSep;
        advSep.Visibility(initialAdvVis);
        items.Append(advSep);

        controls::MenuFlyoutItem openConfigItem;
        openConfigItem.Text(L"設定ファイルを開く (uclock.ini)");
        openConfigItem.Icon(MakeFluentMenuIcon(L"\uE8E5")); // OpenFile
        openConfigItem.Visibility(initialAdvVis);
        openConfigItem.Click([cb = cbs.onOpenConfig](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(openConfigItem);

        controls::MenuFlyoutItem reloadConfigItem;
        reloadConfigItem.Text(L"設定を再読み込み");
        reloadConfigItem.Icon(MakeFluentMenuIcon(L"\uE72C")); // Refresh
        reloadConfigItem.Visibility(initialAdvVis);
        reloadConfigItem.Click([cb = cbs.onReloadConfig](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(reloadConfigItem);

        controls::MenuFlyoutItem searchElementItem;
        searchElementItem.Text(L"時計エリアの要素名を調べる");
        searchElementItem.Icon(MakeFluentMenuIcon(L"\uE721")); // Search
        searchElementItem.Visibility(initialAdvVis);
        searchElementItem.Click([cb = cbs.onSearchClockElement](const auto&, const auto&) {
            if (cb) cb();
        });
        items.Append(searchElementItem);

        const bool hasAnyActionItem =
            cbs.showSnippet ||
            cbs.showTimer ||
            cbs.isTimerActive ||
            cbs.showShortcut ||
            cbs.showCaffeine ||
            cbs.showEyedropper ||
            cbs.showWindowPin ||
            !cbs.pinnedWindows.empty();

        if (hasAnyActionItem) {
            items.Append(controls::MenuFlyoutSeparator());
        }

        // 4. 定型テキスト（サブメニューでパターン 1〜5 を選択コピー）
        if (cbs.showSnippet) {
            controls::MenuFlyoutSubItem snippetSub;
            snippetSub.Text(L"定型テキスト");
            snippetSub.Icon(MakeFluentMenuIcon(L"\uE8C8")); // Copy
            for (size_t i = 0; i < cbs.snippetItems.size(); ++i) {
                const auto& entry = cbs.snippetItems[i];
                controls::MenuFlyoutItem sItem;
                sItem.Text(entry.label);
                sItem.Icon(MakeFluentMenuIcon(entry.iconGlyph.c_str()));
                const int targetIdx = static_cast<int>(i);
                sItem.Click([cb = cbs.onCopySnippet, targetIdx](const auto&, const auto&) {
                    if (cb) cb(targetIdx);
                });
                snippetSub.Items().Append(sItem);
            }
            items.Append(snippetSub);
        }

        // 5. タイマー（ネイティブサブメニュー：稼働中は先頭に停止項目＋区切り線を表示）
        if (cbs.showTimer || cbs.isTimerActive) {
            controls::MenuFlyoutSubItem timerSubItem;
            timerSubItem.Text(cbs.isTimerActive ? L"タイマー（稼働中）" : L"タイマー");
            timerSubItem.Icon(MakeFluentMenuIcon(L"\uE916")); // Stopwatch

            if (cbs.isTimerActive) {
                controls::MenuFlyoutItem stopItem;
                stopItem.Text(cbs.timerStopLabel.empty() ? L"タイマーを停止" : cbs.timerStopLabel);
                stopItem.Icon(MakeFluentMenuIcon(L"\uE71A")); // Stop
                stopItem.Click([cb = cbs.onStopTimer](const auto&, const auto&) {
                    if (cb) cb();
                });
                timerSubItem.Items().Append(stopItem);
                timerSubItem.Items().Append(controls::MenuFlyoutSeparator());
            }

            constexpr int kPresets[] = { 1, 3, 5, 10, 15, 25 };
            bool defaultInPresets = false;
            for (int mins : kPresets) {
                if (mins == cbs.defaultTimerMinutes) {
                    defaultInPresets = true;
                    break;
                }
            }
            if (!defaultInPresets && cbs.defaultTimerMinutes >= 1 && cbs.defaultTimerMinutes <= 180) {
                controls::MenuFlyoutItem defItem;
                defItem.Text(L"既定 (" + std::to_wstring(cbs.defaultTimerMinutes) + L"分)");
                const int targetMins = cbs.defaultTimerMinutes;
                defItem.Click([cb = cbs.onStartTimer, targetMins](const auto&, const auto&) {
                    if (cb) cb(targetMins);
                });
                timerSubItem.Items().Append(defItem);
                timerSubItem.Items().Append(controls::MenuFlyoutSeparator());
            }
            for (int mins : kPresets) {
                controls::MenuFlyoutItem presetItem;
                presetItem.Text(std::to_wstring(mins) + L"分");
                presetItem.Click([cb = cbs.onStartTimer, mins](const auto&, const auto&) {
                    if (cb) cb(mins);
                });
                timerSubItem.Items().Append(presetItem);
            }
            items.Append(timerSubItem);
        }

        // 6.3 ショートカット（チェック ON 時のみ表示）
        if (cbs.showShortcut) {
            controls::MenuFlyoutItem scItem;
            scItem.Text(cbs.shortcutLabel.empty() ? L"ショートカット" : cbs.shortcutLabel);
            scItem.Icon(MakeFluentMenuIcon(L"\uE945")); // Quick/Shortcut
            scItem.Click([cb = cbs.onExecuteShortcut](const auto&, const auto&) {
                if (cb) cb();
            });
            items.Append(scItem);
        }

        // 6.5 カフェイン（サブメニュー：有効中は解除＋時間指定プリセット）
        if (cbs.showCaffeine) {
            controls::MenuFlyoutSubItem cafSub;
            cafSub.Text(cbs.isCaffeineEnabled ? L"カフェイン（有効中）" : L"カフェイン");
            cafSub.Icon(MakeFluentMenuIcon(L"\uEC32")); // Cafe (コーヒーカップ)

            if (cbs.isCaffeineEnabled) {
                controls::MenuFlyoutItem disItem;
                disItem.Text(cbs.caffeineDisableLabel.empty() ? L"カフェインを解除" : cbs.caffeineDisableLabel);
                disItem.Icon(MakeFluentMenuIcon(L"\uE71A")); // Stop
                disItem.Click([cb = cbs.onDisableCaffeine](const auto&, const auto&) {
                    if (cb) cb();
                });
                cafSub.Items().Append(disItem);
                cafSub.Items().Append(controls::MenuFlyoutSeparator());
            }

            struct CafOpt { int minutes; const wchar_t* label; };
            constexpr CafOpt kCafOpts[] = {
                { 0,   L"無制限 (∞)" },
                { 30,  L"30分" },
                { 60,  L"1時間" },
                { 120, L"2時間" },
                { 180, L"3時間" },
                { 240, L"4時間" },
                { 300, L"5時間" },
            };
            for (const auto& opt : kCafOpts) {
                controls::MenuFlyoutItem durItem;
                durItem.Text(opt.label);
                const int mins = opt.minutes;
                durItem.Click([cb = cbs.onEnableCaffeineWithMinutes, mins](const auto&, const auto&) {
                    if (cb) cb(mins);
                });
                cafSub.Items().Append(durItem);
            }
            items.Append(cafSub);
        }

        // 6.6 スポイト（サブメニュー：先頭に「色を抽出」→パレット1上書き、下にパレット 1〜5 コピー）
        if (cbs.showEyedropper) {
            controls::MenuFlyoutSubItem eyeSub;
            eyeSub.Text(L"スポイト");
            eyeSub.Icon(MakeFluentMenuIcon(L"\uEF3C")); // Eyedropper

            controls::MenuFlyoutItem extractItem;
            extractItem.Text(L"色を抽出");
            extractItem.Icon(MakeFluentMenuIcon(L"\uEF3C"));
            extractItem.Click([cb = cbs.onExtractColorToSlot1](const auto&, const auto&) {
                if (cb) cb();
            });
            eyeSub.Items().Append(extractItem);
            eyeSub.Items().Append(controls::MenuFlyoutSeparator());

            for (size_t i = 0; i < cbs.paletteItems.size(); ++i) {
                const auto& p = cbs.paletteItems[i];
                controls::MenuFlyoutItem palItem;
                if (p.hasColor && !p.hexText.empty()) {
                    palItem.Text(L"パレット " + std::to_wstring(i + 1) + L": " + p.hexText);
                    palItem.Icon(MakeColoredDotMenuIcon(p.rgb24));
                    const int targetSlot = static_cast<int>(i);
                    palItem.Click([cb = cbs.onCopyPaletteColor, targetSlot](const auto&, const auto&) {
                        if (cb) cb(targetSlot);
                    });
                } else {
                    palItem.Text(L"パレット " + std::to_wstring(i + 1) + L": 未登録");
                    palItem.Icon(MakeFluentMenuIcon(L"\uEA3A")); // StatusCircleRing
                    palItem.IsEnabled(false);
                }
                eyeSub.Items().Append(palItem);
            }
            items.Append(eyeSub);
        }

        // 6.7 ピン留め（0件なら単体クリックで即起動、1件以上なら単一/複数設定に合わせてサブメニュー化）
        if (cbs.showWindowPin || !cbs.pinnedWindows.empty()) {
            if (cbs.pinnedWindows.empty()) {
                controls::MenuFlyoutItem pinItem;
                pinItem.Text(L"ピン留め");
                pinItem.Icon(MakeFluentMenuIcon(L"\uE718")); // Pin
                pinItem.Click([cb = cbs.onStartWindowPin](const auto&, const auto&) {
                    if (cb) cb();
                });
                items.Append(pinItem);
            } else if (!cbs.allowMultipleWindowPin && cbs.pinnedWindows.size() == 1) {
                // 単一ピン留めモードで 1 件固定中：解除を先頭、差し替えを下に配置
                const auto& pw = cbs.pinnedWindows.front();
                controls::MenuFlyoutSubItem pinSub;
                pinSub.Text(L"ピン留め（有効中）");
                pinSub.Icon(MakeFluentMenuIcon(L"\uE718")); // Pin

                controls::MenuFlyoutItem unpinItem;
                unpinItem.Text(pw.title + L" のピン留めを解除");
                unpinItem.Icon(MakeFluentMenuIcon(L"\uE77A")); // Unpin
                const uint64_t targetHwnd = pw.hwndValue;
                unpinItem.Click([cb = cbs.onUnpinWindow, targetHwnd](const auto&, const auto&) {
                    if (cb) cb(targetHwnd);
                });
                pinSub.Items().Append(unpinItem);
                pinSub.Items().Append(controls::MenuFlyoutSeparator());

                controls::MenuFlyoutItem changeItem;
                changeItem.Text(L"別のウィンドウをピン留め");
                changeItem.Icon(MakeFluentMenuIcon(L"\uE718")); // Pin
                changeItem.Click([cb = cbs.onStartWindowPin](const auto&, const auto&) {
                    if (cb) cb();
                });
                pinSub.Items().Append(changeItem);

                items.Append(pinSub);
            } else {
                // 複数ピン留めモード（最大 3 件）または 2 件以上固定中
                controls::MenuFlyoutSubItem pinSub;
                const std::wstring subTitle = cbs.allowMultipleWindowPin
                    ? (L"ピン留め（" + std::to_wstring(cbs.pinnedWindows.size()) + L" / 3 件）")
                    : (L"ピン留め（" + std::to_wstring(cbs.pinnedWindows.size()) + L" 件）");
                pinSub.Text(subTitle);
                pinSub.Icon(MakeFluentMenuIcon(L"\uE718")); // Pin

                const bool atMultiLimit = (cbs.allowMultipleWindowPin && cbs.pinnedWindows.size() >= 3);
                controls::MenuFlyoutItem startItem;
                startItem.Text(atMultiLimit ? L"ピン留め上限（3 / 3 件）" : L"ピン留めを開始");
                startItem.Icon(MakeFluentMenuIcon(L"\uE718"));
                if (atMultiLimit) {
                    startItem.IsEnabled(false);
                } else {
                    startItem.Click([cb = cbs.onStartWindowPin](const auto&, const auto&) {
                        if (cb) cb();
                    });
                }
                pinSub.Items().Append(startItem);
                pinSub.Items().Append(controls::MenuFlyoutSeparator());

                for (const auto& pw : cbs.pinnedWindows) {
                    controls::MenuFlyoutItem unpinItem;
                    unpinItem.Text(pw.title + L" のピン留めを解除");
                    unpinItem.Icon(MakeFluentMenuIcon(L"\uE77A")); // Unpin
                    const uint64_t targetHwnd = pw.hwndValue;
                    unpinItem.Click([cb = cbs.onUnpinWindow, targetHwnd](const auto&, const auto&) {
                        if (cb) cb(targetHwnd);
                    });
                    pinSub.Items().Append(unpinItem);
                }

                if (cbs.pinnedWindows.size() >= 2) {
                    pinSub.Items().Append(controls::MenuFlyoutSeparator());
                    controls::MenuFlyoutItem unpinAllItem;
                    unpinAllItem.Text(L"ピン留めをすべて解除");
                    unpinAllItem.Icon(MakeFluentMenuIcon(L"\uE77A")); // Unpin
                    unpinAllItem.Click([cb = cbs.onUnpinWindow](const auto&, const auto&) {
                        if (cb) cb(0);
                    });
                    pinSub.Items().Append(unpinAllItem);
                }

                items.Append(pinSub);
            }
        }

        items.Append(controls::MenuFlyoutSeparator());

        // 7. スタートアップ登録（純正チェックマーク付き ToggleMenuFlyoutItem）
        controls::ToggleMenuFlyoutItem startupItem;
        startupItem.Text(L"Windows 起動時に自動起動");
        startupItem.IsChecked(cbs.isStartupEnabled);
        startupItem.Click([cb = cbs.onToggleStartup, startupItem](const auto&, const auto&) {
            if (cb) cb(startupItem.IsChecked());
        });
        items.Append(startupItem);

        // 8. 終了（Shift 押下時はエクスプローラー再起動付き終了へリアルタイム切替）
        controls::MenuFlyoutItem exitItem;
        auto applyShiftMode = [advSep, openConfigItem, reloadConfigItem, searchElementItem, exitItem](bool shiftDown) {
            const auto vis = shiftDown ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            advSep.Visibility(vis);
            openConfigItem.Visibility(vis);
            reloadConfigItem.Visibility(vis);
            searchElementItem.Visibility(vis);
            if (shiftDown) {
                exitItem.Text(L"UClock 終了＋エクスプローラー再起動");
                exitItem.Icon(MakeFluentMenuIcon(L"\uE777")); // UpdateRestore / Restart
            } else {
                exitItem.Text(L"UClock を終了（標準時計に戻す）");
                exitItem.Icon(MakeFluentMenuIcon(L"\uE7E8")); // PowerButton
            }
        };
        applyShiftMode(initialShift);

        auto shiftState = std::make_shared<bool>(initialShift);
        exitItem.Click([onExit = cbs.onExit, onRestart = cbs.onExitAndRestartExplorer, shiftState](const auto&, const auto&) {
            const bool shiftNow = *shiftState || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
            if (shiftNow) {
                if (onRestart) onRestart();
            } else {
                if (onExit) onExit();
            }
        });
        items.Append(exitItem);

        // メニュー表示中に Shift キーの押下・離上を監視してその場で項目を出し入れする
        xaml::DispatcherTimer shiftTimer;
        shiftTimer.Interval(std::chrono::milliseconds(60));
        shiftTimer.Tick([shiftState, applyShiftMode](const auto&, const auto&) {
            const bool shiftNow = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (shiftNow != *shiftState) {
                *shiftState = shiftNow;
                try {
                    applyShiftMode(shiftNow);
                } catch (...) {
                }
            }
        });

        std::weak_ptr<ClockBinding> weakBinding = binding;
        flyout.Closed([weakBinding](const auto&, const auto&) {
            if (auto b = weakBinding.lock()) {
                if (b->menuShiftWatchTimer) {
                    b->menuShiftWatchTimer.Stop();
                    b->menuShiftWatchTimer = nullptr;
                }
                b->activeMenuFlyout = nullptr;
            }
        });

        binding->activeMenuFlyout = flyout;
        binding->menuShiftWatchTimer = shiftTimer;
        shiftTimer.Start();

        primitives::FlyoutShowOptions options;
        options.Placement(primitives::FlyoutPlacementMode::Auto);
        if (hasLocalPos) {
            options.Position(localPos);
        }
        flyout.ShowAt(placementTarget, options);
        return;
    } catch (const winrt::hresult_error& ex) {
        Logger::Warn(L"XAML MenuFlyout 表示に失敗したため Win32 メニューへフォールバックします: " +
            std::wstring(ex.message().c_str()));
    } catch (...) {
        Logger::Warn(L"XAML MenuFlyout 表示中に例外が発生したため Win32 メニューへフォールバックします。");
    }

    if (binding->menuShiftWatchTimer) {
        binding->menuShiftWatchTimer.Stop();
        binding->menuShiftWatchTimer = nullptr;
    }
    binding->activeMenuFlyout = nullptr;
    ContextMenuHandler::Show(cursorPt, cbs);
}

} // namespace uclock::core
