#include "core/ClockVisualControllerHelpers.h"
#include "common/ClockFormatter.h"

#include <chrono>
#include <unordered_set>

namespace uclock::core {

using namespace detail;

ClockVisualController::ClockVisualController(
    HMODULE dllModule,
    const std::wstring& appBaseDir,
    const UClockConfig& initialConfig)
    : m_dllModule(dllModule)
    , m_baseDir(appBaseDir.empty() ? ConfigManager::GetModuleDirectory(dllModule) : appBaseDir)
    , m_iniPath(m_baseDir + L"\\uclock.ini")
    , m_config(initialConfig) {}

ClockVisualController::~ClockVisualController() {
    ShutdownAndRestore();
}

void ClockVisualController::ApplyStyleAndText(
    ClockBinding& binding,
    const UClockConfig& cfg,
    bool animateSlotWidth) {
    auto tb = binding.primaryTextBlock.get();
    if (!tb) return;

    // 書式・フォント・余白設定の変更前スロット実幅を記憶（滑らかな伸縮アニメーションの開始幅）
    double prevSlotW = 0.0;
    if (animateSlotWidth) {
        if (auto slotFe = binding.slotWidthContainer.get()) {
            prevSlotW = binding.slotWidthAnim.GetEffectiveWidth(slotFe);
        }
    }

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
    if (auto badge = binding.timerBadgeBlock.get()) {
        const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
        badge.FontSize(badgeSize);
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

    if (auto badge = binding.timerBadgeBlock.get()) {
        const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
        badge.FontSize(badgeSize);
        if (auto fg = tb.Foreground()) {
            badge.Foreground(fg);
        }
    }

    // 書式やフォント変更時は通常時計の基準幅と幅アニメ状態をリセットして次の確定フレームで再計測する
    binding.normalClockWidth = 0.0;
    binding.fixedSlotWidth = 0.0;
    binding.wasSteadyNormalClock = false;
    binding.lastVisualMode = ClockBinding::SlotVisualMode::Normal;
    if (auto slotFe = binding.slotWidthContainer.get()) {
        binding.slotWidthAnim.Reset(slotFe, binding.origSlotMinWidth, true);
        slotFe.InvalidateMeasure();
        slotFe.InvalidateArrange();
    }
    if (tb.MinWidth() != binding.origMinWidth) {
        if (binding.origMinWidth <= 0.0) {
            tb.ClearValue(xaml::FrameworkElement::MinWidthProperty());
        } else {
            tb.MinWidth(binding.origMinWidth);
        }
    }

    UpdateClockTextOnly(binding, cfg);

    // 設定変更（適用／再読み込み）でスロット幅が変わる場合は、共通モジュールで旧幅から新幅へ滑らかに伸縮する
    if (animateSlotWidth && prevSlotW > 20.0) {
        if (auto slotFe = binding.slotWidthContainer.get()) {
            const double minTargetW = cfg.reserveBadgeSpace ? binding.fixedSlotWidth : 0.0;
            if (binding.slotWidthAnim.BeginMeasureAndTransition(
                    slotFe,
                    binding.origSlotMinWidth,
                    prevSlotW,
                    minTargetW,
                    false,
                    std::chrono::steady_clock::now())) {
                if (binding.timer && binding.currentTickIntervalMs != 16) {
                    binding.currentTickIntervalMs = 16;
                    binding.timer.Interval(std::chrono::milliseconds(16));
                }
            }
        }
    }
}

void ClockVisualController::UpdateClockTextOnly(ClockBinding& binding, const UClockConfig& cfg) {
    try {
    auto tb = binding.primaryTextBlock.get();
    if (!tb) return;

    const auto now = std::chrono::steady_clock::now();
    bool fireFinishedNotification = false;
    bool fireCaffeineAutoOff = false;
    int finishedMinutesForToast = 0;

    std::wstring displayText;
    std::wstring hintText;
    bool showLeftBadge = false;
    bool showCaffeineDot = false;
    bool showPinDot = false;
    bool showPickedColorDot = false;
    uint32_t pickedDotRgb = 0;
    bool showSnippetOverlay = false;
    bool showPaletteOverlay = false;
    bool showChargeOverlay = false;
    bool suppressNativeTip = false;
    bool isTemporaryMode = false;
    bool useLargeSingleLineFont = false;
    int desiredTickMs = std::clamp(cfg.updateIntervalMs, 100, 1000);
    double targetOpacity = binding.origOpacity;

    // スニペット・パレット・チャージオーバーレイ用のスナップショット値
    int snippetIdx = 0;
    int snippetCount = 1;
    std::wstring snippetIconText = L"\uE823";
    bool snippetFlashing = false;
    int paletteIdx = 0;
    double chargeRatio = 0.0;
    bool chargeBursting = false;
    double chargeBurstProgress = 0.0;
    ChargeKind overlayChargeKind = ChargeKind::Shortcut;
    bool burstCaffeineOn = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // 0. カフェイン最大時間の満了チェック（自動解除）
        if (m_qa.caffeineEnabled && m_qa.caffeineHasDeadline && now >= m_qa.caffeineEndTime) {
            m_qa.caffeineEnabled = false;
            m_qa.caffeineHasDeadline = false;
            fireCaffeineAutoOff = true;
        }

        // 0.5 チャージバースト演出の時間満了をモードに関わらず必ずチェックし、永続ロックを防止
        if (m_qa.chargeBurstActive) {
            constexpr double kBurstDurationMs = 320.0;
            const double elapsedMs = static_cast<double>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - m_qa.chargeBurstStartTime).count());
            if (elapsedMs >= kBurstDurationMs) {
                m_qa.chargeBurstActive = false;
                if (m_qa.dialMode == DialMode::ChargeAction) {
                    m_qa.dialMode = DialMode::Origin;
                    m_qa.chargeDelta = 0;
                }
            }
        }

        // 1. カウントダウン満了チェック
        if (m_qa.timerRunning && now >= m_qa.timerEndTime) {
            m_qa.timerRunning = false;
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.timerFinishedBlink = true;
            m_qa.blinkStartTime = now;
            m_qa.feedbackText.clear();
            m_qa.feedbackHasColorDot = false;
            if (cfg.enableTimerNotification) {
                fireFinishedNotification = true;
                finishedMinutesForToast = m_qa.timerTotalMinutes;
            }
        }

        // 2. 終了フェード点滅（CSS の ease-in-out のように 5 回ゆっくり滑らかに呼吸点滅）
        if (m_qa.timerFinishedBlink) {
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                now - m_qa.blinkStartTime).count();
            constexpr double kCycleMs = 1200.0;
            constexpr int kBlinkCount = 5;
            constexpr double kPi = 3.14159265358979323846;

            if (elapsedMs >= static_cast<long long>(kCycleMs * kBlinkCount)) {
                m_qa.timerFinishedBlink = false;
            } else {
                const double phase = std::fmod(static_cast<double>(elapsedMs), kCycleMs) / kCycleMs;
                const double wave = 0.5 + 0.5 * std::cos(phase * 2.0 * kPi);
                targetOpacity = 0.12 + 0.88 * wave;
                displayText = L"タイマー終了";
                isTemporaryMode = true;
                desiredTickMs = std::min(desiredTickMs, 33);
            }
        }

        // 3. フィードバック一時表示（コピー完了・停止完了・スポイト取得色）
        if (displayText.empty() && !m_qa.feedbackText.empty()) {
            if (now < m_qa.feedbackUntil) {
                displayText = m_qa.feedbackText;
                isTemporaryMode = true;
                desiredTickMs = std::min(desiredTickMs, 250);
                if (m_qa.feedbackHasColorDot) {
                    showPickedColorDot = true;
                    pickedDotRgb = m_qa.feedbackColorRgb;
                }
            } else {
                m_qa.feedbackText.clear();
                m_qa.feedbackHasColorDot = false;
            }
        }

