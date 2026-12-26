// Wallpaper project — services/power/PowerStateDetector.cpp
#include "power/PowerStateDetector.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <mutex>
#include <sstream>

namespace wp::power {
namespace {

RectI FromRect(const RECT& rect) {
    return RectI{rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top};
}

// The project loads its host window as Per-Monitor-V2 aware.
// DWM's EXTENDED_FRAME_BOUNDS are always physical pixels, while GetMonitorInfo
// is DPI-virtualised for unaware/system-aware threads; mixing the two would
// misclassify a maximized window as fullscreen.  This scope temporarily makes
// the calling thread PMv2-aware so both APIs report physical pixels.
class ScopedThreadDpiAwareness {
public:
    ScopedThreadDpiAwareness() {
        const DPI_AWARENESS_CONTEXT context = GetThreadDpiAwarenessContext();
        if (!context) return;
        if (GetAwarenessFromDpiAwarenessContext(context) != DPI_AWARENESS_PER_MONITOR_AWARE) {
            previous_ = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        }
    }
    ~ScopedThreadDpiAwareness() {
        if (previous_) SetThreadDpiAwarenessContext(previous_);
    }
    ScopedThreadDpiAwareness(const ScopedThreadDpiAwareness&) = delete;
    ScopedThreadDpiAwareness& operator=(const ScopedThreadDpiAwareness&) = delete;

private:
    DPI_AWARENESS_CONTEXT previous_ = nullptr;
};

bool EqualsIgnoreCaseAscii(const wchar_t* a, const wchar_t* b) {
    while (*a && *b) {
        wchar_t ca = *a++;
        wchar_t cb = *b++;
        if (ca >= L'A' && ca <= L'Z') ca = static_cast<wchar_t>(ca - L'A' + L'a');
        if (cb >= L'A' && cb <= L'Z') cb = static_cast<wchar_t>(cb - L'A' + L'a');
        if (ca != cb) return false;
    }
    return *a == *b;
}

bool IsShellWindowClass(const std::wstring& className) {
    static const wchar_t* const kShellClasses[] = {
        L"Progman",
        L"WorkerW",
        L"Shell_TrayWnd",
        L"Shell_SecondaryTrayWnd",
        L"MultitaskingViewFrame",
        L"ForegroundStaging",
        L"Windows.UI.Core.CoreWindow",
        L"XamlExplorerHostIslandWindow",
        L"ApplicationManager_DesktopShellWindow",
        L"Shell_InputSwitchTopLevelWindow",
        L"LockScreenBackstopFrame",
        L"TaskListThumbnailWnd",
    };
    for (const wchar_t* shellClass : kShellClasses) {
        if (EqualsIgnoreCaseAscii(className.c_str(), shellClass)) return true;
    }
    return false;
}

std::wstring WindowClassName(HWND window) {
    wchar_t buffer[256] = {};
    const int length = GetClassNameW(window, buffer, static_cast<int>(std::size(buffer)));
    if (length <= 0) return {};
    return std::wstring(buffer, static_cast<size_t>(length));
}

WindowGeometryInfo DescribeWindowGeometry(HWND window) {
    WindowGeometryInfo info;
    if (!IsWindow(window)) return info;
    const ScopedThreadDpiAwareness dpiScope;  // physical-pixel geometry only
    info.valid = true;

    DWORD processId = 0;
    GetWindowThreadProcessId(window, &processId);
    info.ownProcess = processId == GetCurrentProcessId();
    const std::wstring className = WindowClassName(window);
    info.shellWindow = IsShellWindowClass(className);
    info.iconic = IsIconic(window) != FALSE;
    info.visible = IsWindowVisible(window) != FALSE;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)))) {
        info.cloaked = cloaked != 0;
    }

    RECT bounds = {};
    if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)))) {
        if (!GetWindowRect(window, &bounds)) return info;
    }
    info.windowBounds = FromRect(bounds);

    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (monitor && GetMonitorInfoW(monitor, &monitorInfo)) {
        info.monitorBounds = FromRect(monitorInfo.rcMonitor);
        info.workAreaBounds = FromRect(monitorInfo.rcWork);
    }
    // This detector monitors one display; the flag stays false until the multi-monitor
    // extension lands.
    info.spansMultipleMonitors = false;
    return info;
}

