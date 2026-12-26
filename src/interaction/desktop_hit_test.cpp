#include "desktop_hit_test.h"
#include "presentation.h"

#include "cursor_alignment.h"
#include "desktop_msaa.h"
#include "icon_reader.h"

#include "pointer_geometry.h"

#include <dwmapi.h>
#include <commctrl.h>
#include <ole2.h>
#include <UIAutomation.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <optional>
#include <vector>

namespace wlp::interaction::detail {
namespace {

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;

constexpr unsigned kWindowWalkLimit = 1024;
constexpr ULONGLONG kIconCacheMaxAge = 1200;
constexpr UINT kShellTimeout = 100;
constexpr int kMaximumIcons = 8192;

struct WindowRegion {
    HRGN value = ::CreateRectRgn(0, 0, 0, 0);
    ~WindowRegion() {
        if (value) ::DeleteObject(value);
    }
};

enum class Coverage { Clear, Covered, Unknown };

bool HasClass(HWND hwnd, const wchar_t* expected) {
    wchar_t name[64]{};
    return ::GetClassNameW(hwnd, name, static_cast<int>(std::size(name))) > 0 &&
           std::wcscmp(name, expected) == 0;
}

DWORD ProcessId(HWND hwnd) {
    DWORD result = 0;
    ::GetWindowThreadProcessId(hwnd, &result);
    return result;
}

HWND DesktopRoot(HWND layer) {
    HWND root = ::GetAncestor(layer, GA_ROOT);
    if (root != nullptr && root == ::GetShellWindow() && HasClass(root, L"Progman") &&
        ::GetAncestor(layer, GA_PARENT) == root) return root;
#if WLP_POINTER_QA
    // The harness runs inside a Win32 desktop without Explorer.
    if (root != nullptr && ::GetShellWindow() == nullptr) return root;
#endif
    return nullptr;
}

Coverage WindowAt(HWND window, POINT point, HRGN region, bool top_level = false) {
    if (!::IsWindowVisible(window) || (top_level && ::IsIconic(window))) return Coverage::Clear;
    RECT rect{};
    if (!::GetWindowRect(window, &rect)) return Coverage::Unknown;
    if (!Contains(rect, point)) return Coverage::Clear;

    if (top_level) {
        // A wall host can translate its verified, fully transparent source
        // while a game reads client coordinates from the physical cursor.
        if (InvisibleCapture(window) || HoverLayer(window)) return Coverage::Clear;
        DWORD cloaked = 0;
        if (SUCCEEDED(::DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked,
                                              sizeof(cloaked))) && cloaked != 0) {
            return Coverage::Clear;
        }
    }

