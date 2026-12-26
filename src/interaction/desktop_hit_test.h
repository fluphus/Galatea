#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace wlp::interaction::detail {

// Call before normal startup so the icon-only child never opens a game, a
// tray icon, the desktop host, or the administrative broker.
std::optional<int> DispatchIconReader(int argc, wchar_t** argv);

bool NativePointerBusy();

enum class LayerExposure {
    Exposed,
    OutsideLayer,
    Unknown,
    TopLevelCover,
    DesktopChildCover,
    ShellControl,
    Icon,
    IconCacheUnavailable,
};

class DesktopHitTest {
public:
    DesktopHitTest() = default;
    ~DesktopHitTest();

    bool Start(HWND layer);
    void Stop();
    void SetActive(bool active);
    void OnShellEvent(HWND window, DWORD event);
    bool Exposed(POINT screen) const;
    LayerExposure Classify(POINT screen, bool include_top_level_cover,
                           HWND* top_level_cover = nullptr) const;
    std::optional<std::size_t> CachedIconCount() const;

private:
    struct Icons;

    void RefreshIcons();
    std::shared_ptr<const Icons> CurrentIcons() const;
    LayerExposure ShellBackground(HWND view, POINT screen, HRGN region) const;

    HWND layer_ = nullptr;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool active_ = false;
    bool stopping_ = false;
    std::thread worker_;
    std::atomic<unsigned long long> generation_{0};
    std::atomic<std::shared_ptr<const Icons>> icons_;
};

}  // namespace wlp::interaction::detail
