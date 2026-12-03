/*
 * pipa_control.c - Unified zero-dependency Win32 ARM64 system tray & CLI control center
 * for Xiaomi Pad 6 (pipa / SM8250-AC) Windows 11 ARM64.
 *
 * Unifies:
 *  1. Backlight brightness slider + native Windows Quick Settings brightness sync
 *     (GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS -> \\.\PipaBacklight, ktz8866.sys)
 *  2. Auto-Brightness (ALS -> ktz8866) via Windows ISensorManager / SENSOR_TYPE_AMBIENT_LIGHT
 *     with hysteresis, smooth stepping, and graceful no-op fallback when SLPI sensors are absent
 *  3. Quad speaker amp mute / volume & Speaker EQ Profile switching (\\.\PipaAmp0..3,
 *     IOCTL_PIPAAMP_GET_PROFILE / SET_PROFILE)
 *  4. Display refresh rate switcher (60 / 120 / 144 Hz via ChangeDisplaySettingsExW)
 *  5. Battery telemetry & 80% Charge Limit toggle (\\.\PipaBatt + pipafg + GetSystemPowerStatus)
 *  6. CPU EPSS Power Profile switcher (Eco / Balanced / Turbo via Services\qcpep8250\Parameters)
 *  7. AC-vs-Battery Auto-Switching (PBT_APMPOWERSTATUSCHANGE -> auto Hz + CPU EPSS profile)
 *  8. Live Hardware Telemetry window (2 s auto-refresh: TSENS/thermal, battery/W, subsystems)
 */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <commctrl.h>
#include <objbase.h>
#include <initguid.h>
#include <sensorsapi.h>
#include <sensors.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../../drivers/ktz8866/ktz8866_ioctl.h"
#include "../../drivers/pipaamp/pipaamp_ioctl.h"
#include "../../drivers/pipabatt/pipabatt_ioctl.h"

#define APP_MUTEX_NAME          L"Local\\PipaControlTrayMutex"
#define TRAY_WND_CLASS          L"PipaControlTrayWnd"
#define POPUP_WND_CLASS         L"PipaControlPopupWnd"
#define TELEM_WND_CLASS         L"PipaControlTelemWnd"
#define REG_PREFS_SUBKEY        L"Software\\woa-pipa\\PipaControl"
#define REG_RUN_SUBKEY          L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define REG_RUN_VALUE           L"PipaControl"

#define REG_PEP_PARAMS_PRIMARY  L"SYSTEM\\CurrentControlSet\\Services\\qcpep8250\\Parameters"
#define REG_PEP_PARAMS_FALLBACK L"SYSTEM\\CurrentControlSet\\Services\\qcpep\\Parameters"
#define REG_PEP_STATUS_PRIMARY  L"SYSTEM\\CurrentControlSet\\Services\\qcpep8250\\Status"
#define REG_PEP_STATUS_FALLBACK L"SYSTEM\\CurrentControlSet\\Services\\qcpep\\Status"
#define REG_BATT_PARAMS         L"SYSTEM\\CurrentControlSet\\Services\\pipabatt\\Parameters"
#define REG_FG_PARAMS           L"SYSTEM\\CurrentControlSet\\Services\\pipafg\\Parameters"
#define REG_GPU_STATUS          L"SYSTEM\\CurrentControlSet\\Services\\pipagpu\\Status"

#define WM_TRAYICON             (WM_APP + 1)
#define TRAY_ICON_ID            1u

#define TIMER_ALS               1u
#define TIMER_TELEM             2u
#define ALS_POLL_MS             1500u
#define TELEM_POLL_MS           2000u

#define HK_BRIGHT_UP            1
#define HK_BRIGHT_DOWN          2
#define HK_BRIGHT_BLANK         3

/* Popup control IDs */
#define IDC_LBL_BRT             101
#define IDC_SLIDER_BRT          102
#define IDC_CHK_GAMMA           103
#define IDC_CHK_WINSYNC         104
#define IDC_CHK_ALS             105
#define IDC_CHK_AUTO_AC         106
#define IDC_LBL_HZ              110
#define IDC_BTN_HZ_60           111
#define IDC_BTN_HZ_120          112
#define IDC_BTN_HZ_144          113
#define IDC_LBL_AMP             120
#define IDC_BTN_AMP_MUTE        121
#define IDC_LBL_BATT            130
#define IDC_CHK_LIMIT80         131
#define IDC_LBL_CPU             140
#define IDC_BTN_CPU_ECO         141
#define IDC_BTN_CPU_BAL         142
#define IDC_BTN_CPU_TURBO       143
#define IDC_BTN_TELEM           150

/* Telemetry dialog control IDs */
#define IDC_TELEM_EDIT          160
#define IDC_TELEM_REFRESH       161
#define IDC_TELEM_CLOSE         162

/* Tray menu IDs */
#define IDM_OPEN_PANEL          201
#define IDM_OPEN_TELEM          202
#define IDM_HZ_60               210
#define IDM_HZ_120              211
#define IDM_HZ_144              212
#define IDM_AMP_TOGGLE_MUTE     220
#define IDM_EQ_BASE             222  /* 222..229 for up to PIPAAMP_MAX_PROFILES (8) */
#define IDM_BATT_LIMIT80        230
#define IDM_CPU_ECO             240
#define IDM_CPU_BAL             241
#define IDM_CPU_TURBO           242
#define IDM_AUTO_AC_BATT        248
#define IDM_AUTO_ALS            249
#define IDM_WIN_BRT_SYNC        250
#define IDM_AUTOSTART           251
#define IDM_EXIT                260

#define SLIDER_THROTTLE_MS      25ULL
#define DEFAULT_STEP_PCT        5
#define ALS_HYSTERESIS_PCT      6
#define ALS_MAX_STEP_PCT        4
#define CPU_PROFILE_ECO         0u
#define CPU_PROFILE_BALANCED    1u
#define CPU_PROFILE_TURBO       2u

/* GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS {aded5e82-b909-4619-9949-f5d71dac0bcb} */
static const GUID PIPA_GUID_VIDEO_BRIGHTNESS = {
    0xADED5E82u, 0xB909u, 0x4619u, { 0x99u, 0x49u, 0xF5u, 0xD7u, 0x1Du, 0xACu, 0x0Bu, 0xCBu }
};

typedef struct _CTRL_STATE {
    HINSTANCE hInst;
    HWND hTrayWnd;
    HWND hPopupWnd;
    HWND hTelemWnd;
    HWND hTelemEdit;
    HWND hLblBrt;
    HWND hSliderBrt;
    HWND hChkGamma;
    HWND hChkWinSync;
    HWND hChkAls;
    HWND hChkAutoAc;
    HWND hLblHz;
    HWND hLblAmp;
    HWND hBtnAmpMute;
    HWND hLblBatt;
    HWND hChkLimit80;
    HWND hLblCpu;
    HFONT hFont;
    HFONT hFontBold;
    HFONT hFontMono;
    HICON hIcon;
    HPOWERNOTIFY hPwrBrtNotify;
    NOTIFYICONDATAW nid;
    BOOL iconAdded;
    BOOL updatingUi;
    BOOL syncWinBrightness;
    BOOL initialWinBrtSeen;
    BOOL autoAcBattery;
    BOOL autoBrightnessAls;
    BOOL alsAvailable;
    BOOL comInitialized;
    BOOL ampMuted;
    int lastAcState;
    float lastLux;
    ULONGLONG lastSendTick;
    UINT msgTaskbarCreated;
} CTRL_STATE;

static CTRL_STATE g_Ctrl;

/* ---- HKCU preferences & Windows startup ---- */

static void SavePrefDword(LPCWSTR name, DWORD val)
{
    HKEY hKey = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_PREFS_SUBKEY, 0, NULL, 0,
                        KEY_SET_VALUE, NULL, &hKey, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(hKey, name, 0, REG_DWORD, (const BYTE *)&val, sizeof(val));
        RegCloseKey(hKey);
    }
}

static BOOL LoadPrefDword(LPCWSTR name, DWORD *val)
{
    HKEY hKey = NULL;
    DWORD type = 0;
    DWORD cb = sizeof(*val);
    LONG rc;

    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_PREFS_SUBKEY, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return FALSE;
    }
    rc = RegQueryValueExW(hKey, name, NULL, &type, (BYTE *)val, &cb);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(*val));
}

static BOOL IsAutostartEnabled(void)
{
    HKEY hKey = NULL;
    DWORD type = 0;
    DWORD cb = 0;
    LONG rc;

    if (RegOpenKeyExW(HKEY_CURRENT_USER, REG_RUN_SUBKEY, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return FALSE;
    }
    rc = RegQueryValueExW(hKey, REG_RUN_VALUE, NULL, &type, NULL, &cb);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ));
}

static void SetAutostartEnabled(BOOL enable)
{
    HKEY hKey = NULL;

    if (RegCreateKeyExW(HKEY_CURRENT_USER, REG_RUN_SUBKEY, 0, NULL, 0,
                        KEY_SET_VALUE, NULL, &hKey, NULL) != ERROR_SUCCESS) {
        return;
    }
    if (enable) {
        WCHAR exePath[MAX_PATH];
        WCHAR cmd[MAX_PATH + 32];
        DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            swprintf_s(cmd, sizeof(cmd) / sizeof(cmd[0]), L"\"%ls\" --tray", exePath);
            RegSetValueExW(hKey, REG_RUN_VALUE, 0, REG_SZ,
                           (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR)));
        }
    } else {
        RegDeleteValueW(hKey, REG_RUN_VALUE);
    }
    RegCloseKey(hKey);
}

static BOOL LaunchSelfElevated(LPCWSTR args)
{
    WCHAR exePath[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exePath, MAX_PATH);
    HINSTANCE res;

    if (len == 0 || len >= MAX_PATH) {
        return FALSE;
    }
    res = ShellExecuteW(NULL, L"runas", exePath, args, NULL, SW_HIDE);
    return ((INT_PTR)res > 32);
}

static BOOL ReadHklmDword(LPCWSTR subkey, LPCWSTR valueName, DWORD *outVal)
{
    HKEY hKey = NULL;
    DWORD type = 0;
    DWORD cb = sizeof(*outVal);
    LONG rc;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return FALSE;
    }
    rc = RegQueryValueExW(hKey, valueName, NULL, &type, (BYTE *)outVal, &cb);
    RegCloseKey(hKey);
    return (rc == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(*outVal));
}

static LONG WriteHklmDword(LPCWSTR subkey, LPCWSTR valueName, DWORD val)
{
    HKEY hKey = NULL;
    LONG rc;

    rc = RegCreateKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, NULL, 0,
                         KEY_SET_VALUE, NULL, &hKey, NULL);
    if (rc != ERROR_SUCCESS) {
        return rc;
    }
    rc = RegSetValueExW(hKey, valueName, 0, REG_DWORD, (const BYTE *)&val, sizeof(val));
    RegCloseKey(hKey);
    return rc;
}