    const int shape = ::GetWindowRgn(window, region);
    if (shape == NULLREGION) return Coverage::Clear;
    if (shape == SIMPLEREGION || shape == COMPLEXREGION) {
        LONG relative_x = point.x - rect.left;
        if ((::GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYOUTRTL) != 0) {
            relative_x = rect.right - 1 - point.x;
        }
        if (!::PtInRegion(region, relative_x, point.y - rect.top)) return Coverage::Clear;
    }
    // ERROR also means there is no custom window region. Treat a window that
    // might be layered or hit-test transparent as an obstruction unless its
    // shape proves the point clear.
    return Coverage::Covered;
}

HWND IconList(HWND view) {
    HWND list = ::FindWindowExW(view, nullptr, L"SysListView32", nullptr);
    if (!list || ProcessId(list) != ProcessId(view) ||
        ::FindWindowExW(view, list, L"SysListView32", nullptr)) return nullptr;
    return list;
}

std::optional<int> IconCount(HWND list) {
    DWORD_PTR count = 0;
    if (!::SendMessageTimeoutW(list, LVM_GETITEMCOUNT, 0, 0,
                               SMTO_BLOCK | SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
                               kShellTimeout, &count) ||
        count > kMaximumIcons) return std::nullopt;
    return static_cast<int>(count);
}

std::optional<std::vector<RECT>> ReadIconBounds(IUIAutomation2* ui, HWND list, RECT list_rect) {
    const auto count = IconCount(list);
    if (!count) return std::nullopt;
    if (*count == 0) return std::vector<RECT>{};
    if (!ui) return std::nullopt;

    ComPtr<IUIAutomationElement> root;
    ComPtr<IUIAutomationCacheRequest> request;
    ComPtr<IUIAutomationCondition> all;
    ComPtr<IUIAutomationElementArray> items;
    if (FAILED(ui->ElementFromHandle(list, root.GetAddressOf())) || !root ||
        FAILED(ui->CreateCacheRequest(request.GetAddressOf())) || !request ||
        FAILED(ui->CreateTrueCondition(all.GetAddressOf())) || !all ||
        FAILED(request->put_AutomationElementMode(AutomationElementMode_None)) ||
        FAILED(request->AddProperty(UIA_BoundingRectanglePropertyId)) ||
        FAILED(request->AddProperty(UIA_IsOffscreenPropertyId)) ||
        FAILED(root->FindAllBuildCache(TreeScope_Children, all.Get(), request.Get(),
                                      items.GetAddressOf())) ||
        !items) return std::nullopt;

    int length = 0;
    if (FAILED(items->get_Length(&length)) || length != *count) return std::nullopt;
    std::vector<RECT> bounds;
    bounds.reserve(static_cast<std::size_t>(length));
    for (int index = 0; index < length; ++index) {
        ComPtr<IUIAutomationElement> item;
        RECT item_rect{};
        if (FAILED(items->GetElement(index, item.GetAddressOf())) || !item ||
            FAILED(item->get_CachedBoundingRectangle(&item_rect))) return std::nullopt;
        if (!Positive(item_rect)) {
            BOOL offscreen = FALSE;
            if (FAILED(item->get_CachedIsOffscreen(&offscreen)) || !offscreen) return std::nullopt;
            continue;
        }
        RECT clipped{};
        if (::IntersectRect(&clipped, &list_rect, &item_rect)) bounds.push_back(clipped);
    }
    if (IconCount(list) != count) return std::nullopt;
    return bounds;
}

ComPtr<IUIAutomation2> OpenAutomation() {
    ComPtr<IUIAutomation2> ui;
    if (FAILED(::CoCreateInstance(__uuidof(CUIAutomation8), nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(ui.GetAddressOf()))) || !ui ||
        FAILED(ui->put_AutoSetFocus(FALSE)) || FAILED(ui->put_ConnectionTimeout(kShellTimeout)) ||
        FAILED(ui->put_TransactionTimeout(kShellTimeout))) ui.Reset();
    return ui;
}

// Runs only in the short, independent reader process. Do not let a caller
// send accessibility queries to arbitrary windows or pass partial results.
IconReader::Bounds ScanShellIcons(HWND list, RECT physical) {
    const HWND root = ::GetShellWindow();
    if (!root || !HasClass(root, L"Progman")) return std::nullopt;
    const HWND view = ::FindWindowExW(root, nullptr, L"SHELLDLL_DefView", nullptr);
    if (!view || ProcessId(view) != ProcessId(root) || IconList(view) != list ||
        !::IsWindowVisible(list)) return std::nullopt;
    const auto before = ReadWindowClient(list);
    if (!before || !SameRect(physical, before->physical)) return std::nullopt;
    const auto count = IconCount(list);
    if (!count) return std::nullopt;
    if (*count == 0) return std::vector<RECT>{};
    auto bounds = ReadStandardIconBounds(list, physical, *count);
    if (!bounds) {
        // Nonstandard Explorer providers can expose a different MSAA tree.
        // Keep even the fallback outside the capture and input processes.
        auto automation = OpenAutomation();
        bounds = ReadIconBounds(automation.Get(), list, physical);
    }
    const auto after = ReadWindowClient(list);
    if (!after || !SameRect(physical, after->physical) || IconList(view) != list ||
        IconCount(list) != count || !::IsWindowVisible(list)) return std::nullopt;
    return bounds;
}

}  // namespace

std::optional<int> DispatchIconReader(int argc, wchar_t** argv) {
    return IconReader::Dispatch(argc, argv, ScanShellIcons);
}

struct DesktopHitTest::Icons {
    HWND view;
    HWND list;
    RECT list_rect;
    unsigned long long generation;
    ULONGLONG read_tick;
    std::vector<RECT> bounds;
};

bool NativePointerBusy() {
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    if (!::GetGUIThreadInfo(0, &info)) {
#if WLP_POINTER_QA
        return ::GetShellWindow() != nullptr;
#else
        return true;
#endif
    }
    return info.hwndCapture != nullptr ||
           (info.flags & (GUI_INMOVESIZE | GUI_INMENUMODE |
                          GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE)) != 0;
}

