#include "core/ClockVisualControllerHelpers.h"
#include "core/ContextMenuHandler.h"
#include "common/ClockFormatter.h"
#include "common/ColorFormat.h"

#include <shellapi.h>
#include <chrono>

namespace uclock::core {

using namespace detail;

void ClockVisualController::PerformCopySnippet(const UClockConfig& cfg, int slotIndex, bool showClockFeedback) {
    std::wstring rawText;
    if (!cfg.snippetSlots.empty()) {
        const int clamped = std::clamp(slotIndex, 0, static_cast<int>(cfg.snippetSlots.size()) - 1);
        rawText = cfg.snippetSlots[static_cast<size_t>(clamped)].text;
    }
    if (rawText.empty()) {
        rawText = cfg.pattern;
    }

    const std::wstring expanded = ClockFormatter::FormatSnippetNow(rawText, cfg.locale);
    ContextMenuHandler::CopyTextToClipboard(expanded);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto now = std::chrono::steady_clock::now();
        if (showClockFeedback) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.feedbackText = L"コピー完了";
            m_qa.feedbackHasColorDot = false;
            m_qa.feedbackUntil = now + std::chrono::milliseconds(1300);
        } else {
            m_qa.snippetFlashUntil = now + std::chrono::milliseconds(420);
            m_qa.snippetCopiedHintUntil = now + std::chrono::milliseconds(1000);
        }
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::StartPomodoroTimer(int minutes) {
    minutes = std::clamp(minutes, 1, 180);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.timerRunning = true;
        m_qa.timerTotalMinutes = minutes;
        m_qa.timerEndTime = std::chrono::steady_clock::now() + std::chrono::minutes(minutes);
        m_qa.timerFinishedBlink = false;
        m_qa.dialMode = DialMode::Origin;
        m_qa.dialMinutes = 0;
        m_qa.feedbackText.clear();
        m_qa.lastInspectClickTick = 0;
    }
    Logger::Info(L"タイマー開始: " + std::to_wstring(minutes) + L"分");
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::CancelPomodoroTimer(bool showFeedback) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.timerRunning = false;
        m_qa.timerTotalMinutes = 0;
        m_qa.timerFinishedBlink = false;
        m_qa.dialMode = DialMode::Origin;
        m_qa.dialMinutes = 0;
        m_qa.lastInspectClickTick = 0;
        if (showFeedback) {
            m_qa.feedbackText = L"タイマー停止";
            m_qa.feedbackHasColorDot = false;
            m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1300);
        } else {
            m_qa.feedbackText.clear();
            m_qa.feedbackHasColorDot = false;
        }
    }
    Logger::Info(L"タイマーを停止しました。");
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::SetCaffeineEnabled(bool enabled) {
    SetCaffeineEnabledWithDuration(enabled, -1);
}

void ClockVisualController::SetCaffeineEnabledWithDuration(bool enabled, int overrideMaxMinutes) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.caffeineEnabled = enabled;
        const int maxMins = (overrideMaxMinutes >= 0) ? overrideMaxMinutes : m_config.caffeineMaxMinutes;
        if (enabled && maxMins > 0) {
            m_qa.caffeineHasDeadline = true;
            m_qa.caffeineEndTime = std::chrono::steady_clock::now() +
                std::chrono::minutes(maxMins);
        } else {
            m_qa.caffeineHasDeadline = false;
        }
    }
    SendCaffeineStateToLoader(enabled);
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::CopyPaletteColor(int slotIndex) {
    std::wstring hexText;
    std::wstring copyFormatStr;
    uint32_t rgb24 = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const int clamped = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
        hexText = m_config.colorPalette[static_cast<size_t>(clamped)];
        copyFormatStr = m_config.eyedropperCopyFormat;
    }
    if (hexText.empty() || !TryParseHexColorRgb(hexText, rgb24)) {
        return;
    }
    const std::wstring formattedCopy = FormatColorValue(rgb24, ParseEyedropperColorFormat(copyFormatStr));
    ContextMenuHandler::CopyTextToClipboard(formattedCopy);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.dialMode = DialMode::Origin;
        m_qa.feedbackText = hexText;
        m_qa.feedbackHasColorDot = true;
        m_qa.feedbackColorRgb = rgb24;
        m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::RequestStartEyedropper(int slotIndex, bool hasClockException, int wheelEnterDir) {
    UClockConfig cfg;
    double slotW = 100.0;
    const int targetSlot = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        cfg = m_config;
        m_qa.dialMode = DialMode::SelectEyedropper;
        m_qa.paletteIndex = targetSlot;
        m_qa.eyedropperOverlayActive = true;
        m_qa.wheelDeltaAccum = 0;
        if (!m_bindings.empty() && m_bindings.front() && m_bindings.front()->fixedSlotWidth > 20.0) {
            slotW = m_bindings.front()->fixedSlotWidth;
        }
    }

    // 時計クリック例外判定用の物理スクリーン矩形を算出
    RECT clockRc{};
    const bool validClockRc = hasClockException && EstimateClockScreenRectAtCursor(slotW, clockRc);

    SyncHintTooltip(L"");
    RefreshAllBindingsOnUiThread();
    SendStartEyedropperToLoader(
        targetSlot,
        cfg.eyedropperAutoCopy,
        cfg.eyedropperLoop,
        cfg.eyedropperShowMagnifier,
        static_cast<int32_t>(ParseEyedropperColorFormat(cfg.eyedropperCopyFormat)),
        wheelEnterDir,
        validClockRc,
        clockRc,
        cfg.colorPalette);
}