static HANDLE OpenDevicePath(LPCWSTR path, BOOL writeAccess)
{
    DWORD access = writeAccess ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

/* ---- 1. Backlight (\\.\PipaBacklight) ---- */

static ULONG PctToRaw(int pct)
{
    if (pct <= 0) { return 0u; }
    if (pct >= 100) { return KTZ8866_MAX_BRIGHTNESS; }
    return (ULONG)((pct * (int)KTZ8866_MAX_BRIGHTNESS + 50) / 100);
}

static int RawToPct(ULONG raw)
{
    int pct;
    if (raw == 0u) { return 0; }
    if (raw >= KTZ8866_MAX_BRIGHTNESS) { return 100; }
    pct = (int)(((ULONGLONG)raw * 100ULL + (KTZ8866_MAX_BRIGHTNESS / 2u)) / KTZ8866_MAX_BRIGHTNESS);
    if (pct < 1) { pct = 1; }
    if (pct > 100) { pct = 100; }
    return pct;
}

static BOOL BkltGetInfo(KTZ8866_BRIGHTNESS_INFO *info)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    ZeroMemory(info, sizeof(*info));
    h = OpenDevicePath(KTZ8866_WIN32_DEVICE_PATH, FALSE);
    if (h == INVALID_HANDLE_VALUE) { return FALSE; }
    ok = DeviceIoControl(h, IOCTL_KTZ8866_GET_BRIGHTNESS, NULL, 0, info, sizeof(*info), &bytes, NULL);
    CloseHandle(h);
    return ok && bytes >= sizeof(*info);
}

static BOOL BkltSetRaw(ULONG raw, BOOL savePref)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    if (raw > KTZ8866_MAX_BRIGHTNESS) { raw = KTZ8866_MAX_BRIGHTNESS; }
    h = OpenDevicePath(KTZ8866_WIN32_DEVICE_PATH, TRUE);
    if (h == INVALID_HANDLE_VALUE) { return FALSE; }
    ok = DeviceIoControl(h, IOCTL_KTZ8866_SET_BRIGHTNESS, &raw, sizeof(raw), NULL, 0, &bytes, NULL);
    CloseHandle(h);
    if (ok && savePref && raw > 0u) {
        SavePrefDword(L"Brightness", raw);
    }
    return ok;
}

static BOOL BkltGetConfig(KTZ8866_CONFIG *cfg)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    ZeroMemory(cfg, sizeof(*cfg));
    h = OpenDevicePath(KTZ8866_WIN32_DEVICE_PATH, FALSE);
    if (h == INVALID_HANDLE_VALUE) { return FALSE; }
    ok = DeviceIoControl(h, IOCTL_KTZ8866_GET_CONFIG, NULL, 0, cfg, sizeof(*cfg), &bytes, NULL);
    CloseHandle(h);
    return ok && bytes >= sizeof(*cfg);
}

static BOOL BkltSetGamma(BOOL enable)
{
    HANDLE h;
    KTZ8866_SET_CONFIG_INPUT in;
    KTZ8866_CONFIG out;
    DWORD bytes = 0;
    BOOL ok;

    in.Flags = KTZ8866_CFG_FLAG_GAMMA;
    in.GammaCurve = enable ? 1u : 0u;
    in.RampStepMs = 0u;
    h = OpenDevicePath(KTZ8866_WIN32_DEVICE_PATH, TRUE);
    if (h == INVALID_HANDLE_VALUE) { return FALSE; }
    ok = DeviceIoControl(h, IOCTL_KTZ8866_SET_CONFIG, &in, sizeof(in), &out, sizeof(out), &bytes, NULL);
    CloseHandle(h);
    return ok;
}

/* ---- 2. Auto-Brightness (Windows Ambient Light Sensor -> ktz8866) ---- */

static BOOL AlsReadLux(float *outLux)
{
    ISensorManager *mgr = NULL;
    ISensorCollection *coll = NULL;
    ISensor *sensor = NULL;
    ISensorDataReport *report = NULL;
    PROPVARIANT pv;
    ULONG count = 0;
    HRESULT hr;
    BOOL ok = FALSE;

    if (outLux) { *outLux = -1.0f; }
    if (!g_Ctrl.comInitialized) {
        hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        if (SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE) {
            g_Ctrl.comInitialized = TRUE;
        } else {
            return FALSE;
        }
    }

    hr = CoCreateInstance(&CLSID_SensorManager, NULL, CLSCTX_INPROC_SERVER,
                          &IID_ISensorManager, (void **)&mgr);
    if (FAILED(hr) || !mgr) {
        g_Ctrl.alsAvailable = FALSE;
        return FALSE;
    }

    hr = ISensorManager_GetSensorsByType(mgr, &SENSOR_TYPE_AMBIENT_LIGHT, &coll);
    if (SUCCEEDED(hr) && coll) {
        if (SUCCEEDED(ISensorCollection_GetCount(coll, &count)) && count > 0u) {
            if (SUCCEEDED(ISensorCollection_GetAt(coll, 0u, &sensor)) && sensor) {
                if (SUCCEEDED(ISensor_GetData(sensor, &report)) && report) {
                    PropVariantInit(&pv);
                    if (SUCCEEDED(ISensorDataReport_GetSensorValue(report, &SENSOR_DATA_TYPE_LIGHT_LEVEL_LUX, &pv))) {
                        float lux = -1.0f;
                        if (pv.vt == VT_R4) { lux = pv.fltVal; }
                        else if (pv.vt == VT_R8) { lux = (float)pv.dblVal; }
                        else if (pv.vt == VT_UI4) { lux = (float)pv.ulVal; }
                        else if (pv.vt == VT_I4) { lux = (float)pv.lVal; }
                        if (lux >= 0.0f) {
                            if (outLux) { *outLux = lux; }
                            g_Ctrl.lastLux = lux;
                            g_Ctrl.alsAvailable = TRUE;
                            ok = TRUE;
                        }
                        PropVariantClear(&pv);
                    }
                    ISensorDataReport_Release(report);
                }
                ISensor_Release(sensor);
            }
        }
        ISensorCollection_Release(coll);
    }
    ISensorManager_Release(mgr);

    if (!ok) {
        g_Ctrl.alsAvailable = FALSE;
    }
    return ok;
}

static int LuxToTargetPct(float lux)
{
    int pct;
    if (lux <= 5.0f) {
        pct = 12;
    } else if (lux <= 30.0f) {
        pct = 12 + (int)((lux - 5.0f) * 18.0f / 25.0f);
    } else if (lux <= 150.0f) {
        pct = 30 + (int)((lux - 30.0f) * 25.0f / 120.0f);
    } else if (lux <= 500.0f) {
        pct = 55 + (int)((lux - 150.0f) * 25.0f / 350.0f);
    } else if (lux <= 1500.0f) {
        pct = 80 + (int)((lux - 500.0f) * 20.0f / 1000.0f);
    } else {
        pct = 100;
    }
    if (pct < 10) { pct = 10; }
    if (pct > 100) { pct = 100; }
    return pct;
}

static void AlsTick(void)
{
    float lux = -1.0f;
    KTZ8866_BRIGHTNESS_INFO info;
    int curPct, targetPct, diff, nextPct;

    if (!g_Ctrl.autoBrightnessAls) {
        return;
    }
    if (!AlsReadLux(&lux)) {
        return; /* Graceful no-op when SLPI ALS sensor is absent */
    }
    if (!BkltGetInfo(&info) || info.DisplayState == 0u || info.Brightness == 0u) {
        return; /* Never wake a blanked/off screen */
    }

    curPct = RawToPct(info.Brightness);
    targetPct = LuxToTargetPct(lux);
    diff = targetPct - curPct;
    if (diff > -ALS_HYSTERESIS_PCT && diff < ALS_HYSTERESIS_PCT) {
        return;
    }
    if (diff > ALS_MAX_STEP_PCT) { diff = ALS_MAX_STEP_PCT; }
    if (diff < -ALS_MAX_STEP_PCT) { diff = -ALS_MAX_STEP_PCT; }
    nextPct = curPct + diff;
    if (nextPct < 10) { nextPct = 10; }
    if (nextPct > 100) { nextPct = 100; }
    BkltSetRaw(PctToRaw(nextPct), FALSE);
}

/* ---- 3. Quad Speaker Amp & EQ Profiles (\\.\PipaAmp0..3) ---- */

static BOOL AmpQuerySummary(int *onlineCount, BOOL *anyMuted, ULONG *attenOut, BOOL *lockedOff)
{
    ULONG i;
    int found = 0;
    BOOL muted = FALSE;
    BOOL locked = FALSE;
    ULONG atten = 0;

    for (i = 0; i < PIPAAMP_MAX_INSTANCES; i++) {
        WCHAR path[32];
        HANDLE h;
        PIPAAMP_VOLUME_STATE vs;
        DWORD bytes = 0;

        swprintf_s(path, sizeof(path) / sizeof(path[0]), PIPAAMP_WIN32_PATH_FMT, (unsigned long)i);
        h = OpenDevicePath(path, FALSE);
        if (h == INVALID_HANDLE_VALUE) { continue; }
        ZeroMemory(&vs, sizeof(vs));
        if (DeviceIoControl(h, IOCTL_PIPAAMP_GET_VOLUME, NULL, 0, &vs, sizeof(vs), &bytes, NULL) &&
            bytes >= sizeof(vs)) {
            found++;
            if (vs.Muted != 0u) { muted = TRUE; }
            if (vs.EnableSpeakerAmp == 0u) { locked = TRUE; }
            atten = vs.CurrentVolAtten;
        } else {
            PIPAAMP_STATUS st;
            ZeroMemory(&st, sizeof(st));
            if (DeviceIoControl(h, IOCTL_PIPAAMP_GET_STATUS, NULL, 0, &st, sizeof(st), &bytes, NULL) &&
                bytes >= sizeof(st)) {
                found++;
                if (st.Muted != 0u) { muted = TRUE; }
                if (st.EnableSpeakerAmp == 0u) { locked = TRUE; }
                atten = st.CurrentVolAtten;
            }
        }
        CloseHandle(h);
    }

    if (onlineCount) { *onlineCount = found; }
    if (anyMuted) { *anyMuted = muted; }
    if (attenOut) { *attenOut = atten; }
    if (lockedOff) { *lockedOff = locked; }
    return (found > 0);
}

static BOOL AmpSetMuteAll(BOOL mute)
{
    ULONG i;
    int okCount = 0;
    ULONG val = mute ? 1u : 0u;

    for (i = 0; i < PIPAAMP_MAX_INSTANCES; i++) {
        WCHAR path[32];
        HANDLE h;
        DWORD bytes = 0;

        swprintf_s(path, sizeof(path) / sizeof(path[0]), PIPAAMP_WIN32_PATH_FMT, (unsigned long)i);
        h = OpenDevicePath(path, TRUE);
        if (h == INVALID_HANDLE_VALUE) { continue; }
        if (DeviceIoControl(h, IOCTL_PIPAAMP_SET_MUTE, &val, sizeof(val), NULL, 0, &bytes, NULL)) {
            okCount++;
        }
        CloseHandle(h);
    }
    return (okCount > 0);
}