        // 4. スクロールダイヤル表示（タイマー / 定型テキスト / 共通チャージ / 画面スポイト）
        if (displayText.empty()) {
            if (m_qa.dialMode == DialMode::SelectTimer) {
                displayText = std::to_wstring(m_qa.dialMinutes) + L"分";
                hintText = L"クリックでタイマー開始";
                showLeftBadge = true;
                isTemporaryMode = true;
                useLargeSingleLineFont = true;
                desiredTickMs = std::min(desiredTickMs, 250);
            } else if (m_qa.dialMode == DialMode::InspectRemaining && m_qa.timerRunning) {
                const auto remainSec = static_cast<int>(
                    std::chrono::duration_cast<std::chrono::seconds>(m_qa.timerEndTime - now).count());
                displayText = FormatRemainingMmSs(remainSec + 1);
                hintText = L"ダブルクリックでタイマーを停止";
                showLeftBadge = true;
                isTemporaryMode = true;
                useLargeSingleLineFont = true;
                desiredTickMs = std::min(desiredTickMs, 250);
            } else if (m_qa.dialMode == DialMode::SelectSnippet) {
                showSnippetOverlay = true;
                isTemporaryMode = true;
                desiredTickMs = std::min(desiredTickMs, 250);

                snippetCount = std::clamp(
                    static_cast<int>(cfg.snippetSlots.size()),
                    kMinSnippetSlots,
                    kMaxSnippetSlots);
                if (m_qa.snippetIndex >= snippetCount) {
                    m_qa.snippetIndex = snippetCount - 1;
                }
                if (m_qa.snippetIndex < 0) {
                    m_qa.snippetIndex = 0;
                }
                snippetIdx = m_qa.snippetIndex;

                std::wstring rawSlotText;
                if (!cfg.snippetSlots.empty()) {
                    const auto& slot = cfg.snippetSlots[static_cast<size_t>(snippetIdx)];
                    snippetIconText = slot.icon.empty() ? L"\uE8C8" : slot.icon;
                    rawSlotText = slot.text;
                }

                if (now < m_qa.snippetFlashUntil) {
                    snippetFlashing = true;
                    desiredTickMs = std::min(desiredTickMs, 33);
                }
                if (now < m_qa.snippetCopiedHintUntil) {
                    hintText = L"コピー完了";
                } else {
                    const std::wstring effective = rawSlotText.empty() ? cfg.pattern : rawSlotText;
                    hintText = ClockFormatter::FormatSnippetNow(effective, cfg.locale);
                    if (hintText.empty()) {
                        hintText = L"（空のパターン）";
                    }
                }
            } else if (m_qa.dialMode == DialMode::ChargeAction) {
                // チャージ操作中はアイコン自体で表現するためフローティングツールチップは出さない
                showChargeOverlay = true;
                isTemporaryMode = true;
                overlayChargeKind = m_qa.chargeBurstActive ? m_qa.burstChargeKind : m_qa.activeChargeKind;
                burstCaffeineOn = m_qa.burstCaffeineTurnedOn;

                const int threshold = std::clamp(cfg.chargeThreshold, 60, 2400);
                chargeRatio = std::clamp(
                    static_cast<double>(m_qa.chargeDelta) / static_cast<double>(threshold),
                    0.0,
                    1.0);

                if (m_qa.chargeBurstActive) {
                    constexpr double kBurstDurationMs = 320.0;
                    const double elapsedMs = static_cast<double>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - m_qa.chargeBurstStartTime).count());
                    if (elapsedMs < kBurstDurationMs) {
                        chargeBursting = true;
                        chargeBurstProgress = std::clamp(elapsedMs / kBurstDurationMs, 0.0, 1.0);
                        desiredTickMs = std::min(desiredTickMs, 16); // 約 60fps で滑らかバースト演出
                    } else {
                        // 場外バースト完了 -> 通常時計へ戻す（誤爆防止ロックは PointerExited まで継続）
                        m_qa.chargeBurstActive = false;
                        showChargeOverlay = false;
                        isTemporaryMode = false;
                        m_qa.dialMode = DialMode::Origin;
                        m_qa.chargeDelta = 0;
                        showLeftBadge = m_qa.timerRunning;
                        showCaffeineDot = m_qa.caffeineEnabled;
                        showPinDot = (m_qa.pinnedWindowCount > 0);
                    }
                } else if (m_qa.chargeLockedUntilExit) {
                    showChargeOverlay = false;
                    isTemporaryMode = false;
                    m_qa.dialMode = DialMode::Origin;
                    m_qa.chargeDelta = 0;
                    showLeftBadge = m_qa.timerRunning;
                    showCaffeineDot = m_qa.caffeineEnabled;
                    showPinDot = (m_qa.pinnedWindowCount > 0);
                } else {
                    desiredTickMs = std::min(desiredTickMs, 16); // チャージ中も 60fps で滑らか補間
                }
            } else if (m_qa.dialMode == DialMode::SelectEyedropper) {
                showPaletteOverlay = true;
                isTemporaryMode = true;
                paletteIdx = std::clamp(m_qa.paletteIndex, 0, kColorPaletteSlots - 1);
                // スポイトオーバーレイ稼働中はローダー側のカーソル追従ライブプレビューを使用するため二重表示を防ぐ
                hintText.clear();
            } else {
                // 通常時計表示（タイマー稼働中は⏱、カフェインはオレンジドット、ピン留めは赤ドットを左スペースへ配置）
                showLeftBadge = m_qa.timerRunning;
                showCaffeineDot = m_qa.caffeineEnabled;
                showPinDot = (m_qa.pinnedWindowCount > 0);
                if (m_qa.timerRunning) {
                    desiredTickMs = std::min(desiredTickMs, 250);
                }

                // カフェイン有効中またはピン留め中に通常時計へホバーした場合はステータス付きヒントを表示
                if ((m_qa.caffeineEnabled || m_qa.pinnedWindowCount > 0) &&
                    m_qa.pointerOverClock &&
                    m_qa.hoverStartTime.time_since_epoch().count() > 0) {
                    desiredTickMs = std::min(desiredTickMs, 250);
                    const auto hoverMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                        now - m_qa.hoverStartTime).count();
                    if (hoverMs >= 380) {
                        suppressNativeTip = true;
                        std::wstring tip = ClockFormatter::FormatNow(L"yyyy年m月d日 (ddd)", cfg.locale);
                        if (m_qa.caffeineEnabled) {
                            std::wstring status = L"スリープ抑止中（カフェイン有効";
                            if (m_qa.caffeineHasDeadline) {
                                const int remainSec = static_cast<int>(
                                    std::chrono::duration_cast<std::chrono::seconds>(m_qa.caffeineEndTime - now).count());
                                status += L"・残り " + FormatCaffeineRemaining(remainSec);
                            }
                            status += L"）";
                            tip += L"\n" + status;
                        }
                        if (m_qa.pinnedWindowCount > 0) {
                            if (m_qa.pinnedWindows.size() == 1 && !m_qa.pinnedWindows[0].title.empty()) {
                                tip += L"\n最前面ピン留め中（" + m_qa.pinnedWindows[0].title + L"）";
                            } else {
                                tip += L"\n最前面ピン留め中（" + std::to_wstring(m_qa.pinnedWindowCount) + L" 件）";
                            }
                        }
                        hintText = std::move(tip);
                    }
                }
            }
        }
    }

    if (fireCaffeineAutoOff) {
        SendCaffeineStateToLoader(false);
        Logger::Info(L"カフェイン最大時間到達により自動解除しました。");
    }
    if (fireFinishedNotification) {
        NotifyLoaderWithSharedState(finishedMinutesForToast, 0, ipc::LoaderCommandKind::TimerFinished);
    }

    // ダイヤル操作中・一時表示中・カフェインホバー中は Windows 標準の日付ツールチップを即座に抑止・クローズ
    SetNativeToolTipsSuppressed(binding, isTemporaryMode || suppressNativeTip);

    // ローダー側の Win32 モダンヒントウィンドウを更新
    SyncHintTooltip(hintText);

    if (displayText.empty()) {
        displayText = ClockFormatter::FormatNow(cfg.pattern, cfg.locale);
    }

    // 1行タイマー表示中はフォントをひと回り大きく、2行通常表示へ戻ったら設定値へ復元
    if (binding.largeTimerFontActive != useLargeSingleLineFont) {
        binding.largeTimerFontActive = useLargeSingleLineFont;
        const double baseSize = (cfg.fontSize > 0.0) ? cfg.fontSize : binding.origFontSize;
        if (useLargeSingleLineFont) {
            tb.FontSize(baseSize + 2.5);
            tb.LineStackingStrategy(xaml::LineStackingStrategy::MaxHeight);
            tb.LineHeight(0.0);
        } else {
            tb.FontSize(baseSize);
            if (cfg.lineHeight > 0.0) {
                tb.LineStackingStrategy(xaml::LineStackingStrategy::BlockLineHeight);
                tb.LineHeight(cfg.lineHeight);
            } else {
                tb.LineStackingStrategy(binding.origLineStacking);
                tb.LineHeight(binding.origLineHeight);
            }
        }
    }

    // オーバーレイ表示（スニペット2段 / 絵の具パレット2段 / チャージ拡大）とメインテキストの可視状態を切り替え
    const bool showTwoRowOverlay = (showSnippetOverlay || showPaletteOverlay);
    const bool useOverlay = (showTwoRowOverlay || showChargeOverlay);
    const auto primaryVis = useOverlay ? xaml::Visibility::Collapsed : xaml::Visibility::Visible;
    if (tb.Visibility() != primaryVis) {
        tb.Visibility(primaryVis);
    }

    // タスクバー基準高さは通常時計表示中のみ 5 秒間隔でキャッシュ更新し、毎 Tick の Win32 呼び出しを削減する
    if (!useOverlay && !isTemporaryMode) {
        const auto sinceHeightCheck = std::chrono::duration_cast<std::chrono::seconds>(
            now - binding.lastTaskbarHeightCheck).count();
        if (binding.lastTaskbarHeightCheck.time_since_epoch().count() == 0 || sinceHeightCheck >= 5) {
            binding.normalTaskbarHeight = MeasureTaskbarHeightDips();
            binding.lastTaskbarHeightCheck = now;
        }
    }
    const double slotAvailHeight = std::clamp(binding.normalTaskbarHeight, 24.0, 72.0);

    // 1. 2 段パネル（定型テキスト または カラーパレット 5 色）
    if (auto snippetGrid = binding.snippetPanel.get()) {
        const auto sVis = showTwoRowOverlay ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (snippetGrid.Visibility() != sVis) {
            snippetGrid.Visibility(sVis);
        }
        if (showTwoRowOverlay) {
            const double panelH = std::clamp(slotAvailHeight * 0.94, 26.0, 44.0);
            snippetGrid.Height(panelH);
            media::SolidColorBrush accentBrush(GetEffectiveAccentColor(cfg));
            media::SolidColorBrush whiteBrush(winrt::Windows::UI::Colors::White());
            media::SolidColorBrush transparentBrush(winrt::Windows::UI::Colors::Transparent());

            if (showPaletteOverlay) {
                // 絵の具パレットモード: 登録色があれば上段に大きな色玉、未登録ならスポイトアイコン \uEF3C
                uint32_t selRgb = 0;
                const bool hasSelColor = TryParseHexColorRgb(
                    cfg.colorPalette[static_cast<size_t>(paletteIdx)], selRgb);

                if (auto orb = binding.paletteColorOrb.get()) {
                    orb.Visibility(hasSelColor ? xaml::Visibility::Visible : xaml::Visibility::Collapsed);
                    if (hasSelColor) {
                        const double orbSz = std::clamp(panelH * 0.44, 11.0, 17.0);
                        orb.Width(orbSz);
                        orb.Height(orbSz);
                        orb.Fill(media::SolidColorBrush(Rgb24ToWinRtColor(selRgb)));
                        orb.Stroke(whiteBrush);
                        orb.StrokeThickness(1.3);
                    }
                }
                if (auto iconTb = binding.snippetIconBlock.get()) {
                    iconTb.Visibility(hasSelColor ? xaml::Visibility::Collapsed : xaml::Visibility::Visible);
                    if (!hasSelColor) {
                        iconTb.IsColorFontEnabled(false);
                        iconTb.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                        iconTb.FontSize(std::clamp(panelH * 0.46, 11.0, 20.0));
                        iconTb.Text(L"\uEF3C"); // Eyedropper
                        if (auto fg = tb.Foreground()) {
                            iconTb.Foreground(fg);
                        }
                        iconTb.Opacity(1.0);
                    }
                }

                // 下段: パレット 5 色それぞれの実際の色を丸ドットで並べる
                const double dotSize = std::clamp(panelH * 0.18, 5.0, 6.5);
                for (int di = 0; di < kColorPaletteSlots; ++di) {
                    if (auto dot = binding.snippetDots[static_cast<size_t>(di)].get()) {
                        dot.Visibility(xaml::Visibility::Visible);
                        const bool isSelected = (di == paletteIdx);
                        const double curDotSz = isSelected ? (dotSize + 1.4) : dotSize;
                        dot.Width(curDotSz);
                        dot.Height(curDotSz);

                        uint32_t slotRgb = 0;
                        const bool slotHasCol = TryParseHexColorRgb(
                            cfg.colorPalette[static_cast<size_t>(di)], slotRgb);
                        if (slotHasCol) {
                            dot.Fill(media::SolidColorBrush(Rgb24ToWinRtColor(slotRgb)));
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(isSelected ? 1.5 : 0.8);
                            dot.Opacity(isSelected ? 1.0 : 0.85);
                        } else {
                            dot.Fill(transparentBrush);
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(isSelected ? 1.4 : 0.9);
                            dot.Opacity(isSelected ? 1.0 : 0.50);
                        }
                    }
                }
            } else {
                // 定型テキストスロットモード
                if (auto orb = binding.paletteColorOrb.get()) {
                    orb.Visibility(xaml::Visibility::Collapsed);
                }
                if (auto iconTb = binding.snippetIconBlock.get()) {
                    iconTb.Visibility(xaml::Visibility::Visible);
                    const bool isFluentGlyph = IsFluentIconGlyphString(snippetIconText);
                    iconTb.IsColorFontEnabled(false);
                    if (isFluentGlyph) {
                        iconTb.FontFamily(media::FontFamily(L"Segoe Fluent Icons"));
                    } else {
                        iconTb.FontFamily(tb.FontFamily());
                    }
                    const double iconFontSz = std::clamp(
                        panelH * (isFluentGlyph ? 0.46 : 0.40),
                        11.0,
                        20.0);
                    if (std::abs(iconTb.FontSize() - iconFontSz) > 0.25) {
                        iconTb.FontSize(iconFontSz);
                    }
                    if (std::wstring_view(iconTb.Text()) != snippetIconText) {
                        iconTb.Text(winrt::hstring(snippetIconText));
                    }
                    if (snippetFlashing) {
                        iconTb.Foreground(accentBrush);
                        iconTb.Opacity(0.55);
                    } else {
                        if (auto fg = tb.Foreground()) {
                            iconTb.Foreground(fg);
                        }
                        iconTb.Opacity(1.0);
                    }
                }

                const double dotSize = std::clamp(panelH * 0.18, 5.0, 6.5);
                for (int di = 0; di < kMaxSnippetSlots; ++di) {
                    if (auto dot = binding.snippetDots[static_cast<size_t>(di)].get()) {
                        const bool visible = (di < snippetCount);
                        const auto dVis = visible ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
                        if (dot.Visibility() != dVis) {
                            dot.Visibility(dVis);
                        }
                        if (!visible) continue;

                        const bool isSelected = (di == snippetIdx);
                        const double curDotSz = (isSelected && snippetFlashing) ? (dotSize + 1.5) : dotSize;
                        dot.Width(curDotSz);
                        dot.Height(curDotSz);

                        if (isSelected) {
                            dot.Fill(accentBrush);
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(1.2);
                            dot.Opacity(1.0);
                        } else {
                            dot.Fill(transparentBrush);
                            dot.Stroke(whiteBrush);
                            dot.StrokeThickness(1.0);
                            dot.Opacity(0.68);
                        }
                    }
                }
            }
        }
    }

    // 2. 共通チャージ（ショートカット \uE945 / カフェイン \uEC32）モノクロアイコン
    if (auto chargeTb = binding.chargeIconBlock.get()) {
        const auto cVis = showChargeOverlay ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
        if (chargeTb.Visibility() != cVis) {
            chargeTb.Visibility(cVis);
        }
        if (showChargeOverlay) {
            const double maxIconSize = std::clamp(slotAvailHeight * 0.86, 20.0, 40.0);
            if (std::abs(chargeTb.FontSize() - maxIconSize) > 0.5) {
                chargeTb.FontSize(maxIconSize);
            }

            const wchar_t* chargeGlyph = L"\uE945"; // LightningBolt (ショートカット)
            if (overlayChargeKind == ChargeKind::Caffeine) {
                chargeGlyph = L"\uEC32"; // Cafe (モノクロ線画コーヒーカップ)
            } else if (overlayChargeKind == ChargeKind::WindowPin) {
                chargeGlyph = L"\uE718"; // Pin (ウィンドウ最前面ピン留め)
            }
            if (std::wstring_view(chargeTb.Text()) != chargeGlyph) {
                chargeTb.Text(chargeGlyph);
            }

            constexpr double kMinScale = 0.38;
            if (!binding.chargeOverlayWasVisible) {
                binding.chargeOverlayWasVisible = true;
                binding.displayedChargeScale = kMinScale;
                binding.hasCachedBurstAccent = false;
            }

            double finalScale = binding.displayedChargeScale;
            if (chargeBursting) {
                const double t = chargeBurstProgress;
                const double easeOut = 1.0 - std::pow(1.0 - t, 3.0);
                finalScale = 1.0 + 2.2 * easeOut;
                const double burstOpacity = (t < 0.18) ? 1.0 : std::max(0.0, 1.0 - (t - 0.18) / 0.82);

                if (!binding.hasCachedBurstAccent) {
                    binding.cachedBurstAccent = GetEffectiveAccentColor(cfg);
                    binding.hasCachedBurstAccent = true;
                }
                winrt::Windows::UI::Color burstCol = binding.cachedBurstAccent;
                if (overlayChargeKind == ChargeKind::Caffeine && !burstCaffeineOn) {
                    // カフェイン解除時はグレーで区別し、ON 時は設定したアクセントカラーで演出する
                    burstCol = winrt::Windows::UI::Color{ 255, 175, 175, 175 };
                }
                chargeTb.Foreground(media::SolidColorBrush(burstCol));
                chargeTb.Opacity(burstOpacity);
            } else {
                const double targetScale = kMinScale + (1.0 - kMinScale) * chargeRatio;
                const double diff = targetScale - binding.displayedChargeScale;
                if (std::abs(diff) < 0.004) {
                    binding.displayedChargeScale = targetScale;
                } else {
                    binding.displayedChargeScale += diff * 0.28;
                }
                finalScale = binding.displayedChargeScale;
                if (auto fg = tb.Foreground()) {
                    chargeTb.Foreground(fg);
                }
                const double norm = std::clamp((finalScale - kMinScale) / (1.0 - kMinScale), 0.0, 1.0);
                chargeTb.Opacity(0.55 + 0.45 * norm);
            }

            if (binding.chargeIconScaleTransform) {
                binding.chargeIconScaleTransform.ScaleX(finalScale);
                binding.chargeIconScaleTransform.ScaleY(finalScale);
            }
        } else {
            binding.chargeOverlayWasVisible = false;
            binding.displayedChargeScale = 0.38;
        }
    }

    // 左側既存スペース内のバッジ表示（ポモドーロ⏱ / カフェインオレンジドット / ピン留め赤ドット / スポイト色ドット）
    const ClockBinding::SlotVisualMode curVisualMode = useOverlay
        ? ClockBinding::SlotVisualMode::Overlay
        : ((isTemporaryMode || binding.largeTimerFontActive)
            ? ClockBinding::SlotVisualMode::TemporaryText
            : ClockBinding::SlotVisualMode::Normal);
    const ClockBinding::SlotVisualMode prevVisualMode = binding.lastVisualMode;
    const bool visualModeChanged = (curVisualMode != prevVisualMode);
    const bool osAnimEnabled = SlotWidthAnimator::IsOsAnimationEnabled();

    const bool anyLeftBadge = !useOverlay && (showLeftBadge || showCaffeineDot || showPinDot || showPickedColorDot);
    bool keepBadgeVisibleDuringClose = false;
    bool badgeAnimating = false;

    if (auto leftHost = binding.leftBadgeHost.get()) {
        if (cfg.reserveBadgeSpace || useOverlay || !osAnimEnabled) {
            // 余白確保 ON・オーバーレイ表示中・OS アニメーション無効時は即時切替
            if (useOverlay || !osAnimEnabled) {
                binding.animatedBadgeWidth = 0.0;
            }
            binding.badgeWidthAnimInitialized = false;
            binding.lastBadgeAnimTime = {};
            leftHost.ClearValue(xaml::FrameworkElement::WidthProperty());
            leftHost.Margin(xaml::Thickness{ 0.0, 0.0, 5.0, 0.0 });
            leftHost.Opacity(1.0);
            const auto hVis = anyLeftBadge ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            if (leftHost.Visibility() != hVis) {
                leftHost.Visibility(hVis);
            }
        } else {
            // 余白確保 OFF（完全自然幅）：バッジ幅と右マージン・不透明度を 60fps イーズアウトで滑らかに開閉する
            // ただしモード切替フレームは SlotWidthAnimator 1 本に幅遷移を任せるため、バッジの途中幅を残さず即確定する
            if (visualModeChanged) {
                binding.badgeWidthAnimInitialized = false;
            }
            const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
            double targetBadgeW = 0.0;
            if (anyLeftBadge) {
                if (showPickedColorDot) {
                    targetBadgeW = 11.0;
                } else if (showLeftBadge) {
                    targetBadgeW = badgeSize + 2.0;
                } else {
                    targetBadgeW = 7.0;
                }
                binding.lastActiveBadgeWidth = targetBadgeW;
            }

            if (!binding.badgeWidthAnimInitialized) {
                binding.animatedBadgeWidth = targetBadgeW;
                binding.badgeWidthAnimInitialized = true;
                binding.lastBadgeAnimTime = now;
            } else {
                double dtMs = 16.0;
                if (binding.lastBadgeAnimTime.time_since_epoch().count() > 0) {
                    dtMs = static_cast<double>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            now - binding.lastBadgeAnimTime).count());
                    dtMs = std::clamp(dtMs, 1.0, 60.0);
                }
                binding.lastBadgeAnimTime = now;

                const double diff = targetBadgeW - binding.animatedBadgeWidth;
                if (std::abs(diff) <= 0.25) {
                    binding.animatedBadgeWidth = targetBadgeW;
                } else {
                    // 時定数 55ms の指数イーズアウト（約 180〜220ms で滑らかに収束）
                    const double alpha = 1.0 - std::exp(-dtMs / 55.0);
                    binding.animatedBadgeWidth += diff * alpha;
                    badgeAnimating = true;
                }
            }

            const bool hostVisible = anyLeftBadge || (binding.animatedBadgeWidth > 0.25);
            keepBadgeVisibleDuringClose = (!anyLeftBadge && hostVisible);
            const auto hVis = hostVisible ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            if (leftHost.Visibility() != hVis) {
                leftHost.Visibility(hVis);
            }
            if (hostVisible) {
                const double refW = std::max(1.0, anyLeftBadge ? targetBadgeW : binding.lastActiveBadgeWidth);
                const double progress = std::clamp(binding.animatedBadgeWidth / refW, 0.0, 1.0);
                leftHost.Width(std::max(0.0, binding.animatedBadgeWidth));
                leftHost.Margin(xaml::Thickness{ 0.0, 0.0, 5.0 * progress, 0.0 });
                leftHost.Opacity(progress);
            } else {
                leftHost.Width(0.0);
                leftHost.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 0.0 });
                leftHost.Opacity(0.0);
            }
        }
    }

    // 閉じアニメーション中は直前のアイコン表示を保持し、ふわっと消えながらスペースを閉じる
    if (!keepBadgeVisibleDuringClose) {
        if (auto badge = binding.timerBadgeBlock.get()) {
            const auto targetVis = (showLeftBadge && !useOverlay && !showPickedColorDot)
                ? xaml::Visibility::Visible
                : xaml::Visibility::Collapsed;
            if (badge.Visibility() != targetVis) {
                badge.Visibility(targetVis);
            }
            if (std::abs(badge.Opacity() - targetOpacity) > 0.005) {
                badge.Opacity(targetOpacity);
            }
        }
        if (auto cafDot = binding.caffeineDot.get()) {
            const bool vis = (showCaffeineDot && !useOverlay && !showPickedColorDot);
            const auto cVis = vis ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            if (cafDot.Visibility() != cVis) {
                cafDot.Visibility(cVis);
            }
            if (vis) {
                if (showLeftBadge) {
                    // ポモドーロ稼働中と重なった場合は、既存スペース内で⏱アイコンの右上隅に小さく添える
                    cafDot.Width(4.5);
                    cafDot.Height(4.5);
                    cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Right);
                    cafDot.VerticalAlignment(xaml::VerticalAlignment::Top);
                    cafDot.Margin(xaml::Thickness{ 0.0, -1.0, -2.0, 0.0 });
                } else if (showPinDot) {
                    // カフェイン＋ピン留め同時有効時は既存スペース内で縦に 2 つ並べる（上＝オレンジ）
                    cafDot.Width(5.0);
                    cafDot.Height(5.0);
                    cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    cafDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    cafDot.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 13.0 });
                } else {
                    // カフェイン単独時は左側の上下中央に直径 5.5px のオレンジドットを配置
                    cafDot.Width(5.5);
                    cafDot.Height(5.5);
                    cafDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    cafDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    cafDot.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 0.0 });
                }
            }
        }
        if (auto pinDot = binding.pinDot.get()) {
            const bool vis = (showPinDot && !useOverlay && !showPickedColorDot);
            const auto pVis = vis ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            if (pinDot.Visibility() != pVis) {
                pinDot.Visibility(pVis);
            }
            if (vis) {
                if (showLeftBadge) {
                    // ポモドーロ稼働中と重なった場合は、⏱アイコンの右下隅に小さく添えてカフェインと干渉しないようにする
                    pinDot.Width(4.5);
                    pinDot.Height(4.5);
                    pinDot.HorizontalAlignment(xaml::HorizontalAlignment::Right);
                    pinDot.VerticalAlignment(xaml::VerticalAlignment::Bottom);
                    pinDot.Margin(xaml::Thickness{ 0.0, 0.0, -2.0, -1.0 });
                } else if (showCaffeineDot) {
                    // カフェイン＋ピン留め同時有効時は既存スペース内で縦に 2 つ並べる（下＝ピンク）
                    pinDot.Width(5.0);
                    pinDot.Height(5.0);
                    pinDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    pinDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    pinDot.Margin(xaml::Thickness{ 0.0, 13.0, 0.0, 0.0 });
                } else {
                    // ピン留め単独時は左側の上下中央に直径 5.5px の赤ドットを配置
                    pinDot.Width(5.5);
                    pinDot.Height(5.5);
                    pinDot.HorizontalAlignment(xaml::HorizontalAlignment::Center);
                    pinDot.VerticalAlignment(xaml::VerticalAlignment::Center);
                    pinDot.Margin(xaml::Thickness{ 0.0, 0.0, 0.0, 0.0 });
                }
            }
        }
        if (auto eyeDot = binding.pickedColorDot.get()) {
            const bool vis = (showPickedColorDot && !useOverlay);
            const auto eVis = vis ? xaml::Visibility::Visible : xaml::Visibility::Collapsed;
            if (eyeDot.Visibility() != eVis) {
                eyeDot.Visibility(eVis);
            }
            if (vis) {
                const uint8_t r = static_cast<uint8_t>((pickedDotRgb >> 16) & 0xFF);
                const uint8_t g = static_cast<uint8_t>((pickedDotRgb >> 8) & 0xFF);
                const uint8_t b = static_cast<uint8_t>(pickedDotRgb & 0xFF);
                eyeDot.Fill(media::SolidColorBrush(winrt::Windows::UI::Color{ 255, r, g, b }));
            }
        }
    }

    // テキスト差し替え前の視覚的な実幅を保持（モード／一時テキスト切替時のトランジション開始幅）
    double prevVisualSlotW = 0.0;
    if (auto slotFe = binding.slotWidthContainer.get()) {
        prevVisualSlotW = binding.slotWidthAnim.GetEffectiveWidth(slotFe);
    }

    bool slotWidthAnimating = false;
    if (binding.slotWidthAnim.IsAnimating()) {
        if (auto slotFe = binding.slotWidthContainer.get()) {
            if (useOverlay || !osAnimEnabled || (cfg.reserveBadgeSpace && visualModeChanged)) {
                // オーバーレイ突入・OS アニメ無効・余白確保 ON 中のモード切替時は即確定して次状態へ移行
                binding.slotWidthAnim.Finish(slotFe, binding.origSlotMinWidth, cfg.reserveBadgeSpace, binding.fixedSlotWidth);
            } else if (!visualModeChanged) {
                slotWidthAnimating = binding.slotWidthAnim.Step(
                    slotFe,
                    binding.origSlotMinWidth,
                    cfg.reserveBadgeSpace,
                    binding.fixedSlotWidth,
                    now);
            }
        } else {
            binding.slotWidthAnim.Finish(nullptr, binding.origSlotMinWidth, cfg.reserveBadgeSpace, binding.fixedSlotWidth);
        }
    }

    if (badgeAnimating || slotWidthAnimating) {
        desiredTickMs = std::min(desiredTickMs, 16); // 開閉・伸縮アニメーション中は 60fps で滑らかに駆動
    }

    // 状態に応じてタイマー間隔を自動調整（チャージ/アニメーション時は 60fps=16ms、点滅時は 30fps=33ms、通常時は省電力）
    if (binding.timer && binding.currentTickIntervalMs != desiredTickMs) {
        binding.currentTickIntervalMs = desiredTickMs;
        binding.timer.Interval(std::chrono::milliseconds(desiredTickMs));
    }

    if (useOverlay) {
        binding.wasSteadyNormalClock = false;
        binding.lastVisualMode = curVisualMode;
        if (auto slotFe = binding.slotWidthContainer.get()) {
            if (cfg.reserveBadgeSpace) {
                if (binding.fixedSlotWidth > 20.0 && std::abs(slotFe.MinWidth() - binding.fixedSlotWidth) > 0.5) {
                    slotFe.MinWidth(binding.fixedSlotWidth);
                }
            } else {
                // 余白確保 OFF 時でも、オーバーレイ表示中に直前の時計幅より狭く縮んでカクつくのを防ぐ
                binding.slotWidthAnim.LockActionMinWidth(slotFe, binding.origSlotMinWidth, prevVisualSlotW);
            }
        }
        return;
    }

    // ステータスバッジ用の余白確保が ON の場合のみ固定幅スロットを維持し、
    // OFF の場合は通常時は完全自然幅でスリムに表示しつつ、モード・テキスト変化は共通モジュールで滑らかに補間する
    const bool textAlreadyMatches = (std::wstring_view(tb.Text()) == displayText);
    const bool isSteadyNormalNow = (!isTemporaryMode && !binding.largeTimerFontActive);

    auto applyFixedSlotWidthForTextWidth = [&](const xaml::FrameworkElement& slotFe, double measuredTextW) {
        if (!slotFe || measuredTextW <= 20.0) return;
        binding.normalClockWidth = measuredTextW;
        const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
        const double badgeReserveWidth = badgeSize + 5.0; // ストップウォッチアイコン実幅 + 右マージン 5px
        const double userSideMargin = std::max(0.0, cfg.marginLeft) + std::max(0.0, cfg.marginRight);
        const double slotPaddingH = GetHorizontalPadding(slotFe);
        double hostMarginH = 0.0;
        if (auto hostPanel = binding.hostStackPanel.get()) {
            const auto hm = hostPanel.Margin();
            hostMarginH = std::max(0.0, hm.Left) + std::max(0.0, hm.Right);
        }
        constexpr double kSidePaddingWidth = 4.0;   // 数字幅の微小揺れ吸収＋左右ゆとり
        constexpr double kMinSlotWidthFloor = 68.0; // 短い書式でも 5 ドット／タイマーが崩れない下限幅
        const double targetSlotW = std::max(
            kMinSlotWidthFloor + slotPaddingH + hostMarginH,
            binding.normalClockWidth + badgeReserveWidth + userSideMargin + slotPaddingH + hostMarginH + kSidePaddingWidth);
        if (std::abs(binding.fixedSlotWidth - targetSlotW) > 0.5) {
            binding.fixedSlotWidth = targetSlotW;
            slotFe.MinWidth(targetSlotW);
        }
    };

    // 余白確保 OFF 時のモード切替／一時テキスト変化後に共通スロット幅アニメを発火するかの判定
    const bool triggerSlotTransitionAfterText =
        !cfg.reserveBadgeSpace &&
        (visualModeChanged ||
         (curVisualMode == ClockBinding::SlotVisualMode::TemporaryText && !textAlreadyMatches));

    if (binding.slotWidthAnim.IsAnimating() && !triggerSlotTransitionAfterText) {
        // 共通スロット幅アニメーション中は Width で制御しているため MinWidth の上書きを行わない
        binding.wasSteadyNormalClock = false;
    } else if (!cfg.reserveBadgeSpace) {
        if (auto slotFe = binding.slotWidthContainer.get()) {
            binding.fixedSlotWidth = 0.0;
            if (!triggerSlotTransitionAfterText) {
                if (isSteadyNormalNow) {
                    if (binding.slotWidthAnim.IsActionLocked()) {
                        binding.slotWidthAnim.ClearActionLock(slotFe, binding.origSlotMinWidth);
                    }
                    if (!anyLeftBadge && !keepBadgeVisibleDuringClose && textAlreadyMatches) {
                        binding.slotWidthAnim.RecordNormalSlotWidth(slotFe.ActualWidth());
                    }
                } else {
                    binding.slotWidthAnim.LockActionMinWidth(slotFe, binding.origSlotMinWidth, prevVisualSlotW);
                }
            }
        }
        if (tb.MinWidth() != binding.origMinWidth) {
            if (binding.origMinWidth <= 0.0) {
                tb.ClearValue(xaml::FrameworkElement::MinWidthProperty());
            } else {
                tb.MinWidth(binding.origMinWidth);
            }
        }
        binding.wasSteadyNormalClock = false;
    } else if (auto slotFe = binding.slotWidthContainer.get()) {
        // テキスト自体は常に自然幅のまま保ち、中央配置された StackPanel の幅として正確計測できるようにする
        if (tb.MinWidth() != binding.origMinWidth) {
            tb.MinWidth(binding.origMinWidth);
        }
        if (isSteadyNormalNow) {
            if (binding.wasSteadyNormalClock && textAlreadyMatches) {
                const double currentW = tb.ActualWidth();
                if (currentW > 20.0) {
                    applyFixedSlotWidthForTextWidth(slotFe, currentW);
                }
            }
            binding.wasSteadyNormalClock = textAlreadyMatches;
        } else {
            binding.wasSteadyNormalClock = false;
            if (binding.fixedSlotWidth > 20.0 && std::abs(slotFe.MinWidth() - binding.fixedSlotWidth) > 0.5) {
                slotFe.MinWidth(binding.fixedSlotWidth);
            }
        }
    } else {
        // 親スロットが取得できなかった環境向けのフォールバック（TextBlock 自体の MinWidth で維持）
        if (isSteadyNormalNow && !showLeftBadge) {
            if (tb.MinWidth() != binding.origMinWidth) {
                tb.MinWidth(binding.origMinWidth);
            }
            if (binding.wasSteadyNormalClock && textAlreadyMatches) {
                const double currentW = tb.ActualWidth();
                if (currentW > 20.0) {
                    binding.normalClockWidth = currentW;
                    const double badgeSize = (cfg.fontSize > 0.0) ? std::clamp(cfg.fontSize + 1.5, 11.0, 18.0) : 13.0;
                    binding.fixedSlotWidth = std::max(68.0, currentW + badgeSize + 9.0);
                }
            }
            binding.wasSteadyNormalClock = textAlreadyMatches;
        } else {
            binding.wasSteadyNormalClock = false;
            if (isTemporaryMode && binding.fixedSlotWidth > 20.0) {
                const double badgeReserve = showLeftBadge ? 18.0 : 0.0;
                const double targetMinW = std::max(0.0, binding.fixedSlotWidth - badgeReserve);
                if (std::abs(tb.MinWidth() - targetMinW) > 0.5) {
                    tb.MinWidth(targetMinW);
                }
            }
        }
    }

    binding.lastVisualMode = curVisualMode;

    // 透明度（フェード点滅）を反映
    if (std::abs(tb.Opacity() - targetOpacity) > 0.005) {
        tb.Opacity(targetOpacity);
    }

    if (!textAlreadyMatches) {
        binding.isApplyingText = true;
        tb.Text(winrt::hstring(displayText));
        binding.isApplyingText = false;
    }

    // 余白確保 OFF 時のモード切替／一時テキスト変化に伴う幅変化を共通モジュールで双方向アニメーションする
    if (triggerSlotTransitionAfterText && prevVisualSlotW > 20.0) {
        if (auto slotFe = binding.slotWidthContainer.get()) {
            const bool enteringTemp = (curVisualMode == ClockBinding::SlotVisualMode::TemporaryText);
            if (!enteringTemp) {
                binding.slotWidthAnim.ClearActionLock(slotFe, binding.origSlotMinWidth);
            }
            const double minTargetW = enteringTemp
                ? std::max(binding.slotWidthAnim.NormalSlotWidth(), prevVisualSlotW)
                : 0.0;
            if (binding.slotWidthAnim.BeginMeasureAndTransition(
                    slotFe,
                    binding.origSlotMinWidth,
                    prevVisualSlotW,
                    minTargetW,
                    enteringTemp,
                    now)) {
                if (binding.timer && binding.currentTickIntervalMs != 16) {
                    binding.currentTickIntervalMs = 16;
                    binding.timer.Interval(std::chrono::milliseconds(16));
                }
            }
        }
    }

    // 初回や書式・余白確保 ON への変更直後は 1 秒待たずその場で Measure して最終幅を即設定する
    // （書式を変えずに余白確保 OFF->ON のみ切り替えた場合も textAlreadyMatches に関わらず即計測する）
    if (cfg.reserveBadgeSpace && !binding.slotWidthAnim.IsAnimating() && isSteadyNormalNow && binding.fixedSlotWidth <= 20.0) {
        if (auto slotFe = binding.slotWidthContainer.get()) {
            tb.Measure(winrt::Windows::Foundation::Size{
                std::numeric_limits<float>::infinity(),
                std::numeric_limits<float>::infinity() });
            const double measuredW = static_cast<double>(tb.DesiredSize().Width);
            if (measuredW > 20.0) {
                applyFixedSlotWidthForTextWidth(slotFe, measuredW);
                binding.wasSteadyNormalClock = true;
            }
        }
    }
    } catch (...) {
        // XAML 例外で explorer.exe を巻き込まないよう保護
    }
}