void ClockVisualController::NotifyEyedropperSlotChanged(int slotIndex) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_qa.eyedropperOverlayActive) {
            return;
        }
        m_qa.dialMode = DialMode::SelectEyedropper;
        m_qa.paletteIndex = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::NotifyEyedropperResult(int resultMode, int slotIndex, uint32_t rgb24, const std::wstring& hexText) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.eyedropperOverlayActive = false;
        m_qa.dialMode = DialMode::Origin;
        m_qa.wheelDeltaAccum = 0;
        if (resultMode == 0 && m_qa.dialDirection != 0) {
            // パレット1から逆戻しキャンセルした余韻で反対方向アクションへ突き抜けるのを防止
            m_qa.originStopBlockedDir = -m_qa.dialDirection;
            m_qa.originStopUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        }
        if (resultMode != 0 && !hexText.empty()) {
            if (resultMode == 1) {
                const int idx = std::clamp(slotIndex, 0, kColorPaletteSlots - 1);
                m_config.colorPalette[static_cast<size_t>(idx)] = hexText;
            }
            m_qa.feedbackText = hexText;
            m_qa.feedbackHasColorDot = true;
            m_qa.feedbackColorRgb = rgb24;
            m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
        }
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::RequestStartWindowPin() {
    SyncHintTooltip(L"");
    SendStartWindowPinToLoader();
}

void ClockVisualController::RequestUnpinWindow(uint64_t hwndValue) {
    SyncHintTooltip(L"");
    ipc::SendUnpinWindowCommand(hwndValue);
}

void ClockVisualController::NotifyWindowPinResult(int resultMode, const std::vector<PinnedWindowInfo>& pinnedWindows) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pinnedWindows = pinnedWindows;
        m_qa.pinnedWindowCount = static_cast<int>(pinnedWindows.size());
        if (resultMode == 1 || resultMode == 2 || resultMode == 3 || resultMode == 4) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.feedbackHasColorDot = false;
            if (resultMode == 1) {
                m_qa.feedbackText = L"ピン留め ON";
            } else if (resultMode == 2) {
                m_qa.feedbackText = L"ピン留め OFF";
            } else if (resultMode == 4) {
                m_qa.feedbackText = L"ピン留め上限です";
            } else {
                m_qa.feedbackText = L"権限不足で変更不可";
            }
            m_qa.feedbackUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        }
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::RequestConfirmOrCancelTimer(const UClockConfig& cfg) {
    int remainSec = 0;
    bool running = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        running = m_qa.timerRunning;
        if (running) {
            remainSec = static_cast<int>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    m_qa.timerEndTime - std::chrono::steady_clock::now()).count()) + 1;
            if (remainSec < 0) remainSec = 0;
        }
        m_qa.dialMode = DialMode::Origin;
        m_qa.lastInspectClickTick = 0;
    }

    if (!running) {
        RefreshAllBindingsOnUiThread();
        return;
    }

    if (cfg.confirmTimerCancel) {
        // explorer.exe をブロックしないようローダー側で確認ダイアログを表示
        RefreshAllBindingsOnUiThread();
        NotifyLoaderWithSharedState(0, remainSec, ipc::LoaderCommandKind::ConfirmCancelTimer);
    } else {
        CancelPomodoroTimer(true);
    }
}

