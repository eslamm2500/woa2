/*
 * pipa_audio_sync.cpp - Windows 11 ARM64 user-mode Core Audio -> pipaamp.sys
 *                       volume & mute synchronization bridge for Xiaomi Pad 6 (pipa).
 *
 * Monitors the Windows default render audio endpoint (IAudioEndpointVolumeCallback +
 * IMMNotificationClient) and forwards safe hardware attenuation and mute commands to
 * \\.\PipaAmp0..3 via IOCTL_PIPAAMP_SET_VOLUME and IOCTL_PIPAAMP_SET_MUTE while
 * respecting each amplifier's kernel-enforced MinVolAtten safety floor and
 * EnableSpeakerAmp policy.
 *
 * Build (MSVC ARM64 / x64, zero external dependencies):
 *   msbuild pipa_audio_sync.vcxproj /p:Configuration=Release /p:Platform=ARM64
 *   (or: cl /EHsc /W4 /WX /O2 /MT /std:c++17 pipa_audio_sync.cpp ole32.lib advapi32.lib)
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <winioctl.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <propidl.h>
#include <objbase.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

#include "../../drivers/pipaamp/pipaamp_ioctl.h"

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

namespace {

constexpr wchar_t kServiceName[] = L"PipaAudioSync";
constexpr double kDefaultRangeDb = 48.0;
constexpr double kMinRangeDb = 12.0;
constexpr double kMaxRangeDb = 96.0;
constexpr float kMuteScalarThreshold = 0.001f;
constexpr DWORD kDebounceMs = 15;
constexpr DWORD kRetryIntervalMs = 2000;

struct Options {
    enum class Mode {
        Watch,
        Once,
        Status,
        Service,
        SetVolume,
        SetMute,
        Reinit,
        Help
    };

    Mode mode = Mode::Watch;
    double manualVolumePct = 50.0;
    bool manualMute = false;
    double extraMinAttenDb = 0.0;
    double rangeDb = kDefaultRangeDb;
    std::wstring endpointFilter;
    bool muteOnMismatch = false;
    bool verbose = false;
};

Options g_opts;
std::atomic<bool> g_stopRequested{false};
HANDLE g_stopEvent = nullptr;
SERVICE_STATUS_HANDLE g_svcStatusHandle = nullptr;
SERVICE_STATUS g_svcStatus = {};

void LogMsg(bool verboseOnly, const wchar_t *fmt, ...)
{
    if (verboseOnly && !g_opts.verbose) {
        return;
    }

    SYSTEMTIME st = {};
    GetLocalTime(&st);

    wchar_t msgBuf[1024];
    va_list args;
    va_start(args, fmt);
    _vsnwprintf_s(msgBuf, _TRUNCATE, fmt, args);
    va_end(args);

    wchar_t fullBuf[1152];
    _snwprintf_s(
        fullBuf,
        _TRUNCATE,
        L"[%02u:%02u:%02u.%03u] pipa-audio-sync: %s\n",
        static_cast<unsigned>(st.wHour),
        static_cast<unsigned>(st.wMinute),
        static_cast<unsigned>(st.wSecond),
        static_cast<unsigned>(st.wMilliseconds),
        msgBuf);

    if (g_opts.mode == Options::Mode::Service) {
        OutputDebugStringW(fullBuf);
    } else {
        fputws(fullBuf, stdout);
        fflush(stdout);
    }
}

double StepsToDb(ULONG steps)
{
    return -static_cast<double>(steps) * (static_cast<double>(PIPAAMP_VOL_STEP_MILLI_DB) / 1000.0);
}

ULONG ComputeSafeAttenSteps(float scalar, ULONG driverMinAtten, double extraMinAttenDb, double rangeDb)
{
    ULONG extraFloorSteps = 0;
    if (extraMinAttenDb > 0.0) {
        double raw = std::round(extraMinAttenDb * 8.0);
        if (raw > static_cast<double>(PIPAAMP_VOL_MAX_ATTEN)) {
            extraFloorSteps = PIPAAMP_VOL_MAX_ATTEN;
        } else if (raw > 0.0) {
            extraFloorSteps = static_cast<ULONG>(raw);
        }
    }

    ULONG effectiveMin = std::max(driverMinAtten, extraFloorSteps);
    if (effectiveMin > PIPAAMP_VOL_MAX_ATTEN) {
        effectiveMin = PIPAAMP_VOL_MAX_ATTEN;
    }

    if (scalar <= kMuteScalarThreshold) {
        return PIPAAMP_VOL_MAX_ATTEN;
    }

    double clampedScalar = std::clamp(static_cast<double>(scalar), static_cast<double>(kMuteScalarThreshold), 1.0);
    double attenBelowFloorDb = std::clamp(-20.0 * std::log10(clampedScalar), 0.0, rangeDb);
    ULONG deltaSteps = static_cast<ULONG>(std::llround(attenBelowFloorDb * 8.0));
    ULONG target = effectiveMin + deltaSteps;
    if (target > PIPAAMP_VOL_MAX_ATTEN) {
        target = PIPAAMP_VOL_MAX_ATTEN;
    }
    return target;
}

bool ContainsCaseInsensitive(const std::wstring &haystack, const std::wstring &needle)
{
    if (needle.empty()) {
        return true;
    }
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](wchar_t a, wchar_t b) {
            return std::towlower(a) == std::towlower(b);
        });
    return it != haystack.end();
}

const wchar_t *AmpStateName(ULONG state)
{
    switch (state) {
    case PIPAAMP_STATE_UNINITIALIZED: return L"UNINIT";
    case PIPAAMP_STATE_PROBE_FAILED:  return L"PROBE_FAILED";
    case PIPAAMP_STATE_MUTED:         return L"MUTED";
    case PIPAAMP_STATE_ACTIVE:        return L"ACTIVE";
    default:                          return L"UNKNOWN";
    }
}

class PipaAmpController {
public:
    static HANDLE OpenInstance(ULONG idx, DWORD desiredAccess)
    {
        wchar_t path[64];
        _snwprintf_s(path, _TRUNCATE, PIPAAMP_WIN32_PATH_FMT, idx);
        return CreateFileW(
            path,
            desiredAccess,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
    }

    static bool QueryVolumeState(HANDLE h, PIPAAMP_VOLUME_STATE *outState)
    {
        if (!outState) {
            return false;
        }
        ZeroMemory(outState, sizeof(*outState));

        DWORD bytes = 0;
        if (DeviceIoControl(
                h,
                IOCTL_PIPAAMP_GET_VOLUME,
                nullptr, 0,
                outState, sizeof(*outState),
                &bytes,
                nullptr) &&
            bytes >= sizeof(*outState)) {
            return true;
        }

        /* Backwards-compatible fallback for older pipaamp.sys without IOCTL_PIPAAMP_GET_VOLUME */
        PIPAAMP_STATUS st = {};
        if (DeviceIoControl(
                h,
                IOCTL_PIPAAMP_GET_STATUS,
                nullptr, 0,
                &st, sizeof(st),
                &bytes,
                nullptr) &&
            bytes >= offsetof(PIPAAMP_STATUS, MinVolAtten)) {
            outState->StructSize = sizeof(*outState);
            outState->CurrentVolAtten = st.CurrentVolAtten;
            outState->MinVolAtten = (bytes >= sizeof(PIPAAMP_STATUS) && st.MinVolAtten <= PIPAAMP_VOL_MAX_ATTEN)
                ? st.MinVolAtten
                : PIPAAMP_VOL_DEFAULT_MIN_ATTEN;
            outState->MaxVolAtten = PIPAAMP_VOL_MAX_ATTEN;
            outState->Muted = st.Muted;
            outState->EnableSpeakerAmp = st.EnableSpeakerAmp;
            return true;
        }

        return false;
    }

    static bool QueryFullStatus(HANDLE h, PIPAAMP_STATUS *outStatus)
    {
        if (!outStatus) {
            return false;
        }
        ZeroMemory(outStatus, sizeof(*outStatus));
        DWORD bytes = 0;
        if (DeviceIoControl(
                h,
                IOCTL_PIPAAMP_GET_STATUS,
                nullptr, 0,
                outStatus, sizeof(*outStatus),
                &bytes,
                nullptr) &&
            bytes >= offsetof(PIPAAMP_STATUS, MinVolAtten)) {
            if (bytes < sizeof(*outStatus)) {
                outStatus->MinVolAtten = PIPAAMP_VOL_DEFAULT_MIN_ATTEN;
            }
            return true;
        }
        return false;
    }

    static bool SendSetVolume(HANDLE h, ULONG attenSteps, PIPAAMP_STATUS *optStatus = nullptr)
    {
        DWORD bytes = 0;
        return DeviceIoControl(
            h,
            IOCTL_PIPAAMP_SET_VOLUME,
            &attenSteps, sizeof(attenSteps),
            optStatus, optStatus ? sizeof(*optStatus) : 0,
            &bytes,
            nullptr) != FALSE;
    }

    static bool SendSetMute(HANDLE h, bool mute, PIPAAMP_STATUS *optStatus = nullptr)
    {
        ULONG val = mute ? 1u : 0u;
        DWORD bytes = 0;
        return DeviceIoControl(
            h,
            IOCTL_PIPAAMP_SET_MUTE,
            &val, sizeof(val),
            optStatus, optStatus ? sizeof(*optStatus) : 0,
            &bytes,
            nullptr) != FALSE;
    }

    static bool SendReinit(HANDLE h, PIPAAMP_STATUS *optStatus = nullptr)
    {
        DWORD bytes = 0;
        return DeviceIoControl(
            h,
            IOCTL_PIPAAMP_REINIT,
            nullptr, 0,
            optStatus, optStatus ? sizeof(*optStatus) : 0,
            &bytes,
            nullptr) != FALSE;
    }

    static int ApplyVolumeAndMute(float scalar, bool muted, double extraMinAttenDb, double rangeDb)
    {
        int updated = 0;
        bool wantMute = muted || (scalar <= kMuteScalarThreshold);

        for (ULONG idx = 0; idx < PIPAAMP_MAX_INSTANCES; ++idx) {
            HANDLE h = OpenInstance(idx, GENERIC_READ | GENERIC_WRITE);
            if (h == INVALID_HANDLE_VALUE) {
                DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                    LogMsg(false, L"PipaAmp%lu open failed (err=%lu; run elevated or as SYSTEM)", idx, err);
                }
                continue;
            }

            PIPAAMP_VOLUME_STATE vs = {};
            ULONG driverMin = PIPAAMP_VOL_DEFAULT_MIN_ATTEN;
            bool enabledByPolicy = true;
            bool currentlyMuted = false;
            ULONG currentAtten = PIPAAMP_VOL_DEFAULT_MIN_ATTEN;

            if (QueryVolumeState(h, &vs)) {
                driverMin = vs.MinVolAtten;
                enabledByPolicy = (vs.EnableSpeakerAmp != 0u);
                currentlyMuted = (vs.Muted != 0u);
                currentAtten = vs.CurrentVolAtten;
            }

            ULONG targetAtten = ComputeSafeAttenSteps(scalar, driverMin, extraMinAttenDb, rangeDb);

            if (!enabledByPolicy && !wantMute) {
                LogMsg(true, L"PipaAmp%lu skipped unmute (EnableSpeakerAmp=0 in registry)", idx);
                CloseHandle(h);
                continue;
            }

            bool ok = true;
            if (wantMute) {
                /* Mute first, then park attenuation at max */
                if (!currentlyMuted) {
                    ok = SendSetMute(h, true);
                }
                if (ok && currentAtten != PIPAAMP_VOL_MAX_ATTEN) {
                    (void)SendSetVolume(h, PIPAAMP_VOL_MAX_ATTEN);
                }
            } else {
                /* Set safe attenuation first, then unmute to avoid volume spikes */
                if (currentAtten != targetAtten) {
                    ok = SendSetVolume(h, targetAtten);
                }
                if (ok && currentlyMuted) {
                    ok = SendSetMute(h, false);
                }
            }

            if (ok) {
                ++updated;
                LogMsg(
                    true,
                    L"PipaAmp%lu -> %s atten=0x%03lX (%.2f dB, floor=%.2f dB)",
                    idx,
                    wantMute ? L"MUTED" : L"ACTIVE",
                    targetAtten,
                    StepsToDb(targetAtten),
                    StepsToDb(driverMin));
            } else {
                LogMsg(false, L"PipaAmp%lu IOCTL failed (err=%lu)", idx, GetLastError());
            }

            CloseHandle(h);
        }

        return updated;
    }

    static int SetMuteAll(bool mute)
    {
        int updated = 0;
        for (ULONG idx = 0; idx < PIPAAMP_MAX_INSTANCES; ++idx) {
            HANDLE h = OpenInstance(idx, GENERIC_READ | GENERIC_WRITE);
            if (h == INVALID_HANDLE_VALUE) {
                continue;
            }
            PIPAAMP_STATUS st = {};
            if (SendSetMute(h, mute, &st)) {
                ++updated;
                LogMsg(false, L"PipaAmp%lu mute=%d -> state=%s", idx, mute ? 1 : 0, AmpStateName(st.AmpState));
            } else {
                LogMsg(false, L"PipaAmp%lu SET_MUTE(%d) failed (err=%lu)", idx, mute ? 1 : 0, GetLastError());
            }
            CloseHandle(h);
        }
        return updated;
    }

    static int ReinitAll()
    {
        int updated = 0;
        for (ULONG idx = 0; idx < PIPAAMP_MAX_INSTANCES; ++idx) {
            HANDLE h = OpenInstance(idx, GENERIC_READ | GENERIC_WRITE);
            if (h == INVALID_HANDLE_VALUE) {
                continue;
            }
            PIPAAMP_STATUS st = {};
            if (SendReinit(h, &st)) {
                ++updated;
                LogMsg(
                    false,
                    L"PipaAmp%lu reinit ok: chip=0x%04lX acf=%lu state=%s vol=0x%03lX (%.2f dB) min=0x%03lX (%.2f dB)",
                    idx,
                    st.ChipId,
                    st.AcfLoaded,
                    AmpStateName(st.AmpState),
                    st.CurrentVolAtten,
                    StepsToDb(st.CurrentVolAtten),
                    st.MinVolAtten,
                    StepsToDb(st.MinVolAtten));
            } else {
                LogMsg(false, L"PipaAmp%lu REINIT failed (err=%lu)", idx, GetLastError());
            }
            CloseHandle(h);
        }
        return updated;
    }

    static int PrintAllStatus()
    {
        int found = 0;
        for (ULONG idx = 0; idx < PIPAAMP_MAX_INSTANCES; ++idx) {
            HANDLE h = OpenInstance(idx, GENERIC_READ);
            if (h == INVALID_HANDLE_VALUE) {
                continue;
            }
            PIPAAMP_STATUS st = {};
            if (QueryFullStatus(h, &st)) {
                ++found;
                wprintf(
                    L"  PipaAmp%lu: chip=0x%04lX addr=0x%02lX ch=%lu slot=%lu state=%-12s muted=%lu en=%lu "
                    L"acf=%lu vol=0x%03lX (%.2f dB) minFloor=0x%03lX (%.2f dB) sysst=0x%04lX faultsRec=%lu i2c=0x%08lX\n",
                    idx,
                    st.ChipId,
                    st.I2cAddr,
                    st.Channel,
                    st.RxSlot,
                    AmpStateName(st.AmpState),
                    st.Muted,
                    st.EnableSpeakerAmp,
                    st.AcfLoaded,
                    st.CurrentVolAtten,
                    StepsToDb(st.CurrentVolAtten),
                    st.MinVolAtten,
                    StepsToDb(st.MinVolAtten),
                    st.SysSt,
                    st.FaultRecoveries,
                    st.LastI2cStatus);
            } else {
                wprintf(L"  PipaAmp%lu: IOCTL_PIPAAMP_GET_STATUS failed (err=%lu)\n", idx, GetLastError());
            }
            CloseHandle(h);
        }
        if (found == 0) {
            wprintf(L"  (No \\\\.\\PipaAmp0..3 devices found)\n");
        }
        return found;
    }
};

