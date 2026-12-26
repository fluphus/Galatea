// Wallpaper project — services/audio/AudioSessionController.cpp
#include "audio/AudioSessionController.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <audiopolicy.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

#include "common/Utf8Path.h"

using Microsoft::WRL::ComPtr;

namespace wp::audio {
namespace {

// EventContext GUID so other IAudioSessionEvents clients can tell our changes
// apart from the user's own.
const GUID kOurEventContext = {
    0x6d2b7a12, 0x5c9e, 0x4f37, {0x9b, 0xa2, 0x3c, 0x77, 0x21, 0x84, 0x5e, 0x01}};

std::string WideToUtf8(const wchar_t* text) {
    if (!text || !*text) return {};
    const int length = static_cast<int>(wcslen(text));
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return {};
    std::string out(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), bytes, nullptr, nullptr);
    return out;
}

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool SameVolume(float a, float b) { return std::abs(a - b) <= 1e-3f; }

// ---------------------------------------------------------------------------
// IMMNotificationClient: device added/removed/default changed.
// Callbacks only latch a pending event; the owner polls ConsumeDeviceChange().
// ---------------------------------------------------------------------------
class AudioDeviceNotificationClient final : public IMMNotificationClient {
public:
    using Handler = std::function<void(AudioDeviceChangeKind, std::wstring, bool)>;

    explicit AudioDeviceNotificationClient(Handler handler) : handler_(std::move(handler)) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG value = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (value == 0) delete this;
        return value;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *object = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR deviceId, DWORD /*newState*/) override {
        handler_(AudioDeviceChangeKind::DeviceStateChanged, deviceId ? deviceId : L"", true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR deviceId) override {
        handler_(AudioDeviceChangeKind::DeviceAdded, deviceId ? deviceId : L"", true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR deviceId) override {
        handler_(AudioDeviceChangeKind::DeviceRemoved, deviceId ? deviceId : L"", true);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole /*role*/,
                                                     LPCWSTR deviceId) override {
        handler_(AudioDeviceChangeKind::DefaultDeviceChanged, deviceId ? deviceId : L"",
                 flow == eRender);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR deviceId,
                                                     const PROPERTYKEY /*key*/) override {
        handler_(AudioDeviceChangeKind::PropertyValueChanged, deviceId ? deviceId : L"", true);
        return S_OK;
    }

private:
    ~AudioDeviceNotificationClient() = default;
    std::atomic<ULONG> ref_{1};
    Handler handler_;
};

// ---------------------------------------------------------------------------
// IAudioSessionNotification: new session on the default endpoint (skeleton).
// ---------------------------------------------------------------------------
class AudioSessionNotificationClient final : public IAudioSessionNotification {
public:
    using Handler = std::function<void()>;
    explicit AudioSessionNotificationClient(Handler handler) : handler_(std::move(handler)) {}

    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(ref_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG value = static_cast<ULONG>(ref_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (value == 0) delete this;
        return value;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IAudioSessionNotification)) {
            *object = static_cast<IAudioSessionNotification*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl* /*newSession*/) override {
        if (handler_) handler_();
        return S_OK;
    }

private:
    ~AudioSessionNotificationClient() = default;
    std::atomic<ULONG> ref_{1};
    Handler handler_;
};

}  // namespace

const char* ToString(AudioDeviceChangeKind kind) noexcept {
    switch (kind) {
        case AudioDeviceChangeKind::Unknown: return "unknown";
        case AudioDeviceChangeKind::DefaultDeviceChanged: return "default_device_changed";
        case AudioDeviceChangeKind::DeviceAdded: return "device_added";
        case AudioDeviceChangeKind::DeviceRemoved: return "device_removed";
        case AudioDeviceChangeKind::DeviceStateChanged: return "device_state_changed";
        case AudioDeviceChangeKind::PropertyValueChanged: return "property_value_changed";
    }
    return "unknown";
}

struct AudioSessionController::Impl {
    struct SessionRef {
        std::string instanceIdentifier;
        std::string sessionIdentifier;
        std::string displayName;
        std::string endpointId;
        uint32_t processId = 0;
        bool systemSounds = false;
        AudioSessionState state = AudioSessionStateInactive;
        ComPtr<IAudioSessionControl2> control;
        ComPtr<ISimpleAudioVolume> volume;
        ComPtr<IAudioMeterInformation> meter;
    };