void ClockVisualController::HandleWheelInput(int delta, const UClockConfig& cfg) {
    if (delta == 0) return;

    const WheelActionKind upAct = ParseWheelActionKind(cfg.wheelUpAction);
    const WheelActionKind downAct = ParseWheelActionKind(cfg.wheelDownAction);
    const int step = std::clamp(cfg.wheelStepMinutes, 1, 60);
    const int threshold = std::clamp(cfg.chargeThreshold, 60, 2400);
    const int slotCount = std::clamp(
        static_cast<int>(cfg.snippetSlots.size()),
        kMinSnippetSlots,
        kMaxSnippetSlots);
    const int dir = (delta > 0) ? 1 : -1;
    const int absDelta = std::abs(delta);
    auto accumulateWithReverseReset = [](int& accum, int signedDelta) {
        if (signedDelta == 0) return;
        if ((accum > 0 && signedDelta < 0) || (accum < 0 && signedDelta > 0)) {
            accum = 0;
        }
        accum += signedDelta;
    };

    std::wstring shortcutToFire;
    bool caffeineStateChanged = false;
    bool newCaffeineState = false;
    bool startEyedropperNow = false;
    int startEyedropperDir = 0;
    bool startWindowPinNow = false;

    auto tryTriggerCharge = [&](ChargeKind kind) {
        m_qa.chargeDelta = threshold;
        m_qa.chargeLockedUntilExit = cfg.chargePreventRepeat;
        m_qa.chargeLockedDir = cfg.chargePreventRepeat ? m_qa.dialDirection : 0;
        m_qa.chargeBurstActive = true;
        m_qa.burstChargeKind = kind;
        m_qa.chargeBurstStartTime = std::chrono::steady_clock::now();
        if (kind == ChargeKind::Shortcut) {
            shortcutToFire = cfg.shortcutKeys;
        } else if (kind == ChargeKind::Caffeine) {
            m_qa.caffeineEnabled = !m_qa.caffeineEnabled;
            m_qa.burstCaffeineTurnedOn = m_qa.caffeineEnabled;
            if (m_qa.caffeineEnabled && cfg.caffeineMaxMinutes > 0) {
                m_qa.caffeineHasDeadline = true;
                m_qa.caffeineEndTime = std::chrono::steady_clock::now() +
                    std::chrono::minutes(cfg.caffeineMaxMinutes);
            } else {
                m_qa.caffeineHasDeadline = false;
            }
            caffeineStateChanged = true;
            newCaffeineState = m_qa.caffeineEnabled;
        } else if (kind == ChargeKind::WindowPin) {
            startWindowPinNow = true;
        }
    };

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = true;
        m_qa.pendingSingleClick = false;
        m_qa.pendingSingleClickTick = 0;
        m_qa.timerFinishedBlink = false;
        m_qa.feedbackText.clear();
        m_qa.feedbackHasColorDot = false;

        bool blockedAtOrigin = false;
        auto enterOriginWithStopper = [&](int blockDir) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.wheelDeltaAccum = 0;
            m_qa.originStopBlockedDir = blockDir;
            m_qa.originStopUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        };

        const bool chargeDirLocked =
            cfg.chargePreventRepeat &&
            m_qa.chargeLockedUntilExit &&
            (m_qa.chargeLockedDir == 0 || m_qa.chargeLockedDir == dir);

        if (m_qa.dialMode == DialMode::Origin) {
            const auto now = std::chrono::steady_clock::now();
            if (m_qa.originStopBlockedDir != 0) {
                if (dir == m_qa.originStopBlockedDir && now < m_qa.originStopUntil) {
                    // 連続スワイプの余韻が続いている間は原点でピタッと止め続ける（スライディング延長）
                    m_qa.originStopUntil = now + std::chrono::milliseconds(260);
                    m_qa.wheelDeltaAccum = 0;
                    blockedAtOrigin = true;
                } else {
                    m_qa.originStopBlockedDir = 0;
                }
            }

            if (!blockedAtOrigin) {
                const WheelActionKind target = (dir > 0) ? upAct : downAct;
                if (target == WheelActionKind::Shortcut ||
                    target == WheelActionKind::Caffeine ||
                    target == WheelActionKind::WindowPin) {
                    // チャージ式は細かい delta（高精度タッチパッド含む）をそのまま累積する
                    m_qa.wheelDeltaAccum = 0;
                    if (!m_qa.chargeBurstActive && !chargeDirLocked) {
                        ChargeKind kind = ChargeKind::Shortcut;
                        if (target == WheelActionKind::Caffeine) {
                            kind = ChargeKind::Caffeine;
                        } else if (target == WheelActionKind::WindowPin) {
                            kind = ChargeKind::WindowPin;
                        }
                        m_qa.dialDirection = dir;
                        m_qa.dialMode = DialMode::ChargeAction;
                        m_qa.activeChargeKind = kind;
                        m_qa.chargeDelta = absDelta;
                        if (m_qa.chargeDelta >= threshold) {
                            tryTriggerCharge(kind);
                        }
                    }
                } else if (target != WheelActionKind::None) {
                    // ステップ式（タイマー・定型テキスト・スポイト）は累積絶対値 120 で 1 ピッチ確定（余りは保持）
                    accumulateWithReverseReset(m_qa.wheelDeltaAccum, delta);
                    if (std::abs(m_qa.wheelDeltaAccum) >= 120) {
                        const int rem = std::abs(m_qa.wheelDeltaAccum) - 120;
                        if (target == WheelActionKind::Timer) {
                            m_qa.dialDirection = dir;
                            if (m_qa.timerRunning) {
                                m_qa.wheelDeltaAccum = 0;
                                m_qa.dialMode = DialMode::InspectRemaining;
                                m_qa.lastInspectClickTick = 0;
                            } else {
                                m_qa.dialMode = DialMode::SelectTimer;
                                m_qa.dialMinutes = step;
                                m_qa.wheelDeltaAccum = rem;
                                while (m_qa.wheelDeltaAccum >= 120) {
                                    m_qa.wheelDeltaAccum -= 120;
                                    m_qa.dialMinutes = std::min(180, m_qa.dialMinutes + step);
                                }
                            }
                        } else if (target == WheelActionKind::Snippet) {
                            m_qa.dialDirection = dir;
                            m_qa.dialMode = DialMode::SelectSnippet;
                            m_qa.snippetIndex = 0;
                            m_qa.snippetCopiedHintUntil = {};
                            m_qa.wheelDeltaAccum = rem;
                            while (m_qa.wheelDeltaAccum >= 120) {
                                m_qa.wheelDeltaAccum -= 120;
                                if (m_qa.snippetIndex + 1 < slotCount) {
                                    ++m_qa.snippetIndex;
                                } else if (cfg.snippetLoop && slotCount > 1) {
                                    m_qa.snippetIndex = 0;
                                }
                            }
                        } else if (target == WheelActionKind::Eyedropper) {
                            // スポイト方向へスクロールした瞬間に自動で抽出モード（オーバーレイ）を開始する
                            m_qa.dialDirection = dir;
                            m_qa.wheelDeltaAccum = 0;
                            m_qa.dialMode = DialMode::SelectEyedropper;
                            m_qa.paletteIndex = 0;
                            startEyedropperNow = true;
                            startEyedropperDir = dir;
                        }
                    }
                } else {
                    m_qa.wheelDeltaAccum = 0;
                }
            }
        } else if (m_qa.dialMode == DialMode::SelectTimer) {
            const int signedDelta = (dir == m_qa.dialDirection) ? absDelta : -absDelta;
            accumulateWithReverseReset(m_qa.wheelDeltaAccum, signedDelta);
            while (m_qa.wheelDeltaAccum >= 120) {
                m_qa.wheelDeltaAccum -= 120;
                m_qa.dialMinutes = std::min(180, m_qa.dialMinutes + step);
            }
            while (m_qa.wheelDeltaAccum <= -120) {
                m_qa.wheelDeltaAccum += 120;
                if (m_qa.dialMinutes > step) {
                    m_qa.dialMinutes -= step;
                } else {
                    m_qa.dialMinutes = 0;
                    enterOriginWithStopper(dir);
                    break;
                }
            }
        } else if (m_qa.dialMode == DialMode::InspectRemaining) {
            if (dir != m_qa.dialDirection) {
                accumulateWithReverseReset(m_qa.wheelDeltaAccum, -absDelta);
                if (m_qa.wheelDeltaAccum <= -120) {
                    m_qa.lastInspectClickTick = 0;
                    enterOriginWithStopper(dir);
                }
            } else {
                m_qa.wheelDeltaAccum = 0;
            }
        } else if (m_qa.dialMode == DialMode::SelectSnippet) {
            const int signedDelta = (dir == m_qa.dialDirection) ? absDelta : -absDelta;
            accumulateWithReverseReset(m_qa.wheelDeltaAccum, signedDelta);
            while (m_qa.wheelDeltaAccum >= 120) {
                m_qa.wheelDeltaAccum -= 120;
                m_qa.snippetCopiedHintUntil = {};
                if (m_qa.snippetIndex + 1 < slotCount) {
                    ++m_qa.snippetIndex;
                } else if (cfg.snippetLoop && slotCount > 1) {
                    m_qa.snippetIndex = 0;
                }
            }
            while (m_qa.wheelDeltaAccum <= -120) {
                m_qa.wheelDeltaAccum += 120;
                m_qa.snippetCopiedHintUntil = {};
                if (m_qa.snippetIndex > 0) {
                    --m_qa.snippetIndex;
                } else {
                    enterOriginWithStopper(dir);
                    break;
                }
            }
        } else if (m_qa.dialMode == DialMode::ChargeAction) {
            if (!m_qa.chargeBurstActive && !chargeDirLocked) {
                const bool sameDir = (dir == m_qa.dialDirection);
                m_qa.chargeDelta += sameDir ? absDelta : -absDelta;
                if (m_qa.chargeDelta <= 0) {
                    m_qa.chargeDelta = 0;
                    m_qa.activeChargeKind = ChargeKind::None;
                    enterOriginWithStopper(dir);
                } else if (m_qa.chargeDelta >= threshold) {
                    tryTriggerCharge(m_qa.activeChargeKind);
                }
            }
        } else if (m_qa.dialMode == DialMode::SelectEyedropper) {
            // 稼働中のパレット切替・逆戻しキャンセルはローダー側スポイトフックで処理する
        }

        if (blockedAtOrigin) {
            return;
        }
    }

    if (startEyedropperNow) {
        RequestStartEyedropper(0, true, startEyedropperDir);
        return;
    }
    if (!shortcutToFire.empty()) {
        SendExecuteShortcutToLoader(shortcutToFire);
    }
    if (caffeineStateChanged) {
        SendCaffeineStateToLoader(newCaffeineState);
    }
    if (startWindowPinNow) {
        SendStartWindowPinToLoader();
    }
    RefreshAllBindingsOnUiThread();
}

