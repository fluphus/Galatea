#include "touchpad_input.h"

#include "touchpad_gesture.h"

extern "C" {
#include <hidsdi.h>
}
#include <hidusage.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <new>
#include <utility>
#include <vector>

namespace wlp::interaction::detail {
namespace {

constexpr wchar_t kInputClass[] = L"WlpTouchpadInput";
constexpr UINT_PTR kArmTimer = 1;
constexpr UINT kArmIntervalMs = 25;
constexpr ULONGLONG kRawIdleMs = 140;
constexpr DWORD kMaxRawBytes = 32 * 1024;
constexpr DWORD kMaxDescriptorBytes = 64 * 1024;
constexpr unsigned kMaxControls = 1024;
constexpr USAGE kConfidence = 0x47;

bool Down(int key) {
    return (::GetAsyncKeyState(key) & 0x8000) != 0;
}

std::optional<TouchpadOptions> WindowsOptions() {
#ifdef TOUCHPAD_PARAMETERS_VERSION_1
    // SPI_GETTOUCHPADPARAMETERS is a read-only Windows 11 24H2 request. Use
    // its documented value to keep the rest of the target on its existing SDK level.
    constexpr UINT kReadTouchpadParameters = 0x00AE;
    TOUCHPAD_PARAMETERS_V1 settings{};
    settings.versionNumber = TOUCHPAD_PARAMETERS_VERSION_1;
    if (::SystemParametersInfoW(kReadTouchpadParameters, sizeof(settings), &settings, 0) &&
        settings.touchpadActive && (settings.panEnabled || settings.zoomEnabled)) {
        return TouchpadOptions{settings.panEnabled != 0, settings.zoomEnabled != 0,
                               settings.scrollDirectionReversed != 0};
    }
#endif
    return std::nullopt;
}

bool IsTouchpad(USAGE page, USAGE usage) {
    return page == HID_USAGE_PAGE_DIGITIZER && usage == HID_USAGE_DIGITIZER_TOUCH_PAD;
}

bool CanRegister(HWND window) {
    UINT count = 0;
    if (::GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) == UINT(-1) ||
        count > kMaxControls) return false;
    if (count == 0) return true;
    std::vector<RAWINPUTDEVICE> devices(count);
    const UINT read = ::GetRegisteredRawInputDevices(devices.data(), &count, sizeof(RAWINPUTDEVICE));
    if (read == UINT(-1) || read > devices.size()) return false;
    return std::none_of(devices.begin(), devices.begin() + read, [window](const auto& device) {
        if (device.hwndTarget == window) return false;
        return IsTouchpad(device.usUsagePage, device.usUsage) ||
               (device.usUsagePage == HID_USAGE_PAGE_DIGITIZER &&
                (device.dwFlags & RIDEV_PAGEONLY) != 0);
    });
}

const HIDP_VALUE_CAPS* FindValue(std::span<const HIDP_VALUE_CAPS> values, USAGE page, USAGE usage,
                                USHORT link, std::optional<UCHAR> report = std::nullopt) {
    const auto value = std::find_if(values.begin(), values.end(), [&](const auto& cap) {
        return cap.UsagePage == page && cap.LinkCollection == link && !cap.IsRange &&
               cap.NotRange.Usage == usage && cap.ReportCount == 1 && cap.LogicalMin >= 0 &&
               (!report || cap.ReportID == *report);
    });
    return value == values.end() ? nullptr : &*value;
}

std::optional<USHORT> FindButton(std::span<const HIDP_BUTTON_CAPS> buttons, USAGE usage,
                                 USHORT link, UCHAR report) {
    for (const auto& cap : buttons) {
        if (cap.UsagePage != HID_USAGE_PAGE_DIGITIZER || cap.LinkCollection != link ||
            cap.ReportID != report) continue;
        if (!cap.IsRange && cap.NotRange.Usage == usage) return cap.NotRange.DataIndex;
        if (cap.IsRange && usage >= cap.Range.UsageMin && usage <= cap.Range.UsageMax) {
            return static_cast<USHORT>(cap.Range.DataIndexMin + usage - cap.Range.UsageMin);
        }
    }
    return std::nullopt;
}

const HIDP_DATA* Field(std::span<const HIDP_DATA> data, USHORT index) {
    const auto item = std::find_if(data.begin(), data.end(), [index](const auto& field) {
        return field.DataIndex == index;
    });
    return item == data.end() ? nullptr : &*item;
}

double AxisRatio(const HIDP_VALUE_CAPS& x, const HIDP_VALUE_CAPS& y) {
    const double width = static_cast<double>(x.PhysicalMax) - x.PhysicalMin;
    const double height = static_cast<double>(y.PhysicalMax) - y.PhysicalMin;
    if (x.Units == 0 || x.Units != y.Units || width <= 0 || height <= 0) return 1;
    const auto exponent = [](ULONG value) {
        const auto nibble = static_cast<int>(value & 0xf);
        return nibble >= 8 ? nibble - 16 : nibble;
    };
    return std::clamp(height / width * std::pow(10.0, exponent(y.UnitsExp) - exponent(x.UnitsExp)),
                      0.2, 3.0);
}

struct Axis {
    USHORT index;
    ULONG minimum;
    ULONG maximum;