DesktopHitTest::~DesktopHitTest() { Stop(); }

bool DesktopHitTest::Start(HWND layer) {
    layer_ = layer;
    try {
        worker_ = std::thread(&DesktopHitTest::RefreshIcons, this);
    } catch (const std::system_error&) {
        layer_ = nullptr;
        return false;
    }
    return true;
}

void DesktopHitTest::Stop() {
    {
        const std::lock_guard hold(mutex_);
        stopping_ = true;
        active_ = false;
    }
    wake_.notify_one();
    if (worker_.joinable()) worker_.join();
    icons_.store(nullptr);
    layer_ = nullptr;
    stopping_ = false;
}

void DesktopHitTest::SetActive(bool active) {
    {
        const std::lock_guard hold(mutex_);
        if (active_ == active) return;
        active_ = active;
        generation_.fetch_add(1);
    }
    wake_.notify_one();
}

void DesktopHitTest::OnShellEvent(HWND window, DWORD event) {
    switch (event) {
    case EVENT_OBJECT_CREATE:
    case EVENT_OBJECT_DESTROY:
    case EVENT_OBJECT_SHOW:
    case EVENT_OBJECT_HIDE:
    case EVENT_OBJECT_REORDER:
    case EVENT_OBJECT_LOCATIONCHANGE:
    case EVENT_OBJECT_NAMECHANGE:
    case EVENT_OBJECT_PARENTCHANGE:
        break;
    default:
        return;
    }
    const auto icons = icons_.load();
    if (!icons) return;
    if (window == icons->list || window == icons->view ||
        window == ::GetAncestor(icons->view, GA_PARENT) ||
        ::IsChild(icons->view, window)) {
        generation_.fetch_add(1);
        wake_.notify_one();
    }
}

void DesktopHitTest::RefreshIcons() {
    const DpiContext dpi;
    IconReader reader;
    std::unique_lock hold(mutex_);
    while (!stopping_) {
        if (!active_) {
            hold.unlock();
            icons_.store(nullptr);
            reader.Stop();
            hold.lock();
        }
        wake_.wait(hold, [this] { return active_ || stopping_; });
        if (stopping_) break;
        const auto generation = generation_.load();
        hold.unlock();

        try {
            std::shared_ptr<const Icons> next;
            const HWND root = dpi ? DesktopRoot(layer_) : nullptr;
            const HWND view = root ? ::FindWindowExW(root, nullptr, L"SHELLDLL_DefView", nullptr)
                                   : nullptr;
            const HWND list = view ? IconList(view) : nullptr;
            const auto client = list ? ReadWindowClient(list) : std::nullopt;
            if (client && ::IsWindowVisible(list) && ProcessId(view) == ProcessId(root)) {
                const ULONGLONG read_tick = ::GetTickCount64();
                if (auto bounds = reader.Read(list, client->physical)) {
                    next = std::make_shared<Icons>(Icons{view, list, client->physical,
                                                        generation, read_tick, std::move(*bounds)});
                }
            }
            icons_.store(std::move(next));
        } catch (const std::bad_alloc&) {
            icons_.store(nullptr);
        }

        hold.lock();
        wake_.wait_for(hold, 400ms, [this, generation] {
            return stopping_ || !active_ || generation_.load() != generation;
        });
    }
    hold.unlock();
    reader.Stop();
}

std::shared_ptr<const DesktopHitTest::Icons> DesktopHitTest::CurrentIcons() const {
    auto icons = icons_.load();
    if (icons && (icons->generation != generation_.load() ||
                  ::GetTickCount64() - icons->read_tick > kIconCacheMaxAge)) return nullptr;
    return icons;
}

std::optional<std::size_t> DesktopHitTest::CachedIconCount() const {
    const auto icons = CurrentIcons();
    if (!icons) return std::nullopt;
    return icons->bounds.size();
}