void ClockVisualController::HandlePointerEntered() {
    bool shouldWakeTick = false;
    double slotW = 100.0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = true;
        m_qa.hoverStartTime = std::chrono::steady_clock::now();
        shouldWakeTick = (m_qa.caffeineEnabled || m_qa.pinnedWindowCount > 0);
        if (!m_bindings.empty() && m_bindings.front() && m_bindings.front()->fixedSlotWidth > 20.0) {
            slotW = m_bindings.front()->fixedSlotWidth;
        }
    }
    RECT hoverRc{};
    const bool validRc = EstimateClockScreenRectAtCursor(slotW, hoverRc);
    SendClockHoverStateToLoader(true, validRc ? &hoverRc : nullptr);
    if (shouldWakeTick) {
        RefreshAllBindingsOnUiThread();
    }
}

void ClockVisualController::HandlePointerExited() {
    bool changed = false;
    bool firePendingSingleClick = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.pointerOverClock = false;
        m_qa.hoverStartTime = {};
        if (m_qa.pendingSingleClick) {
            m_qa.pendingSingleClick = false;
            m_qa.pendingSingleClickTick = 0;
            firePendingSingleClick = true;
        }
        // カーソル離脱でチャージ発火ロックを解除し、通常時計へ自動復帰
        // ※ スポイトオーバーレイ稼働中はパレット表示を維持するため Origin へ戻さない
        m_qa.chargeLockedUntilExit = false;
        m_qa.chargeLockedDir = 0;
        m_qa.chargeBurstActive = false;
        m_qa.chargeDelta = 0;
        m_qa.activeChargeKind = ChargeKind::None;
        m_qa.wheelDeltaAccum = 0;
        m_qa.pendingTouchpadDelta = 0;
        m_qa.originStopBlockedDir = 0;
        m_qa.originStopUntil = {};
        if (!m_qa.eyedropperOverlayActive &&
            (m_qa.dialMode != DialMode::Origin || m_qa.caffeineEnabled || m_qa.pinnedWindowCount > 0)) {
            m_qa.dialMode = DialMode::Origin;
            m_qa.dialMinutes = 0;
            m_qa.lastInspectClickTick = 0;
            m_qa.snippetCopiedHintUntil = {};
            changed = true;
        }
    }
    if (firePendingSingleClick) {
        StopDeferredSingleClickTimerOnUiThread();
        SendExecuteShortcutToLoader(L"Win+N");
    }
    SendClockHoverStateToLoader(false);
    if (changed) {
        RefreshAllBindingsOnUiThread();
    }
}