class VolumeCallback final : public IAudioEndpointVolumeCallback {
public:
    explicit VolumeCallback(HANDLE notifyEvent)
        : m_refCount(1), m_notifyEvent(notifyEvent)
    {
        InitializeCriticalSection(&m_cs);
    }

    ~VolumeCallback()
    {
        DeleteCriticalSection(&m_cs);
    }

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG c = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (c == 0) {
            delete this;
        }
        return c;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == __uuidof(IAudioEndpointVolumeCallback)) {
            *ppv = static_cast<IAudioEndpointVolumeCallback *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA pNotify) override
    {
        if (!pNotify) {
            return E_INVALIDARG;
        }
        EnterCriticalSection(&m_cs);
        m_lastScalar = pNotify->fMasterVolume;
        m_lastMuted = (pNotify->bMuted != FALSE);
        m_hasUpdate = true;
        LeaveCriticalSection(&m_cs);

        if (m_notifyEvent) {
            SetEvent(m_notifyEvent);
        }
        return S_OK;
    }

    bool ConsumeUpdate(float *scalarOut, bool *mutedOut)
    {
        bool had = false;
        EnterCriticalSection(&m_cs);
        if (m_hasUpdate) {
            *scalarOut = m_lastScalar;
            *mutedOut = m_lastMuted;
            m_hasUpdate = false;
            had = true;
        }
        LeaveCriticalSection(&m_cs);
        return had;
    }