    mutable std::mutex mutex;
    Config config{};
    bool comInitialized = false;
    bool initialized = false;
    bool notificationsRegistered = false;
    std::string lastError;

    std::vector<uint32_t> gamePids;
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<AudioDeviceNotificationClient> deviceNotifications;
    ComPtr<AudioSessionNotificationClient> sessionNotifications;
    std::string defaultEndpointId;
    int endpointCount = 0;

    std::vector<SessionRef> sessions;
    bool sessionsDirty = true;

    SessionRestoreStore store;
    OtherAudioDetector activity{};

    std::atomic<bool> deviceChangePending{false};
    AudioDeviceChange pendingChange{};
    std::function<void(const AudioDeviceChange&)> deviceChangeCallback;

    bool IsGamePid(uint32_t pid) const {
        return std::find(gamePids.begin(), gamePids.end(), pid) != gamePids.end();
    }

    void ClearSessions() {
        sessions.clear();
        endpointCount = 0;
    }

    ComPtr<IMMDevice> PickDefaultDevice() {
        ComPtr<IMMDevice> device;
        if (enumerator) {
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) &&
                device) {
                return device;
            }
            device.Reset();
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device)) && device) {
                return device;
            }
            device.Reset();
        }
        return device;
    }

    bool AddSessionsFromEndpoint(IMMDevice* endpoint) {
        ComPtr<IAudioSessionManager2> manager;
        if (FAILED(endpoint->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                      reinterpret_cast<void**>(manager.GetAddressOf())))) {
            return false;
        }
        ComPtr<IAudioSessionEnumerator> sessionEnumerator;
        if (FAILED(manager->GetSessionEnumerator(&sessionEnumerator))) return false;

        LPWSTR endpointIdRaw = nullptr;
        std::string endpointId;
        if (SUCCEEDED(endpoint->GetId(&endpointIdRaw)) && endpointIdRaw) {
            endpointId = WideToUtf8(endpointIdRaw);
            CoTaskMemFree(endpointIdRaw);
        }

        int count = 0;
        if (FAILED(sessionEnumerator->GetCount(&count))) return false;
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> control;
            if (FAILED(sessionEnumerator->GetSession(i, &control)) || !control) continue;
            ComPtr<IAudioSessionControl2> control2;
            if (FAILED(control.As(&control2)) || !control2) continue;

            LPWSTR instanceRaw = nullptr;
            if (FAILED(control2->GetSessionInstanceIdentifier(&instanceRaw)) || !instanceRaw) {
                continue;
            }
            LPWSTR sessionRaw = nullptr;
            if (FAILED(control2->GetSessionIdentifier(&sessionRaw))) sessionRaw = nullptr;
            LPWSTR displayRaw = nullptr;
            if (FAILED(control2->GetDisplayName(&displayRaw))) displayRaw = nullptr;

            SessionRef ref;
            ref.instanceIdentifier = WideToUtf8(instanceRaw);
            CoTaskMemFree(instanceRaw);
            if (ref.instanceIdentifier.empty()) continue;
            if (sessionRaw) {
                ref.sessionIdentifier = WideToUtf8(sessionRaw);
                CoTaskMemFree(sessionRaw);
            }
            if (displayRaw) {
                ref.displayName = WideToUtf8(displayRaw);
                CoTaskMemFree(displayRaw);
            }
            ref.endpointId = endpointId;

            DWORD processId = 0;
            control2->GetProcessId(&processId);
            ref.processId = processId;
            ref.systemSounds = control2->IsSystemSoundsSession() == S_OK;
            AudioSessionState state = AudioSessionStateInactive;
            control->GetState(&state);
            ref.state = state;
            control->QueryInterface(IID_PPV_ARGS(&ref.volume));
            control->QueryInterface(IID_PPV_ARGS(&ref.meter));
            ref.control = std::move(control2);
            sessions.push_back(std::move(ref));
        }
        return true;
    }

    void RefreshSessionsInternal() {
        ClearSessions();
        if (!enumerator) return;

        std::vector<ComPtr<IMMDevice>> endpoints;
        const ComPtr<IMMDevice> defaultDevice = PickDefaultDevice();
        if (defaultDevice) {
            LPWSTR defaultIdRaw = nullptr;
            if (SUCCEEDED(defaultDevice->GetId(&defaultIdRaw)) && defaultIdRaw) {
                defaultEndpointId = WideToUtf8(defaultIdRaw);
                CoTaskMemFree(defaultIdRaw);
            }
        }
        if (config.scanAllRenderEndpoints) {
            ComPtr<IMMDeviceCollection> collection;
            if (SUCCEEDED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) &&
                collection) {
                UINT count = 0;
                if (SUCCEEDED(collection->GetCount(&count))) {
                    for (UINT i = 0; i < count; ++i) {
                        ComPtr<IMMDevice> device;
                        if (SUCCEEDED(collection->Item(i, &device)) && device) {
                            endpoints.push_back(std::move(device));
                        }
                    }
                }
            }
        }
        if (endpoints.empty() && defaultDevice) endpoints.push_back(defaultDevice);

        endpointCount = static_cast<int>(endpoints.size());
        for (const auto& endpoint : endpoints) {
            if (endpoint) AddSessionsFromEndpoint(endpoint.Get());
        }
        sessionsDirty = false;
    }

    void OnDeviceChange(AudioDeviceChangeKind kind, std::wstring deviceId, bool isRender) {
        std::function<void(const AudioDeviceChange&)> callback;
        AudioDeviceChange change;
        {
            std::lock_guard<std::mutex> lock(mutex);
            change.kind = kind;
            change.deviceId = WideToUtf8(deviceId.c_str());
            change.isRender = isRender;
            pendingChange = change;
            deviceChangePending.store(true, std::memory_order_release);
            sessionsDirty = true;
            callback = deviceChangeCallback;
        }
        if (callback) callback(change);
    }

    void OnNewSession() {
        std::lock_guard<std::mutex> lock(mutex);
        sessionsDirty = true;
    }

    // Reads current mute/volume of a session; false when unavailable.
    static bool ReadSessionValues(const SessionRef& ref, bool& muted, float& volume) {
        if (!ref.volume) return false;
        BOOL mute = FALSE;
        float level = 1.0f;
        if (FAILED(ref.volume->GetMute(&mute)) || FAILED(ref.volume->GetMasterVolume(&level))) {
            return false;
        }
        muted = mute != FALSE;
        volume = level;
        return true;
    }

    static bool WriteSessionValues(const SessionRef& ref, bool muted, float volume) {
        if (!ref.volume) return false;
        BOOL currentMute = FALSE;
        float currentVolume = 1.0f;
        const bool readable =
            SUCCEEDED(ref.volume->GetMute(&currentMute)) && SUCCEEDED(ref.volume->GetMasterVolume(&currentVolume));
        bool applied = false;
        if (!readable || (currentMute != FALSE) != muted) {
            if (SUCCEEDED(ref.volume->SetMute(muted ? TRUE : FALSE, &kOurEventContext))) applied = true;
        }
        if (!readable || !SameVolume(currentVolume, volume)) {
            if (SUCCEEDED(ref.volume->SetMasterVolume(volume, &kOurEventContext))) applied = true;
        }
        return applied || (readable && (currentMute != FALSE) == muted && SameVolume(currentVolume, volume));
    }

    const SessionVolumeSnapshot* EnsureSnapshot(const SessionRef& ref) {
        if (const SessionVolumeSnapshot* existing = store.FindByInstance(ref.instanceIdentifier)) {
            return existing;
        }
        // Crash-recovery path: a new process instance normally gets a new
        // instance identifier, so also match the stable session identifier and
        // migrate the recorded originals to the new key.
        if (const SessionVolumeSnapshot* old = store.FindBySession(ref.sessionIdentifier)) {
            const bool modified = old->modified;
            const bool originalMute = old->originalMute;
            const float originalVolume = old->originalVolume;
            const std::string sessionIdentifier = old->sessionIdentifier;
            store.Forget(old->instanceIdentifier);
            store.RememberIfAbsent(ref.instanceIdentifier, sessionIdentifier, ref.processId,
                                   originalMute, originalVolume);
            if (SessionVolumeSnapshot* moved = store.FindByInstance(ref.instanceIdentifier)) {
                moved->modified = modified;
            }
            return store.FindByInstance(ref.instanceIdentifier);
        }
        bool muted = false;
        float volume = 1.0f;
        if (!ReadSessionValues(ref, muted, volume)) return nullptr;
        store.RememberIfAbsent(ref.instanceIdentifier, ref.sessionIdentifier, ref.processId, muted,
                               volume);
        return store.FindByInstance(ref.instanceIdentifier);
    }

    bool ApplyToSession(const SessionRef& ref, const AudioDecision& decision) {
        if (!ref.volume) return false;
        const SessionVolumeSnapshot* snapshot = EnsureSnapshot(ref);
        if (!snapshot) return false;

        bool muted = false;
        float volume = 1.0f;
        ReadSessionValues(ref, muted, volume);

        switch (decision.mode) {
            case AudioTargetMode::UserVolume: {
                const bool targetMute = snapshot->originalMute;
                const float targetVolume =
                    std::clamp(snapshot->originalVolume, 0.0f, 1.0f);
                const bool ok = WriteSessionValues(ref, targetMute, targetVolume);
                store.Forget(snapshot->instanceIdentifier);
                return ok;
            }
            case AudioTargetMode::Mute: {
                const bool ok = WriteSessionValues(ref, true, volume);
                store.MarkModified(snapshot->instanceIdentifier);
                return ok;
            }
            case AudioTargetMode::Duck: {
                const float targetVolume = std::clamp(decision.targetVolume, 0.0f, 1.0f);
                const bool ok = WriteSessionValues(ref, false, targetVolume);
                store.MarkModified(snapshot->instanceIdentifier);
                return ok;
            }
        }
        return false;
    }

    bool ApplyImpl(const AudioDecision& decision) {
        if (!initialized || !enumerator) return false;
        if (sessionsDirty) RefreshSessionsInternal();
        size_t controllable = 0;
        for (const auto& ref : sessions) {
            if (!IsGamePid(ref.processId)) continue;
            if (!ref.volume) continue;
            ++controllable;
            ApplyToSession(ref, decision);
        }
        if (controllable == 0) {
            // The game may have (re)created its session; refresh once.
            RefreshSessionsInternal();
            for (const auto& ref : sessions) {
                if (!IsGamePid(ref.processId)) continue;
                if (!ref.volume) continue;
                ++controllable;
                ApplyToSession(ref, decision);
            }
        }
        return controllable > 0;
    }

    bool RestoreImpl() {
        if (!initialized) return false;
        if (sessionsDirty) RefreshSessionsInternal();
        bool any = false;
        const std::vector<SessionVolumeSnapshot> snapshots = store.entries();
        for (const auto& snapshot : snapshots) {
            if (!snapshot.modified) continue;
            const SessionRef* match = nullptr;
            for (const auto& ref : sessions) {
                if (!ref.volume) continue;
                if (ref.instanceIdentifier == snapshot.instanceIdentifier ||
                    (!snapshot.sessionIdentifier.empty() &&
                     ref.sessionIdentifier == snapshot.sessionIdentifier)) {
                    match = &ref;
                    break;
                }
            }
            if (!match) continue;
            if (WriteSessionValues(*match, snapshot.originalMute, snapshot.originalVolume)) {
                store.Forget(snapshot.instanceIdentifier);
                any = true;
            }
        }
        return any;
    }
};