LayerExposure DesktopHitTest::ShellBackground(HWND view, POINT screen, HRGN region) const {
    if ((::GetWindowLongPtrW(view, GWL_EXSTYLE) & WS_EX_LAYERED) == 0) {
        return LayerExposure::ShellControl;
    }
    const HWND list = IconList(view);
    if (!list) return LayerExposure::Unknown;
    HWND child = ::GetWindow(view, GW_CHILD);
    for (unsigned step = 0; child && step < kWindowWalkLimit; ++step) {
        const auto coverage = WindowAt(child, screen, region);
        if (coverage == Coverage::Unknown) return LayerExposure::Unknown;
        if (coverage == Coverage::Covered && child != list) return LayerExposure::ShellControl;
        child = ::GetWindow(child, GW_HWNDNEXT);
    }
    if (child) return LayerExposure::Unknown;

    const auto list_coverage = WindowAt(list, screen, region);
    if (list_coverage == Coverage::Clear) return LayerExposure::Exposed;
    if (list_coverage != Coverage::Covered) return LayerExposure::Unknown;
    const auto client = ReadWindowClient(list);
    if (!client || !Contains(client->physical, screen)) return LayerExposure::ShellControl;
    child = ::GetWindow(list, GW_CHILD);
    for (unsigned step = 0; child && step < kWindowWalkLimit; ++step) {
        const auto coverage = WindowAt(child, screen, region);
        if (coverage == Coverage::Unknown) return LayerExposure::Unknown;
        if (coverage == Coverage::Covered) return LayerExposure::ShellControl;
        child = ::GetWindow(child, GW_HWNDNEXT);
    }
    if (child) return LayerExposure::Unknown;

    const auto icons = CurrentIcons();
    if (!icons || icons->view != view || icons->list != list ||
        !SameRect(icons->list_rect, client->physical)) return LayerExposure::IconCacheUnavailable;
    return std::any_of(icons->bounds.begin(), icons->bounds.end(), [screen](RECT icon) {
        return Contains(icon, screen);
    }) ? LayerExposure::Icon : LayerExposure::Exposed;
}

bool DesktopHitTest::Exposed(POINT screen) const {
    return Classify(screen, true) == LayerExposure::Exposed;
}

LayerExposure DesktopHitTest::Classify(POINT screen, bool include_top_level_cover,
                                      HWND* top_level_cover) const {
    if (top_level_cover) *top_level_cover = nullptr;
    const HWND floating = FloatingSurface(layer_);
    const HWND root = floating ? floating : DesktopRoot(layer_);
    if (!root) return LayerExposure::Unknown;
    const WindowRegion region;
    if (!region.value) return LayerExposure::Unknown;
    const Coverage layer_coverage = WindowAt(layer_, screen, region.value);
    const Coverage root_coverage = WindowAt(root, screen, region.value, true);
    if (layer_coverage == Coverage::Unknown || root_coverage == Coverage::Unknown) {
        return LayerExposure::Unknown;
    }
    if (layer_coverage == Coverage::Clear || root_coverage == Coverage::Clear) {
        return LayerExposure::OutsideLayer;
    }

    if (include_top_level_cover) {
        HWND above = ::GetWindow(root, GW_HWNDPREV);
        for (unsigned step = 0; above && step < kWindowWalkLimit; ++step) {
            const auto coverage = WindowAt(above, screen, region.value, true);
            if (coverage == Coverage::Unknown) return LayerExposure::Unknown;
            if (coverage == Coverage::Covered) {
                if (top_level_cover) *top_level_cover = above;
                return LayerExposure::TopLevelCover;
            }
            above = ::GetWindow(above, GW_HWNDPREV);
        }
        if (above) return LayerExposure::Unknown;
    }
    if (floating || root == layer_) return LayerExposure::Exposed;

    // Read the actual Progman child stack every time ownership is requested.
    // Other wallpaper processes require no registration or hook ordering.
    HWND above = ::GetWindow(layer_, GW_HWNDPREV);
    for (unsigned step = 0; above && step < kWindowWalkLimit; ++step) {
        if (::GetAncestor(above, GA_PARENT) != root) return LayerExposure::Unknown;
        const auto coverage = WindowAt(above, screen, region.value);
        if (coverage == Coverage::Unknown) return LayerExposure::Unknown;
        if (coverage == Coverage::Covered) {
            if (!HasClass(above, L"SHELLDLL_DefView") || ProcessId(above) != ProcessId(root) ||
                above != ::FindWindowExW(root, nullptr, L"SHELLDLL_DefView", nullptr)) {
                return LayerExposure::DesktopChildCover;
            }
            const auto shell = ShellBackground(above, screen, region.value);
            if (shell != LayerExposure::Exposed) return shell;
        }
        above = ::GetWindow(above, GW_HWNDPREV);
    }
    if (above || ::GetAncestor(layer_, GA_PARENT) != root) return LayerExposure::Unknown;
    return LayerExposure::Exposed;
}

}  // namespace wlp::interaction::detail