private:
    LONG m_refCount;
    HANDLE m_notifyEvent;
    CRITICAL_SECTION m_cs;
    float m_lastScalar = 0.0f;
    bool m_lastMuted = true;
    bool m_hasUpdate = false;
};

class DeviceNotificationClient final : public IMMNotificationClient {
public:
    explicit DeviceNotificationClient(HANDLE endpointChangedEvent)
        : m_refCount(1), m_changedEvent(endpointChangedEvent) {}

    ULONG STDMETHODCALLTYPE AddRef() override
    {
        return static_cast<ULONG>(InterlockedIncrement(&m_refCount));
    }

    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG c = static_cast<ULONG>(InterlockedDecrement(&m_refCount));
        if (c == 0) {
            delete this;
        }
        return c;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override
    {
        if (!ppv) {
            return E_POINTER;
        }
        if (riid == IID_IUnknown || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient *>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override
    {
        if (flow == eRender && role == eConsole && m_changedEvent) {
            SetEvent(m_changedEvent);
        }
        return S_OK;
    }

private:
    LONG m_refCount;
    HANDLE m_changedEvent;
};

std::wstring GetEndpointFriendlyName(IMMDevice *device)
{
    if (!device) {
        return L"(unknown)";
    }
    IPropertyStore *store = nullptr;
    std::wstring result = L"(unknown)";
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) && store) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(PKEY_Device_FriendlyName, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                result = pv.pwszVal;
            }
            PropVariantClear(&pv);
        }
        store->Release();
    }
    return result;
}