static BOOL AmpGetProfileState(PIPAAMP_PROFILE_STATE *ps)
{
    WCHAR path[32];
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    ZeroMemory(ps, sizeof(*ps));
    swprintf_s(path, sizeof(path) / sizeof(path[0]), PIPAAMP_WIN32_PATH_FMT, 0ul);
    h = OpenDevicePath(path, FALSE);
    if (h == INVALID_HANDLE_VALUE) { return FALSE; }
    ok = DeviceIoControl(h, IOCTL_PIPAAMP_GET_PROFILE, NULL, 0, ps, sizeof(*ps), &bytes, NULL);
    CloseHandle(h);
    return ok && bytes >= sizeof(*ps) && ps->ProfileCount > 0u;
}

static BOOL AmpSetProfileAll(ULONG profileIdx)
{
    ULONG i;
    int okCount = 0;

    for (i = 0; i < PIPAAMP_MAX_INSTANCES; i++) {
        WCHAR path[32];
        HANDLE h;
        DWORD bytes = 0;

        swprintf_s(path, sizeof(path) / sizeof(path[0]), PIPAAMP_WIN32_PATH_FMT, (unsigned long)i);
        h = OpenDevicePath(path, TRUE);
        if (h == INVALID_HANDLE_VALUE) { continue; }
        if (DeviceIoControl(h, IOCTL_PIPAAMP_SET_PROFILE, &profileIdx, sizeof(profileIdx), NULL, 0, &bytes, NULL)) {
            okCount++;
        }
        CloseHandle(h);
    }
    return (okCount > 0);
}

/* ---- 4. Display Refresh Rate (60 / 120 / 144 Hz) ---- */

static DWORD DisplayGetRefreshHz(void)
{
    DEVMODEW dm;
    ZeroMemory(&dm, sizeof(dm));
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm)) {
        return 0u;
    }
    return dm.dmDisplayFrequency;
}

static BOOL DisplaySetRefreshHz(DWORD targetHz)
{
    DEVMODEW cur;
    DEVMODEW cand;
    DEVMODEW best;
    BOOL found = FALSE;
    DWORD idx = 0;
    LONG rc;

    ZeroMemory(&cur, sizeof(cur));
    cur.dmSize = sizeof(cur);
    if (!EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &cur)) {
        return FALSE;
    }

    ZeroMemory(&best, sizeof(best));
    for (idx = 0; ; idx++) {
        ZeroMemory(&cand, sizeof(cand));
        cand.dmSize = sizeof(cand);
        if (!EnumDisplaySettingsW(NULL, idx, &cand)) {
            break;
        }
        if (cand.dmPelsWidth == cur.dmPelsWidth &&
            cand.dmPelsHeight == cur.dmPelsHeight &&
            cand.dmBitsPerPel == cur.dmBitsPerPel &&
            cand.dmDisplayFrequency == targetHz) {
            best = cand;
            found = TRUE;
            break;
        }
    }
    if (!found) {
        best = cur;
        best.dmDisplayFrequency = targetHz;
        best.dmFields = DM_DISPLAYFREQUENCY;
    }

    rc = ChangeDisplaySettingsExW(NULL, &best, NULL, CDS_TEST, NULL);
    if (rc != DISP_CHANGE_SUCCESSFUL) {
        return FALSE;
    }
    rc = ChangeDisplaySettingsExW(NULL, &best, NULL, CDS_UPDATEREGISTRY, NULL);
    return (rc == DISP_CHANGE_SUCCESSFUL);
}

/* ---- 5. Battery & 80% Charge Limit (\\.\PipaBatt + pipafg + registry fallback) ---- */

static BOOL BattQueryStatus(ULONG *socPct, BOOL *acOnline, ULONG *limitPct, BOOL *limitActive)
{
    SYSTEM_POWER_STATUS sps;
    HANDLE h;
    PIPABATT_CHARGE_STATUS st;
    DWORD bytes = 0;
    BOOL gotDriver = FALSE;
    DWORD regLimit = 0;

    *socPct = 0xFFFFFFFFu;
    *acOnline = FALSE;
    *limitPct = 0u;
    *limitActive = FALSE;

    if (GetSystemPowerStatus(&sps)) {
        if (sps.BatteryLifePercent <= 100) {
            *socPct = sps.BatteryLifePercent;
        }
        *acOnline = (sps.ACLineStatus == 1) ? TRUE : FALSE;
    }

    h = OpenDevicePath(PIPABATT_WIN32_DEVICE_PATH, FALSE);
    if (h != INVALID_HANDLE_VALUE) {
        ZeroMemory(&st, sizeof(st));
        if (DeviceIoControl(h, IOCTL_PIPABATT_GET_STATUS, NULL, 0, &st, sizeof(st), &bytes, NULL) &&
            bytes >= sizeof(st)) {
            gotDriver = TRUE;
            if (st.SocPct <= 100u) {
                *socPct = st.SocPct;
            }
            *limitPct = st.ChargeLimitPct;
            *limitActive = (st.LimitActive != 0u) ? TRUE : FALSE;
        }
        CloseHandle(h);
    }

    if (!gotDriver && ReadHklmDword(REG_BATT_PARAMS, L"ChargeLimitPct", &regLimit)) {
        *limitPct = regLimit;
    }
    return TRUE;
}

static BOOL BattSetChargeLimit(ULONG limitPct, BOOL allowElevate)
{
    HANDLE h;
    PIPABATT_CHARGE_LIMIT_REQ req;
    PIPABATT_CHARGE_STATUS out;
    DWORD bytes = 0;
    BOOL ioctlOk = FALSE;
    LONG regRc;

    req.LimitPct = limitPct;
    req.BypassMode = (limitPct > 0u) ? 1u : 0u;

    h = OpenDevicePath(PIPABATT_WIN32_DEVICE_PATH, TRUE);
    if (h != INVALID_HANDLE_VALUE) {
        ZeroMemory(&out, sizeof(out));
        ioctlOk = DeviceIoControl(h, IOCTL_PIPABATT_SET_CHARGE_LIMIT,
                                  &req, sizeof(req), &out, sizeof(out), &bytes, NULL);
        CloseHandle(h);
    }

    regRc = WriteHklmDword(REG_BATT_PARAMS, L"ChargeLimitPct", limitPct);
    if (regRc == ERROR_SUCCESS) {
        WriteHklmDword(REG_BATT_PARAMS, L"ChargeLimitBypass", req.BypassMode);
    } else if (!ioctlOk && regRc == ERROR_ACCESS_DENIED && allowElevate) {
        WCHAR args[64];
        swprintf_s(args, sizeof(args) / sizeof(args[0]), L"--charge-limit %lu", (unsigned long)limitPct);
        return LaunchSelfElevated(args);
    }
    return ioctlOk || (regRc == ERROR_SUCCESS);
}

/* ---- 6. CPU EPSS Power Profile (Eco / Balanced / Turbo) ---- */

static LPCWSTR CpuProfileName(DWORD prof)
{
    switch (prof) {
    case CPU_PROFILE_ECO:      return L"Eco";
    case CPU_PROFILE_TURBO:    return L"Turbo";
    case CPU_PROFILE_BALANCED:
    default:                   return L"Balanced";
    }
}

static DWORD CpuGetProfile(void)
{
    DWORD val = CPU_PROFILE_BALANCED;
    if (ReadHklmDword(REG_PEP_PARAMS_PRIMARY, L"CpuPerfProfile", &val)) {
        return (val <= CPU_PROFILE_TURBO) ? val : CPU_PROFILE_BALANCED;
    }
    if (ReadHklmDword(REG_PEP_PARAMS_FALLBACK, L"CpuPerfProfile", &val)) {
        return (val <= CPU_PROFILE_TURBO) ? val : CPU_PROFILE_BALANCED;
    }
    return CPU_PROFILE_BALANCED;
}

static BOOL CpuSetProfile(DWORD prof, BOOL allowElevate)
{
    LONG rc1;
    LONG rc2;

    if (prof > CPU_PROFILE_TURBO) {
        prof = CPU_PROFILE_BALANCED;
    }
    rc1 = WriteHklmDword(REG_PEP_PARAMS_PRIMARY, L"CpuPerfProfile", prof);
    rc2 = WriteHklmDword(REG_PEP_PARAMS_FALLBACK, L"CpuPerfProfile", prof);
    if (rc1 == ERROR_SUCCESS || rc2 == ERROR_SUCCESS) {
        return TRUE;
    }
    if ((rc1 == ERROR_ACCESS_DENIED || rc2 == ERROR_ACCESS_DENIED) && allowElevate) {
        WCHAR args[64];
        swprintf_s(args, sizeof(args) / sizeof(args[0]), L"--profile %ls", CpuProfileName(prof));
        return LaunchSelfElevated(args);
    }
    return FALSE;
}

/* ---- 7. AC-vs-Battery Auto-Switching ---- */

static void ApplyAutoAcBatteryPolicy(BOOL forceApply)
{
    SYSTEM_POWER_STATUS sps;
    int acNow;
    DWORD acHz = 144u, batHz = 60u;
    DWORD acProf = CPU_PROFILE_BALANCED, batProf = CPU_PROFILE_ECO;

    if (!g_Ctrl.autoAcBattery) {
        return;
    }
    if (!GetSystemPowerStatus(&sps) || (sps.ACLineStatus != 0 && sps.ACLineStatus != 1)) {
        return;
    }
    acNow = (int)sps.ACLineStatus;
    if (!forceApply && acNow == g_Ctrl.lastAcState) {
        return;
    }
    g_Ctrl.lastAcState = acNow;

    (void)LoadPrefDword(L"AcRefreshHz", &acHz);
    (void)LoadPrefDword(L"BatRefreshHz", &batHz);
    (void)LoadPrefDword(L"AcCpuProfile", &acProf);
    (void)LoadPrefDword(L"BatCpuProfile", &batProf);

    if (acNow == 1) {
        if (!DisplaySetRefreshHz(acHz) && acHz == 144u) {
            DisplaySetRefreshHz(120u);
        }
        CpuSetProfile(acProf, FALSE);
    } else {
        DisplaySetRefreshHz(batHz);
        CpuSetProfile(batProf, FALSE);
    }
}

/* ---- 8. Live Hardware Telemetry Builder ---- */

