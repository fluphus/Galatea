#include "icon_reader.h"

#include "common/win32_raii.h"
#include "pointer_geometry.h"

#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

namespace wlp::interaction::detail {
namespace {

using win32::UniqueHandle;
constexpr auto kMode = L"__desktop-icon-reader";
constexpr DWORD kProtocol = 0x49434f31; // ICO1
constexpr int kMaximumBounds = 8192;
constexpr DWORD kReplyTimeout = 850;
std::atomic<bool> enabled{false};

// The mapping and three synchronization handles are anonymous. The only
// content crossing the process boundary is window geometry, never icon names,
// input events or game data. Event handoff gives each side exclusive access.
struct Exchange {
    DWORD protocol, serial;
    HWND list;
    RECT client;
    DWORD completed;
    int count;
    RECT rects[kMaximumBounds];
};
static_assert(std::is_trivially_copyable_v<Exchange>);

struct View {
    Exchange* packet = nullptr;
    bool Attach(HANDLE mapping) {
        packet = static_cast<Exchange*>(
            ::MapViewOfFile(mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Exchange)));
        return packet != nullptr;
    }
    ~View() { if (packet) ::UnmapViewOfFile(packet); }
};

HANDLE Inherited(const wchar_t* value) {
    if (!value || !*value || std::wcsspn(value, L"0123456789") != std::wcslen(value)) return nullptr;
    const auto n = std::wcstoull(value, nullptr, 10);
    if (!n || n >= (std::numeric_limits<uintptr_t>::max)()) return nullptr;
    const auto h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(n));
    DWORD flags = 0;
    return ::GetHandleInformation(h, &flags) && (flags & HANDLE_FLAG_INHERIT) ? h : nullptr;
}

int Serve(wchar_t** args, IconReader::ReadBounds read) {
    const UniqueHandle owner(Inherited(args[0])), request(Inherited(args[1])),
                       reply(Inherited(args[2])), mapping(Inherited(args[3]));
    View view;
    if (!owner || !request || !reply || !mapping || !view.Attach(mapping.get()) ||
        view.packet->protocol != kProtocol || !read) return 2;
    const DpiContext dpi;
    if (!dpi || FAILED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 3;
    const auto release = win32::MakeScopeExit([] { ::CoUninitialize(); });
    const HANDLE signals[]{owner.get(), request.get()};
    for (;;) {
        const DWORD event = ::WaitForMultipleObjects(2, signals, FALSE, INFINITE);
        if (event == WAIT_OBJECT_0) return 0;
        if (event != WAIT_OBJECT_0 + 1) return 4;
        auto& packet = *view.packet;
        const DWORD serial = packet.serial;
        if (!serial) return 0;
        if (packet.protocol != kProtocol) return 5;
        const auto bounds = read(packet.list, packet.client);
        int count = -1;
        if (bounds && bounds->size() <= kMaximumBounds) {
            std::copy(bounds->begin(), bounds->end(), packet.rects);
            count = static_cast<int>(bounds->size());
        }
        packet.count = count;
        packet.completed = serial;
        if (!::SetEvent(reply.get())) return 6;
    }
}

}  // namespace

std::optional<int> IconReader::Dispatch(int argc, wchar_t** argv, ReadBounds read) {
    if (argc > 1 && std::wstring_view(argv[1]) == kMode) {
        return argc == 6 ? Serve(argv + 2, read) : 2;
    }
    enabled.store(true);
    return std::nullopt;
}

struct IconReader::Process {
    UniqueHandle process, job, request, reply;
    View view;
    DWORD serial = 0;
    bool outstanding = false;