    std::optional<double> Read(std::span<const HIDP_DATA> data) const {
        const auto* field = Field(data, index);
        if (!field || field->RawValue < minimum || field->RawValue > maximum) return std::nullopt;
        return static_cast<double>(field->RawValue - minimum) / (maximum - minimum);
    }
};

Axis ReadAxis(const HIDP_VALUE_CAPS& cap) {
    return {cap.NotRange.DataIndex, static_cast<ULONG>(cap.LogicalMin), static_cast<ULONG>(cap.LogicalMax)};
}

struct Finger {
    USHORT id;
    USHORT tip;
    USHORT confidence;
    Axis x;
    Axis y;
    double y_ratio;
};

class HidTouchpad {
public:
    bool Read(HANDLE device) {
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT size = sizeof(info);
        if (!device || ::GetRawInputDeviceInfoW(device, RIDI_DEVICEINFO, &info, &size) == UINT(-1) ||
            info.dwType != RIM_TYPEHID || !IsTouchpad(info.hid.usUsagePage, info.hid.usUsage)) return false;

        size = 0;
        if (::GetRawInputDeviceInfoW(device, RIDI_PREPARSEDDATA, nullptr, &size) == UINT(-1) ||
            size == 0 || size > kMaxDescriptorBytes) return false;
        descriptor_.resize(size);
        if (::GetRawInputDeviceInfoW(device, RIDI_PREPARSEDDATA, descriptor_.data(), &size) == UINT(-1)) {
            return false;
        }

        HIDP_CAPS capabilities{};
        if (::HidP_GetCaps(Data(), &capabilities) != HIDP_STATUS_SUCCESS ||
            !IsTouchpad(capabilities.UsagePage, capabilities.Usage) ||
            capabilities.InputReportByteLength == 0 ||
            capabilities.NumberInputValueCaps > kMaxControls ||
            capabilities.NumberInputButtonCaps > kMaxControls ||
            capabilities.NumberLinkCollectionNodes > kMaxControls) return false;

        USHORT value_count = capabilities.NumberInputValueCaps;
        USHORT button_count = capabilities.NumberInputButtonCaps;
        std::vector<HIDP_VALUE_CAPS> values(value_count);
        std::vector<HIDP_BUTTON_CAPS> buttons(button_count);
        if (value_count == 0 || button_count == 0 ||
            ::HidP_GetValueCaps(HidP_Input, values.data(), &value_count, Data()) != HIDP_STATUS_SUCCESS ||
            ::HidP_GetButtonCaps(HidP_Input, buttons.data(), &button_count, Data()) != HIDP_STATUS_SUCCESS) {
            return false;
        }
        values.resize(value_count);
        buttons.resize(button_count);
        const auto* count = FindValue(values, HID_USAGE_PAGE_DIGITIZER, HID_USAGE_DIGITIZER_CONTACT_COUNT, 0);
        if (!count) return false;
        report_id_ = count->ReportID;
        count_ = count->NotRange.DataIndex;
        const auto* scan = FindValue(values, HID_USAGE_PAGE_DIGITIZER, HID_USAGE_DIGITIZER_SCAN_TIME, 0, report_id_);
        if (!scan) return false;
        scan_ = scan->NotRange.DataIndex;
        bytes_ = capabilities.InputReportByteLength;

        for (USHORT link = 1; link < capabilities.NumberLinkCollectionNodes; ++link) {
            const auto* id = FindValue(values, HID_USAGE_PAGE_DIGITIZER,
                                       HID_USAGE_DIGITIZER_CONTACT_IDENTIFIER, link, report_id_);
            if (!id) continue;
            const auto* x = FindValue(values, HID_USAGE_PAGE_GENERIC, HID_USAGE_GENERIC_X, link, report_id_);
            const auto* y = FindValue(values, HID_USAGE_PAGE_GENERIC, HID_USAGE_GENERIC_Y, link, report_id_);
            const auto tip = FindButton(buttons, HID_USAGE_DIGITIZER_TIP_SWITCH, link, report_id_);
            const auto confidence = FindButton(buttons, kConfidence, link, report_id_);
            if (!x || !y || !tip || !confidence ||
                x->LogicalMax <= x->LogicalMin || y->LogicalMax <= y->LogicalMin ||
                fingers_.size() == contacts_.size()) return false;
            fingers_.push_back(Finger{id->NotRange.DataIndex, *tip, *confidence,
                                      ReadAxis(*x), ReadAxis(*y), AxisRatio(*x, *y)});
        }
        if (fingers_.empty()) return false;
        for (const auto& button : buttons) {
            if (button.UsagePage == HID_USAGE_PAGE_BUTTON && button.ReportID == report_id_) {
                const USHORT first = button.IsRange ? button.Range.DataIndexMin : button.NotRange.DataIndex;
                const USHORT last = button.IsRange ? button.Range.DataIndexMax : first;
                click_buttons_.push_back({first, last});
            }
        }
        const ULONG controls = ::HidP_MaxDataListLength(HidP_Input, Data());
        if (controls == 0 || controls > kMaxControls) return false;
        fields_.resize(controls);
        return true;
    }