bool ReadDefaultRenderEndpoint(std::wstring *nameOut, float *scalarOut, bool *mutedOut)
{
    IMMDeviceEnumerator *enumerator = nullptr;
    IMMDevice *device = nullptr;
    IAudioEndpointVolume *epVol = nullptr;
    bool ok = false;

    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        reinterpret_cast<void **>(&enumerator));
    if (SUCCEEDED(hr) && enumerator) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (SUCCEEDED(hr) && device) {
            if (nameOut) {
                *nameOut = GetEndpointFriendlyName(device);
            }
            hr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&epVol));
            if (SUCCEEDED(hr) && epVol) {
                float scalar = 0.0f;
                BOOL muted = FALSE;
                if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&scalar)) &&
                    SUCCEEDED(epVol->GetMute(&muted))) {
                    if (scalarOut) {
                        *scalarOut = scalar;
                    }
                    if (mutedOut) {
                        *mutedOut = (muted != FALSE);
                    }
                    ok = true;
                }
                epVol->Release();
            }
            device->Release();
        }
        enumerator->Release();
    }
    return ok;
}

int RunWatchLoop()
{
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        LogMsg(false, L"CoInitializeEx failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return 1;
    }

    HANDLE hVolEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE hEndpointEvent = CreateEventW(nullptr, FALSE, TRUE, nullptr); /* trigger initial bind */
    if (!hVolEvent || !hEndpointEvent) {
        LogMsg(false, L"CreateEventW failed (err=%lu)", GetLastError());
        if (hVolEvent) CloseHandle(hVolEvent);
        if (hEndpointEvent) CloseHandle(hEndpointEvent);
        CoUninitialize();
        return 1;
    }

    IMMDeviceEnumerator *enumerator = nullptr;
    IMMDevice *device = nullptr;
    IAudioEndpointVolume *epVol = nullptr;
    auto *volCb = new VolumeCallback(hVolEvent);
    auto *devCb = new DeviceNotificationClient(hEndpointEvent);
    bool devCbRegistered = false;
    bool volCbRegistered = false;
    bool endpointMatchesFilter = true;
    std::wstring currentEndpointName;

    auto releaseEndpoint = [&]() {
        if (epVol && volCbRegistered) {
            epVol->UnregisterControlChangeNotify(volCb);
            volCbRegistered = false;
        }
        if (epVol) {
            epVol->Release();
            epVol = nullptr;
        }
        if (device) {
            device->Release();
            device = nullptr;
        }
    };

    auto bindEndpoint = [&]() -> bool {
        releaseEndpoint();

        if (!enumerator) {
            HRESULT cHr = CoCreateInstance(
                __uuidof(MMDeviceEnumerator),
                nullptr,
                CLSCTX_ALL,
                __uuidof(IMMDeviceEnumerator),
                reinterpret_cast<void **>(&enumerator));
            if (FAILED(cHr) || !enumerator) {
                LogMsg(true, L"MMDeviceEnumerator unavailable (hr=0x%08lX); retrying...", static_cast<unsigned long>(cHr));
                return false;
            }
            if (SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(devCb))) {
                devCbRegistered = true;
            }
        }

        HRESULT eHr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
        if (FAILED(eHr) || !device) {
            LogMsg(true, L"No default render audio endpoint yet (hr=0x%08lX); retrying...", static_cast<unsigned long>(eHr));
            return false;
        }

        currentEndpointName = GetEndpointFriendlyName(device);
        endpointMatchesFilter = ContainsCaseInsensitive(currentEndpointName, g_opts.endpointFilter);

        eHr = device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(&epVol));
        if (FAILED(eHr) || !epVol) {
            LogMsg(false, L"Activate(IAudioEndpointVolume) failed on '%s' (hr=0x%08lX)", currentEndpointName.c_str(), static_cast<unsigned long>(eHr));
            releaseEndpoint();
            return false;
        }

        eHr = epVol->RegisterControlChangeNotify(volCb);
        if (FAILED(eHr)) {
            LogMsg(false, L"RegisterControlChangeNotify failed (hr=0x%08lX)", static_cast<unsigned long>(eHr));
            releaseEndpoint();
            return false;
        }
        volCbRegistered = true;

        float scalar = 0.0f;
        BOOL muted = FALSE;
        if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&scalar)) && SUCCEEDED(epVol->GetMute(&muted))) {
            LogMsg(
                false,
                L"Bound endpoint '%s' (filterMatch=%d, vol=%.0f%%, muted=%d)",
                currentEndpointName.c_str(),
                endpointMatchesFilter ? 1 : 0,
                static_cast<double>(scalar) * 100.0,
                muted ? 1 : 0);

            if (endpointMatchesFilter) {
                int n = PipaAmpController::ApplyVolumeAndMute(scalar, muted != FALSE, g_opts.extraMinAttenDb, g_opts.rangeDb);
                LogMsg(true, L"Initial sync applied to %d amplifier(s)", n);
            } else if (g_opts.muteOnMismatch) {
                int n = PipaAmpController::SetMuteAll(true);
                LogMsg(false, L"Endpoint mismatch -> muted %d internal speaker amplifier(s)", n);
            }
        }
        return true;
    };

    HANDLE waitHandles[3] = { g_stopEvent, hEndpointEvent, hVolEvent };
    bool bound = false;

    while (!g_stopRequested.load()) {
        DWORD timeout = bound ? INFINITE : kRetryIntervalMs;
        DWORD wr = WaitForMultipleObjects(3, waitHandles, FALSE, timeout);

        if (wr == WAIT_OBJECT_0 || g_stopRequested.load()) {
            break;
        }
        if (wr == WAIT_OBJECT_0 + 1 || (wr == WAIT_TIMEOUT && !bound)) {
            bound = bindEndpoint();
            continue;
        }
        if (wr == WAIT_OBJECT_0 + 2) {
            /* Coalesce rapid slider drags */
            if (WaitForSingleObject(g_stopEvent, kDebounceMs) == WAIT_OBJECT_0) {
                break;
            }
            float scalar = 0.0f;
            bool muted = false;
            if (volCb->ConsumeUpdate(&scalar, &muted)) {
                if (endpointMatchesFilter) {
                    int n = PipaAmpController::ApplyVolumeAndMute(scalar, muted, g_opts.extraMinAttenDb, g_opts.rangeDb);
                    LogMsg(
                        false,
                        L"Sync '%s': vol=%.0f%% muted=%d -> %d amp(s)",
                        currentEndpointName.c_str(),
                        static_cast<double>(scalar) * 100.0,
                        muted ? 1 : 0,
                        n);
                } else if (g_opts.verbose) {
                    LogMsg(true, L"Ignored update on filtered endpoint '%s'", currentEndpointName.c_str());
                }
            }
        }
    }

    releaseEndpoint();
    if (enumerator) {
        if (devCbRegistered) {
            enumerator->UnregisterEndpointNotificationCallback(devCb);
        }
        enumerator->Release();
    }
    volCb->Release();
    devCb->Release();
    CloseHandle(hVolEvent);
    CloseHandle(hEndpointEvent);
    CoUninitialize();

    LogMsg(false, L"Stopped cleanly.");
    return 0;
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopRequested.store(true);
        if (g_stopEvent) {
            SetEvent(g_stopEvent);
        }
        return TRUE;
    }
    return FALSE;
}