UserNotificationState QueryNotificationState() {
    QUERY_USER_NOTIFICATION_STATE state{};
    if (FAILED(SHQueryUserNotificationState(&state))) return UserNotificationState::Unknown;
    switch (state) {
        case QUNS_NOT_PRESENT: return UserNotificationState::NotPresent;
        case QUNS_BUSY: return UserNotificationState::Busy;
        case QUNS_RUNNING_D3D_FULL_SCREEN: return UserNotificationState::RunningD3DFullScreen;
        case QUNS_PRESENTATION_MODE: return UserNotificationState::PresentationMode;
        case QUNS_ACCEPTS_NOTIFICATIONS: return UserNotificationState::AcceptsNotifications;
        case QUNS_QUIET_TIME: return UserNotificationState::QuietTime;
        case QUNS_APP: return UserNotificationState::App;
        default: return UserNotificationState::Unknown;
    }
}

DWORD ReadSettingDword(const POWERBROADCAST_SETTING& setting) {
    DWORD value = 0;
    const DWORD bytes = std::min<DWORD>(setting.DataLength, static_cast<DWORD>(sizeof(value)));
    if (bytes > 0) memcpy(&value, setting.Data, bytes);
    return value;
}

// --- optional foreground watcher (single detector per process) --------------
std::atomic<HWND> g_foregroundWatcherWindow{nullptr};
std::atomic<UINT> g_foregroundWatcherMessage{0};

void CALLBACK ForegroundWinEventProc(HWINEVENTHOOK /*hook*/, DWORD event, HWND /*hwnd*/, LONG /*idObject*/,
                                     LONG /*idChild*/, DWORD /*thread*/, DWORD /*ms*/) {
    if (event != EVENT_SYSTEM_FOREGROUND) return;
    const HWND target = g_foregroundWatcherWindow.load(std::memory_order_relaxed);
    const UINT message = g_foregroundWatcherMessage.load(std::memory_order_relaxed);
    if (target && message) PostMessageW(target, message, 0, 0);
}

}  // namespace

struct PowerStateDetector::Impl {
    mutable std::mutex mutex;
    HWND window = nullptr;
    DWORD sessionId = 0;
    bool initialized = false;
    Config config{};
    RegistrationStatus registration{};

    HPOWERNOTIFY displayNotify = nullptr;
    HPOWERNOTIFY powerSavingNotify = nullptr;
    HPOWERNOTIFY energySaverNotify = nullptr;

    HWINEVENTHOOK eventHook = nullptr;
    HWND watcherWindow = nullptr;
    UINT watcherMessage = 0;

    // Latched signal state, updated by notification callbacks.
    bool suspended = false;
    DisplayState display = DisplayState::Unknown;
    bool sessionLocked = false;
    bool remoteSession = false;
    bool bossKey = false;
    bool energySaver = false;
    bool energySaverKnown = false;
    bool onBattery = false;
    bool onBatteryKnown = false;

    PowerStateMachine machine;
};

PowerStateDetector::PowerStateDetector() : impl_(std::make_unique<Impl>()) {}

PowerStateDetector::~PowerStateDetector() { Shutdown(); }

bool PowerStateDetector::Initialize(HWND notifyWindow) {
    if (!notifyWindow) return false;
    Shutdown();

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->window = notifyWindow;
    impl_->registration = RegistrationStatus{};
    DWORD sessionId = 0;
    impl_->sessionId = ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) ? sessionId : 0;

    impl_->registration.wtsSession =
        WTSRegisterSessionNotification(notifyWindow, NOTIFY_FOR_THIS_SESSION) != FALSE;
    impl_->displayNotify = RegisterPowerSettingNotification(
        notifyWindow, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    impl_->registration.displayState = impl_->displayNotify != nullptr;
    impl_->powerSavingNotify = RegisterPowerSettingNotification(
        notifyWindow, &GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);
    impl_->registration.powerSavingStatus = impl_->powerSavingNotify != nullptr;
    // 24H2+ optional notification. Failing registration is not fatal: we fall
    // back to GUID_POWER_SAVING_STATUS and SYSTEM_POWER_STATUS.SystemStatusFlag.
    impl_->energySaverNotify = RegisterPowerSettingNotification(
        notifyWindow, &GUID_ENERGY_SAVER_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);
    impl_->registration.energySaverStatus = impl_->energySaverNotify != nullptr;

    if (!impl_->registration.wtsSession) {
        impl_->registration.lastError += "WTSRegisterSessionNotification failed; ";
    }
    if (!impl_->registration.displayState) {
        impl_->registration.lastError += "display-state notification failed; ";
    }
    impl_->initialized = true;
    return true;
}