    std::optional<TouchpadPacket> Parse(const BYTE* report, DWORD bytes) {
        if (bytes != bytes_ || report[0] != report_id_) return std::nullopt;
        ULONG count = static_cast<ULONG>(fields_.size());
        if (::HidP_GetData(HidP_Input, fields_.data(), &count, Data(),
                           reinterpret_cast<PCHAR>(const_cast<BYTE*>(report)), bytes) != HIDP_STATUS_SUCCESS ||
            count > fields_.size()) return std::nullopt;

        const std::span<const HIDP_DATA> data(fields_.data(), count);
        const auto* total = Field(data, count_);
        const auto* scan = Field(data, scan_);
        if (!total || !scan || total->RawValue > contacts_.size()) return std::nullopt;
        const bool clicked = std::any_of(data.begin(), data.end(), [&](const HIDP_DATA& field) {
            return field.On && std::any_of(click_buttons_.begin(), click_buttons_.end(), [&](auto range) {
                return field.DataIndex >= range.first && field.DataIndex <= range.second;
            });
        });
        std::size_t i = 0;
        for (const auto& finger : fingers_) {
            const auto* id = Field(data, finger.id);
            const auto* tip = Field(data, finger.tip);
            const auto* confidence = Field(data, finger.confidence);
            const auto x = finger.x.Read(data);
            const auto y = finger.y.Read(data);
            if (!id || (tip && tip->On && (!x || !y))) return std::nullopt;
            contacts_[i++] = {id->RawValue, x.value_or(0), y.value_or(0) * finger.y_ratio,
                              tip && tip->On, confidence && confidence->On};
        }
        return TouchpadPacket{scan->RawValue, total->RawValue, {contacts_.data(), i}, clicked};
    }

private:
    PHIDP_PREPARSED_DATA Data() {
        return reinterpret_cast<PHIDP_PREPARSED_DATA>(descriptor_.data());
    }

    UCHAR report_id_ = 0;
    USHORT count_ = 0;
    USHORT scan_ = 0;
    USHORT bytes_ = 0;
    std::vector<BYTE> descriptor_;
    std::vector<Finger> fingers_;
    std::vector<std::pair<USHORT, USHORT>> click_buttons_;
    std::vector<HIDP_DATA> fields_;
    std::array<TouchpadContact, 5> contacts_{};
};

}  // namespace