AudioSessionController::AudioSessionController() : impl_(std::make_unique<Impl>()) {}

AudioSessionController::~AudioSessionController() { Shutdown(); }

void AudioSessionController::SetConfig(const Config& config) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->config = config;
    impl_->activity.SetConfig(config.otherAudio);
    impl_->sessionsDirty = true;
}

AudioSessionController::Config AudioSessionController::config() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->config;
}

bool AudioSessionController::Initialize(std::string* error) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->initialized) return true;

    const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (comResult == RPC_E_CHANGED_MODE) {
        // Caller already initialised COM as STA; stay on that thread.
        impl_->comInitialized = false;
    } else if (FAILED(comResult)) {
        if (error) *error = "CoInitializeEx failed: 0x" + std::to_string(static_cast<unsigned>(comResult));
        return false;
    } else {
        impl_->comInitialized = true;
    }

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  IID_PPV_ARGS(&impl_->enumerator));
    if (FAILED(hr) || !impl_->enumerator) {
        if (error) *error = "MMDeviceEnumerator creation failed: 0x" + std::to_string(static_cast<unsigned>(hr));
        if (impl_->comInitialized) {
            CoUninitialize();
            impl_->comInitialized = false;
        }
        return false;
    }

    impl_->activity.SetConfig(impl_->config.otherAudio);
    impl_->sessionsDirty = true;
    impl_->RefreshSessionsInternal();

    if (impl_->config.registerDeviceNotifications) {
        auto* client = new AudioDeviceNotificationClient(
            [this](AudioDeviceChangeKind kind, std::wstring deviceId, bool isRender) {
                impl_->OnDeviceChange(kind, std::move(deviceId), isRender);
            });
        impl_->deviceNotifications.Attach(client);
        hr = impl_->enumerator->RegisterEndpointNotificationCallback(client);
        if (SUCCEEDED(hr)) {
            if (const ComPtr<IMMDevice> defaultDevice = impl_->PickDefaultDevice()) {
                ComPtr<IAudioSessionManager2> manager;
                if (SUCCEEDED(defaultDevice->Activate(
                        __uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                        reinterpret_cast<void**>(manager.GetAddressOf()))) &&
                    manager) {
                    auto* sessionClient = new AudioSessionNotificationClient(
                        [this]() { impl_->OnNewSession(); });
                    impl_->sessionNotifications.Attach(sessionClient);
                    if (FAILED(manager->RegisterSessionNotification(sessionClient))) {
                        impl_->sessionNotifications.Reset();
                    }
                }
            }
        }
    }
    impl_->initialized = true;
    return true;
}