void PowerStateDetector::Shutdown() {
    UninstallForegroundWatcher();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized && !impl_->window) return;
    if (impl_->displayNotify) {
        UnregisterPowerSettingNotification(impl_->displayNotify);
        impl_->displayNotify = nullptr;
    }
    if (impl_->powerSavingNotify) {
        UnregisterPowerSettingNotification(impl_->powerSavingNotify);
        impl_->powerSavingNotify = nullptr;
    }
    if (impl_->energySaverNotify) {
        UnregisterPowerSettingNotification(impl_->energySaverNotify);
        impl_->energySaverNotify = nullptr;
    }
    if (impl_->registration.wtsSession && impl_->window) {
        WTSUnRegisterSessionNotification(impl_->window);
    }
    impl_->registration = RegistrationStatus{};
    impl_->window = nullptr;
    impl_->initialized = false;
    impl_->suspended = false;
    impl_->display = DisplayState::Unknown;
    impl_->sessionLocked = false;
    impl_->remoteSession = false;
    impl_->bossKey = false;
    impl_->energySaver = false;
    impl_->energySaverKnown = false;
    impl_->onBattery = false;
    impl_->onBatteryKnown = false;
}

bool PowerStateDetector::initialized() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->initialized;
}

HWND PowerStateDetector::notifyWindow() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->window;
}

void PowerStateDetector::SetConfig(const Config& config) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->config = config;
}

PowerStateDetector::Config PowerStateDetector::config() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->config;
}

PowerSignals PowerStateDetector::Poll(const OcclusionTarget* target) {
    PowerSignals signals;

    SYSTEM_POWER_STATUS powerStatus{};
    const bool powerStatusOk = GetSystemPowerStatus(&powerStatus) != FALSE;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        signals.suspended = impl_->suspended;
        signals.display = impl_->display;
        signals.sessionLocked = impl_->sessionLocked;
        signals.remoteSession = impl_->remoteSession;
        signals.bossKeyActive = impl_->bossKey;

        if (powerStatusOk) {
            if (powerStatus.ACLineStatus == 0) {
                impl_->onBattery = true;
                impl_->onBatteryKnown = true;
            } else if (powerStatus.ACLineStatus == 1) {
                impl_->onBattery = false;
                impl_->onBatteryKnown = true;
            }
            if (!impl_->energySaverKnown) {
                // The 24H2 GUID may be
                // unavailable, SystemStatusFlag still reflects battery saver.
                impl_->energySaver = powerStatus.SystemStatusFlag != 0;
            }
        }
        signals.energySaver = impl_->energySaver;
        signals.onBattery = impl_->onBattery;
    }

    signals.notification = QueryNotificationState();

    if (const HWND foreground = GetForegroundWindow()) {
        ForegroundClassifierConfig foregroundConfig;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            foregroundConfig = impl_->config.foreground;
        }
        const WindowGeometryInfo info = DescribeWindowGeometry(foreground);
        const ForegroundKind kind = ClassifyForegroundWindow(info, foregroundConfig);
        signals.foregroundFullscreen = kind == ForegroundKind::Fullscreen;
        signals.foregroundMaximizedOnly = kind == ForegroundKind::Maximized;
    }

    if (target) {
        const OcclusionInfo occlusion = ComputeOcclusion(*target);
        signals.occlusionKnown = occlusion.known;
        signals.wallpaperVisibleFraction = occlusion.visibleFraction;
    }
    return signals;
}