    bool Start() {
        wchar_t path[32768]{};
        const auto n = ::GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (!n || n >= std::size(path)) return false;
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        UniqueHandle owner(::OpenProcess(SYNCHRONIZE, TRUE, ::GetCurrentProcessId()));
        UniqueHandle mapping(::CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE,
                                                   0, sizeof(Exchange), nullptr));
        request.reset(::CreateEventW(&sa, FALSE, FALSE, nullptr));
        reply.reset(::CreateEventW(&sa, FALSE, FALSE, nullptr));
        if (!owner || !mapping || !request || !reply || !view.Attach(mapping.get())) return false;
        view.packet->protocol = kProtocol;
        HANDLE pass[]{owner.get(), request.get(), reply.get(), mapping.get()};
        SIZE_T bytes = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (bytes == 0) return false;
        std::vector<std::byte> attributes(bytes);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (!::InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return false;
        const auto cleanup = win32::MakeScopeExit([&] {
            ::DeleteProcThreadAttributeList(startup.lpAttributeList);
        });
        if (!::UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                         pass, sizeof(pass), nullptr, nullptr)) return false;
        std::wstring args = std::wstring(L"\"") + path + L"\" " + kMode;
        for (HANDLE handle : pass) {
            args += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(handle));
        }
        PROCESS_INFORMATION child{};
        if (!::CreateProcessW(path, args.data(), nullptr, nullptr, TRUE,
                              EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
                              &startup.StartupInfo, &child)) return false;
        process.reset(child.hProcess);
        ::CloseHandle(child.hThread);
        for (HANDLE handle : pass) ::SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0);

        // The child already waits on its parent. A job also covers a provider
        // that hangs inside a call while the parent is being shut down.
        job.reset(::CreateJobObjectW(nullptr, nullptr));
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION options{};
            options.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            if (!::SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                                           &options, sizeof(options)) ||
                !::AssignProcessToJobObject(job.get(), process.get())) job.reset();
        }
        return true;
    }

    bool Query(HWND list, RECT client, Bounds& result) {
        auto& packet = *view.packet;
        if (++serial == 0) ++serial;
        packet.serial = serial;
        packet.list = list;
        packet.client = client;
        packet.count = -1;
        packet.completed = 0;
        outstanding = true;
        if (!::SetEvent(request.get())) return false;
        const HANDLE signals[]{process.get(), reply.get()};
        if (::WaitForMultipleObjects(2, signals, FALSE, kReplyTimeout) != WAIT_OBJECT_0 + 1) return false;
        outstanding = false;
        if (packet.protocol != kProtocol || packet.completed != serial || packet.serial != serial ||
            packet.list != list || !SameRect(packet.client, client)) return false;
        const int count = packet.count;
        if (count == -1) return true; // no reliable snapshot this time
        if (count < 0 || count > kMaximumBounds) return false;
        std::vector<RECT> rects(packet.rects, packet.rects + count);
        for (const auto& r : rects) {
            if (r.left < client.left || r.top < client.top || r.right > client.right ||
                r.bottom > client.bottom || r.left >= r.right || r.top >= r.bottom) return false;
        }
        result = std::move(rects);
        return true;
    }

    ~Process() {
        if (!process || ::WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) return;
        if (!outstanding) {
            view.packet->serial = 0;
            ::SetEvent(request.get());
            if (::WaitForSingleObject(process.get(), 250) != WAIT_TIMEOUT) return;
        }
        // This is exclusively the helper just created by Start(). There are
        // no game handles, pending writes or recovery obligations in it.
        if (job) job.reset();
        else ::TerminateProcess(process.get(), ERROR_TIMEOUT);
        (void)::WaitForSingleObject(process.get(), 100);
    }
};

IconReader::IconReader() = default;
IconReader::~IconReader() = default;

void IconReader::Stop() { process_.reset(); }

IconReader::Bounds IconReader::Read(HWND list, RECT client) {
    if (!enabled.load() || !list || !Positive(client) || ::GetTickCount64() < retry_after_)
        return std::nullopt;
    if (!process_) {
        auto next = std::make_unique<Process>();
        if (next->Start()) process_ = std::move(next);
    }
    Bounds bounds;
    if (process_ && process_->Query(list, client, bounds)) {
        failures_ = 0;
        return bounds;
    }
    Stop();
    // Don't relaunch an unhealthy provider in a tight loop.
    retry_after_ = ::GetTickCount64() + (500ull << std::min(failures_, 5u));
    if (failures_ < 5) ++failures_;
    return std::nullopt;
}

}  // namespace wlp::interaction::detail