void AudioSessionController::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->initialized) return;
    }
    RestoreAllOriginal();

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->enumerator && impl_->deviceNotifications) {
        impl_->enumerator->UnregisterEndpointNotificationCallback(impl_->deviceNotifications.Get());
    }
    if (impl_->sessionNotifications) {
        if (const ComPtr<IMMDevice> defaultDevice = impl_->PickDefaultDevice()) {
            ComPtr<IAudioSessionManager2> manager;
            if (SUCCEEDED(defaultDevice->Activate(
                    __uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(manager.GetAddressOf()))) &&
                manager) {
                manager->UnregisterSessionNotification(impl_->sessionNotifications.Get());
            }
        }
    }
    impl_->sessionNotifications.Reset();
    impl_->deviceNotifications.Reset();
    impl_->ClearSessions();
    impl_->enumerator.Reset();
    impl_->initialized = false;
    impl_->sessionsDirty = true;
    if (impl_->comInitialized) {
        CoUninitialize();
        impl_->comInitialized = false;
    }
}

bool AudioSessionController::initialized() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->initialized;
}

void AudioSessionController::SetGamePids(std::vector<uint32_t> processIds) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->gamePids = std::move(processIds);
    impl_->sessionsDirty = true;
}

void AudioSessionController::AddGamePid(uint32_t processId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (std::find(impl_->gamePids.begin(), impl_->gamePids.end(), processId) ==
        impl_->gamePids.end()) {
        impl_->gamePids.push_back(processId);
        impl_->sessionsDirty = true;
    }
}