static LPCWSTR QueryServiceStateStr(LPCWSTR svcName)
{
    SC_HANDLE scm;
    SC_HANDLE svc;
    SERVICE_STATUS_PROCESS ssp;
    DWORD needed = 0;
    LPCWSTR res = L"Not Installed";

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (!scm) {
        return L"SCM N/A";
    }
    svc = OpenServiceW(scm, svcName, SERVICE_QUERY_STATUS);
    if (svc) {
        ZeroMemory(&ssp, sizeof(ssp));
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof(ssp), &needed)) {
            switch (ssp.dwCurrentState) {
            case SERVICE_RUNNING:       res = L"RUNNING"; break;
            case SERVICE_STOPPED:       res = L"STOPPED"; break;
            case SERVICE_START_PENDING: res = L"STARTING"; break;
            case SERVICE_STOP_PENDING:  res = L"STOPPING"; break;
            default:                    res = L"OTHER"; break;
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return res;
}

static void AppendFmt(WCHAR *buf, size_t cap, const WCHAR *fmt, ...)
{
    size_t len = wcslen(buf);
    va_list ap;

    if (len + 1 >= cap) {
        return;
    }
    va_start(ap, fmt);
    _vsnwprintf_s(buf + len, cap - len, _TRUNCATE, fmt, ap);
    va_end(ap);
}

static LPCWSTR PolicyStateName(ULONG ps)
{
    switch (ps) {
    case PIPABATT_POLICY_NORMAL:         return L"Normal";
    case PIPABATT_POLICY_TAPER_SOC:      return L"SoC Taper";
    case PIPABATT_POLICY_TAPER_TEMP:     return L"Thermal Taper";
    case PIPABATT_POLICY_LIMIT_HOLD:     return L"Limit Hold";
    case PIPABATT_POLICY_SAFETY_CUTBACK: return L"Safety Cutback";
    default:                             return L"Unknown";
    }
}

static void AppendTsensRegKeys(WCHAR *buf, size_t cap, LPCWSTR subkey)
{
    HKEY hKey = NULL;
    DWORD idx = 0;
    int shown = 0;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS) {
        return;
    }
    for (idx = 0; idx < 32 && shown < 8; idx++) {
        WCHAR name[64];
        DWORD nameLen = 64;
        DWORD type = 0;
        DWORD val = 0;
        DWORD valLen = sizeof(val);
        LONG rc = RegEnumValueW(hKey, idx, name, &nameLen, NULL, &type, (LPBYTE)&val, &valLen);
        if (rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (rc == ERROR_SUCCESS && type == REG_DWORD && valLen == sizeof(DWORD)) {
            if (wcsstr(name, L"Tsens") || wcsstr(name, L"Temp")) {
                LONG signedVal = (LONG)val;
                AppendFmt(buf, cap, L"  %-22ls : %.1f C\r\n", name, (double)signedVal / 10.0);
                shown++;
            }
        }
    }
    RegCloseKey(hKey);
}

static void BuildTelemetryReport(WCHAR *buf, size_t cap)
{
    DWORD cpuProf = CpuGetProfile();
    DWORD dvfsEn = 0;
    SYSTEM_POWER_STATUS sps;
    HANDLE hBatt;
    PIPABATT_TELEMETRY bt;
    PIPABATT_CHARGE_STATUS bs;
    BOOL haveBt = FALSE, haveBs = FALSE;
    DWORD bytes = 0;
    DWORD fgVbat = 0, fgIbat = 0, fgTemp = 0, fgSoc = 0;
    BOOL haveFgVbat, haveFgIbat, haveFgTemp;
    KTZ8866_BRIGHTNESS_INFO bkInfo;
    KTZ8866_CONFIG bkCfg;
    PIPAAMP_PROFILE_STATE ampProf;
    int ampCnt = 0;
    BOOL ampMuted = FALSE, ampLocked = FALSE;
    ULONG ampAtten = 0;
    DWORD gpuCx = 0, gpuZap = 0, gpuVenus = 0;

    buf[0] = L'\0';

    /* 1. SoC & Thermal */
    AppendFmt(buf, cap, L"=== SoC & Thermal (SM8250-AC / qcpep8250) ===\r\n");
    (void)ReadHklmDword(REG_PEP_PARAMS_PRIMARY, L"CpuPerformanceEnable", &dvfsEn);
    AppendFmt(buf, cap, L"  EPSS Profile           : %ls (DVFS=%ls)\r\n",
              CpuProfileName(cpuProf), dvfsEn ? L"Enabled" : L"Default/Off");
    AppendTsensRegKeys(buf, cap, REG_PEP_STATUS_PRIMARY);
    AppendTsensRegKeys(buf, cap, REG_PEP_STATUS_FALLBACK);

    /* 2. Battery & Fast-Charging */
    AppendFmt(buf, cap, L"\r\n=== Battery & Fast-Charge (pipabatt / pipafg) ===\r\n");
    ZeroMemory(&sps, sizeof(sps));
    (void)GetSystemPowerStatus(&sps);

    ZeroMemory(&bt, sizeof(bt));
    ZeroMemory(&bs, sizeof(bs));
    hBatt = OpenDevicePath(PIPABATT_WIN32_DEVICE_PATH, FALSE);
    if (hBatt != INVALID_HANDLE_VALUE) {
        haveBt = DeviceIoControl(hBatt, IOCTL_PIPABATT_GET_TELEMETRY, NULL, 0, &bt, sizeof(bt), &bytes, NULL) &&
                 bytes >= sizeof(bt);
        haveBs = DeviceIoControl(hBatt, IOCTL_PIPABATT_GET_STATUS, NULL, 0, &bs, sizeof(bs), &bytes, NULL) &&
                 bytes >= sizeof(bs);
        CloseHandle(hBatt);
    }

    haveFgVbat = ReadHklmDword(REG_FG_PARAMS, L"FgVbatMv", &fgVbat);
    haveFgIbat = ReadHklmDword(REG_FG_PARAMS, L"FgIbatMa", &fgIbat);
    haveFgTemp = ReadHklmDword(REG_FG_PARAMS, L"FgTempCx10", &fgTemp);
    (void)ReadHklmDword(REG_FG_PARAMS, L"FgSocPct", &fgSoc);

    {
        ULONG soc = (haveBs && bs.SocPct <= 100u) ? bs.SocPct :
                    (sps.BatteryLifePercent <= 100 ? sps.BatteryLifePercent : fgSoc);
        ULONG vbatMv = (haveBt && bt.VbatMv > 0u) ? bt.VbatMv : (haveFgVbat ? fgVbat : 0u);
        LONG ibatMa = haveBt ? bt.IbatMa : (haveFgIbat ? (LONG)fgIbat : 0);
        double watts = ((double)vbatMv * (double)ibatMa) / 1000000.0;

        AppendFmt(buf, cap, L"  Battery SoC / Power    : %lu%% (%ls)\r\n",
                  (unsigned long)soc, (sps.ACLineStatus == 1) ? L"AC Online" : L"On Battery");
        AppendFmt(buf, cap, L"  Voltage / Current      : %lu mV | %ld mA (%.2f W)\r\n",
                  (unsigned long)vbatMv, (long)ibatMa, watts);
        if (haveBt) {
            AppendFmt(buf, cap, L"  VBUS / IBUS / DieTemp  : %lu mV | %ld mA | %.1f C\r\n",
                      (unsigned long)bt.VbusMv, (long)bt.IbusMa, (double)bt.DieTempCx10 / 10.0);
        }
        if (haveFgTemp) {
            AppendFmt(buf, cap, L"  Battery Temp (FG)      : %.1f C\r\n", (double)(LONG)fgTemp / 10.0);
        }
        if (haveBs) {
            AppendFmt(buf, cap, L"  Charge Limit / Policy  : %lu%% (%ls) | %ls | Pump=%ls | OCP=%lu mA\r\n",
                      (unsigned long)bs.ChargeLimitPct,
                      bs.LimitActive ? L"Holding" : (bs.ChargeLimitPct ? L"Armed" : L"Off"),
                      PolicyStateName(bs.PolicyState),
                      bs.PumpEnabled ? L"ON" : L"OFF",
                      (unsigned long)bs.EffectiveBusOcpMa);
        }
    }

    /* 3. Display, Backlight & ALS */
    AppendFmt(buf, cap, L"\r\n=== Display, Backlight & Sensors ===\r\n");
    AppendFmt(buf, cap, L"  Refresh Rate / AutoAC  : %lu Hz | Auto AC/Batt=%ls\r\n",
              (unsigned long)DisplayGetRefreshHz(), g_Ctrl.autoAcBattery ? L"ON" : L"OFF");
    if (BkltGetInfo(&bkInfo)) {
        BOOL haveCfg = BkltGetConfig(&bkCfg);
        AppendFmt(buf, cap, L"  Backlight (ktz8866)    : %d%% (%lu/2047) | Gamma=%ls | Ramp=%lu ms\r\n",
                  RawToPct(bkInfo.Brightness), (unsigned long)bkInfo.Brightness,
                  (haveCfg && bkCfg.GammaCurve) ? L"ON" : L"OFF",
                  haveCfg ? (unsigned long)bkCfg.RampStepMs : 0ul);
    } else {
        AppendFmt(buf, cap, L"  Backlight (ktz8866)    : offline\r\n");
    }
    if (g_Ctrl.alsAvailable && g_Ctrl.lastLux >= 0.0f) {
        AppendFmt(buf, cap, L"  Auto-Brightness (ALS)  : %ls (%.1f lux)\r\n",
                  g_Ctrl.autoBrightnessAls ? L"ON" : L"OFF", (double)g_Ctrl.lastLux);
    } else {
        AppendFmt(buf, cap, L"  Auto-Brightness (ALS)  : %ls (SLPI ALS not detected)\r\n",
                  g_Ctrl.autoBrightnessAls ? L"ON" : L"OFF");
    }

    /* 4. Subsystem Health Summary */
    AppendFmt(buf, cap, L"\r\n=== Subsystem Health ===\r\n");
    (void)ReadHklmDword(REG_GPU_STATUS, L"CxGdscrAfter", &gpuCx);
    (void)ReadHklmDword(REG_GPU_STATUS, L"ZapSegmentsLoaded", &gpuZap);
    (void)ReadHklmDword(REG_GPU_STATUS, L"VenusPasSupported", &gpuVenus);
    AppendFmt(buf, cap, L"  GPU     (pipagpu)      : %ls (CX=0x%08lX ZapSegs=%lu VenusPAS=%lu)\r\n",
              QueryServiceStateStr(L"pipagpu"), (unsigned long)gpuCx, (unsigned long)gpuZap, (unsigned long)gpuVenus);
    if (AmpQuerySummary(&ampCnt, &ampMuted, &ampAtten, &ampLocked)) {
        WCHAR eqName[32] = L"N/A";
        if (AmpGetProfileState(&ampProf) && ampProf.ActiveProfile < PIPAAMP_MAX_PROFILES) {
            MultiByteToWideChar(CP_ACP, 0, ampProf.ProfileNames[ampProf.ActiveProfile], -1, eqName, 32);
        }
        AppendFmt(buf, cap, L"  Audio   (pipaamp)      : %ls (%d/4, %ls, %.1f dB, EQ=%ls)\r\n",
                  QueryServiceStateStr(L"pipaamp"), ampCnt,
                  ampLocked ? L"Locked" : (ampMuted ? L"Muted" : L"Active"),
                  -(double)ampAtten * 0.125, eqName);
    } else {
        AppendFmt(buf, cap, L"  Audio   (pipaamp)      : %ls (0/4 amps)\r\n", QueryServiceStateStr(L"pipaamp"));
    }
    AppendFmt(buf, cap, L"  WiFi/BT (pipapwr)      : %ls\r\n", QueryServiceStateStr(L"pipapwr"));
    AppendFmt(buf, cap, L"  Touch   (nt36532spi)   : %ls\r\n", QueryServiceStateStr(L"nt36532spi"));
    AppendFmt(buf, cap, L"  Hall    (pipahall)     : %ls\r\n", QueryServiceStateStr(L"pipahall"));
    AppendFmt(buf, cap, L"  USB-C   (pipausbc)     : %ls\r\n", QueryServiceStateStr(L"pipausbc"));
}

static void RefreshTelemetryWindow(void)
{
    WCHAR report[4096];

    if (!g_Ctrl.hTelemWnd || !g_Ctrl.hTelemEdit || !IsWindowVisible(g_Ctrl.hTelemWnd)) {
        return;
    }
    BuildTelemetryReport(report, sizeof(report) / sizeof(report[0]));
    SetWindowTextW(g_Ctrl.hTelemEdit, report);
}

static LRESULT CALLBACK TelemWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_TIMER:
        if (wParam == TIMER_TELEM) {
            RefreshTelemetryWindow();
            return 0;
        }
        break;

    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_TELEM_REFRESH) {
            RefreshTelemetryWindow();
            return 0;
        }
        if (LOWORD(wParam) == IDC_TELEM_CLOSE) {
            KillTimer(hwnd, TIMER_TELEM);
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        break;

    case WM_CLOSE:
        KillTimer(hwnd, TIMER_TELEM);
        ShowWindow(hwnd, SW_HIDE);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void ShowTelemetryWindow(void)
{
    if (!g_Ctrl.hTelemWnd) {
        WNDCLASSEXW wc;
        HWND hBtn;
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        int w = 520;
        int h = 440;

        ZeroMemory(&wc, sizeof(wc));
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = TelemWndProc;
        wc.hInstance = g_Ctrl.hInst;
        wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.hIcon = g_Ctrl.hIcon;
        wc.lpszClassName = TELEM_WND_CLASS;
        RegisterClassExW(&wc);

        g_Ctrl.hTelemWnd = CreateWindowExW(
            0, TELEM_WND_CLASS, L"Pipa Hardware Telemetry (2s live)",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
            (sw - w) / 2, (sh - h) / 2, w, h,
            NULL, NULL, g_Ctrl.hInst, NULL);
        if (!g_Ctrl.hTelemWnd) {
            return;
        }

        g_Ctrl.hTelemEdit = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            10, 10, 484, 344,
            g_Ctrl.hTelemWnd, (HMENU)(UINT_PTR)IDC_TELEM_EDIT, g_Ctrl.hInst, NULL);
        SendMessageW(g_Ctrl.hTelemEdit, WM_SETFONT, (WPARAM)g_Ctrl.hFontMono, TRUE);

        hBtn = CreateWindowExW(
            0, L"BUTTON", L"Refresh Now", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            290, 364, 100, 28,
            g_Ctrl.hTelemWnd, (HMENU)(UINT_PTR)IDC_TELEM_REFRESH, g_Ctrl.hInst, NULL);
        SendMessageW(hBtn, WM_SETFONT, (WPARAM)g_Ctrl.hFont, TRUE);

        hBtn = CreateWindowExW(
            0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
            398, 364, 96, 28,
            g_Ctrl.hTelemWnd, (HMENU)(UINT_PTR)IDC_TELEM_CLOSE, g_Ctrl.hInst, NULL);
        SendMessageW(hBtn, WM_SETFONT, (WPARAM)g_Ctrl.hFont, TRUE);
    }

    ShowWindow(g_Ctrl.hTelemWnd, SW_SHOWNORMAL);
    SetForegroundWindow(g_Ctrl.hTelemWnd);
    RefreshTelemetryWindow();
    SetTimer(g_Ctrl.hTelemWnd, TIMER_TELEM, TELEM_POLL_MS, NULL);
}