class TouchpadInput::Impl {
public:
    bool Start(void* context, Hit hit, Zoom zoom);
    void Enable(bool enabled);
    bool Active() const;
    TouchpadState State() const { return state_; }
    void Stop();

private:
    static LRESULT CALLBACK Procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam);
    std::optional<TouchpadTarget> Target();
    void Poll();
    void Accept(HRAWINPUT handle);
    void ResetRaw();
    void Disarm();

    HWND window_ = nullptr;
    void* context_ = nullptr;
    Hit hit_ = nullptr;
    Zoom zoom_ = nullptr;
    bool enabled_ = false;
    bool armed_ = false;
    TouchpadState state_ = TouchpadState::Offline;
    bool cancelled_ = false;
    HANDLE device_ = nullptr;
    std::optional<HidTouchpad> descriptor_;
    std::vector<std::byte> raw_input_;
    ULONGLONG last_raw_ = 0;
    ULONGLONG retry_at_ = 0;
    TouchpadOptions options_;
    TouchpadGesture gesture_;
};

bool TouchpadInput::Impl::Start(void* context, Hit hit, Zoom zoom) {
    if (window_ || !hit || !zoom) return false;
    const HINSTANCE instance = ::GetModuleHandleW(nullptr);
    WNDCLASSW window_class{};
    window_class.hInstance = instance;
    window_class.lpfnWndProc = Procedure;
    window_class.lpszClassName = kInputClass;
    if (!::RegisterClassW(&window_class) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }
    window_ = ::CreateWindowExW(0, kInputClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                 nullptr, instance, this);
    if (!window_) return false;
    context_ = context;
    hit_ = hit;
    zoom_ = zoom;
    return true;
}

void TouchpadInput::Impl::Enable(bool enabled) {
    if (!window_ || enabled == enabled_) return;
    enabled_ = enabled;
    if (enabled_) {
        enabled_ = ::SetTimer(window_, kArmTimer, kArmIntervalMs, nullptr) != 0;
        state_ = enabled_ ? TouchpadState::Ready : TouchpadState::Unavailable;
    } else {
        state_ = TouchpadState::Offline;
        ::KillTimer(window_, kArmTimer);
        Disarm();
        cancelled_ = false;
        retry_at_ = 0;
    }
}

bool TouchpadInput::Impl::Active() const {
    return armed_ && gesture_.Tracking() && ::GetTickCount64() - last_raw_ <= kRawIdleMs;
}

void TouchpadInput::Impl::Stop() {
    if (!window_) return;
    Enable(false);
    ::DestroyWindow(window_);
    window_ = nullptr;
    context_ = nullptr;
    hit_ = nullptr;
    zoom_ = nullptr;
}

LRESULT CALLBACK TouchpadInput::Impl::Procedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
    if (self) {
        try {
            if (message == WM_TIMER && wparam == kArmTimer && self->enabled_) {
                self->Poll();
                return 0;
            }
            if (message == WM_INPUT && self->armed_) self->Accept(reinterpret_cast<HRAWINPUT>(lparam));
        } catch (const std::bad_alloc&) {
            self->Disarm();
            self->retry_at_ = ::GetTickCount64() + 1000;
        }
    }
    return ::DefWindowProcW(window, message, wparam, lparam);
}

std::optional<TouchpadTarget> TouchpadInput::Impl::Target() {
    if (!Down(VK_LMENU) && !Down(VK_RMENU)) {
        cancelled_ = false;
        return std::nullopt;
    }
    if (Down(VK_ESCAPE)) cancelled_ = true;
    if (cancelled_ || Down(VK_CONTROL) || Down(VK_SHIFT) || Down(VK_LWIN) || Down(VK_RWIN) ||
        Down(VK_LBUTTON) || Down(VK_RBUTTON) || Down(VK_MBUTTON) ||
        Down(VK_XBUTTON1) || Down(VK_XBUTTON2)) return std::nullopt;

    POINT screen{};
    if (!::GetPhysicalCursorPos(&screen)) return std::nullopt;
    const auto tile = hit_(context_, screen);
    if (!tile) return std::nullopt;
    return TouchpadTarget{screen, *tile};
}