void AudioSessionController::ClearGamePids() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->gamePids.clear();
}

std::vector<uint32_t> AudioSessionController::gamePids() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->gamePids;
}

size_t AudioSessionController::RefreshSessions() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return 0;
    impl_->RefreshSessionsInternal();
    return impl_->sessions.size();
}

AudioScanResult AudioSessionController::Scan() {
    AudioScanResult result;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return result;
    impl_->RefreshSessionsInternal();

    const uint32_t ownPid = GetCurrentProcessId();
    const int64_t now = NowMs();
    float otherPeak = 0.0f;
    int activeOther = 0;

    std::vector<AudioSessionInfo> infos;
    infos.reserve(impl_->sessions.size());
    for (const auto& ref : impl_->sessions) {
        AudioSessionInfo info;
        info.instanceIdentifier = ref.instanceIdentifier;
        info.sessionIdentifier = ref.sessionIdentifier;
        info.displayName = ref.displayName;
        info.endpointId = ref.endpointId;
        info.processId = ref.processId;
        info.systemSounds = ref.systemSounds;
        info.active = ref.state == AudioSessionStateActive;
        info.isGameSession = impl_->IsGamePid(ref.processId);
        info.controllable = ref.volume != nullptr;
        bool muted = false;
        float volume = 1.0f;
        if (Impl::ReadSessionValues(ref, muted, volume)) {
            info.muted = muted;
            info.volume = volume;
        }
        if (ref.meter) {
            float peak = 0.0f;
            if (SUCCEEDED(ref.meter->GetPeakValue(&peak)) && std::isfinite(peak)) {
                info.peak = peak;
                info.meterAvailable = true;
            }
        }

        const bool excluded = info.isGameSession || info.systemSounds || info.processId == ownPid ||
                              info.processId == 0 ||
                              std::find(impl_->config.ignoredProcessIds.begin(),
                                        impl_->config.ignoredProcessIds.end(),
                                        info.processId) != impl_->config.ignoredProcessIds.end();
        if (!excluded && info.audibleSource()) {
            ++activeOther;
            otherPeak = std::max(otherPeak, info.peak);
        }
        infos.push_back(std::move(info));
    }

    impl_->activity.AddSample(otherPeak, now);

    result.endpointCount = impl_->endpointCount;
    result.sessionCount = static_cast<int>(infos.size());
    result.gameSessionCount = static_cast<int>(std::count_if(
        infos.begin(), infos.end(), [](const AudioSessionInfo& info) { return info.isGameSession; }));
    result.activeOtherSessionCount = activeOther;
    result.otherAppsPeak = otherPeak;
    result.otherAppsPlaying = impl_->activity.playing();
    result.sessions = std::move(infos);
    return result;
}