LRESULT CALLBACK ClockVisualController::UiThreadMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        if (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONDBLCLK || wParam == WM_LBUTTONUP) {
            std::shared_ptr<ClockVisualController> controller;
            {
                std::lock_guard<std::mutex> lock(g_mouseHookSlotMutex);
                controller = g_mouseHookController.lock();
            }
            if (controller) {
                if (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONDBLCLK) {
                    if (controller->TryConsumeLeftMouseDown()) {
                        // ボタンへ渡る前に Win32 レベルで左クリックを完全遮断（通知センター抑止）
                        return 1;
                    }
                } else if (wParam == WM_LBUTTONUP) {
                    if (controller->TryConsumeLeftMouseUp()) {
                        return 1;
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

void ClockVisualController::NotifyTouchpadWheel(int delta) {
    if (m_shuttingDown.load() || m_suspended.load() || delta == 0) {
        return;
    }

    coreui::CoreDispatcher disp{ nullptr };
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_qa.eyedropperOverlayActive) {
            return;
        }
        // XAML PointerWheelChanged が直近 100ms 以内に処理済みなら二重発火を防止する
        const auto now = std::chrono::steady_clock::now();
        if (m_qa.lastXamlWheelTime.time_since_epoch().count() != 0 &&
            (now - m_qa.lastXamlWheelTime) < std::chrono::milliseconds(100)) {
            return;
        }

        // 高頻度 120Hz パケットを UI スレッドキューへ溢れさせないよう 1 本の RunAsync へ合体する
        m_qa.pendingTouchpadDelta += delta;
        if (m_qa.touchpadDispatchPending) {
            return;
        }
        for (const auto& b : m_bindings) {
            if (b && b->dispatcher) {
                disp = b->dispatcher;
                break;
            }
        }
        if (!disp) {
            m_qa.pendingTouchpadDelta = 0;
            return;
        }
        m_qa.touchpadDispatchPending = true;
    }

    auto weakSelf = weak_from_this();
    try {
        disp.RunAsync(coreui::CoreDispatcherPriority::Normal, [weakSelf]() {
            auto self = weakSelf.lock();
            if (!self) return;

            int batchedDelta = 0;
            bool eyedropperActive = false;
            {
                std::lock_guard<std::mutex> lock(self->m_mutex);
                batchedDelta = self->m_qa.pendingTouchpadDelta;
                self->m_qa.pendingTouchpadDelta = 0;
                self->m_qa.touchpadDispatchPending = false;
                eyedropperActive = self->m_qa.eyedropperOverlayActive;
            }
            if (!eyedropperActive && batchedDelta != 0) {
                self->TryHandleUiThreadMouseWheel(batchedDelta);
            }
        });
    } catch (...) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_qa.touchpadDispatchPending = false;
        m_qa.pendingTouchpadDelta = 0;
    }
}

bool ClockVisualController::TryHandleUiThreadMouseWheel(int delta) {
    if (m_shuttingDown.load() || m_suspended.load() || delta == 0) {
        return false;
    }

    DialMode dialMode = DialMode::Origin;
    UClockConfig latestCfg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        dialMode = m_qa.dialMode;
        latestCfg = m_config;
    }

    const bool upEnabled = ParseWheelActionKind(latestCfg.wheelUpAction) != WheelActionKind::None;
    const bool downEnabled = ParseWheelActionKind(latestCfg.wheelDownAction) != WheelActionKind::None;
    if (!upEnabled && !downEnabled && dialMode == DialMode::Origin) {
        return false;
    }

    HandleWheelInput(delta, latestCfg);
    return true;
}