void TouchpadInput::Impl::Poll() {
    // Polling is needed when Alt is pressed while the cursor is stationary.
    if (!Target()) {
        Disarm();
        return;
    }
    const auto now = ::GetTickCount64();
    if (armed_) {
        if (last_raw_ != 0 && now - last_raw_ > kRawIdleMs) ResetRaw();
        return;
    }
    if (now < retry_at_) return;
    retry_at_ = now + 1000;
    const auto options = WindowsOptions();
    if (!options || !CanRegister(window_)) {
        state_ = TouchpadState::Unavailable;
        return;
    }
    options_ = *options;

    const RAWINPUTDEVICE sink{HID_USAGE_PAGE_DIGITIZER, HID_USAGE_DIGITIZER_TOUCH_PAD,
                              RIDEV_INPUTSINK, window_};
    armed_ = ::RegisterRawInputDevices(&sink, 1, sizeof(sink)) != FALSE;
    state_ = armed_ ? TouchpadState::Listening : TouchpadState::Unavailable;
    if (armed_) retry_at_ = 0;
}

void TouchpadInput::Impl::Accept(HRAWINPUT handle) {
    const auto target = Target();
    if (!target) {
        Disarm();
        return;
    }
    RAWINPUTHEADER header{};
    UINT bytes = sizeof(header);
    if (::GetRawInputData(handle, RID_HEADER, &header, &bytes, sizeof(header)) != sizeof(header) ||
        header.dwType != RIM_TYPEHID || !header.hDevice) return;
    if (header.hDevice != device_) {
        ResetRaw();
        if (state_ < TouchpadState::Data) state_ = TouchpadState::Data;
        device_ = header.hDevice;
        HidTouchpad candidate;
        if (candidate.Read(device_)) descriptor_ = std::move(candidate);
    }
    if (!descriptor_) return;

    constexpr DWORD kPayloadOffset = static_cast<DWORD>(offsetof(RAWINPUT, data.hid.bRawData));
    bytes = 0;
    if (::GetRawInputData(handle, RID_INPUT, nullptr, &bytes, sizeof(header)) == UINT(-1) ||
        bytes < kPayloadOffset || bytes > kMaxRawBytes) return;
    raw_input_.resize(bytes);
    const UINT read = ::GetRawInputData(handle, RID_INPUT, raw_input_.data(), &bytes, sizeof(header));
    if (read != bytes || read == UINT(-1)) return;
    const auto& hid = reinterpret_cast<const RAWINPUT*>(raw_input_.data())->data.hid;
    if (hid.dwSizeHid == 0 || hid.dwCount > (read - kPayloadOffset) / hid.dwSizeHid) return;

    last_raw_ = ::GetTickCount64();
    for (DWORD i = 0; i < hid.dwCount; ++i) {
        const auto packet = descriptor_->Parse(hid.bRawData + i * hid.dwSizeHid, hid.dwSizeHid);
        if (!packet) continue;
        if (state_ < TouchpadState::Decoded) state_ = TouchpadState::Decoded;
        const auto zoom = gesture_.Feed(*packet, *target, options_);
        if (zoom) {
            state_ = TouchpadState::Zoom;
            zoom_(context_, zoom->target.screen, zoom->target.tile, zoom->wheel_delta);
        }
    }
    raw_input_.clear();
}

void TouchpadInput::Impl::ResetRaw() {
    last_raw_ = 0;
    gesture_.Reset();
    raw_input_.clear();
    descriptor_.reset();
    device_ = nullptr;
}

void TouchpadInput::Impl::Disarm() {
    if (armed_) {
        const RAWINPUTDEVICE remove{HID_USAGE_PAGE_DIGITIZER, HID_USAGE_DIGITIZER_TOUCH_PAD,
                                    RIDEV_REMOVE, nullptr};
        (void)::RegisterRawInputDevices(&remove, 1, sizeof(remove));
        armed_ = false;
        retry_at_ = 0;
    }
    ResetRaw();
}

TouchpadInput::TouchpadInput() : impl_(std::make_unique<Impl>()) {}
TouchpadInput::~TouchpadInput() { impl_->Stop(); }
bool TouchpadInput::Start(void* context, Hit hit, Zoom zoom) { return impl_->Start(context, hit, zoom); }
void TouchpadInput::SetEnabled(bool enabled) { impl_->Enable(enabled); }
bool TouchpadInput::ActiveGesture() const { return impl_->Active(); }
TouchpadState TouchpadInput::State() const { return impl_->State(); }
void TouchpadInput::Stop() { impl_->Stop(); }

}  // namespace wlp::interaction::detail