bool AudioSessionController::ApplyPolicy(const AudioDecision& decision) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->ApplyImpl(decision);
}

bool AudioSessionController::SetGameVolume(float volume) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return false;
    if (impl_->sessionsDirty) impl_->RefreshSessionsInternal();
    const float target = std::clamp(volume, 0.0f, 1.0f);
    bool applied = false;
    for (const auto& ref : impl_->sessions) {
        if (!impl_->IsGamePid(ref.processId) || !ref.volume) continue;
        bool muted = false;
        float current = 1.0f;
        if (!Impl::ReadSessionValues(ref, muted, current)) continue;
        // Remember the pre-modification values first so a crash cannot leave
        // the game stuck at the value we just wrote.
        const SessionVolumeSnapshot* snapshot = impl_->EnsureSnapshot(ref);
        if (snapshot == nullptr) continue;
        if (Impl::WriteSessionValues(ref, muted, target)) {
            applied = true;
            impl_->store.MarkModified(snapshot->instanceIdentifier);
        }
    }
    return applied;
}

bool AudioSessionController::SetGameMuted(bool muted) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return false;
    if (impl_->sessionsDirty) impl_->RefreshSessionsInternal();
    bool applied = false;
    for (const auto& ref : impl_->sessions) {
        if (!impl_->IsGamePid(ref.processId) || !ref.volume) continue;
        bool current_muted = false;
        float current_volume = 1.0f;
        if (!Impl::ReadSessionValues(ref, current_muted, current_volume)) continue;
        const SessionVolumeSnapshot* snapshot = impl_->EnsureSnapshot(ref);
        if (snapshot == nullptr) continue;
        if (Impl::WriteSessionValues(ref, muted, current_volume)) {
            applied = true;
            impl_->store.MarkModified(snapshot->instanceIdentifier);
        }
    }
    return applied;
}
bool AudioSessionController::ApplyPolicyFaded(const AudioDecision& decision,
                                              const std::function<bool()>& shouldCancel) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->initialized) return false;
    if (impl_->sessionsDirty) impl_->RefreshSessionsInternal();

    struct Ramp {
        Impl::SessionRef ref;
        float startVolume = 1.0f;
        float targetVolume = 1.0f;
    };
    std::vector<Ramp> ramps;
    for (const auto& ref : impl_->sessions) {
        if (!impl_->IsGamePid(ref.processId) || !ref.volume) continue;
        const SessionVolumeSnapshot* snapshot = impl_->EnsureSnapshot(ref);
        if (!snapshot) continue;
        Ramp ramp;
        ramp.ref = ref;
        bool muted = false;
        float volume = 1.0f;
        Impl::ReadSessionValues(ref, muted, volume);
        ramp.startVolume = volume;
        switch (decision.mode) {
            case AudioTargetMode::Duck:
                ramp.targetVolume = std::clamp(decision.targetVolume, 0.0f, 1.0f);
                break;
            case AudioTargetMode::Mute:
                ramp.targetVolume = 0.0f;
                break;
            case AudioTargetMode::UserVolume:
                ramp.targetVolume = std::clamp(snapshot->originalVolume, 0.0f, 1.0f);
                break;
        }
        ramps.push_back(std::move(ramp));
    }
    if (ramps.empty()) return false;

    const int steps = std::clamp(decision.fadeSteps, 1, 32);
    const int64_t stepMs = decision.fadeMs / steps;
    bool cancelled = false;
    if (stepMs > 0 && decision.fadeMs > 0) {
        for (int step = 1; step <= steps; ++step) {
            const float t = static_cast<float>(step) / static_cast<float>(steps);
            for (auto& ramp : ramps) {
                const float volume = ramp.startVolume + (ramp.targetVolume - ramp.startVolume) * t;
                Impl::WriteSessionValues(ramp.ref, false, volume);
            }
            if (shouldCancel && shouldCancel()) {
                cancelled = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(stepMs > 0 ? stepMs : 1));
        }
    }
    if (cancelled) {
        impl_->ApplyImpl(decision);
        return true;
    }

    // Final state: Mute -> SetMute(true) after the volume ramp; otherwise the
    // target volume with the original mute flag (UserVolume) or unmuted (Duck).
    for (auto& ramp : ramps) {
        switch (decision.mode) {
            case AudioTargetMode::Mute:
                Impl::WriteSessionValues(ramp.ref, true, ramp.targetVolume);
                break;
            case AudioTargetMode::Duck:
                Impl::WriteSessionValues(ramp.ref, false, ramp.targetVolume);
                break;
            case AudioTargetMode::UserVolume: {
                if (const SessionVolumeSnapshot* snapshot =
                        impl_->store.FindByInstance(ramp.ref.instanceIdentifier)) {
                    Impl::WriteSessionValues(ramp.ref, snapshot->originalMute,
                                             std::clamp(snapshot->originalVolume, 0.0f, 1.0f));
                    impl_->store.Forget(snapshot->instanceIdentifier);
                }
                break;
            }
        }
        if (decision.mode != AudioTargetMode::UserVolume) {
            if (const SessionVolumeSnapshot* snapshot =
                    impl_->store.FindByInstance(ramp.ref.instanceIdentifier)) {
                impl_->store.MarkModified(snapshot->instanceIdentifier);
            }
        }
    }
    return true;
}