void ClockVisualController::SetNativeToolTipsSuppressed(ClockBinding& binding, bool suppress) {
    try {
        if (suppress) {
            if (!binding.nativeToolTipsSuppressed) {
                std::unordered_set<void*> visited;
                auto inspectAndSuppress = [&](const xaml::DependencyObject& startObj) {
                    xaml::DependencyObject cur = startObj;
                    for (int depth = 0; depth < 14 && cur; ++depth) {
                        if (IsStopParentBoundary(cur)) {
                            break;
                        }
                        void* key = winrt::get_abi(cur);
                        if (visited.insert(key).second) {
                            auto tip = controls::ToolTipService::GetToolTip(cur);
                            if (tip) {
                                if (auto tt = tip.try_as<controls::ToolTip>()) {
                                    tt.IsOpen(false);
                                }
                                ClockBinding::SuppressedNativeToolTip saved;
                                saved.element = cur;
                                saved.originalToolTip = tip;
                                binding.suppressedNativeToolTips.push_back(std::move(saved));
                                controls::ToolTipService::SetToolTip(cur, nullptr);
                            }
                        }
                        cur = media::VisualTreeHelper::GetParent(cur);
                    }
                };

                if (auto primary = binding.primaryTextBlock.get()) {
                    inspectAndSuppress(primary);
                }
                if (auto target = binding.eventTarget.get()) {
                    inspectAndSuppress(target);
                }
                binding.nativeToolTipsSuppressed = true;
            }

            // すでに開いていた標準 ToolTip ポップアップがあれば即座に閉じる
            if (auto primary = binding.primaryTextBlock.get()) {
                if (auto xamlRoot = primary.XamlRoot()) {
                    auto popups = media::VisualTreeHelper::GetOpenPopupsForXamlRoot(xamlRoot);
                    for (const auto& popup : popups) {
                        if (auto child = popup.Child()) {
                            if (auto tt = child.try_as<controls::ToolTip>()) {
                                tt.IsOpen(false);
                                popup.IsOpen(false);
                            }
                        }
                    }
                }
            }
        } else if (binding.nativeToolTipsSuppressed) {
            for (const auto& saved : binding.suppressedNativeToolTips) {
                if (auto el = saved.element.get()) {
                    if (saved.originalToolTip) {
                        controls::ToolTipService::SetToolTip(el, saved.originalToolTip);
                    }
                }
            }
            binding.suppressedNativeToolTips.clear();
            binding.nativeToolTipsSuppressed = false;
        }
    } catch (...) {
    }
}