void ReportServiceStatus(DWORD currentState, DWORD win32ExitCode, DWORD waitHint)
{
    static DWORD checkPoint = 1;
    g_svcStatus.dwCurrentState = currentState;
    g_svcStatus.dwWin32ExitCode = win32ExitCode;
    g_svcStatus.dwWaitHint = waitHint;
    g_svcStatus.dwControlsAccepted = (currentState == SERVICE_START_PENDING)
        ? 0
        : (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN);
    g_svcStatus.dwCheckPoint = (currentState == SERVICE_RUNNING || currentState == SERVICE_STOPPED)
        ? 0
        : checkPoint++;
    if (g_svcStatusHandle) {
        SetServiceStatus(g_svcStatusHandle, &g_svcStatus);
    }
}

VOID WINAPI ServiceCtrlHandler(DWORD ctrlCode)
{
    switch (ctrlCode) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 3000);
        g_stopRequested.store(true);
        if (g_stopEvent) {
            SetEvent(g_stopEvent);
        }
        break;
    default:
        break;
    }
}

VOID WINAPI ServiceMain(DWORD, LPWSTR *)
{
    g_svcStatusHandle = RegisterServiceCtrlHandlerW(kServiceName, ServiceCtrlHandler);
    if (!g_svcStatusHandle) {
        return;
    }

    ZeroMemory(&g_svcStatus, sizeof(g_svcStatus));
    g_svcStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_stopEvent) {
        ReportServiceStatus(SERVICE_STOPPED, GetLastError(), 0);
        return;
    }

    ReportServiceStatus(SERVICE_RUNNING, NO_ERROR, 0);
    int rc = RunWatchLoop();

    CloseHandle(g_stopEvent);
    g_stopEvent = nullptr;
    ReportServiceStatus(SERVICE_STOPPED, static_cast<DWORD>(rc), 0);
}