/* ---- Programmatic 16x16 tray icon ---- */

static HICON CreateControlTrayIcon(void)
{
    static const char *kIcon[16] = {
        "....XXXXXXXX....",
        "..XX........XX..",
        ".X..XXXXXXXX..X.",
        ".X.X........X.X.",
        "X..X..XXXX..X..X",
        "X..X.XXXXXX.X..X",
        "X..X.XX..XX.X..X",
        "X..X.XX..XX.X..X",
        "X..X.XXXXXX.X..X",
        "X..X..XXXX..X..X",
        ".X.X........X.X.",
        ".X..XXXXXXXX..X.",
        "..XX........XX..",
        "....XXXXXXXX....",
        "................",
        "................"
    };
    BITMAPV5HEADER bi;
    void *bits = NULL;
    HDC hdc;
    HBITMAP hColor = NULL;
    HBITMAP hMask = NULL;
    ICONINFO ii;
    HICON hIcon = NULL;
    DWORD *px;
    int y, x;

    ZeroMemory(&bi, sizeof(bi));
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = 16;
    bi.bV5Height = -16;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    hdc = GetDC(NULL);
    hColor = CreateDIBSection(hdc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, hdc);
    if (!hColor || !bits) {
        if (hColor) { DeleteObject(hColor); }
        return LoadIconW(NULL, IDI_APPLICATION);
    }

    px = (DWORD *)bits;
    for (y = 0; y < 16; y++) {
        for (x = 0; x < 16; x++) {
            px[y * 16 + x] = (kIcon[y][x] == 'X') ? 0xFF4FC3F7u : 0x00000000u;
        }
    }

    hMask = CreateBitmap(16, 16, 1, 1, NULL);
    ZeroMemory(&ii, sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    hIcon = CreateIconIndirect(&ii);

    if (hMask) { DeleteObject(hMask); }
    DeleteObject(hColor);
    return hIcon ? hIcon : LoadIconW(NULL, IDI_APPLICATION);
}

/* ---- UI Sync ---- */

static void SyncUi(void)
{
    KTZ8866_BRIGHTNESS_INFO bInfo;
    KTZ8866_CONFIG bCfg;
    BOOL haveBklt;
    int pct = -1;
    DWORD hz;
    int ampCnt = 0;
    BOOL ampMuted = FALSE;
    BOOL ampLocked = FALSE;
    ULONG ampAtten = 0;
    ULONG soc = 0xFFFFFFFFu;
    BOOL acOnline = FALSE;
    ULONG limitPct = 0u;
    BOOL limitActive = FALSE;
    DWORD cpuProf;
    WCHAR buf[128];

    haveBklt = BkltGetInfo(&bInfo);
    if (haveBklt) {
        pct = RawToPct(bInfo.Brightness);
    }
    hz = DisplayGetRefreshHz();
    AmpQuerySummary(&ampCnt, &ampMuted, &ampAtten, &ampLocked);
    g_Ctrl.ampMuted = ampMuted;
    BattQueryStatus(&soc, &acOnline, &limitPct, &limitActive);
    cpuProf = CpuGetProfile();

    if (g_Ctrl.iconAdded) {
        if (pct >= 0) {
            swprintf_s(g_Ctrl.nid.szTip, sizeof(g_Ctrl.nid.szTip) / sizeof(g_Ctrl.nid.szTip[0]),
                       L"Pipa Control: %d%% | %luHz | %ls", pct, (unsigned long)hz, CpuProfileName(cpuProf));
        } else {
            swprintf_s(g_Ctrl.nid.szTip, sizeof(g_Ctrl.nid.szTip) / sizeof(g_Ctrl.nid.szTip[0]),
                       L"Pipa Control: %luHz | %ls", (unsigned long)hz, CpuProfileName(cpuProf));
        }
        g_Ctrl.nid.uFlags = NIF_TIP;
        Shell_NotifyIconW(NIM_MODIFY, &g_Ctrl.nid);
    }

    if (!g_Ctrl.hPopupWnd) {
        return;
    }

    g_Ctrl.updatingUi = TRUE;

    if (haveBklt) {
        SendMessageW(g_Ctrl.hSliderBrt, TBM_SETPOS, TRUE, (LPARAM)(pct > 0 ? pct : 1));
        swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"Brightness: %d%% (%lu/2047)",
                   pct, (unsigned long)bInfo.Brightness);
        SetWindowTextW(g_Ctrl.hLblBrt, buf);
        if (BkltGetConfig(&bCfg)) {
            SendMessageW(g_Ctrl.hChkGamma, BM_SETCHECK, bCfg.GammaCurve ? BST_CHECKED : BST_UNCHECKED, 0);
        }
    } else {
        SetWindowTextW(g_Ctrl.hLblBrt, L"Brightness: driver offline");
    }
    SendMessageW(g_Ctrl.hChkWinSync, BM_SETCHECK, g_Ctrl.syncWinBrightness ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_Ctrl.hChkAls, BM_SETCHECK, g_Ctrl.autoBrightnessAls ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_Ctrl.hChkAutoAc, BM_SETCHECK, g_Ctrl.autoAcBattery ? BST_CHECKED : BST_UNCHECKED, 0);

    swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"Display Refresh Rate: %lu Hz", (unsigned long)hz);
    SetWindowTextW(g_Ctrl.hLblHz, buf);

    if (ampCnt > 0) {
        double db = -(double)ampAtten * 0.125;
        swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"Speakers (%d/4): %ls (%.1f dB)",
                   ampCnt, ampLocked ? L"Locked Off" : (ampMuted ? L"Muted" : L"Active"), db);
        SetWindowTextW(g_Ctrl.hLblAmp, buf);
        SetWindowTextW(g_Ctrl.hBtnAmpMute, ampMuted ? L"Unmute Speakers" : L"Mute Speakers");
    } else {
        SetWindowTextW(g_Ctrl.hLblAmp, L"Speakers: pipaamp offline");
        SetWindowTextW(g_Ctrl.hBtnAmpMute, L"Toggle Mute");
    }

    if (soc <= 100u) {
        swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"Battery: %lu%% (%ls)%ls",
                   (unsigned long)soc, acOnline ? L"AC" : L"Battery",
                   limitActive ? L" [Held]" : L"");
    } else {
        swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"Battery: %ls",
                   acOnline ? L"AC Power" : L"On Battery");
    }
    SetWindowTextW(g_Ctrl.hLblBatt, buf);
    SendMessageW(g_Ctrl.hChkLimit80, BM_SETCHECK, (limitPct > 0u && limitPct <= 85u) ? BST_CHECKED : BST_UNCHECKED, 0);

    swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"CPU EPSS Profile: %ls", CpuProfileName(cpuProf));
    SetWindowTextW(g_Ctrl.hLblCpu, buf);

    g_Ctrl.updatingUi = FALSE;
}