void ClockVisualController::SyncHintTooltip(const std::wstring& hintText) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_qa.lastSentHintText != hintText) {
            m_qa.lastSentHintText = hintText;
            changed = true;
        }
    }
    if (changed) {
        SendHintToLoader(hintText);
    }
}

void ClockVisualController::RefreshAllBindingsOnUiThread() {
    UClockConfig cfg;
    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
        snapshot = m_bindings;
    }

    auto weakSelf = weak_from_this();
    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;
        if (binding->dispatcher.HasThreadAccess()) {
            UpdateClockTextOnly(*binding, cfg);
        } else {
            try {
                binding->dispatcher.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf, binding, cfg]() {
                    try {
                        if (auto self = weakSelf.lock()) {
                            if (!self->m_shuttingDown.load() && !self->m_suspended.load()) {
                                self->UpdateClockTextOnly(*binding, cfg);
                            }
                        }
                    } catch (...) {
                    }
                });
            } catch (...) {
            }
        }
    }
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
            if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;
            try {
                binding->lastTaskbarHeightCheck = {};
                binding->hasCachedBurstAccent = false;
                if (binding->timer) {
                    const int tickMs = std::clamp(newCfg.updateIntervalMs, 100, 1000);
                    binding->currentTickIntervalMs = tickMs;
                    binding->timer.Interval(std::chrono::milliseconds(tickMs));
                }
                self->ApplyStyleAndText(*binding, newCfg, true);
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
        // 1. タイマー停止＆開いているコンテキストメニューを安全に閉じる
        if (binding.menuShiftWatchTimer) {
            binding.menuShiftWatchTimer.Stop();
            binding.menuShiftWatchTimer = nullptr;
        }
        if (binding.singleClickDelayTimer) {
            binding.singleClickDelayTimer.Stop();
            binding.singleClickDelayTimer = nullptr;
        }
        if (binding.activeMenuFlyout) {
            binding.activeMenuFlyout.Hide();
            binding.activeMenuFlyout = nullptr;
        }
        if (binding.timer) {
            binding.timer.Stop();
            binding.timer.Tick(binding.timerTickToken);
            binding.timer = nullptr;
        }

        // 2. イベントハンドラと同一スレッドマウスフックをすべて解除
        if (binding.mouseHook) {
            UnhookWindowsHookEx(binding.mouseHook);
            binding.mouseHook = nullptr;
        }
        binding.mouseHookThreadId = 0;
        if (auto target = binding.eventTarget.get()) {
            if (binding.contextRequestedToken.value != 0) {
                target.ContextRequested(binding.contextRequestedToken);
                binding.contextRequestedToken = {};
            }
            if (binding.rightTappedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::RightTappedEvent(),
                    winrt::box_value(binding.rightTappedHandler));
            }
            if (binding.pointerWheelHandler) {
                target.RemoveHandler(
                    xaml::UIElement::PointerWheelChangedEvent(),
                    winrt::box_value(binding.pointerWheelHandler));
            }
            if (binding.pointerEnteredHandler) {
                target.RemoveHandler(
                    xaml::UIElement::PointerEnteredEvent(),
                    winrt::box_value(binding.pointerEnteredHandler));
            }
            if (binding.pointerExitedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::PointerExitedEvent(),
                    winrt::box_value(binding.pointerExitedHandler));
            }
            if (binding.doubleTappedHandler) {
                target.RemoveHandler(
                    xaml::UIElement::DoubleTappedEvent(),
                    winrt::box_value(binding.doubleTappedHandler));
            }
        }
        binding.rightTappedHandler = nullptr;
        binding.pointerWheelHandler = nullptr;
        binding.pointerEnteredHandler = nullptr;
        binding.pointerExitedHandler = nullptr;
        binding.doubleTappedHandler = nullptr;

        // 2.4 フローティングヒントウィンドウを非表示にし、退避していた標準ツールチップを復元
        SetNativeToolTipsSuppressed(binding, false);
        SyncHintTooltip(L"");

        // 2.5 左側タイマーアイコンの撤去と親 StackPanel・固定幅スロットを原状回復
        auto savedSlotFe = binding.slotWidthContainer.get();
        auto savedHostPanel = binding.hostStackPanel.get();
        if (savedSlotFe) {
            binding.slotWidthAnim.Reset(savedSlotFe, binding.origSlotMinWidth, true);
        }
        binding.lastVisualMode = ClockBinding::SlotVisualMode::Normal;
        binding.slotWidthContainer = nullptr;
        binding.fixedSlotWidth = 0.0;

        if (savedHostPanel) {
            auto removeChildIfPresent = [&](const xaml::UIElement& el) {
                if (!el) return;
                uint32_t idx = 0;
                if (savedHostPanel.Children().IndexOf(el, idx)) {
                    savedHostPanel.Children().RemoveAt(idx);
                }
            };
            removeChildIfPresent(binding.leftBadgeHost.get());
            removeChildIfPresent(binding.snippetPanel.get());
            removeChildIfPresent(binding.chargeIconBlock.get());

            if (binding.changedPanelOrientation) {
                savedHostPanel.Orientation(binding.origPanelOrientation);
                savedHostPanel.HorizontalAlignment(binding.origPanelHorizontalAlignment);
                savedHostPanel.Background(binding.origPanelBackground);
                binding.origPanelBackground = nullptr;
                binding.changedPanelOrientation = false;
            }
        }
        binding.leftBadgeHost = nullptr;
        binding.timerBadgeBlock = nullptr;
        binding.caffeineDot = nullptr;
        binding.pinDot = nullptr;
        binding.pickedColorDot = nullptr;
        binding.snippetPanel = nullptr;
        binding.snippetIconBlock = nullptr;
        binding.paletteColorOrb = nullptr;
        for (auto& dot : binding.snippetDots) {
            dot = nullptr;
        }
        binding.chargeIconBlock = nullptr;
        binding.chargeIconScaleTransform = nullptr;
        binding.hostStackPanel = nullptr;

        // 3. メイン TextBlock のプロパティ監視解除＆原状回復
        auto savedTb = binding.primaryTextBlock.get();
        if (savedTb) {
            savedTb.Visibility(xaml::Visibility::Visible);
            if (binding.textChangedCallbackToken != 0) {
                savedTb.UnregisterPropertyChangedCallback(
                    controls::TextBlock::TextProperty(),
                    binding.textChangedCallbackToken);
                binding.textChangedCallbackToken = 0;
            }

            binding.isApplyingText = true;
            if (binding.origFontFamily) {
                savedTb.FontFamily(binding.origFontFamily);
            }
            savedTb.FontSize(binding.origFontSize);
            savedTb.LineStackingStrategy(binding.origLineStacking);
            savedTb.LineHeight(binding.origLineHeight);
            if (binding.origMinWidth <= 0.0) {
                savedTb.ClearValue(xaml::FrameworkElement::MinWidthProperty());
            } else {
                savedTb.MinWidth(binding.origMinWidth);
            }
            savedTb.Opacity(binding.origOpacity);
            savedTb.FontWeight(binding.origFontWeight);
            savedTb.TextTrimming(binding.origTextTrimming);
            savedTb.TextWrapping(binding.origTextWrapping);
            savedTb.TextAlignment(binding.origTextAlignment);
            savedTb.VerticalAlignment(binding.origVerticalAlignment);
            savedTb.Margin(binding.origMargin);

            // 万一前回の異常終了等で 2 段テキストが origText に混入していた場合は標準の時刻表示 (HH:mm) へ安全復元
            std::wstring restoreText(binding.origText.c_str());
            if (restoreText.find(L'\n') != std::wstring::npos || restoreText.find(L'\r') != std::wstring::npos) {
                restoreText = ClockFormatter::FormatNow(L"HH:nn", L"ja");
            }
            savedTb.Text(winrt::hstring(restoreText));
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

        // 6. すべてのプロパティ復元後にレイアウトを再計測させ、広げた時計幅を元の幅へ確実に縮め直す
        if (savedTb) {
            savedTb.InvalidateMeasure();
            savedTb.InvalidateArrange();
        }
        if (savedHostPanel) {
            savedHostPanel.InvalidateMeasure();
            savedHostPanel.InvalidateArrange();
        }
        if (savedSlotFe) {
            savedSlotFe.InvalidateMeasure();
            savedSlotFe.InvalidateArrange();
            xaml::DependencyObject p = media::VisualTreeHelper::GetParent(savedSlotFe);
            for (int depth = 0; depth < 3 && p; ++depth) {
                if (auto pUi = p.try_as<xaml::UIElement>()) {
                    pUi.InvalidateMeasure();
                    pUi.InvalidateArrange();
                }
                p = media::VisualTreeHelper::GetParent(p);
            }
            savedSlotFe.UpdateLayout();
        } else if (savedHostPanel) {
            savedHostPanel.UpdateLayout();
        }
    } catch (...) {
        // 復元中の例外は飲み込み explorer.exe の安定性を最優先
    }
}