void PrintUsage()
{
    wprintf(
        L"pipa-audio-sync - Xiaomi Pad 6 (pipa) Windows Core Audio -> pipaamp.sys volume & mute bridge\n\n"
        L"Usage:\n"
        L"  pipa-audio-sync.exe [mode] [options]\n\n"
        L"Modes:\n"
        L"  --watch                     Monitor default audio endpoint and sync live (default)\n"
        L"  --once                      Sync current Windows master volume/mute once and exit\n"
        L"  --status                    Show Windows audio endpoint and \\\\.\\PipaAmp0..3 status\n"
        L"  --service                   Run as Windows Service ('PipaAudioSync')\n"
        L"  --set-volume <0..100>       Manually set amp volume percent (respects MinVolAtten)\n"
        L"  --set-mute <0|1>            Manually unmute (0) or mute (1) all active amps\n"
        L"  --reinit                    Trigger IOCTL_PIPAAMP_REINIT on all amps\n"
        L"  --help, -h                  Show this help\n\n"
        L"Options:\n"
        L"  --min-atten-db <dB>         Additional user attenuation floor in dB (>= kernel MinVolAtten)\n"
        L"  --range-db <dB>             Logarithmic dynamic range below floor (default: 48.0, 12..96)\n"
        L"  --endpoint-filter <substr>  Only sync when default render endpoint name contains <substr>\n"
        L"  --mute-on-mismatch          Mute internal speakers when default endpoint misses filter\n"
        L"  --verbose, -v               Enable verbose per-amp sync logs\n");
}