OcclusionInfo PowerStateDetector::ComputeOcclusion(const OcclusionTarget& target) const {
    OcclusionInfo result;
    if (target.wallpaperRect.empty()) return result;
    const ScopedThreadDpiAwareness dpiScope;  // occluder rects must be physical px
    const RectI wallpaper = NormalizeRect(target.wallpaperRect);

    std::vector<HWND> exclusions = target.exclusions;
    if (target.wallpaperWindow) exclusions.push_back(target.wallpaperWindow);

    // A Progman child is drawn in its root's z-order band. Windows below
    // that band (for example, an independent wallpaper) cannot cover it.
    const HWND root = target.wallpaperWindow ? GetAncestor(target.wallpaperWindow, GA_ROOT) : nullptr;
    std::vector<RectI> occluders;
    for (HWND window = GetTopWindow(nullptr); window != nullptr; window = GetWindow(window, GW_HWNDNEXT)) {
        if (window == root) break;
        if (std::find(exclusions.begin(), exclusions.end(), window) != exclusions.end()) continue;
        if (!IsWindowVisible(window) || IsIconic(window)) continue;
        DWORD processId = 0;
        GetWindowThreadProcessId(window, &processId);
        if (processId == GetCurrentProcessId()) continue;
        if (IsShellWindowClass(WindowClassName(window))) continue;
        // Skip fully transparent or translucent layered overlays (HUDs, widgets,
        // or invisible cursor-aligned sources) so they do not falsely trigger eco.
        if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED) != 0) {
            BYTE alpha = 255;
            DWORD flags = 0;
            if (GetLayeredWindowAttributes(window, nullptr, &alpha, &flags)) {
                if (((flags & LWA_ALPHA) != 0 && alpha < 245) || (flags & LWA_COLORKEY) != 0) {
                    continue;
                }
            }
        }
        DWORD cloaked = 0;
        if (SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
            cloaked != 0) {
            continue;
        }
        RECT bounds = {};
        if (FAILED(DwmGetWindowAttribute(window, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) ||
            IsRectEmpty(&bounds)) {
            if (!GetWindowRect(window, &bounds)) continue;
        }
        // Respect SetWindowRgn clipping (e.g. sibling Galatea floating/tile layers
        // or shaped widgets) so a region-clipped window never counts as full-rect.
        RECT rgn_box = {};
        const int rgn_type = GetWindowRgnBox(window, &rgn_box);
        if (rgn_type == NULLREGION) {
            continue;
        }
        if (rgn_type == SIMPLEREGION) {
            RECT win_rect = {};
            if (GetWindowRect(window, &win_rect)) {
                OffsetRect(&rgn_box, win_rect.left, win_rect.top);
                RECT clipped = {};
                if (!::IntersectRect(&clipped, &bounds, &rgn_box)) continue;
                bounds = clipped;
            }
        } else if (rgn_type == COMPLEXREGION) {
            // Shaped / multi-rect overlays are not solid opaque rectangles.
            continue;
        }
        const RectI rect = FromRect(bounds);
        if (IntersectRect(rect, wallpaper).empty()) continue;
        occluders.push_back(rect);
    }

    result.known = true;
    result.occluderCount = static_cast<int>(occluders.size());
    result.visibleFraction = ComputeVisibleFraction(wallpaper, occluders);
    return result;
}

PowerEvaluation PowerStateDetector::Evaluate(int64_t nowMs, const OcclusionTarget* target) {
    const PowerSignals signals = Poll(target);
    return impl_->machine.Update(signals, nowMs);
}

PowerStateMachine& PowerStateDetector::stateMachine() noexcept { return impl_->machine; }
const PowerStateMachine& PowerStateDetector::stateMachine() const noexcept { return impl_->machine; }

void PowerStateDetector::OnSessionChange(WPARAM wParam, LPARAM lParam) {
    const DWORD sessionId = static_cast<DWORD>(lParam);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->sessionId != 0 && sessionId != impl_->sessionId) return;
        switch (wParam) {
            case WTS_SESSION_LOCK: impl_->sessionLocked = true; break;
            case WTS_SESSION_UNLOCK: impl_->sessionLocked = false; break;
            case WTS_CONSOLE_DISCONNECT: impl_->sessionLocked = true; break;
            case WTS_CONSOLE_CONNECT: impl_->sessionLocked = false; break;
            case WTS_REMOTE_DISCONNECT: impl_->remoteSession = true; break;
            case WTS_REMOTE_CONNECT: impl_->remoteSession = false; break;
            case WTS_SESSION_LOGOFF: impl_->sessionLocked = true; break;
            case WTS_SESSION_LOGON: impl_->sessionLocked = false; break;
            default: break;
        }
    }
}

void PowerStateDetector::OnPowerBroadcast(WPARAM wParam, LPARAM lParam) {
    switch (wParam) {
        case PBT_APMSUSPEND: {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->suspended = true;
            break;
        }
        case PBT_APMRESUMEAUTOMATIC:
        case PBT_APMRESUMESUSPEND:
        case PBT_APMRESUMECRITICAL: {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->suspended = false;
            break;
        }
        case PBT_POWERSETTINGCHANGE:
            if (lParam != 0) {
                OnPowerSettingChange(*reinterpret_cast<const POWERBROADCAST_SETTING*>(lParam));
            }
            break;
        default:
            break;
    }
}

