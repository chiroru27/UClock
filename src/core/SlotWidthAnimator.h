#pragma once

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Xaml.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

namespace uclock::core {

// タスクバー時計スロットの横幅トランジション（広がる・縮む双方向 60fps イーズアウト）と
// アクション表示中の下限幅ロックを一元管理する共通モジュール
class SlotWidthAnimator {
public:
    using Clock = std::chrono::steady_clock;

    // Windows 本体の「アニメーション効果」設定 (SPI_GETCLIENTAREAANIMATION) を取得
    static bool IsOsAnimationEnabled() {
        BOOL enabled = TRUE;
        if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &enabled, 0)) {
            return enabled != FALSE;
        }
        return true;
    }

    // 現在の視覚的なスロット実幅を取得（アニメーション中なら補間中の現在幅を返す）
    double GetEffectiveWidth(const winrt::Windows::UI::Xaml::FrameworkElement& slotFe) const {
        if (m_animActive && m_currentW > 20.0) {
            return m_currentW;
        }
        if (slotFe) {
            const double actual = slotFe.ActualWidth();
            if (actual > 20.0) {
                return actual;
            }
        }
        return (m_actionLockW > 20.0) ? m_actionLockW : m_normalSlotW;
    }

    // 余白確保 OFF 時の素の通常時計幅を記録
    void RecordNormalSlotWidth(double width) {
        if (width > 20.0) {
            m_normalSlotW = width;
        }
    }

    double NormalSlotWidth() const { return m_normalSlotW; }
    bool IsAnimating() const { return m_animActive; }
    bool IsActionLocked() const { return m_actionLocked; }
    double ActionLockWidth() const { return m_actionLockW; }

    // すべての幅オーバーライド・ロック・履歴をクリア（書式リセット・終了原状回復用）
    void Reset(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth,
        bool clearNormalWidth = true) {
        m_animActive = false;
        m_currentW = 0.0;
        m_targetW = 0.0;
        m_lastTickTime = {};
        m_actionLocked = false;
        m_actionLockW = 0.0;
        if (clearNormalWidth) {
            m_normalSlotW = 0.0;
        }
        if (slotFe) {
            slotFe.ClearValue(winrt::Windows::UI::Xaml::FrameworkElement::WidthProperty());
            RestoreOrigMinWidth(slotFe, origMinWidth);
        }
    }

    // アクション表示中（チャージ・スニペット・スポイト・タイマー調整／残り時間等）の下限幅をロックし、
    // 直前の時計幅より狭く縮んでカクつくのを防ぐ
    void LockActionMinWidth(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth,
        double preferredMinWidth) {
        if (!slotFe) return;

        // アニメーション進行中なら現在幅を引き継いで確定してから下限ロックへ移行
        double baseW = GetEffectiveWidth(slotFe);
        if (m_animActive) {
            m_animActive = false;
            m_lastTickTime = {};
            slotFe.ClearValue(winrt::Windows::UI::Xaml::FrameworkElement::WidthProperty());
        }

        double lockW = std::max({ m_normalSlotW, m_actionLockW, preferredMinWidth, baseW });
        if (lockW <= 20.0) {
            RestoreOrigMinWidth(slotFe, origMinWidth);
            return;
        }

        m_actionLocked = true;
        m_actionLockW = lockW;
        if (std::abs(slotFe.MinWidth() - lockW) > 0.5) {
            slotFe.MinWidth(lockW);
        }
    }

    // アクションロック状態を解除（MinWidth も標準へ戻す）
    void ClearActionLock(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth) {
        m_actionLocked = false;
        m_actionLockW = 0.0;
        if (slotFe && !m_animActive) {
            RestoreOrigMinWidth(slotFe, origMinWidth);
        }
    }

    // テキスト・スタイル更新直後の自然幅を計測し、fromWidth と 1.5px 以上差があれば
    // 双方向（広がる・縮む）の 60fps イーズアウト遷移を開始する
    // keepLockAfterFinish が true の場合、完了後も最終幅を下限ロックとして維持する（一時表示用）
    bool BeginMeasureAndTransition(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth,
        double fromWidth,
        double minTargetWidth,
        bool keepLockAfterFinish,
        Clock::time_point now) {
        if (!slotFe || fromWidth <= 20.0) {
            return false;
        }

        try {
            // 計測前に一時的な幅制限を外して XAML の純粋な希望幅を取得する
            slotFe.ClearValue(winrt::Windows::UI::Xaml::FrameworkElement::WidthProperty());
            RestoreOrigMinWidth(slotFe, origMinWidth);
            slotFe.Measure(winrt::Windows::Foundation::Size{
                std::numeric_limits<float>::infinity(),
                std::numeric_limits<float>::infinity() });
            const double measuredW = static_cast<double>(slotFe.DesiredSize().Width);
            const double targetW = std::max(measuredW, minTargetWidth);

            m_keepLockAfterFinish = keepLockAfterFinish;
            if (keepLockAfterFinish && targetW > 20.0) {
                m_actionLocked = true;
                m_actionLockW = targetW;
            }

            if (!IsOsAnimationEnabled() || targetW <= 20.0 || std::abs(targetW - fromWidth) <= 1.5) {
                // OS アニメーション無効時または微小差はアニメーションせず即確定
                m_animActive = false;
                m_currentW = targetW;
                m_targetW = targetW;
                m_lastTickTime = {};
                if (keepLockAfterFinish && targetW > 20.0) {
                    slotFe.MinWidth(targetW);
                } else if (minTargetWidth > 20.0) {
                    slotFe.MinWidth(minTargetWidth);
                }
                return false;
            }

            // 広がる方向でも旧幅から滑らかに伸びるよう、アニメ中は MinWidth を外し Width のみで制御する
            m_animActive = true;
            m_currentW = fromWidth;
            m_targetW = targetW;
            m_lastTickTime = now;
            slotFe.Width(fromWidth);
            return true;
        } catch (...) {
            m_animActive = false;
            return false;
        }
    }

    // 1 フレーム進める（継続中なら true -> 60fps 維持、完了または非アクティブなら false）
    bool Step(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth,
        bool reserveBadgeSpace,
        double fixedSlotWidth,
        Clock::time_point now) {
        if (!m_animActive) {
            return false;
        }
        if (!slotFe) {
            m_animActive = false;
            return false;
        }

        double dtMs = 16.0;
        if (m_lastTickTime.time_since_epoch().count() > 0) {
            dtMs = static_cast<double>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - m_lastTickTime).count());
            dtMs = std::clamp(dtMs, 1.0, 60.0);
        }
        m_lastTickTime = now;

        const double diff = m_targetW - m_currentW;
        if (std::abs(diff) <= 0.4) {
            Finish(slotFe, origMinWidth, reserveBadgeSpace, fixedSlotWidth);
            return false;
        }

        // 時定数 55ms の指数イーズアウト（約 180〜220ms で滑らかに収束）
        const double alpha = 1.0 - std::exp(-dtMs / 55.0);
        m_currentW += diff * alpha;
        slotFe.Width(std::max(1.0, m_currentW));
        return true;
    }

    // アニメーションを終了して Width 制限を解除し、適切な MinWidth 状態へ着地させる
    void Finish(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth,
        bool reserveBadgeSpace,
        double fixedSlotWidth) {
        const bool keepLock = m_keepLockAfterFinish;
        m_animActive = false;
        m_lastTickTime = {};
        m_keepLockAfterFinish = false;

        if (!slotFe) return;

        slotFe.ClearValue(winrt::Windows::UI::Xaml::FrameworkElement::WidthProperty());
        if (reserveBadgeSpace && fixedSlotWidth > 20.0) {
            slotFe.MinWidth(fixedSlotWidth);
        } else if (keepLock && m_actionLocked && m_actionLockW > 20.0) {
            slotFe.MinWidth(m_actionLockW);
        } else {
            RestoreOrigMinWidth(slotFe, origMinWidth);
        }
    }

private:
    static void RestoreOrigMinWidth(
        const winrt::Windows::UI::Xaml::FrameworkElement& slotFe,
        double origMinWidth) {
        if (origMinWidth <= 0.0) {
            slotFe.ClearValue(winrt::Windows::UI::Xaml::FrameworkElement::MinWidthProperty());
        } else {
            slotFe.MinWidth(origMinWidth);
        }
    }

    bool m_animActive = false;
    double m_currentW = 0.0;
    double m_targetW = 0.0;
    Clock::time_point m_lastTickTime{};

    bool m_actionLocked = false;
    bool m_keepLockAfterFinish = false;
    double m_actionLockW = 0.0;
    double m_normalSlotW = 0.0;
};

} // namespace uclock::core