void ClockVisualController::StartDeferredSingleClickTimerOnUiThread() {
    std::shared_ptr<ClockBinding> targetBinding;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_bindings.empty()) {
            targetBinding = m_bindings.front();
        }
    }
    if (!targetBinding) return;

    try {
        if (targetBinding->singleClickDelayTimer) {
            targetBinding->singleClickDelayTimer.Stop();
            targetBinding->singleClickDelayTimer = nullptr;
        }
        xaml::DispatcherTimer dt;
        dt.Interval(std::chrono::milliseconds(220));
        auto weakSelf = weak_from_this();
        std::weak_ptr<ClockBinding> weakBinding = targetBinding;
        dt.Tick([weakSelf, weakBinding](const auto&, const auto&) {
            try {
                if (auto b = weakBinding.lock()) {
                    if (b->singleClickDelayTimer) {
                        b->singleClickDelayTimer.Stop();
                        b->singleClickDelayTimer = nullptr;
                    }
                }
                auto self = weakSelf.lock();
                if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;

                bool shouldFireSingle = false;
                {
                    std::lock_guard<std::mutex> lock(self->m_mutex);
                    if (self->m_qa.pendingSingleClick) {
                        self->m_qa.pendingSingleClick = false;
                        self->m_qa.pendingSingleClickTick = 0;
                        shouldFireSingle = (self->m_qa.dialMode == DialMode::Origin);
                    }
                }
                if (shouldFireSingle) {
                    // 220ms 以内に 2 回目のクリックが来なかったため通常の通知センター開閉を実行
                    SendExecuteShortcutToLoader(L"Win+N");
                }
            } catch (...) {
            }
        });
        targetBinding->singleClickDelayTimer = dt;
        dt.Start();
    } catch (...) {
    }
}