void PowerStateDetector::OnPowerSettingChange(const POWERBROADCAST_SETTING& setting) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const DWORD value = ReadSettingDword(setting);
    if (IsEqualGUID(setting.PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) {
        switch (value) {
            case 0: impl_->display = DisplayState::Off; break;   // PowerMonitorOff
            case 1: impl_->display = DisplayState::On; break;    // PowerMonitorOn
            case 2: impl_->display = DisplayState::Dim; break;   // PowerMonitorDim
            default: impl_->display = DisplayState::Unknown; break;
        }
        return;
    }
    if (IsEqualGUID(setting.PowerSetting, GUID_POWER_SAVING_STATUS)) {
        impl_->energySaver = value != 0;
        impl_->energySaverKnown = true;
        return;
    }
    if (IsEqualGUID(setting.PowerSetting, GUID_ENERGY_SAVER_STATUS)) {
        // ENERGY_SAVER_OFF == 0, STANDARD == 1, HIGH_SAVINGS == 2.
        impl_->energySaver = value != 0;
        impl_->energySaverKnown = true;
        return;
    }
    if (IsEqualGUID(setting.PowerSetting, GUID_ACDC_POWER_SOURCE)) {
        impl_->onBattery = value == 1;
        impl_->onBatteryKnown = true;
        return;
    }
}

void PowerStateDetector::SetBossKeyActive(bool active) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->bossKey = active;
}

bool PowerStateDetector::bossKeyActive() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->bossKey;
}

bool PowerStateDetector::InstallForegroundWatcher(HWND window, UINT message) {
    if (!window || message == 0) return false;
    UninstallForegroundWatcher();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->watcherWindow = window;
        impl_->watcherMessage = message;
    }
    g_foregroundWatcherWindow.store(window, std::memory_order_relaxed);
    g_foregroundWatcherMessage.store(message, std::memory_order_relaxed);
    const HWINEVENTHOOK hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                                              &ForegroundWinEventProc, 0, 0,
                                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!hook) {
        g_foregroundWatcherWindow.store(nullptr, std::memory_order_relaxed);
        g_foregroundWatcherMessage.store(0, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->watcherWindow = nullptr;
        impl_->watcherMessage = 0;
        return false;
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->eventHook = hook;
    return true;
}

void PowerStateDetector::UninstallForegroundWatcher() {
    HWINEVENTHOOK hook = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        hook = impl_->eventHook;
        impl_->eventHook = nullptr;
        impl_->watcherWindow = nullptr;
        impl_->watcherMessage = 0;
    }
    if (hook) UnhookWinEvent(hook);
    g_foregroundWatcherWindow.store(nullptr, std::memory_order_relaxed);
    g_foregroundWatcherMessage.store(0, std::memory_order_relaxed);
}

PowerStateDetector::RegistrationStatus PowerStateDetector::registration() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->registration;
}

std::string PowerStateDetector::Diagnostics() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::ostringstream out;
    out << "initialized=" << (impl_->initialized ? 1 : 0) << " window=" << impl_->window
        << " wts=" << (impl_->registration.wtsSession ? 1 : 0)
        << " display=" << (impl_->registration.displayState ? 1 : 0)
        << " powerSaving=" << (impl_->registration.powerSavingStatus ? 1 : 0)
        << " energySaver=" << (impl_->registration.energySaverStatus ? 1 : 0)
        << " displayState=" << ToString(impl_->display) << " suspended=" << (impl_->suspended ? 1 : 0)
        << " locked=" << (impl_->sessionLocked ? 1 : 0) << " remote=" << (impl_->remoteSession ? 1 : 0)
        << " boss=" << (impl_->bossKey ? 1 : 0) << " energySaverOn=" << (impl_->energySaver ? 1 : 0)
        << " onBattery=" << (impl_->onBattery ? 1 : 0) << " state=" << ToString(impl_->machine.state());
    if (!impl_->registration.lastError.empty()) {
        out << " regError=\"" << impl_->registration.lastError << "\"";
    }
    return out.str();
}

}  // namespace wp::power