bool AudioSessionController::RestoreAllOriginal() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->RestoreImpl();
}

std::vector<AudioSessionInfo> AudioSessionController::GameSessions() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<AudioSessionInfo> result;
    for (const auto& ref : impl_->sessions) {
        if (!impl_->IsGamePid(ref.processId)) continue;
        AudioSessionInfo info;
        info.instanceIdentifier = ref.instanceIdentifier;
        info.sessionIdentifier = ref.sessionIdentifier;
        info.displayName = ref.displayName;
        info.endpointId = ref.endpointId;
        info.processId = ref.processId;
        info.systemSounds = ref.systemSounds;
        info.active = ref.state == AudioSessionStateActive;
        info.isGameSession = true;
        info.controllable = ref.volume != nullptr;
        bool muted = false;
        float volume = 1.0f;
        if (Impl::ReadSessionValues(ref, muted, volume)) {
            info.muted = muted;
            info.volume = volume;
        }
        if (ref.meter) {
            float peak = 0.0f;
            if (SUCCEEDED(ref.meter->GetPeakValue(&peak))) {
                info.peak = peak;
                info.meterAvailable = true;
            }
        }
        result.push_back(std::move(info));
    }
    return result;
}

size_t AudioSessionController::gameSessionCount() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    size_t count = 0;
    for (const auto& ref : impl_->sessions) {
        if (impl_->IsGamePid(ref.processId)) ++count;
    }
    return count;
}