void ClockVisualController::StopDeferredSingleClickTimerOnUiThread() {
    std::vector<std::shared_ptr<ClockBinding>> snapshot;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        snapshot = m_bindings;
    }
    for (const auto& b : snapshot) {
        if (!b) continue;
        try {
            if (b->singleClickDelayTimer) {
                b->singleClickDelayTimer.Stop();
                b->singleClickDelayTimer = nullptr;
            }
        } catch (...) {
        }
    }
}

bool ClockVisualController::TryConsumeLeftMouseDown() {
    UClockConfig cfg;
    DialMode mode = DialMode::Origin;
    int minutesToStart = 0;
    int snippetIdxToCopy = 0;
    bool wasBlinking = false;
    bool inspectDoubleClicked = false;
    bool originDoubleClicked = false;
    bool scheduleDeferredSingle = false;
    coreui::CoreDispatcher disp{ nullptr };

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // コンテキストメニュー表示中はメニュー項目の左クリックを絶対に横取りしない
        for (const auto& b : m_bindings) {
            if (b && b->activeMenuFlyout) {
                return false;
            }
        }
        cfg = m_config;
        if (!m_bindings.empty() && m_bindings.front()) {
            disp = m_bindings.front()->dispatcher;
        }

        if (m_qa.timerFinishedBlink && m_qa.pointerOverClock) {
            m_qa.timerFinishedBlink = false;
            m_qa.pendingSingleClick = false;
            m_qa.pendingSingleClickTick = 0;
            m_qa.suppressNextLeftUp = true;
            wasBlinking = true;
        } else {
            mode = m_qa.dialMode;
            if (mode == DialMode::Origin) {
                // 「ダブルクリック時の操作を優先させる」ON 時は 1 回目の左クリックを 220ms 保留して通知センター起動を緩和
                if (cfg.doubleClickSuppressNotification &&
                    _wcsicmp(cfg.doubleClickAction.c_str(), L"None") != 0 &&
                    m_qa.pointerOverClock) {
                    const ULONGLONG nowTick = GetTickCount64();
                    if (m_qa.pendingSingleClick && (nowTick - m_qa.pendingSingleClickTick) <= 220) {
                        m_qa.pendingSingleClick = false;
                        m_qa.pendingSingleClickTick = 0;
                        m_qa.suppressNextLeftUp = true;
                        originDoubleClicked = true;
                    } else {
                        m_qa.pendingSingleClick = true;
                        m_qa.pendingSingleClickTick = nowTick;
                        m_qa.suppressNextLeftUp = true;
                        scheduleDeferredSingle = true;
                    }
                }
            } else if (mode == DialMode::SelectTimer) {
                minutesToStart = m_qa.dialMinutes;
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::SelectSnippet) {
                snippetIdxToCopy = m_qa.snippetIndex;
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::ChargeAction) {
                // チャージ中の左クリックはキャンセルして原点へ戻す（通知センター抑止）
                m_qa.dialMode = DialMode::Origin;
                m_qa.chargeDelta = 0;
                m_qa.activeChargeKind = ChargeKind::None;
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::SelectEyedropper) {
                // スポイト稼働中の割り込みクリックは通知センター誤起動を抑止するのみ
                m_qa.suppressNextLeftUp = true;
            } else if (mode == DialMode::InspectRemaining) {
                m_qa.suppressNextLeftUp = true;
                const ULONGLONG nowTick = GetTickCount64();
                const ULONGLONG dblMs = static_cast<ULONGLONG>(GetDoubleClickTime());
                if (m_qa.lastInspectClickTick != 0 && (nowTick - m_qa.lastInspectClickTick) <= dblMs) {
                    m_qa.lastInspectClickTick = 0;
                    inspectDoubleClicked = true;
                } else {
                    m_qa.lastInspectClickTick = nowTick;
                }
            }
        }
    }

    if (!wasBlinking && mode == DialMode::Origin && !originDoubleClicked && !scheduleDeferredSingle) {
        return false;
    }

    // フック内から直接重い処理を行わず、同じ UI スレッドへ非同期ディスパッチして即座にクリックを遮断
    auto weakSelf = weak_from_this();
    auto executeAction = [weakSelf, cfg, mode, minutesToStart, snippetIdxToCopy, wasBlinking,
                          inspectDoubleClicked, originDoubleClicked, scheduleDeferredSingle]() {
        try {
            auto self = weakSelf.lock();
            if (!self || self->m_shuttingDown.load() || self->m_suspended.load()) return;

            if (wasBlinking) {
                self->StopDeferredSingleClickTimerOnUiThread();
                self->RefreshAllBindingsOnUiThread();
                return;
            }
            if (originDoubleClicked) {
                self->StopDeferredSingleClickTimerOnUiThread();
                self->HandleDoubleTapped(cfg);
                return;
            }
            if (scheduleDeferredSingle) {
                self->StartDeferredSingleClickTimerOnUiThread();
                return;
            }
            if (mode == DialMode::SelectTimer && minutesToStart > 0) {
                self->StartPomodoroTimer(minutesToStart);
                return;
            }
            if (mode == DialMode::SelectSnippet) {
                self->PerformCopySnippet(cfg, snippetIdxToCopy);
                return;
            }
            if (mode == DialMode::ChargeAction) {
                self->RefreshAllBindingsOnUiThread();
                return;
            }
            if (mode == DialMode::SelectEyedropper) {
                return;
            }
            if (mode == DialMode::InspectRemaining && inspectDoubleClicked) {
                self->RequestConfirmOrCancelTimer(cfg);
            }
        } catch (...) {
        }
    };

    if (disp) {
        try {
            disp.RunAsync(coreui::CoreDispatcherPriority::High, executeAction);
        } catch (...) {
            executeAction();
        }
    } else {
        executeAction();
    }

    return true;
}