static void ShowPopupNearCursor(void)
{
    POINT pt;
    RECT wa;
    int w = 332;
    int h = 408;
    int x, y;

    SyncUi();
    GetCursorPos(&pt);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);

    x = pt.x - w / 2;
    y = pt.y - h - 12;
    if (x < wa.left + 8) { x = wa.left + 8; }
    if (x + w > wa.right - 8) { x = wa.right - w - 8; }
    if (y < wa.top + 8) { y = wa.top + 8; }
    if (y + h > wa.bottom - 8) { y = wa.bottom - h - 8; }

    SetWindowPos(g_Ctrl.hPopupWnd, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(g_Ctrl.hPopupWnd);
    SetFocus(g_Ctrl.hSliderBrt);
}

static void ShowContextMenu(HWND hwnd)
{
    HMENU hMenu;
    HMENU hHzMenu;
    HMENU hEqMenu;
    HMENU hCpuMenu;
    PIPAAMP_PROFILE_STATE ampProf;
    DWORD hz = DisplayGetRefreshHz();
    DWORD cpuProf = CpuGetProfile();
    ULONG soc = 0xFFFFFFFFu, limitPct = 0u;
    BOOL ac = FALSE, limitActive = FALSE;
    POINT pt;

    BattQueryStatus(&soc, &ac, &limitPct, &limitActive);

    hMenu = CreatePopupMenu();
    if (!hMenu) { return; }

    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_PANEL, L"Open Pipa Control Panel");
    AppendMenuW(hMenu, MF_STRING, IDM_OPEN_TELEM, L"Hardware Telemetry...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);

    hHzMenu = CreatePopupMenu();
    if (hHzMenu) {
        AppendMenuW(hHzMenu, MF_STRING | (hz == 60u ? MF_CHECKED : 0),  IDM_HZ_60,  L"60 Hz");
        AppendMenuW(hHzMenu, MF_STRING | (hz == 120u ? MF_CHECKED : 0), IDM_HZ_120, L"120 Hz");
        AppendMenuW(hHzMenu, MF_STRING | (hz == 144u ? MF_CHECKED : 0), IDM_HZ_144, L"144 Hz");
        AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hHzMenu, L"Refresh Rate");
    }

    hEqMenu = CreatePopupMenu();
    if (hEqMenu) {
        if (AmpGetProfileState(&ampProf)) {
            ULONG i;
            ULONG cnt = (ampProf.ProfileCount > PIPAAMP_MAX_PROFILES) ? PIPAAMP_MAX_PROFILES : ampProf.ProfileCount;
            for (i = 0; i < cnt; i++) {
                WCHAR label[32];
                label[0] = L'\0';
                MultiByteToWideChar(CP_ACP, 0, ampProf.ProfileNames[i], -1, label, 32);
                if (label[0] == L'\0') {
                    swprintf_s(label, 32, L"Profile %lu", (unsigned long)i);
                }
                AppendMenuW(hEqMenu, MF_STRING | (ampProf.ActiveProfile == i ? MF_CHECKED : 0),
                            (UINT_PTR)(IDM_EQ_BASE + i), label);
            }
        } else {
            AppendMenuW(hEqMenu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"(pipaamp offline)");
        }
        AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hEqMenu, L"Speaker EQ Profile");
    }

    hCpuMenu = CreatePopupMenu();
    if (hCpuMenu) {
        AppendMenuW(hCpuMenu, MF_STRING | (cpuProf == CPU_PROFILE_ECO ? MF_CHECKED : 0),      IDM_CPU_ECO,   L"Eco (Power Saver)");
        AppendMenuW(hCpuMenu, MF_STRING | (cpuProf == CPU_PROFILE_BALANCED ? MF_CHECKED : 0), IDM_CPU_BAL,   L"Balanced");
        AppendMenuW(hCpuMenu, MF_STRING | (cpuProf == CPU_PROFILE_TURBO ? MF_CHECKED : 0),    IDM_CPU_TURBO, L"Turbo (3.19 GHz Prime)");
        AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hCpuMenu, L"CPU EPSS Profile");
    }

    AppendMenuW(hMenu, MF_STRING | (g_Ctrl.ampMuted ? MF_CHECKED : 0),
                IDM_AMP_TOGGLE_MUTE, L"Mute Quad Speakers");
    AppendMenuW(hMenu, MF_STRING | ((limitPct > 0u && limitPct <= 85u) ? MF_CHECKED : 0),
                IDM_BATT_LIMIT80, L"80% Battery Charge Limit");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING | (g_Ctrl.autoAcBattery ? MF_CHECKED : 0),
                IDM_AUTO_AC_BATT, L"Auto AC/Battery Profile");
    AppendMenuW(hMenu, MF_STRING | (g_Ctrl.autoBrightnessAls ? MF_CHECKED : 0),
                IDM_AUTO_ALS, L"Auto-Brightness (ALS)");
    AppendMenuW(hMenu, MF_STRING | (g_Ctrl.syncWinBrightness ? MF_CHECKED : 0),
                IDM_WIN_BRT_SYNC, L"Sync Windows Brightness Slider");
    AppendMenuW(hMenu, MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : 0),
                IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, IDM_EXIT, L"Exit");

    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(hMenu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

static void AddTrayIcon(HWND hwnd)
{
    ZeroMemory(&g_Ctrl.nid, sizeof(g_Ctrl.nid));
    g_Ctrl.nid.cbSize = sizeof(g_Ctrl.nid);
    g_Ctrl.nid.hWnd = hwnd;
    g_Ctrl.nid.uID = TRAY_ICON_ID;
    g_Ctrl.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_Ctrl.nid.uCallbackMessage = WM_TRAYICON;
    g_Ctrl.nid.hIcon = g_Ctrl.hIcon;
    wcscpy_s(g_Ctrl.nid.szTip, sizeof(g_Ctrl.nid.szTip) / sizeof(g_Ctrl.nid.szTip[0]), L"Pipa Control");
    g_Ctrl.iconAdded = Shell_NotifyIconW(NIM_ADD, &g_Ctrl.nid);
    SyncUi();
}

static void SetAutoAlsEnabled(BOOL enable)
{
    g_Ctrl.autoBrightnessAls = enable;
    SavePrefDword(L"AutoBrightnessAls", enable ? 1u : 0u);
    if (g_Ctrl.hTrayWnd) {
        if (enable) {
            SetTimer(g_Ctrl.hTrayWnd, TIMER_ALS, ALS_POLL_MS, NULL);
            AlsTick();
        } else {
            KillTimer(g_Ctrl.hTrayWnd, TIMER_ALS);
        }
    }
}

static void SetAutoAcBatteryEnabled(BOOL enable)
{
    g_Ctrl.autoAcBattery = enable;
    SavePrefDword(L"AutoAcBattery", enable ? 1u : 0u);
    if (enable) {
        ApplyAutoAcBatteryPolicy(TRUE);
    }
}

/* ---- Window Procedures ---- */

static LRESULT CALLBACK PopupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE) {
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        break;

    case WM_HSCROLL:
        if ((HWND)lParam == g_Ctrl.hSliderBrt && !g_Ctrl.updatingUi) {
            int code = LOWORD(wParam);
            int pct = (int)SendMessageW(g_Ctrl.hSliderBrt, TBM_GETPOS, 0, 0);
            ULONGLONG now = GetTickCount64();
            BOOL finalCommit = (code != TB_THUMBTRACK);

            if (finalCommit || (now - g_Ctrl.lastSendTick >= SLIDER_THROTTLE_MS)) {
                ULONG raw = PctToRaw(pct);
                WCHAR buf[64];
                g_Ctrl.lastSendTick = now;
                BkltSetRaw(raw, finalCommit);
                swprintf_s(buf, sizeof(buf) / sizeof(buf[0]), L"Brightness: %d%% (%lu/2047)",
                           pct, (unsigned long)raw);
                SetWindowTextW(g_Ctrl.hLblBrt, buf);
            }
        }
        return 0;

    case WM_COMMAND:
        if (g_Ctrl.updatingUi) {
            return 0;
        }
        switch (LOWORD(wParam)) {
        case IDC_CHK_GAMMA:
            BkltSetGamma(SendMessageW(g_Ctrl.hChkGamma, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SyncUi();
            return 0;
        case IDC_CHK_WINSYNC:
            g_Ctrl.syncWinBrightness = (SendMessageW(g_Ctrl.hChkWinSync, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SavePrefDword(L"SyncWinBrightness", g_Ctrl.syncWinBrightness ? 1u : 0u);
            return 0;
        case IDC_CHK_ALS:
            SetAutoAlsEnabled(SendMessageW(g_Ctrl.hChkAls, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SyncUi();
            return 0;
        case IDC_CHK_AUTO_AC:
            SetAutoAcBatteryEnabled(SendMessageW(g_Ctrl.hChkAutoAc, BM_GETCHECK, 0, 0) == BST_CHECKED);
            SyncUi();
            return 0;
        case IDC_BTN_HZ_60:    DisplaySetRefreshHz(60u);  SyncUi(); return 0;
        case IDC_BTN_HZ_120:   DisplaySetRefreshHz(120u); SyncUi(); return 0;
        case IDC_BTN_HZ_144:   DisplaySetRefreshHz(144u); SyncUi(); return 0;
        case IDC_BTN_AMP_MUTE: AmpSetMuteAll(!g_Ctrl.ampMuted); SyncUi(); return 0;
        case IDC_CHK_LIMIT80: {
            BOOL en = (SendMessageW(g_Ctrl.hChkLimit80, BM_GETCHECK, 0, 0) == BST_CHECKED);
            BattSetChargeLimit(en ? 80u : 0u, TRUE);
            SyncUi();
            return 0;
        }
        case IDC_BTN_CPU_ECO:   CpuSetProfile(CPU_PROFILE_ECO, TRUE);      SyncUi(); return 0;
        case IDC_BTN_CPU_BAL:   CpuSetProfile(CPU_PROFILE_BALANCED, TRUE); SyncUi(); return 0;
        case IDC_BTN_CPU_TURBO: CpuSetProfile(CPU_PROFILE_TURBO, TRUE);    SyncUi(); return 0;
        case IDC_BTN_TELEM:
            ShowWindow(hwnd, SW_HIDE);
            ShowTelemetryWindow();
            return 0;
        default: break;
        }
        break;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == g_Ctrl.msgTaskbarCreated && g_Ctrl.msgTaskbarCreated != 0u) {
        AddTrayIcon(hwnd);
        return 0;
    }

    switch (msg) {
    case WM_TIMER:
        if (wParam == TIMER_ALS) {
            AlsTick();
            return 0;
        }
        break;

    case WM_TRAYICON:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            if (IsWindowVisible(g_Ctrl.hPopupWnd)) {
                ShowWindow(g_Ctrl.hPopupWnd, SW_HIDE);
            } else {
                ShowPopupNearCursor();
            }
        } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowWindow(g_Ctrl.hPopupWnd, SW_HIDE);
            ShowContextMenu(hwnd);
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMPOWERSTATUSCHANGE) {
            ApplyAutoAcBatteryPolicy(FALSE);
            SyncUi();
            return TRUE;
        }
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            const POWERBROADCAST_SETTING *ps = (const POWERBROADCAST_SETTING *)lParam;
            if (ps->DataLength >= sizeof(DWORD) &&
                memcmp(&ps->PowerSetting, &PIPA_GUID_VIDEO_BRIGHTNESS, sizeof(GUID)) == 0) {
                DWORD pct = *(const DWORD *)ps->Data;
                if (!g_Ctrl.initialWinBrtSeen) {
                    g_Ctrl.initialWinBrtSeen = TRUE;
                } else if (g_Ctrl.syncWinBrightness) {
                    int clamped = (pct > 100u) ? 100 : (int)pct;
                    ULONG raw = (clamped == 0) ? 20u : PctToRaw(clamped);
                    BkltSetRaw(raw, TRUE);
                    SyncUi();
                }
            }
            return TRUE;
        }
        break;

    case WM_HOTKEY: {
        KTZ8866_BRIGHTNESS_INFO info;
        if (!BkltGetInfo(&info)) {
            return 0;
        }
        if (wParam == HK_BRIGHT_UP || wParam == HK_BRIGHT_DOWN) {
            int cur = (info.Brightness > 0u) ? RawToPct(info.Brightness) : RawToPct(info.ActiveBrightness);
            int next = cur + ((wParam == HK_BRIGHT_UP) ? DEFAULT_STEP_PCT : -DEFAULT_STEP_PCT);
            if (next < 1) { next = 1; }
            if (next > 100) { next = 100; }
            BkltSetRaw(PctToRaw(next), TRUE);
            SyncUi();
        } else if (wParam == HK_BRIGHT_BLANK) {
            if (info.Brightness > 0u) {
                BkltSetRaw(0u, FALSE);
            } else {
                ULONG r = (info.ActiveBrightness > 0u) ? info.ActiveBrightness : KTZ8866_DEFAULT_BRIGHTNESS;
                BkltSetRaw(r, FALSE);
            }
            SyncUi();
        }
        return 0;
    }

    case WM_COMMAND: {
        UINT id = LOWORD(wParam);
        if (id >= IDM_EQ_BASE && id < IDM_EQ_BASE + PIPAAMP_MAX_PROFILES) {
            AmpSetProfileAll((ULONG)(id - IDM_EQ_BASE));
            SyncUi();
            return 0;
        }
        switch (id) {
        case IDM_OPEN_PANEL:      ShowPopupNearCursor(); break;
        case IDM_OPEN_TELEM:      ShowTelemetryWindow(); break;
        case IDM_HZ_60:           DisplaySetRefreshHz(60u);  SyncUi(); break;
        case IDM_HZ_120:          DisplaySetRefreshHz(120u); SyncUi(); break;
        case IDM_HZ_144:          DisplaySetRefreshHz(144u); SyncUi(); break;
        case IDM_AMP_TOGGLE_MUTE: AmpSetMuteAll(!g_Ctrl.ampMuted); SyncUi(); break;
        case IDM_BATT_LIMIT80: {
            ULONG soc = 0, limit = 0;
            BOOL ac = FALSE, active = FALSE;
            BattQueryStatus(&soc, &ac, &limit, &active);
            BattSetChargeLimit((limit > 0u && limit <= 85u) ? 0u : 80u, TRUE);
            SyncUi();
            break;
        }
        case IDM_CPU_ECO:         CpuSetProfile(CPU_PROFILE_ECO, TRUE);      SyncUi(); break;
        case IDM_CPU_BAL:         CpuSetProfile(CPU_PROFILE_BALANCED, TRUE); SyncUi(); break;
        case IDM_CPU_TURBO:       CpuSetProfile(CPU_PROFILE_TURBO, TRUE);    SyncUi(); break;
        case IDM_AUTO_AC_BATT:    SetAutoAcBatteryEnabled(!g_Ctrl.autoAcBattery); SyncUi(); break;
        case IDM_AUTO_ALS:        SetAutoAlsEnabled(!g_Ctrl.autoBrightnessAls); SyncUi(); break;
        case IDM_WIN_BRT_SYNC:
            g_Ctrl.syncWinBrightness = !g_Ctrl.syncWinBrightness;
            SavePrefDword(L"SyncWinBrightness", g_Ctrl.syncWinBrightness ? 1u : 0u);
            SyncUi();
            break;
        case IDM_AUTOSTART:       SetAutostartEnabled(!IsAutostartEnabled()); break;
        case IDM_EXIT:            DestroyWindow(hwnd); break;
        default: break;
        }
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, TIMER_ALS);
        if (g_Ctrl.hPwrBrtNotify) {
            UnregisterPowerSettingNotification(g_Ctrl.hPwrBrtNotify);
            g_Ctrl.hPwrBrtNotify = NULL;
        }
        UnregisterHotKey(hwnd, HK_BRIGHT_UP);
        UnregisterHotKey(hwnd, HK_BRIGHT_DOWN);
        UnregisterHotKey(hwnd, HK_BRIGHT_BLANK);
        if (g_Ctrl.iconAdded) {
            Shell_NotifyIconW(NIM_DELETE, &g_Ctrl.nid);
            g_Ctrl.iconAdded = FALSE;
        }
        if (g_Ctrl.hTelemWnd) {
            DestroyWindow(g_Ctrl.hTelemWnd);
            g_Ctrl.hTelemWnd = NULL;
        }
        if (g_Ctrl.hPopupWnd) {
            DestroyWindow(g_Ctrl.hPopupWnd);
            g_Ctrl.hPopupWnd = NULL;
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static HWND MakeCtrl(LPCWSTR cls, LPCWSTR txt, DWORD style, int x, int y, int w, int h, int id, HFONT font)
{
    HWND hw = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
                              x, y, w, h, g_Ctrl.hPopupWnd, (HMENU)(UINT_PTR)id, g_Ctrl.hInst, NULL);
    if (hw && font) {
        SendMessageW(hw, WM_SETFONT, (WPARAM)font, TRUE);
    }
    return hw;
}

static BOOL CreatePopupWindow(void)
{
    WNDCLASSEXW wc;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PopupWndProc;
    wc.hInstance = g_Ctrl.hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = POPUP_WND_CLASS;
    if (!RegisterClassExW(&wc)) {
        return FALSE;
    }

    g_Ctrl.hPopupWnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST, POPUP_WND_CLASS, L"Pipa Control",
        WS_POPUP | WS_BORDER, 0, 0, 332, 408, g_Ctrl.hTrayWnd, NULL, g_Ctrl.hInst, NULL);
    if (!g_Ctrl.hPopupWnd) {
        return FALSE;
    }

    /* Section 1: Backlight & ALS */
    g_Ctrl.hLblBrt = MakeCtrl(L"STATIC", L"Brightness: --%", SS_LEFT, 14, 10, 304, 20, IDC_LBL_BRT, g_Ctrl.hFontBold);
    g_Ctrl.hSliderBrt = MakeCtrl(TRACKBAR_CLASSW, L"", WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, 10, 32, 312, 28, IDC_SLIDER_BRT, NULL);
    SendMessageW(g_Ctrl.hSliderBrt, TBM_SETRANGE, TRUE, MAKELONG(1, 100));
    SendMessageW(g_Ctrl.hSliderBrt, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(g_Ctrl.hSliderBrt, TBM_SETLINESIZE, 0, 5);
    g_Ctrl.hChkGamma = MakeCtrl(L"BUTTON", L"KTZ8866 Gamma", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 62, 130, 20, IDC_CHK_GAMMA, g_Ctrl.hFont);
    g_Ctrl.hChkWinSync = MakeCtrl(L"BUTTON", L"Sync Win Slider", BS_AUTOCHECKBOX | WS_TABSTOP, 156, 62, 160, 20, IDC_CHK_WINSYNC, g_Ctrl.hFont);
    g_Ctrl.hChkAls = MakeCtrl(L"BUTTON", L"Auto-Brightness (ALS)", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 84, 150, 20, IDC_CHK_ALS, g_Ctrl.hFont);
    g_Ctrl.hChkAutoAc = MakeCtrl(L"BUTTON", L"Auto AC/Batt", BS_AUTOCHECKBOX | WS_TABSTOP, 174, 84, 142, 20, IDC_CHK_AUTO_AC, g_Ctrl.hFont);

    /* Section 2: Display Refresh Rate */
    g_Ctrl.hLblHz = MakeCtrl(L"STATIC", L"Display Refresh Rate: -- Hz", SS_LEFT, 14, 114, 304, 20, IDC_LBL_HZ, g_Ctrl.hFontBold);
    MakeCtrl(L"BUTTON", L"60 Hz",  BS_PUSHBUTTON | WS_TABSTOP, 14,  136, 94, 26, IDC_BTN_HZ_60,  g_Ctrl.hFont);
    MakeCtrl(L"BUTTON", L"120 Hz", BS_PUSHBUTTON | WS_TABSTOP, 118, 136, 94, 26, IDC_BTN_HZ_120, g_Ctrl.hFont);
    MakeCtrl(L"BUTTON", L"144 Hz", BS_PUSHBUTTON | WS_TABSTOP, 222, 136, 94, 26, IDC_BTN_HZ_144, g_Ctrl.hFont);

    /* Section 3: Quad Speakers */
    g_Ctrl.hLblAmp = MakeCtrl(L"STATIC", L"Speakers: --", SS_LEFT, 14, 174, 304, 20, IDC_LBL_AMP, g_Ctrl.hFontBold);
    g_Ctrl.hBtnAmpMute = MakeCtrl(L"BUTTON", L"Mute Speakers", BS_PUSHBUTTON | WS_TABSTOP, 14, 196, 302, 26, IDC_BTN_AMP_MUTE, g_Ctrl.hFont);

    /* Section 4: Battery & 80% Charge Limit */
    g_Ctrl.hLblBatt = MakeCtrl(L"STATIC", L"Battery: --", SS_LEFT, 14, 234, 304, 20, IDC_LBL_BATT, g_Ctrl.hFontBold);
    g_Ctrl.hChkLimit80 = MakeCtrl(L"BUTTON", L"80% Battery Charge Limit (preserve health)", BS_AUTOCHECKBOX | WS_TABSTOP, 14, 256, 304, 22, IDC_CHK_LIMIT80, g_Ctrl.hFont);

    /* Section 5: CPU EPSS Power Profile */
    g_Ctrl.hLblCpu = MakeCtrl(L"STATIC", L"CPU EPSS Profile: Balanced", SS_LEFT, 14, 288, 304, 20, IDC_LBL_CPU, g_Ctrl.hFontBold);
    MakeCtrl(L"BUTTON", L"Eco",      BS_PUSHBUTTON | WS_TABSTOP, 14,  312, 94, 28, IDC_BTN_CPU_ECO,   g_Ctrl.hFont);
    MakeCtrl(L"BUTTON", L"Balanced", BS_PUSHBUTTON | WS_TABSTOP, 118, 312, 94, 28, IDC_BTN_CPU_BAL,   g_Ctrl.hFont);
    MakeCtrl(L"BUTTON", L"Turbo",    BS_PUSHBUTTON | WS_TABSTOP, 222, 312, 94, 28, IDC_BTN_CPU_TURBO, g_Ctrl.hFont);

    /* Section 6: Hardware Telemetry */
    MakeCtrl(L"BUTTON", L"Hardware Telemetry...", BS_PUSHBUTTON | WS_TABSTOP, 14, 356, 302, 28, IDC_BTN_TELEM, g_Ctrl.hFont);

    return TRUE;
}

static int RunTrayMode(void)
{
    HANDLE hMutex;
    WNDCLASSEXW wc;
    INITCOMMONCONTROLSEX icc;
    DWORD prefVal = 0;
    MSG msg;

    hMutex = CreateMutexW(NULL, FALSE, APP_MUTEX_NAME);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }

    ZeroMemory(&icc, sizeof(icc));
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    g_Ctrl.msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_Ctrl.hIcon = CreateControlTrayIcon();
    g_Ctrl.hFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_Ctrl.hFontBold = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_Ctrl.hFontMono = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    g_Ctrl.syncWinBrightness = LoadPrefDword(L"SyncWinBrightness", &prefVal) ? (prefVal != 0u) : TRUE;
    g_Ctrl.autoAcBattery = LoadPrefDword(L"AutoAcBattery", &prefVal) ? (prefVal != 0u) : FALSE;
    g_Ctrl.autoBrightnessAls = LoadPrefDword(L"AutoBrightnessAls", &prefVal) ? (prefVal != 0u) : FALSE;
    g_Ctrl.initialWinBrtSeen = FALSE;
    g_Ctrl.lastAcState = -1;
    g_Ctrl.lastLux = -1.0f;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = g_Ctrl.hInst;
    wc.lpszClassName = TRAY_WND_CLASS;
    if (!RegisterClassExW(&wc)) {
        if (hMutex) { CloseHandle(hMutex); }
        return 1;
    }

    g_Ctrl.hTrayWnd = CreateWindowExW(0, TRAY_WND_CLASS, L"PipaControlTray", 0, 0, 0, 0, 0,
                                      NULL, NULL, g_Ctrl.hInst, NULL);
    if (!g_Ctrl.hTrayWnd || !CreatePopupWindow()) {
        if (hMutex) { CloseHandle(hMutex); }
        return 1;
    }

    AddTrayIcon(g_Ctrl.hTrayWnd);
    g_Ctrl.hPwrBrtNotify = RegisterPowerSettingNotification(
        g_Ctrl.hTrayWnd, &PIPA_GUID_VIDEO_BRIGHTNESS, DEVICE_NOTIFY_WINDOW_HANDLE);

    if (g_Ctrl.autoAcBattery) {
        ApplyAutoAcBatteryPolicy(TRUE);
    }
    if (g_Ctrl.autoBrightnessAls) {
        SetTimer(g_Ctrl.hTrayWnd, TIMER_ALS, ALS_POLL_MS, NULL);
    }

    if (!RegisterHotKey(g_Ctrl.hTrayWnd, HK_BRIGHT_UP, MOD_WIN | MOD_ALT | MOD_NOREPEAT, VK_UP)) {
        RegisterHotKey(g_Ctrl.hTrayWnd, HK_BRIGHT_UP, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_UP);
    }
    if (!RegisterHotKey(g_Ctrl.hTrayWnd, HK_BRIGHT_DOWN, MOD_WIN | MOD_ALT | MOD_NOREPEAT, VK_DOWN)) {
        RegisterHotKey(g_Ctrl.hTrayWnd, HK_BRIGHT_DOWN, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_DOWN);
    }
    RegisterHotKey(g_Ctrl.hTrayWnd, HK_BRIGHT_BLANK, MOD_WIN | MOD_ALT | MOD_NOREPEAT, '0');

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_Ctrl.comInitialized) {
        CoUninitialize();
        g_Ctrl.comInitialized = FALSE;
    }
    if (g_Ctrl.hFont) { DeleteObject(g_Ctrl.hFont); }
    if (g_Ctrl.hFontBold) { DeleteObject(g_Ctrl.hFontBold); }
    if (g_Ctrl.hFontMono) { DeleteObject(g_Ctrl.hFontMono); }
    if (g_Ctrl.hIcon) { DestroyIcon(g_Ctrl.hIcon); }
    if (hMutex) { CloseHandle(hMutex); }
    return 0;
}

/* ---- CLI Mode ---- */

static void AttachParentConsoleIfAvailable(void)
{
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        FILE *fp = NULL;
        freopen_s(&fp, "CONOUT$", "w", stdout);
        freopen_s(&fp, "CONOUT$", "w", stderr);
    }
}

static void PrintUsage(void)
{
    wprintf(
        L"pipa-control - Xiaomi Pad 6 (pipa) Unified Hardware Control Center\n"
        L"\n"
        L"Usage:\n"
        L"  pipa-control                            Launch system tray control center\n"
        L"  pipa-control --status                   Print live hardware telemetry summary\n"
        L"  pipa-control --brightness <0-100>       Set KTZ8866 brightness %%\n"
        L"  pipa-control --hz <60|120|144>          Switch display refresh rate\n"
        L"  pipa-control --mute <0|1>               Mute (1) or unmute (0) quad speakers\n"
        L"  pipa-control --eq <index>               Select AW88261 speaker EQ profile (0..N-1)\n"
        L"  pipa-control --charge-limit <0|50..100> Set battery charge limit (0=off, 80=80%%)\n"
        L"  pipa-control --profile <eco|balanced|turbo> Set qcpep8250 CPU EPSS profile\n");
}

static int RunCliMode(int argc, LPWSTR *argv)
{
    if (_wcsicmp(argv[1], L"--tray") == 0) {
        return RunTrayMode();
    }

    AttachParentConsoleIfAvailable();

    if (_wcsicmp(argv[1], L"--help") == 0 || _wcsicmp(argv[1], L"-h") == 0) {
        PrintUsage();
        return 0;
    }

    if (_wcsicmp(argv[1], L"--status") == 0 || _wcsicmp(argv[1], L"--telemetry") == 0) {
        WCHAR report[4096];
        BuildTelemetryReport(report, sizeof(report) / sizeof(report[0]));
        wprintf(L"%ls", report);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--brightness") == 0 && argc >= 3) {
        int pct = _wtoi(argv[2]);
        if (pct < 0) { pct = 0; }
        if (pct > 100) { pct = 100; }
        if (!BkltSetRaw(PctToRaw(pct), TRUE)) {
            fwprintf(stderr, L"Error: failed to set brightness\n");
            return 1;
        }
        wprintf(L"Brightness set to %d%%\n", pct);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--hz") == 0 && argc >= 3) {
        DWORD hz = (DWORD)_wtoi(argv[2]);
        if (!DisplaySetRefreshHz(hz)) {
            fwprintf(stderr, L"Error: display mode %lu Hz not supported or rejected\n", (unsigned long)hz);
            return 1;
        }
        wprintf(L"Display refresh rate set to %lu Hz\n", (unsigned long)hz);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--mute") == 0 && argc >= 3) {
        BOOL m = (_wtoi(argv[2]) != 0);
        if (!AmpSetMuteAll(m)) {
            fwprintf(stderr, L"Error: failed to update pipaamp mute state\n");
            return 1;
        }
        wprintf(L"Speakers %ls\n", m ? L"muted" : L"unmuted");
        return 0;
    }

    if (_wcsicmp(argv[1], L"--eq") == 0 && argc >= 3) {
        ULONG idx = (ULONG)_wtoi(argv[2]);
        if (!AmpSetProfileAll(idx)) {
            fwprintf(stderr, L"Error: failed to set speaker EQ profile %lu\n", (unsigned long)idx);
            return 1;
        }
        wprintf(L"Speaker EQ profile set to %lu\n", (unsigned long)idx);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--charge-limit") == 0 && argc >= 3) {
        ULONG lim = (ULONG)_wtoi(argv[2]);
        if (lim != 0u && (lim < 50u || lim > 100u)) {
            fwprintf(stderr, L"Error: charge limit must be 0 (disabled) or 50..100\n");
            return 2;
        }
        if (!BattSetChargeLimit(lim, FALSE)) {
            fwprintf(stderr, L"Error: failed to set charge limit (try running as Administrator)\n");
            return 1;
        }
        wprintf(L"Battery charge limit set to %lu%%\n", (unsigned long)lim);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--profile") == 0 && argc >= 3) {
        DWORD prof = CPU_PROFILE_BALANCED;
        if (_wcsicmp(argv[2], L"eco") == 0 || _wcsicmp(argv[2], L"0") == 0) {
            prof = CPU_PROFILE_ECO;
        } else if (_wcsicmp(argv[2], L"balanced") == 0 || _wcsicmp(argv[2], L"1") == 0) {
            prof = CPU_PROFILE_BALANCED;
        } else if (_wcsicmp(argv[2], L"turbo") == 0 || _wcsicmp(argv[2], L"2") == 0) {
            prof = CPU_PROFILE_TURBO;
        } else {
            fwprintf(stderr, L"Error: profile must be eco, balanced, or turbo\n");
            return 2;
        }
        if (!CpuSetProfile(prof, FALSE)) {
            fwprintf(stderr, L"Error: failed to write CpuPerfProfile (run as Administrator)\n");
            return 1;
        }
        wprintf(L"CPU EPSS profile set to %ls (%lu)\n", CpuProfileName(prof), (unsigned long)prof);
        return 0;
    }

    fwprintf(stderr, L"Unknown option: %ls\n\n", argv[1]);
    PrintUsage();
    return 2;
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE hPrev, LPWSTR lpCmdLine, int nCmdShow)
{
    int argc = 0;
    LPWSTR *argv;
    int rc;

    UNREFERENCED_PARAMETER(hPrev);
    UNREFERENCED_PARAMETER(lpCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    ZeroMemory(&g_Ctrl, sizeof(g_Ctrl));
    g_Ctrl.hInst = hInst;
    g_Ctrl.lastAcState = -1;
    g_Ctrl.lastLux = -1.0f;

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc <= 1) {
        if (argv) { LocalFree(argv); }
        return RunTrayMode();
    }

    rc = RunCliMode(argc, argv);
    LocalFree(argv);
    return rc;
}
