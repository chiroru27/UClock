#include "loader/TouchpadWatcher.h"
#include "common/Logger.h"

extern "C" {
#include <hidsdi.h>
#include <hidpi.h>
}

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace uclock::loader {

namespace {

constexpr wchar_t kTouchpadWndClass[] = L"UClock_TouchpadRawInput_v1";
constexpr USAGE kHidPageGenericDesktop = 0x01;
constexpr USAGE kHidUsageGenericX = 0x30;
constexpr USAGE kHidUsageGenericY = 0x31;
constexpr USAGE kHidPageDigitizer = 0x0D;
constexpr USAGE kHidUsageDigitizerTouchPad = 0x05;
constexpr USAGE kHidUsageDigitizerTipSwitch = 0x42;
constexpr USAGE kHidUsageDigitizerContactCount = 0x54;

struct ContactSlot {
    USHORT linkCollection = 0;
    LONG xMin = 0;
    LONG xMax = 1;
    LONG yMin = 0;
    LONG yMax = 1;
    bool hasTipSwitch = false;
    bool hasX = false;
    bool hasY = false;
};

struct CachedTouchpadDevice {
    bool valid = false;
    std::vector<BYTE> preparsedBytes;
    ULONG maxDigitizerUsages = 0;
    USHORT contactCountLink = 0;
    bool hasContactCount = false;
    std::vector<ContactSlot> slots;

    PHIDP_PREPARSED_DATA Preparsed() {
        return preparsedBytes.empty()
            ? nullptr
            : reinterpret_cast<PHIDP_PREPARSED_DATA>(preparsedBytes.data());
    }
};

struct TouchpadSession {
    struct NormPoint {
        double x;
        double y;
    };

    std::function<bool()> isClockHovered;
    std::function<void(int)> onWheelDelta;
    std::unordered_map<HANDLE, CachedTouchpadDevice> devices;

    std::vector<NormPoint> frameContacts;
    ULONG expectedContacts = 0;
    ULONG receivedInFrame = 0;

    bool hasPrevTwoFinger = false;
    double prevX = 0.0;
    double prevY = 0.0;
    double fracAccum = 0.0;
    ULONGLONG lastPacketTick = 0;

    ULONGLONG lastScrollDirQueryTick = 0;
    double cachedScrollDirSign = -1.0;

    std::vector<BYTE> rawBuf;
    std::vector<USAGE> usageBuf;
    std::vector<NormPoint> activeContactsBuf;

    void ResetTracking() {
        frameContacts.clear();
        expectedContacts = 0;
        receivedInFrame = 0;
        hasPrevTwoFinger = false;
        fracAccum = 0.0;
    }

    void ProcessCompletedFrame(const std::vector<NormPoint>& activeContacts) {
        if (activeContacts.size() == 2) {
            const double avgX = (activeContacts[0].x + activeContacts[1].x) * 0.5;
            const double avgY = (activeContacts[0].y + activeContacts[1].y) * 0.5;
            const ULONGLONG nowTick = GetTickCount64();

            if (hasPrevTwoFinger && (nowTick - lastPacketTick) <= 180) {
                const double dX = avgX - prevX;
                const double dY = avgY - prevY;
                if (std::abs(dY) <= 0.25 && std::abs(dX) <= 0.25 &&
                    std::abs(dY) >= std::abs(dX) * 0.7 && std::abs(dY) > 0.0005) {
                    const double sign = GetScrollDirectionSign();
                    fracAccum += sign * dY * 1800.0;
                    const int emitDelta = static_cast<int>(std::trunc(fracAccum));
                    if (emitDelta != 0) {
                        fracAccum -= static_cast<double>(emitDelta);
                        if (onWheelDelta) {
                            onWheelDelta(emitDelta);
                        }
                    }
                }
            }

            prevX = avgX;
            prevY = avgY;
            hasPrevTwoFinger = true;
            lastPacketTick = nowTick;
        } else {
            hasPrevTwoFinger = false;
            fracAccum = 0.0;
        }
    }

    double GetScrollDirectionSign() {
        const ULONGLONG now = GetTickCount64();
        if (lastScrollDirQueryTick == 0 || (now - lastScrollDirQueryTick) >= 5000) {
            lastScrollDirQueryTick = now;
            DWORD scrollDir = 1;
            DWORD size = sizeof(scrollDir);
            const LSTATUS st = RegGetValueW(
                HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\PrecisionTouchPad",
                L"ScrollDirection",
                RRF_RT_REG_DWORD,
                nullptr,
                &scrollDir,
                &size);
            if (st == ERROR_SUCCESS && scrollDir == 0) {
                // ScrollDirection=0 (Mac風): 下スワイプ(dY>0)で上スクロール(+delta)
                cachedScrollDirSign = 1.0;
            } else {
                // ScrollDirection=1 (Windows既定): 下スワイプ(dY>0)で下スクロール(-delta)
                cachedScrollDirSign = -1.0;
            }
        }
        return cachedScrollDirSign;
    }

    CachedTouchpadDevice* GetOrLoadDevice(HANDLE hDevice) {
        auto it = devices.find(hDevice);
        if (it != devices.end()) {
            return it->second.valid ? &it->second : nullptr;
        }

        CachedTouchpadDevice dev;
        UINT ppdSize = 0;
        if (GetRawInputDeviceInfoW(hDevice, RIDI_PREPARSEDDATA, nullptr, &ppdSize) != 0 || ppdSize == 0) {
            devices.emplace(hDevice, std::move(dev));
            return nullptr;
        }

        dev.preparsedBytes.resize(ppdSize);
        if (GetRawInputDeviceInfoW(hDevice, RIDI_PREPARSEDDATA, dev.preparsedBytes.data(), &ppdSize) == static_cast<UINT>(-1)) {
            devices.emplace(hDevice, std::move(dev));
            return nullptr;
        }

        PHIDP_PREPARSED_DATA ppd = dev.Preparsed();
        HIDP_CAPS caps{};
        if (!ppd || HidP_GetCaps(ppd, &caps) != HIDP_STATUS_SUCCESS) {
            devices.emplace(hDevice, std::move(dev));
            return nullptr;
        }

        dev.maxDigitizerUsages = HidP_MaxUsageListLength(HidP_Input, kHidPageDigitizer, ppd);

        std::unordered_map<USHORT, ContactSlot> slotMap;

        if (caps.NumberInputButtonCaps > 0) {
            USHORT btnCount = caps.NumberInputButtonCaps;
            std::vector<HIDP_BUTTON_CAPS> btnCaps(btnCount);
            if (HidP_GetButtonCaps(HidP_Input, btnCaps.data(), &btnCount, ppd) == HIDP_STATUS_SUCCESS) {
                for (USHORT i = 0; i < btnCount; ++i) {
                    const auto& bc = btnCaps[i];
                    if (bc.UsagePage != kHidPageDigitizer) continue;
                    const bool isTip = bc.IsRange
                        ? (bc.Range.UsageMin <= kHidUsageDigitizerTipSwitch && kHidUsageDigitizerTipSwitch <= bc.Range.UsageMax)
                        : (bc.NotRange.Usage == kHidUsageDigitizerTipSwitch);
                    if (isTip) {
                        auto& slot = slotMap[bc.LinkCollection];
                        slot.linkCollection = bc.LinkCollection;
                        slot.hasTipSwitch = true;
                    }
                }
            }
        }

        if (caps.NumberInputValueCaps > 0) {
            USHORT valCount = caps.NumberInputValueCaps;
            std::vector<HIDP_VALUE_CAPS> valCaps(valCount);
            if (HidP_GetValueCaps(HidP_Input, valCaps.data(), &valCount, ppd) == HIDP_STATUS_SUCCESS) {
                for (USHORT i = 0; i < valCount; ++i) {
                    const auto& vc = valCaps[i];
                    const USAGE uMin = vc.IsRange ? vc.Range.UsageMin : vc.NotRange.Usage;
                    const USAGE uMax = vc.IsRange ? vc.Range.UsageMax : vc.NotRange.Usage;

                    // X と Y が 1 つのレンジ (0x30..0x31) として定義される機種にも対応するため独立 if で判定する
                    if (vc.UsagePage == kHidPageDigitizer &&
                        uMin <= kHidUsageDigitizerContactCount &&
                        kHidUsageDigitizerContactCount <= uMax) {
                        dev.contactCountLink = vc.LinkCollection;
                        dev.hasContactCount = true;
                    }
                    if (vc.UsagePage == kHidPageGenericDesktop) {
                        const LONG logMin = vc.LogicalMin;
                        const LONG logMax = (vc.LogicalMax > vc.LogicalMin) ? vc.LogicalMax : (vc.LogicalMin + 1);
                        if (uMin <= kHidUsageGenericX && kHidUsageGenericX <= uMax) {
                            auto& slot = slotMap[vc.LinkCollection];
                            slot.linkCollection = vc.LinkCollection;
                            slot.xMin = logMin;
                            slot.xMax = logMax;
                            slot.hasX = true;
                        }
                        if (uMin <= kHidUsageGenericY && kHidUsageGenericY <= uMax) {
                            auto& slot = slotMap[vc.LinkCollection];
                            slot.linkCollection = vc.LinkCollection;
                            slot.yMin = logMin;
                            slot.yMax = logMax;
                            slot.hasY = true;
                        }
                    }
                }
            }
        }

        for (const auto& kv : slotMap) {
            if (kv.second.hasTipSwitch && kv.second.hasX && kv.second.hasY) {
                dev.slots.push_back(kv.second);
            }
        }
        std::sort(dev.slots.begin(), dev.slots.end(), [](const ContactSlot& a, const ContactSlot& b) {
            return a.linkCollection < b.linkCollection;
        });

        dev.valid = !dev.slots.empty();
        Logger::Info(
            L"Touchpadデバイス解析: slots=" + std::to_wstring(dev.slots.size()) +
            L", hasContactCount=" + (dev.hasContactCount ? L"1" : L"0") +
            L", valid=" + (dev.valid ? L"1" : L"0"));
        auto inserted = devices.emplace(hDevice, std::move(dev));
        return inserted.first->second.valid ? &inserted.first->second : nullptr;
    }

    void HandleRawInput(HRAWINPUT hRawInput) {
        if (!isClockHovered || !isClockHovered()) {
            ResetTracking();
            return;
        }

        UINT rawSize = 0;
        if (GetRawInputData(hRawInput, RID_INPUT, nullptr, &rawSize, sizeof(RAWINPUTHEADER)) != 0 || rawSize == 0) {
            return;
        }

        if (rawBuf.size() < rawSize) {
            rawBuf.resize(rawSize);
        }
        UINT copySize = rawSize;
        if (GetRawInputData(hRawInput, RID_INPUT, rawBuf.data(), &copySize, sizeof(RAWINPUTHEADER)) != rawSize) {
            return;
        }

        const auto* raw = reinterpret_cast<const RAWINPUT*>(rawBuf.data());
        if (raw->header.dwType != RIM_TYPEHID || raw->data.hid.dwCount == 0 || raw->data.hid.dwSizeHid == 0) {
            return;
        }

        CachedTouchpadDevice* dev = GetOrLoadDevice(raw->header.hDevice);
        if (!dev || !dev->valid) {
            return;
        }

        PHIDP_PREPARSED_DATA ppd = dev->Preparsed();
        if (!ppd) {
            return;
        }

        const size_t needUsages = std::max<ULONG>(dev->maxDigitizerUsages, 8);
        if (usageBuf.size() < needUsages) {
            usageBuf.resize(needUsages);
        }
        const ULONG reportLen = raw->data.hid.dwSizeHid;
        const BYTE* basePtr = raw->data.hid.bRawData;

        for (DWORD repIdx = 0; repIdx < raw->data.hid.dwCount; ++repIdx) {
            const PCHAR reportPtr = reinterpret_cast<PCHAR>(const_cast<BYTE*>(basePtr + static_cast<size_t>(repIdx) * reportLen));

            bool gotCount = false;
            if (dev->hasContactCount) {
                ULONG contactCount = 0;
                if (HidP_GetUsageValue(
                        HidP_Input,
                        kHidPageDigitizer,
                        dev->contactCountLink,
                        kHidUsageDigitizerContactCount,
                        &contactCount,
                        ppd,
                        reportPtr,
                        reportLen) == HIDP_STATUS_SUCCESS) {
                    gotCount = true;
                    if (contactCount > 0) {
                        // 新しいマルチタッチフレーム開始（Parallel / Hybrid / Serial 共通）
                        frameContacts.clear();
                        expectedContacts = contactCount;
                        receivedInFrame = 0;
                    } else if (expectedContacts == 0) {
                        // フレーム開始前の継続パケット（ContactCount == 0）は無視
                        continue;
                    }
                }
            }

            activeContactsBuf.clear();

            for (const auto& slot : dev->slots) {
                ULONG usageLen = static_cast<ULONG>(usageBuf.size());
                if (HidP_GetUsages(
                        HidP_Input,
                        kHidPageDigitizer,
                        slot.linkCollection,
                        usageBuf.data(),
                        &usageLen,
                        ppd,
                        reportPtr,
                        reportLen) != HIDP_STATUS_SUCCESS) {
                    continue;
                }

                bool tipDown = false;
                for (ULONG u = 0; u < usageLen; ++u) {
                    if (usageBuf[u] == kHidUsageDigitizerTipSwitch) {
                        tipDown = true;
                        break;
                    }
                }
                if (!tipDown) {
                    continue;
                }

                ULONG rawX = 0;
                ULONG rawY = 0;
                if (HidP_GetUsageValue(
                        HidP_Input,
                        kHidPageGenericDesktop,
                        slot.linkCollection,
                        kHidUsageGenericX,
                        &rawX,
                        ppd,
                        reportPtr,
                        reportLen) != HIDP_STATUS_SUCCESS ||
                    HidP_GetUsageValue(
                        HidP_Input,
                        kHidPageGenericDesktop,
                        slot.linkCollection,
                        kHidUsageGenericY,
                        &rawY,
                        ppd,
                        reportPtr,
                        reportLen) != HIDP_STATUS_SUCCESS) {
                    continue;
                }

                const double xSpan = static_cast<double>(std::max<LONG>(1, slot.xMax - slot.xMin));
                const double ySpan = static_cast<double>(std::max<LONG>(1, slot.yMax - slot.yMin));
                const double nx = static_cast<double>(static_cast<LONG>(rawX) - slot.xMin) / xSpan;
                const double ny = static_cast<double>(static_cast<LONG>(rawY) - slot.yMin) / ySpan;
                activeContactsBuf.push_back(NormPoint{ nx, ny });
            }

            if (dev->hasContactCount && gotCount) {
                frameContacts.insert(frameContacts.end(), activeContactsBuf.begin(), activeContactsBuf.end());
                const ULONG remaining = (expectedContacts > receivedInFrame) ? (expectedContacts - receivedInFrame) : 0;
                const ULONG consumed = std::min<ULONG>(static_cast<ULONG>(dev->slots.size()), remaining);
                receivedInFrame += consumed;
                if (expectedContacts > 0 && receivedInFrame >= expectedContacts) {
                    ProcessCompletedFrame(frameContacts);
                    frameContacts.clear();
                    expectedContacts = 0;
                    receivedInFrame = 0;
                }
            } else {
                ProcessCompletedFrame(activeContactsBuf);
            }
        }
    }
};

std::mutex g_touchpadMutex;
std::atomic<bool> g_touchpadRunning{ false };
std::atomic<bool> g_touchpadStopRequested{ false };
HWND g_touchpadHwnd = nullptr;
std::thread g_touchpadThread;

LRESULT CALLBACK TouchpadWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* sess = reinterpret_cast<TouchpadSession*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        sess = reinterpret_cast<TouchpadSession*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(sess));
        return 0;
    }
    case WM_INPUT:
        if (sess && lParam) {
            sess->HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RunTouchpadThread(
    HINSTANCE hInstance,
    std::function<bool()> isClockHovered,
    std::function<void(int)> onWheelDelta) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TouchpadWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kTouchpadWndClass;
    RegisterClassExW(&wc);

    TouchpadSession sess;
    sess.isClockHovered = std::move(isClockHovered);
    sess.onWheelDelta = std::move(onWheelDelta);

    HWND hwnd = CreateWindowExW(
        0,
        kTouchpadWndClass,
        L"",
        0,
        0, 0, 0, 0,
        HWND_MESSAGE,
        nullptr,
        hInstance,
        &sess);

    if (hwnd) {
        {
            std::lock_guard<std::mutex> lock(g_touchpadMutex);
            g_touchpadHwnd = hwnd;
        }

        if (g_touchpadStopRequested.load()) {
            // 起動直後に停止要求が来た場合は Raw Input 登録やメッセージループに入らず破棄する
            DestroyWindow(hwnd);
        } else {
            RAWINPUTDEVICE rid{};
            rid.usUsagePage = kHidPageDigitizer;
            rid.usUsage = kHidUsageDigitizerTouchPad;
            rid.dwFlags = RIDEV_INPUTSINK;
            rid.hwndTarget = hwnd;
            if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
                Logger::Warn(L"高精度タッチパッド Raw Input の登録に失敗しました。");
            } else {
                Logger::Info(L"高精度タッチパッド Raw Input の監視を開始しました。");
            }

            MSG msg{};
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            RAWINPUTDEVICE ridRemove{};
            ridRemove.usUsagePage = kHidPageDigitizer;
            ridRemove.usUsage = kHidUsageDigitizerTouchPad;
            ridRemove.dwFlags = RIDEV_REMOVE;
            ridRemove.hwndTarget = nullptr;
            RegisterRawInputDevices(&ridRemove, 1, sizeof(ridRemove));
        }

        {
            std::lock_guard<std::mutex> lock(g_touchpadMutex);
            if (g_touchpadHwnd == hwnd) {
                g_touchpadHwnd = nullptr;
            }
        }
    }

    g_touchpadRunning.store(false);
}

} // namespace

void TouchpadWatcher::Start(
    HINSTANCE hInstance,
    std::function<bool()> isClockHovered,
    std::function<void(int)> onWheelDelta) {
    bool expected = false;
    if (!g_touchpadRunning.compare_exchange_strong(expected, true)) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_touchpadMutex);
    if (g_touchpadThread.joinable()) {
        g_touchpadThread.join();
    }
    g_touchpadStopRequested.store(false);
    g_touchpadThread = std::thread(
        RunTouchpadThread,
        hInstance,
        std::move(isClockHovered),
        std::move(onWheelDelta));
}

void TouchpadWatcher::Stop() {
    g_touchpadStopRequested.store(true);
    HWND target = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_touchpadMutex);
        target = g_touchpadHwnd;
    }
    if (target && IsWindow(target)) {
        PostMessageW(target, WM_CLOSE, 0, 0);
    }

    std::thread th;
    {
        std::lock_guard<std::mutex> lock(g_touchpadMutex);
        if (g_touchpadThread.joinable()) {
            th = std::move(g_touchpadThread);
        }
    }
    if (th.joinable()) {
        th.join();
    }
    g_touchpadRunning.store(false);
}

} // namespace uclock::loader