bool ParseArgs(int argc, wchar_t *argv[], Options *out)
{
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--watch") {
            out->mode = Options::Mode::Watch;
        } else if (a == L"--once") {
            out->mode = Options::Mode::Once;
        } else if (a == L"--status") {
            out->mode = Options::Mode::Status;
        } else if (a == L"--service") {
            out->mode = Options::Mode::Service;
        } else if (a == L"--reinit") {
            out->mode = Options::Mode::Reinit;
        } else if (a == L"--help" || a == L"-h" || a == L"/?") {
            out->mode = Options::Mode::Help;
        } else if (a == L"--verbose" || a == L"-v") {
            out->verbose = true;
        } else if (a == L"--mute-on-mismatch") {
            out->muteOnMismatch = true;
        } else if (a == L"--set-volume" && i + 1 < argc) {
            out->mode = Options::Mode::SetVolume;
            out->manualVolumePct = std::clamp(_wtof(argv[++i]), 0.0, 100.0);
        } else if (a == L"--set-mute" && i + 1 < argc) {
            out->mode = Options::Mode::SetMute;
            out->manualMute = (_wtoi(argv[++i]) != 0);
        } else if (a == L"--min-atten-db" && i + 1 < argc) {
            out->extraMinAttenDb = std::max(0.0, _wtof(argv[++i]));
        } else if (a == L"--range-db" && i + 1 < argc) {
            out->rangeDb = std::clamp(_wtof(argv[++i]), kMinRangeDb, kMaxRangeDb);
        } else if (a == L"--endpoint-filter" && i + 1 < argc) {
            out->endpointFilter = argv[++i];
        } else {
            fwprintf(stderr, L"Unknown or incomplete argument: %s\n", a.c_str());
            return false;
        }
    }
    return true;
}

} // namespace