void ClockVisualController::DetachExpiredBindingOnUiThread(const std::shared_ptr<ClockBinding>& binding) {
    if (!binding) {
        return;
    }

    bool removed = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = std::find(m_bindings.begin(), m_bindings.end(), binding);
        if (it != m_bindings.end()) {
            m_bindings.erase(it);
            removed = true;
            // 失効したバインディングが保持していた WH_MOUSE フックは、同一スレッドに残存する別モニター時計へ引き継ぐ
            if (binding->mouseHook && binding->mouseHookThreadId != 0) {
                for (const auto& alive : m_bindings) {
                    if (alive && !alive->mouseHook && alive->mouseHookThreadId == binding->mouseHookThreadId) {
                        alive->mouseHook = binding->mouseHook;
                        binding->mouseHook = nullptr;
                        break;
                    }
                }
            }
        }
    }

    if (removed) {
        RestoreBindingOnUiThread(*binding);
    }
}

void ClockVisualController::RestoreBindingsSnapshot(
    std::vector<std::shared_ptr<ClockBinding>>& snapshot) {
    for (const auto& binding : snapshot) {
        if (!binding || !binding->dispatcher) continue;

        if (binding->dispatcher.HasThreadAccess()) {
            RestoreBindingOnUiThread(*binding);
        } else {
            auto sync = std::make_shared<UiSyncState>();
            if (!sync->hDone) {
                continue;
            }
            try {
                auto selfStrong = shared_from_this();
                binding->dispatcher.RunAsync(
                    coreui::CoreDispatcherPriority::High,
                    [selfStrong, binding, sync]() {
                        selfStrong->RestoreBindingOnUiThread(*binding);
                        if (sync->hDone) {
                            SetEvent(sync->hDone);
                        }
                    });
                WaitForSingleObject(sync->hDone, 3000);
            } catch (...) {
            }
        }
    }
}