bool ClockVisualController::TryConsumeLeftMouseUp() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_qa.suppressNextLeftUp) {
        m_qa.suppressNextLeftUp = false;
        return true;
    }
    return false;
}

void ClockVisualController::HandleDoubleTapped(const UClockConfig& cfg) {
    DialMode mode = DialMode::Origin;
    bool curCaffeine = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        mode = m_qa.dialMode;
        curCaffeine = m_qa.caffeineEnabled;
    }
    // ダイヤル操作中・残り時間表示中はマウスフック側で処理済み
    if (mode != DialMode::Origin) {
        return;
    }

    if (_wcsicmp(cfg.doubleClickAction.c_str(), L"OpenSettings") == 0) {
        HANDLE hOpenSettings = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc::kOpenSettingsEventName);
        if (hOpenSettings) {
            SetEvent(hOpenSettings);
            CloseHandle(hOpenSettings);
        } else {
            ShellExecuteW(nullptr, L"open", m_iniPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"CopySnippet") == 0) {
        PerformCopySnippet(cfg, 0, true);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"StartTimer") == 0) {
        StartPomodoroTimer(cfg.timerMinutes);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"ExecuteShortcut") == 0) {
        SendExecuteShortcutToLoader(cfg.shortcutKeys);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"ToggleCaffeine") == 0) {
        SetCaffeineEnabled(!curCaffeine);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"StartEyedropper") == 0) {
        // ダブルクリック起動時は空きスロット優先、すべて埋まっていればスロット1(0)へ格納
        int slotIdx = 0;
        for (int i = 0; i < kColorPaletteSlots; ++i) {
            if (cfg.colorPalette[static_cast<size_t>(i)].empty()) {
                slotIdx = i;
                break;
            }
        }
        RequestStartEyedropper(slotIdx, true, 0);
    } else if (_wcsicmp(cfg.doubleClickAction.c_str(), L"StartWindowPin") == 0) {
        RequestStartWindowPin();
    }
}

void ClockVisualController::RequestCancelTimer() {
    CancelPomodoroTimer(true);
}

} // namespace uclock::core
