#pragma once

#include <windows.h>

#include <memory>
#include <optional>
#include <vector>

namespace wlp::interaction::detail {

// Only the icon cache thread owns this connection. The mouse hook never waits
// on the desktop provider, a process handle or a shared-memory transaction.
class IconReader {
public:
    using Bounds = std::optional<std::vector<RECT>>;
    using ReadBounds = Bounds (*)(HWND list, RECT client);

    IconReader();
    ~IconReader();
    IconReader(const IconReader&) = delete;
    IconReader& operator=(const IconReader&) = delete;

    // Executables which support the private child mode opt in at their entry
    // point. ReadBounds is a compiled-in function, never a command-line value.
    static std::optional<int> Dispatch(int argc, wchar_t** argv, ReadBounds read);
    Bounds Read(HWND list, RECT client);
    void Stop();

private:
    struct Process;
    std::unique_ptr<Process> process_;
    unsigned failures_ = 0;
    ULONGLONG retry_after_ = 0;
};

}  // namespace wlp::interaction::detail