void ClockVisualController::SuspendAndRestore() {
    m_suspended.store(true);

    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot.swap(m_bindings);
        m_pendingAttachItems.clear();
        // XAML ツリー起点 (m_observedSeeds) のみ保持し、ランタイム状態はすべて初期化
        m_qa = QuickActionRuntime{};
    }
    SendClockHoverStateToLoader(false);
    RestoreBindingsSnapshot(snapshot);
}

bool ClockVisualController::ResumeFromStandby(IXamlDiagnostics* diag) {
    if (m_shuttingDown.load()) {
        return false;
    }

    // 休止中に uclock.ini が編集されていた場合も最新設定で復帰する
    const std::wstring latestBaseDir = ipc::ReadAppBaseDirFromSharedState();
    if (!latestBaseDir.empty()) {
        m_baseDir = latestBaseDir;
        m_iniPath = m_baseDir + L"\\uclock.ini";
    }
    const UClockConfig latestCfg = ConfigManager::Load(m_iniPath);
    Logger::Initialize(m_baseDir + L"\\uclock.log", latestCfg.enableLog);

    std::vector<ObservedXamlSeed> seedsSnapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = latestCfg;
        m_qa = QuickActionRuntime{};
        m_adviseCompleted = true;
        seedsSnapshot.swap(m_observedSeeds);
    }

    // 失効した XAML シードの判定（COM 参照解決）はロック外で安全に行う
    seedsSnapshot.erase(
        std::remove_if(
            seedsSnapshot.begin(),
            seedsSnapshot.end(),
            [](const ObservedXamlSeed& s) {
                try {
                    return !s.dispatcher || !s.element.get();
                } catch (...) {
                    return true;
                }
            }),
        seedsSnapshot.end());

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_observedSeeds.insert(
            m_observedSeeds.end(),
            std::make_move_iterator(seedsSnapshot.begin()),
            std::make_move_iterator(seedsSnapshot.end()));
    }
    m_suspended.store(false);

    // AdviseVisualTreeChange を再実行せず、保持している XAML 起点から即再アタッチする
    if (AttachViaDiagnosticsFallback(diag) && HasBindings()) {
        Logger::Info(L"休止状態からタスクバー時計へ即再アタッチしました。");
        return true;
    }
    Logger::Warn(L"休止状態からの再アタッチに失敗しました。");
    return false;
}

void ClockVisualController::ShutdownAndRestore() {
    bool expected = false;
    if (!m_shuttingDown.compare_exchange_strong(expected, true)) {
        return;
    }
    m_suspended.store(true);

    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot.swap(m_bindings);
        m_observedSeeds.clear();
        m_pendingAttachItems.clear();
        m_qa = QuickActionRuntime{};
    }
    SendClockHoverStateToLoader(false);
    RestoreBindingsSnapshot(snapshot);
}

} // namespace uclock::core