const OtherAudioDetector& AudioSessionController::activityDetector() const {
    return impl_->activity;
}

SessionRestoreStore& AudioSessionController::restoreStore() { return impl_->store; }
const SessionRestoreStore& AudioSessionController::restoreStore() const { return impl_->store; }

bool AudioSessionController::SaveRestoreState(const std::string& path, std::string* error) const {
    std::error_code ec;
    const std::filesystem::path filePath = Utf8Path(path);
    if (filePath.has_parent_path()) {
        std::filesystem::create_directories(filePath.parent_path(), ec);
    }
    return impl_->store.SaveToFile(path, error);
}

bool AudioSessionController::LoadRestoreState(const std::string& path, std::string* error) {
    return impl_->store.LoadFromFile(path, error);
}

std::string AudioSessionController::DefaultRestoreStatePath(std::string_view appName) {
    PWSTR localAppData = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &localAppData)) ||
        !localAppData) {
        return std::string("audio-session-restore.json");
    }
    std::string path = WideToUtf8(localAppData);
    CoTaskMemFree(localAppData);
    path += "\\";
    path += appName;
    path += "\\audio-session-restore.json";
    return path;
}

void AudioSessionController::SetDeviceChangeCallback(
    std::function<void(const AudioDeviceChange&)> callback) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->deviceChangeCallback = std::move(callback);
}

bool AudioSessionController::ConsumeDeviceChange(AudioDeviceChange& change) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->deviceChangePending.exchange(false, std::memory_order_acq_rel)) return false;
    change = impl_->pendingChange;
    return true;
}

bool AudioSessionController::HasPendingDeviceChange() const {
    return impl_->deviceChangePending.load(std::memory_order_acquire);
}

std::string AudioSessionController::Diagnostics() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::ostringstream out;
    out << "initialized=" << (impl_->initialized ? 1 : 0)
        << " endpoints=" << impl_->endpointCount << " sessions=" << impl_->sessions.size()
        << " games=" << impl_->gamePids.size() << " restoredEntries=" << impl_->store.size()
        << " modified=" << impl_->store.modifiedCount()
        << " otherPlaying=" << (impl_->activity.playing() ? 1 : 0)
        << " defaultEndpoint=" << impl_->defaultEndpointId;
    return out.str();
}

}  // namespace wp::audio