int wmain(int argc, wchar_t *argv[])
{
    if (!ParseArgs(argc, argv, &g_opts)) {
        PrintUsage();
        return 2;
    }

    switch (g_opts.mode) {
    case Options::Mode::Help:
        PrintUsage();
        return 0;

    case Options::Mode::Status: {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        wprintf(L"=== Windows Default Render Audio Endpoint ===\n");
        if (SUCCEEDED(hr)) {
            std::wstring name;
            float scalar = 0.0f;
            bool muted = false;
            if (ReadDefaultRenderEndpoint(&name, &scalar, &muted)) {
                wprintf(L"  Endpoint : %s\n", name.c_str());
                wprintf(L"  Volume   : %.1f%% (muted=%d)\n", static_cast<double>(scalar) * 100.0, muted ? 1 : 0);
            } else {
                wprintf(L"  (No active default render audio endpoint)\n");
            }
            CoUninitialize();
        }
        wprintf(L"\n=== Quad AW88261 Amplifiers (\\\\.\\PipaAmp0..3) ===\n");
        PipaAmpController::PrintAllStatus();
        return 0;
    }

    case Options::Mode::Once: {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) {
            LogMsg(false, L"CoInitializeEx failed hr=0x%08lX", static_cast<unsigned long>(hr));
            return 1;
        }
        std::wstring name;
        float scalar = 0.0f;
        bool muted = false;
        bool ok = ReadDefaultRenderEndpoint(&name, &scalar, &muted);
        CoUninitialize();
        if (!ok) {
            LogMsg(false, L"Failed to read default render audio endpoint.");
            return 1;
        }
        if (!ContainsCaseInsensitive(name, g_opts.endpointFilter)) {
            LogMsg(false, L"Default endpoint '%s' does not match filter '%s'", name.c_str(), g_opts.endpointFilter.c_str());
            if (g_opts.muteOnMismatch) {
                PipaAmpController::SetMuteAll(true);
            }
            return 0;
        }
        int n = PipaAmpController::ApplyVolumeAndMute(scalar, muted, g_opts.extraMinAttenDb, g_opts.rangeDb);
        LogMsg(false, L"Synced '%s' (vol=%.0f%%, muted=%d) -> %d amp(s)", name.c_str(), static_cast<double>(scalar) * 100.0, muted ? 1 : 0, n);
        return (n > 0) ? 0 : 1;
    }

    case Options::Mode::SetVolume: {
        float scalar = static_cast<float>(g_opts.manualVolumePct / 100.0);
        int n = PipaAmpController::ApplyVolumeAndMute(scalar, false, g_opts.extraMinAttenDb, g_opts.rangeDb);
        LogMsg(false, L"Set manual volume %.1f%% -> %d amp(s)", g_opts.manualVolumePct, n);
        return (n > 0) ? 0 : 1;
    }

    case Options::Mode::SetMute: {
        int n = PipaAmpController::SetMuteAll(g_opts.manualMute);
        return (n > 0) ? 0 : 1;
    }

    case Options::Mode::Reinit: {
        int n = PipaAmpController::ReinitAll();
        return (n > 0) ? 0 : 1;
    }

    case Options::Mode::Service: {
        SERVICE_TABLE_ENTRYW svcTable[] = {
            { const_cast<LPWSTR>(kServiceName), ServiceMain },
            { nullptr, nullptr }
        };
        if (!StartServiceCtrlDispatcherW(svcTable)) {
            DWORD err = GetLastError();
            if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                fwprintf(stderr, L"--service must be started by the Windows Service Control Manager (use --watch for console mode).\n");
            }
            return 1;
        }
        return 0;
    }

    case Options::Mode::Watch:
    default:
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_stopEvent) {
            return 1;
        }
        SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
        LogMsg(false, L"Watching default Windows audio endpoint (Ctrl+C to stop)...");
        int rc = RunWatchLoop();
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
        return rc;
    }
}
