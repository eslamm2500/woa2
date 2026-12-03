/*
 * pipa-brightness.c - Zero-dependency Win32 system tray & CLI brightness controller
 * for Xiaomi Pad 6 (pipa) KTZ8866 I2C backlight driver (\\.\PipaBacklight).
 *
 * Features:
 * - Dual-mode: silent system tray app when launched with no arguments (or --tray),
 *   or CLI utility (--get, --set <0-100>, --raw <0-2047>, --step <+/-N>, --gamma <0|1>,
 *   --ramp <ms>, --reload, --restore) attaching cleanly to the parent console.
 * - Touch-friendly frameless popup slider (1..100%) with quick preset buttons and
 *   perceptual gamma toggle; rate-limited (~25 ms) live I2C updates + final commit.
 * - Global hotkeys: Win+Alt+Up (+5%), Win+Alt+Down (-5%), Win+Alt+0 (blank toggle),
 *   with Ctrl+Alt fallback if Win+Alt is already taken.
 * - Right-click tray menu: presets, Blank (0%), Gamma toggle, Ramp speed submenu,
 *   Start with Windows toggle (HKCU\...\Run), Exit.
 * - Persists brightness via ktz8866.sys device registry key and mirrors preferences
 *   under HKCU\Software\woa-pipa\PipaBrightness for --restore across driver updates.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <commctrl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "../../drivers/ktz8866/ktz8866_ioctl.h"

#define APP_MUTEX_NAME          L"Local\\PipaBrightnessTrayMutex"
#define TRAY_WND_CLASS          L"PipaBrightnessTrayWnd"
#define POPUP_WND_CLASS         L"PipaBrightnessPopupWnd"
#define REG_PREFS_SUBKEY        L"Software\\woa-pipa\\PipaBrightness"
#define REG_RUN_SUBKEY          L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define REG_RUN_VALUE           L"PipaBrightness"

#define WM_TRAYICON             (WM_APP + 1)
#define TRAY_ICON_ID            1u

#define HK_BRIGHT_UP            1
#define HK_BRIGHT_DOWN          2
#define HK_BRIGHT_BLANK         3

#define IDC_SLIDER              101
#define IDC_LABEL               102
#define IDC_CHK_GAMMA           103
#define IDC_BTN_10              110
#define IDC_BTN_25              111
#define IDC_BTN_50              112
#define IDC_BTN_75              113
#define IDC_BTN_100             114

#define IDM_HEADER              200
#define IDM_SET_100             201
#define IDM_SET_75              202
#define IDM_SET_50              203
#define IDM_SET_25              204
#define IDM_SET_10              205
#define IDM_SET_0               206
#define IDM_TOGGLE_GAMMA        210
#define IDM_RAMP_0              220
#define IDM_RAMP_128            221
#define IDM_RAMP_512            222
#define IDM_RAMP_1024           223
#define IDM_SYNC_WIN_BRT        225
#define IDM_AUTOSTART           230
#define IDM_EXIT                240

#define SLIDER_THROTTLE_MS      25ULL
#define DEFAULT_STEP_PCT        5

/* GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS {aded5e82-b909-4619-9949-f5d71dac0bcb} */
static const GUID PIPA_GUID_VIDEO_BRIGHTNESS = {
    0xADED5E82u, 0xB909u, 0x4619u, { 0x99u, 0x49u, 0xF5u, 0xD7u, 0x1Du, 0xACu, 0x0Bu, 0xCBu }
};

typedef struct _APP_STATE {
    HINSTANCE hInst;
    HWND hTrayWnd;
    HWND hPopupWnd;
    HWND hSlider;
    HWND hLabel;
    HWND hChkGamma;
    HFONT hFont;
    HFONT hFontBold;
    HICON hIcon;
    HPOWERNOTIFY hPwrBrtNotify;
    NOTIFYICONDATAW nid;
    BOOL iconAdded;
    BOOL updatingUi;
    BOOL syncWinBrightness;
    BOOL initialWinBrtSeen;
    ULONGLONG lastSendTick;
    UINT msgTaskbarCreated;
} APP_STATE;

static APP_STATE g_App;

/* ---- Percentage <-> 11-bit raw (0..2047) conversion ---- */

static ULONG PctToRaw(int pct)
{
    if (pct <= 0) {
        return 0u;
    }
    if (pct >= 100) {
        return KTZ8866_MAX_BRIGHTNESS;
    }
    /* Map 1..100 -> 1..2047 linearly (ktz8866.sys applies perceptual gamma curve). */
    return (ULONG)((pct * (int)KTZ8866_MAX_BRIGHTNESS + 50) / 100);
}

static int RawToPct(ULONG raw)
{
    int pct;

    if (raw == 0u) {
        return 0;
    }
    if (raw >= KTZ8866_MAX_BRIGHTNESS) {
        return 100;
    }
    pct = (int)(((ULONGLONG)raw * 100ULL + (KTZ8866_MAX_BRIGHTNESS / 2u)) / KTZ8866_MAX_BRIGHTNESS);
    if (pct < 1) {
        pct = 1;
    } else if (pct > 100) {
        pct = 100;
    }
    return pct;
}

/* ---- Driver IOCTL helpers ---- */

static HANDLE OpenBacklight(BOOL writeAccess)
{
    DWORD access = writeAccess ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
    return CreateFileW(
        KTZ8866_WIN32_DEVICE_PATH,
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
}

static BOOL DriverGetBrightness(KTZ8866_BRIGHTNESS_INFO *info)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    ZeroMemory(info, sizeof(*info));
    h = OpenBacklight(FALSE);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = DeviceIoControl(
        h,
        IOCTL_KTZ8866_GET_BRIGHTNESS,
        NULL, 0,
        info, sizeof(*info),
        &bytes,
        NULL);
    CloseHandle(h);
    return ok && bytes >= sizeof(*info);
}

static BOOL DriverSetBrightness(ULONG raw)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    if (raw > KTZ8866_MAX_BRIGHTNESS) {
        raw = KTZ8866_MAX_BRIGHTNESS;
    }
    h = OpenBacklight(TRUE);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = DeviceIoControl(
        h,
        IOCTL_KTZ8866_SET_BRIGHTNESS,
        &raw, sizeof(raw),
        NULL, 0,
        &bytes,
        NULL);
    CloseHandle(h);
    return ok;
}

static BOOL DriverReloadRegistry(void)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    h = OpenBacklight(TRUE);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = DeviceIoControl(
        h,
        IOCTL_KTZ8866_RELOAD_REGISTRY,
        NULL, 0,
        NULL, 0,
        &bytes,
        NULL);
    CloseHandle(h);
    return ok;
}

static BOOL DriverGetConfig(KTZ8866_CONFIG *cfg)
{
    HANDLE h;
    DWORD bytes = 0;
    BOOL ok;

    ZeroMemory(cfg, sizeof(*cfg));
    h = OpenBacklight(FALSE);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = DeviceIoControl(
        h,
        IOCTL_KTZ8866_GET_CONFIG,
        NULL, 0,
        cfg, sizeof(*cfg),
        &bytes,
        NULL);
    CloseHandle(h);
    return ok && bytes >= sizeof(*cfg);
}

static BOOL DriverSetConfig(ULONG flags, ULONG gammaCurve, ULONG rampStepMs, KTZ8866_CONFIG *outCfg)
{
    HANDLE h;
    KTZ8866_SET_CONFIG_INPUT in;
    KTZ8866_CONFIG tmp;
    DWORD bytes = 0;
    BOOL ok;

    in.Flags = flags;
    in.GammaCurve = gammaCurve;
    in.RampStepMs = rampStepMs;

    h = OpenBacklight(TRUE);
    if (h == INVALID_HANDLE_VALUE) {
        return FALSE;
    }
    ok = DeviceIoControl(
        h,
        IOCTL_KTZ8866_SET_CONFIG,
        &in, sizeof(in),
        outCfg ? outCfg : &tmp, sizeof(tmp),
        &bytes,
        NULL);
    CloseHandle(h);
    return ok;
}

/* ---- HKCU preferences & Windows startup helpers ---- */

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

static BOOL ApplyAndPersistRaw(ULONG raw, BOOL savePref)
{
    if (!DriverSetBrightness(raw)) {
        return FALSE;
    }
    if (savePref && raw > 0u) {
        SavePrefDword(L"Brightness", raw);
    }
    return TRUE;
}

static BOOL StepBrightnessPct(int deltaPct, int *outPct)
{
    KTZ8866_BRIGHTNESS_INFO info;
    int curPct;
    int newPct;
    ULONG raw;

    if (!DriverGetBrightness(&info)) {
        return FALSE;
    }
    curPct = (info.Brightness > 0u) ? RawToPct(info.Brightness) : RawToPct(info.ActiveBrightness);
    newPct = curPct + deltaPct;
    if (newPct < 1) {
        newPct = 1;
    } else if (newPct > 100) {
        newPct = 100;
    }
    raw = PctToRaw(newPct);
    if (!ApplyAndPersistRaw(raw, TRUE)) {
        return FALSE;
    }
    if (outPct) {
        *outPct = newPct;
    }
    return TRUE;
}

static BOOL RestoreFromPrefs(void)
{
    DWORD val = 0;
    ULONG flags = 0;
    DWORD gamma = 1;
    DWORD ramp = 512;
    BOOL any = FALSE;

    if (LoadPrefDword(L"GammaCurve", &gamma)) {
        flags |= KTZ8866_CFG_FLAG_GAMMA;
    }
    if (LoadPrefDword(L"RampStepMs", &ramp)) {
        flags |= KTZ8866_CFG_FLAG_RAMP_MS;
    }
    if (flags != 0u) {
        if (DriverSetConfig(flags, gamma, ramp, NULL)) {
            any = TRUE;
        }
    }
    if (LoadPrefDword(L"Brightness", &val) && val > 0u && val <= KTZ8866_MAX_BRIGHTNESS) {
        if (DriverSetBrightness(val)) {
            any = TRUE;
        }
    }
    return any;
}

/* ---- Programmatic 16x16 sun tray icon (zero .ico dependency) ---- */

static HICON CreateSunTrayIcon(void)
{
    static const char *kSun[16] = {
        ".......XX.......",
        ".......XX.......",
        "..X....XX....X..",
        "...X........X...",
        ".....XXXXXX.....",
        "....XXXXXXXX....",
        "....XXXXXXXX....",
        "XXX.XXXXXXXX.XXX",
        "XXX.XXXXXXXX.XXX",
        "....XXXXXXXX....",
        "....XXXXXXXX....",
        ".....XXXXXX.....",
        "...X........X...",
        "..X....XX....X..",
        ".......XX.......",
        ".......XX......."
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
    bi.bV5Height = -16; /* top-down */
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
        if (hColor) {
            DeleteObject(hColor);
        }
        return LoadIconW(NULL, IDI_APPLICATION);
    }

    px = (DWORD *)bits;
    for (y = 0; y < 16; y++) {
        for (x = 0; x < 16; x++) {
            px[y * 16 + x] = (kSun[y][x] == 'X') ? 0xFFFFD84Du : 0x00000000u;
        }
    }

    hMask = CreateBitmap(16, 16, 1, 1, NULL);
    ZeroMemory(&ii, sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;
    hIcon = CreateIconIndirect(&ii);

    if (hMask) {
        DeleteObject(hMask);
    }
    DeleteObject(hColor);
    return hIcon ? hIcon : LoadIconW(NULL, IDI_APPLICATION);
}

/* ---- Tray & Popup UI helpers ---- */

static void UpdateTrayTooltip(int pct)
{
    if (!g_App.iconAdded) {
        return;
    }
    if (pct >= 0) {
        swprintf_s(g_App.nid.szTip, sizeof(g_App.nid.szTip) / sizeof(g_App.nid.szTip[0]),
                   L"Pipa Backlight: %d%%", pct);
    } else {
        wcscpy_s(g_App.nid.szTip, sizeof(g_App.nid.szTip) / sizeof(g_App.nid.szTip[0]),
                 L"Pipa Backlight (driver unavailable)");
    }
    g_App.nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_App.nid);
}

static void SyncUiFromDriver(void)
{
    KTZ8866_BRIGHTNESS_INFO info;
    KTZ8866_CONFIG cfg;
    int pct;
    WCHAR text[64];

    if (!DriverGetBrightness(&info)) {
        UpdateTrayTooltip(-1);
        if (g_App.hLabel) {
            SetWindowTextW(g_App.hLabel, L"Backlight: driver offline");
        }
        return;
    }

    pct = (info.Brightness > 0u) ? RawToPct(info.Brightness) : 0;
    UpdateTrayTooltip(pct);

    if (g_App.hPopupWnd && g_App.hSlider && g_App.hLabel) {
        g_App.updatingUi = TRUE;
        SendMessageW(g_App.hSlider, TBM_SETPOS, TRUE, (LPARAM)(pct > 0 ? pct : 1));
        if (pct == 0) {
            swprintf_s(text, sizeof(text) / sizeof(text[0]), L"Brightness: Blank (0%%)");
        } else {
            swprintf_s(text, sizeof(text) / sizeof(text[0]), L"Brightness: %d%% (%lu/2047)",
                       pct, (unsigned long)info.Brightness);
        }
        SetWindowTextW(g_App.hLabel, text);
        if (g_App.hChkGamma && DriverGetConfig(&cfg)) {
            SendMessageW(g_App.hChkGamma, BM_SETCHECK,
                         cfg.GammaCurve ? BST_CHECKED : BST_UNCHECKED, 0);
        }
        g_App.updatingUi = FALSE;
    }
}

static void ShowPopupNearCursor(void)
{
    POINT pt;
    RECT wa;
    int w = 300;
    int h = 136;
    int x, y;

    SyncUiFromDriver();
    GetCursorPos(&pt);
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);

    x = pt.x - w / 2;
    y = pt.y - h - 12;
    if (x < wa.left + 8) {
        x = wa.left + 8;
    }
    if (x + w > wa.right - 8) {
        x = wa.right - w - 8;
    }
    if (y < wa.top + 8) {
        y = wa.top + 8;
    }
    if (y + h > wa.bottom - 8) {
        y = wa.bottom - h - 8;
    }

    SetWindowPos(g_App.hPopupWnd, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(g_App.hPopupWnd);
    SetFocus(g_App.hSlider);
}

static void ShowContextMenu(HWND hwnd)
{
    KTZ8866_BRIGHTNESS_INFO info;
    KTZ8866_CONFIG cfg;
    BOOL haveInfo = DriverGetBrightness(&info);
    BOOL haveCfg = DriverGetConfig(&cfg);
    HMENU hMenu;
    HMENU hRampMenu;
    WCHAR header[64];
    POINT pt;

    hMenu = CreatePopupMenu();
    if (!hMenu) {
        return;
    }

    if (haveInfo) {
        swprintf_s(header, sizeof(header) / sizeof(header[0]), L"Pipa Backlight: %d%% (%lu/2047)",
                   RawToPct(info.Brightness), (unsigned long)info.Brightness);
    } else {
        wcscpy_s(header, sizeof(header) / sizeof(header[0]), L"Pipa Backlight (offline)");
    }
    AppendMenuW(hMenu, MF_STRING | MF_DISABLED | MF_GRAYED, IDM_HEADER, header);
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(hMenu, MF_STRING, IDM_SET_100, L"100%  (Max)");
    AppendMenuW(hMenu, MF_STRING, IDM_SET_75,  L"75%");
    AppendMenuW(hMenu, MF_STRING, IDM_SET_50,  L"50%");
    AppendMenuW(hMenu, MF_STRING, IDM_SET_25,  L"25%");
    AppendMenuW(hMenu, MF_STRING, IDM_SET_10,  L"10%");
    AppendMenuW(hMenu, MF_STRING, IDM_SET_0,   L"0%    (Blank)");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);

    AppendMenuW(hMenu,
                MF_STRING | ((haveCfg && cfg.GammaCurve) ? MF_CHECKED : MF_UNCHECKED),
                IDM_TOGGLE_GAMMA,
                L"Perceptual Gamma Curve");

    hRampMenu = CreatePopupMenu();
    if (hRampMenu) {
        AppendMenuW(hRampMenu, MF_STRING | ((haveCfg && cfg.RampStepMs == 0u) ? MF_CHECKED : 0),
                    IDM_RAMP_0, L"Instant (0 ms)");
        AppendMenuW(hRampMenu, MF_STRING | ((haveCfg && cfg.RampStepMs == 128u) ? MF_CHECKED : 0),
                    IDM_RAMP_128, L"Fast (128 ms)");
        AppendMenuW(hRampMenu, MF_STRING | ((haveCfg && cfg.RampStepMs == 512u) ? MF_CHECKED : 0),
                    IDM_RAMP_512, L"Smooth (512 ms, default)");
        AppendMenuW(hRampMenu, MF_STRING | ((haveCfg && cfg.RampStepMs == 1024u) ? MF_CHECKED : 0),
                    IDM_RAMP_1024, L"Slow (1024 ms)");
        AppendMenuW(hMenu, MF_POPUP, (UINT_PTR)hRampMenu, L"Dimming Ramp");
    }

    AppendMenuW(hMenu,
                MF_STRING | (g_App.syncWinBrightness ? MF_CHECKED : MF_UNCHECKED),
                IDM_SYNC_WIN_BRT,
                L"Sync Windows Brightness Slider");
    AppendMenuW(hMenu,
                MF_STRING | (IsAutostartEnabled() ? MF_CHECKED : MF_UNCHECKED),
                IDM_AUTOSTART,
                L"Start with Windows");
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
    ZeroMemory(&g_App.nid, sizeof(g_App.nid));
    g_App.nid.cbSize = sizeof(g_App.nid);
    g_App.nid.hWnd = hwnd;
    g_App.nid.uID = TRAY_ICON_ID;
    g_App.nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_App.nid.uCallbackMessage = WM_TRAYICON;
    g_App.nid.hIcon = g_App.hIcon;
    wcscpy_s(g_App.nid.szTip, sizeof(g_App.nid.szTip) / sizeof(g_App.nid.szTip[0]), L"Pipa Backlight");
    g_App.iconAdded = Shell_NotifyIconW(NIM_ADD, &g_App.nid);
    SyncUiFromDriver();
}

static void ApplyRampChoice(ULONG rampMs)
{
    if (DriverSetConfig(KTZ8866_CFG_FLAG_RAMP_MS, 0u, rampMs, NULL)) {
        SavePrefDword(L"RampStepMs", rampMs);
    }
}

static void ToggleGammaCurve(void)
{
    KTZ8866_CONFIG cfg;
    ULONG nextGamma = 1u;

    if (DriverGetConfig(&cfg)) {
        nextGamma = cfg.GammaCurve ? 0u : 1u;
    }
    if (DriverSetConfig(KTZ8866_CFG_FLAG_GAMMA, nextGamma, 0u, NULL)) {
        SavePrefDword(L"GammaCurve", nextGamma);
    }
    SyncUiFromDriver();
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
        if ((HWND)lParam == g_App.hSlider && !g_App.updatingUi) {
            int code = LOWORD(wParam);
            int pct = (int)SendMessageW(g_App.hSlider, TBM_GETPOS, 0, 0);
            ULONGLONG now = GetTickCount64();
            BOOL finalCommit = (code != TB_THUMBTRACK);

            if (finalCommit || (now - g_App.lastSendTick >= SLIDER_THROTTLE_MS)) {
                ULONG raw = PctToRaw(pct);
                WCHAR text[64];
                g_App.lastSendTick = now;
                ApplyAndPersistRaw(raw, finalCommit);
                swprintf_s(text, sizeof(text) / sizeof(text[0]), L"Brightness: %d%% (%lu/2047)",
                           pct, (unsigned long)raw);
                SetWindowTextW(g_App.hLabel, text);
                UpdateTrayTooltip(pct);
            }
        }
        return 0;

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int preset = -1;

        if (id == IDC_BTN_10)  { preset = 10; }
        if (id == IDC_BTN_25)  { preset = 25; }
        if (id == IDC_BTN_50)  { preset = 50; }
        if (id == IDC_BTN_75)  { preset = 75; }
        if (id == IDC_BTN_100) { preset = 100; }

        if (preset >= 0) {
            ApplyAndPersistRaw(PctToRaw(preset), TRUE);
            SyncUiFromDriver();
            return 0;
        }
        if (id == IDC_CHK_GAMMA && HIWORD(wParam) == BN_CLICKED && !g_App.updatingUi) {
            BOOL checked = (SendMessageW(g_App.hChkGamma, BM_GETCHECK, 0, 0) == BST_CHECKED);
            if (DriverSetConfig(KTZ8866_CFG_FLAG_GAMMA, checked ? 1u : 0u, 0u, NULL)) {
                SavePrefDword(L"GammaCurve", checked ? 1u : 0u);
            }
            SyncUiFromDriver();
            return 0;
        }
        break;
    }

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == g_App.msgTaskbarCreated && g_App.msgTaskbarCreated != 0u) {
        AddTrayIcon(hwnd);
        return 0;
    }

    switch (msg) {
    case WM_TRAYICON:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            if (IsWindowVisible(g_App.hPopupWnd)) {
                ShowWindow(g_App.hPopupWnd, SW_HIDE);
            } else {
                ShowPopupNearCursor();
            }
        } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowWindow(g_App.hPopupWnd, SW_HIDE);
            ShowContextMenu(hwnd);
        }
        return 0;

    case WM_HOTKEY:
        if (wParam == HK_BRIGHT_UP) {
            int pct = 0;
            if (StepBrightnessPct(DEFAULT_STEP_PCT, &pct)) {
                SyncUiFromDriver();
            }
        } else if (wParam == HK_BRIGHT_DOWN) {
            int pct = 0;
            if (StepBrightnessPct(-DEFAULT_STEP_PCT, &pct)) {
                SyncUiFromDriver();
            }
        } else if (wParam == HK_BRIGHT_BLANK) {
            KTZ8866_BRIGHTNESS_INFO info;
            if (DriverGetBrightness(&info)) {
                if (info.Brightness > 0u) {
                    DriverSetBrightness(0u);
                } else {
                    ULONG restore = (info.ActiveBrightness > 0u) ? info.ActiveBrightness : KTZ8866_DEFAULT_BRIGHTNESS;
                    DriverSetBrightness(restore);
                }
                SyncUiFromDriver();
            }
        }
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_POWERSETTINGCHANGE && lParam != 0) {
            const POWERBROADCAST_SETTING *ps = (const POWERBROADCAST_SETTING *)lParam;
            if (ps->DataLength >= sizeof(DWORD) &&
                memcmp(&ps->PowerSetting, &PIPA_GUID_VIDEO_BRIGHTNESS, sizeof(GUID)) == 0) {
                DWORD pct = *(const DWORD *)ps->Data;
                if (!g_App.initialWinBrtSeen) {
                    g_App.initialWinBrtSeen = TRUE;
                } else if (g_App.syncWinBrightness) {
                    int clamped = (pct > 100u) ? 100 : (int)pct;
                    ULONG raw = (clamped == 0) ? 20u : PctToRaw(clamped);
                    ApplyAndPersistRaw(raw, TRUE);
                    SyncUiFromDriver();
                }
            }
            return TRUE;
        }
        break;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_SET_100:      ApplyAndPersistRaw(PctToRaw(100), TRUE); SyncUiFromDriver(); break;
        case IDM_SET_75:       ApplyAndPersistRaw(PctToRaw(75),  TRUE); SyncUiFromDriver(); break;
        case IDM_SET_50:       ApplyAndPersistRaw(PctToRaw(50),  TRUE); SyncUiFromDriver(); break;
        case IDM_SET_25:       ApplyAndPersistRaw(PctToRaw(25),  TRUE); SyncUiFromDriver(); break;
        case IDM_SET_10:       ApplyAndPersistRaw(PctToRaw(10),  TRUE); SyncUiFromDriver(); break;
        case IDM_SET_0:        DriverSetBrightness(0u);                 SyncUiFromDriver(); break;
        case IDM_TOGGLE_GAMMA: ToggleGammaCurve(); break;
        case IDM_RAMP_0:       ApplyRampChoice(0u);    break;
        case IDM_RAMP_128:     ApplyRampChoice(128u);  break;
        case IDM_RAMP_512:     ApplyRampChoice(512u);  break;
        case IDM_RAMP_1024:    ApplyRampChoice(1024u); break;
        case IDM_SYNC_WIN_BRT:
            g_App.syncWinBrightness = !g_App.syncWinBrightness;
            SavePrefDword(L"SyncWinBrightness", g_App.syncWinBrightness ? 1u : 0u);
            break;
        case IDM_AUTOSTART:    SetAutostartEnabled(!IsAutostartEnabled()); break;
        case IDM_EXIT:         DestroyWindow(hwnd); break;
        default:               break;
        }
        return 0;

    case WM_DESTROY:
        if (g_App.hPwrBrtNotify) {
            UnregisterPowerSettingNotification(g_App.hPwrBrtNotify);
            g_App.hPwrBrtNotify = NULL;
        }
        UnregisterHotKey(hwnd, HK_BRIGHT_UP);
        UnregisterHotKey(hwnd, HK_BRIGHT_DOWN);
        UnregisterHotKey(hwnd, HK_BRIGHT_BLANK);
        if (g_App.iconAdded) {
            Shell_NotifyIconW(NIM_DELETE, &g_App.nid);
            g_App.iconAdded = FALSE;
        }
        if (g_App.hPopupWnd) {
            DestroyWindow(g_App.hPopupWnd);
            g_App.hPopupWnd = NULL;
        }
        PostQuitMessage(0);
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static BOOL CreatePopupWindow(void)
{
    WNDCLASSEXW wc;
    HWND hBtn;
    static const struct { int id; LPCWSTR text; } kPresets[5] = {
        { IDC_BTN_10,  L"10%"  },
        { IDC_BTN_25,  L"25%"  },
        { IDC_BTN_50,  L"50%"  },
        { IDC_BTN_75,  L"75%"  },
        { IDC_BTN_100, L"100%" }
    };
    int i;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = PopupWndProc;
    wc.hInstance = g_App.hInst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = POPUP_WND_CLASS;
    if (!RegisterClassExW(&wc)) {
        return FALSE;
    }

    g_App.hPopupWnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST,
        POPUP_WND_CLASS,
        L"Pipa Brightness",
        WS_POPUP | WS_BORDER,
        0, 0, 300, 136,
        g_App.hTrayWnd,
        NULL,
        g_App.hInst,
        NULL);
    if (!g_App.hPopupWnd) {
        return FALSE;
    }

    g_App.hLabel = CreateWindowExW(
        0, L"STATIC", L"Brightness: --%",
        WS_CHILD | WS_VISIBLE | SS_LEFT,
        14, 10, 272, 20,
        g_App.hPopupWnd, (HMENU)(UINT_PTR)IDC_LABEL, g_App.hInst, NULL);
    SendMessageW(g_App.hLabel, WM_SETFONT, (WPARAM)g_App.hFontBold, TRUE);

    g_App.hSlider = CreateWindowExW(
        0, TRACKBAR_CLASSW, L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | TBS_HORZ | TBS_NOTICKS,
        10, 34, 280, 30,
        g_App.hPopupWnd, (HMENU)(UINT_PTR)IDC_SLIDER, g_App.hInst, NULL);
    SendMessageW(g_App.hSlider, TBM_SETRANGE, TRUE, MAKELONG(1, 100));
    SendMessageW(g_App.hSlider, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(g_App.hSlider, TBM_SETLINESIZE, 0, 5);

    for (i = 0; i < 5; i++) {
        hBtn = CreateWindowExW(
            0, L"BUTTON", kPresets[i].text,
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            14 + i * 55, 70, 50, 26,
            g_App.hPopupWnd, (HMENU)(UINT_PTR)kPresets[i].id, g_App.hInst, NULL);
        SendMessageW(hBtn, WM_SETFONT, (WPARAM)g_App.hFont, TRUE);
    }

    g_App.hChkGamma = CreateWindowExW(
        0, L"BUTTON", L"Perceptual gamma curve (KTZ8866)",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
        14, 104, 272, 22,
        g_App.hPopupWnd, (HMENU)(UINT_PTR)IDC_CHK_GAMMA, g_App.hInst, NULL);
    SendMessageW(g_App.hChkGamma, WM_SETFONT, (WPARAM)g_App.hFont, TRUE);

    return TRUE;
}

static int RunTrayMode(BOOL restoreFirst)
{
    HANDLE hMutex;
    WNDCLASSEXW wc;
    INITCOMMONCONTROLSEX icc;
    MSG msg;

    hMutex = CreateMutexW(NULL, FALSE, APP_MUTEX_NAME);
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hMutex);
        return 0;
    }

    if (restoreFirst) {
        RestoreFromPrefs();
    }

    ZeroMemory(&icc, sizeof(icc));
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    g_App.msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    g_App.hIcon = CreateSunTrayIcon();
    g_App.hFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    g_App.hFontBold = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                  CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = g_App.hInst;
    wc.lpszClassName = TRAY_WND_CLASS;
    if (!RegisterClassExW(&wc)) {
        if (hMutex) {
            CloseHandle(hMutex);
        }
        return 1;
    }

    g_App.hTrayWnd = CreateWindowExW(
        0, TRAY_WND_CLASS, L"PipaBrightnessTray",
        0, 0, 0, 0, 0,
        NULL, NULL, g_App.hInst, NULL);
    if (!g_App.hTrayWnd || !CreatePopupWindow()) {
        if (hMutex) {
            CloseHandle(hMutex);
        }
        return 1;
    }

    AddTrayIcon(g_App.hTrayWnd);

    {
        DWORD prefSync = 1u;
        g_App.syncWinBrightness = LoadPrefDword(L"SyncWinBrightness", &prefSync) ? (prefSync != 0u) : TRUE;
        g_App.initialWinBrtSeen = FALSE;
        g_App.hPwrBrtNotify = RegisterPowerSettingNotification(
            g_App.hTrayWnd, &PIPA_GUID_VIDEO_BRIGHTNESS, DEVICE_NOTIFY_WINDOW_HANDLE);
    }

    /* Register Win+Alt+Up/Down/0 hotkeys; fall back to Ctrl+Alt+Up/Down if unavailable. */
    if (!RegisterHotKey(g_App.hTrayWnd, HK_BRIGHT_UP, MOD_WIN | MOD_ALT | MOD_NOREPEAT, VK_UP)) {
        RegisterHotKey(g_App.hTrayWnd, HK_BRIGHT_UP, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_UP);
    }
    if (!RegisterHotKey(g_App.hTrayWnd, HK_BRIGHT_DOWN, MOD_WIN | MOD_ALT | MOD_NOREPEAT, VK_DOWN)) {
        RegisterHotKey(g_App.hTrayWnd, HK_BRIGHT_DOWN, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_DOWN);
    }
    RegisterHotKey(g_App.hTrayWnd, HK_BRIGHT_BLANK, MOD_WIN | MOD_ALT | MOD_NOREPEAT, '0');

    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (g_App.hFont) {
        DeleteObject(g_App.hFont);
    }
    if (g_App.hFontBold) {
        DeleteObject(g_App.hFontBold);
    }
    if (g_App.hIcon) {
        DestroyIcon(g_App.hIcon);
    }
    if (hMutex) {
        CloseHandle(hMutex);
    }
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

static LPCWSTR DisplayStateName(ULONG state)
{
    switch (state) {
    case 0u: return L"Off";
    case 1u: return L"On";
    case 2u: return L"Dim";
    default: return L"Unknown";
    }
}

static void PrintUsage(void)
{
    wprintf(
        L"pipa-brightness - Xiaomi Pad 6 (pipa) KTZ8866 Backlight Utility\n"
        L"\n"
        L"Usage:\n"
        L"  pipa-brightness                  Launch system tray slider & hotkeys\n"
        L"  pipa-brightness --tray           Launch system tray (--restore to apply HKCU prefs)\n"
        L"  pipa-brightness --get            Print current brightness & driver config\n"
        L"  pipa-brightness --set <0-100>    Set brightness percentage (0 blanks panel)\n"
        L"  pipa-brightness --raw <0-2047>   Set raw 11-bit logical brightness\n"
        L"  pipa-brightness --step <+/-N>    Adjust brightness by N%% (e.g. +10 or -5)\n"
        L"  pipa-brightness --gamma <0|1>    Set perceptual gamma curve (0=linear, 1=gamma)\n"
        L"  pipa-brightness --ramp <ms>      Set KTZ8866 dimming ramp (0..32768 ms)\n"
        L"  pipa-brightness --reload         Reload driver Brightness/Gamma/Ramp from registry\n"
        L"  pipa-brightness --restore        Restore saved HKCU brightness/gamma/ramp prefs\n"
        L"\n"
        L"Tray hotkeys: Win+Alt+Up (+5%%), Win+Alt+Down (-5%%), Win+Alt+0 (blank toggle)\n");
}

static int RunCliMode(int argc, LPWSTR *argv)
{
    int i;
    BOOL wantTray = FALSE;
    BOOL wantRestore = FALSE;

    for (i = 1; i < argc; i++) {
        if (_wcsicmp(argv[i], L"--tray") == 0) {
            wantTray = TRUE;
        } else if (_wcsicmp(argv[i], L"--restore") == 0) {
            wantRestore = TRUE;
        }
    }
    if (wantTray) {
        return RunTrayMode(wantRestore);
    }

    AttachParentConsoleIfAvailable();

    if (_wcsicmp(argv[1], L"--help") == 0 || _wcsicmp(argv[1], L"-h") == 0 || _wcsicmp(argv[1], L"/?") == 0) {
        PrintUsage();
        return 0;
    }

    if (_wcsicmp(argv[1], L"--get") == 0 || _wcsicmp(argv[1], L"get") == 0) {
        KTZ8866_BRIGHTNESS_INFO info;
        KTZ8866_CONFIG cfg;
        if (!DriverGetBrightness(&info)) {
            fwprintf(stderr, L"Error: failed to query %ls (Win32 error %lu)\n",
                     KTZ8866_WIN32_DEVICE_PATH, (unsigned long)GetLastError());
            return 1;
        }
        wprintf(L"Brightness: %d%% (raw=%lu/%lu, active=%lu, state=%ls)\n",
                RawToPct(info.Brightness),
                (unsigned long)info.Brightness,
                (unsigned long)info.MaxBrightness,
                (unsigned long)info.ActiveBrightness,
                DisplayStateName(info.DisplayState));
        if (DriverGetConfig(&cfg)) {
            wprintf(L"Config:     gamma=%ls, ramp=%lu ms (code=%lu), dac=%lu/2047\n",
                    cfg.GammaCurve ? L"on" : L"off",
                    (unsigned long)cfg.RampStepMs,
                    (unsigned long)cfg.RampCode,
                    (unsigned long)cfg.AppliedDac);
        }
        return 0;
    }

    if ((_wcsicmp(argv[1], L"--set") == 0 || _wcsicmp(argv[1], L"set") == 0) && argc >= 3) {
        int pct = _wtoi(argv[2]);
        ULONG raw;
        if (pct < 0) { pct = 0; }
        if (pct > 100) { pct = 100; }
        raw = PctToRaw(pct);
        if (!ApplyAndPersistRaw(raw, TRUE)) {
            fwprintf(stderr, L"Error: failed to set brightness (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        wprintf(L"Set brightness to %d%% (raw=%lu/2047)\n", pct, (unsigned long)raw);
        return 0;
    }

    if ((_wcsicmp(argv[1], L"--raw") == 0 || _wcsicmp(argv[1], L"raw") == 0) && argc >= 3) {
        long v = _wtol(argv[2]);
        ULONG raw;
        if (v < 0) { v = 0; }
        if (v > (long)KTZ8866_MAX_BRIGHTNESS) { v = (long)KTZ8866_MAX_BRIGHTNESS; }
        raw = (ULONG)v;
        if (!ApplyAndPersistRaw(raw, TRUE)) {
            fwprintf(stderr, L"Error: failed to set raw brightness (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        wprintf(L"Set brightness to raw=%lu/2047 (%d%%)\n", (unsigned long)raw, RawToPct(raw));
        return 0;
    }

    if ((_wcsicmp(argv[1], L"--step") == 0 || _wcsicmp(argv[1], L"step") == 0) && argc >= 3) {
        int delta = _wtoi(argv[2]);
        int newPct = 0;
        if (!StepBrightnessPct(delta, &newPct)) {
            fwprintf(stderr, L"Error: failed to step brightness (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        wprintf(L"Brightness: %d%%\n", newPct);
        return 0;
    }

    if (_wcsicmp(argv[1], L"up") == 0 || _wcsicmp(argv[1], L"down") == 0) {
        int step = (argc >= 3) ? abs(_wtoi(argv[2])) : DEFAULT_STEP_PCT;
        int delta = (_wcsicmp(argv[1], L"up") == 0) ? step : -step;
        int newPct = 0;
        if (!StepBrightnessPct(delta, &newPct)) {
            fwprintf(stderr, L"Error: failed to step brightness (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        wprintf(L"Brightness: %d%%\n", newPct);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--gamma") == 0 && argc >= 3) {
        ULONG g = (_wtoi(argv[2]) != 0) ? 1u : 0u;
        KTZ8866_CONFIG outCfg;
        if (!DriverSetConfig(KTZ8866_CFG_FLAG_GAMMA, g, 0u, &outCfg)) {
            fwprintf(stderr, L"Error: failed to set gamma (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        SavePrefDword(L"GammaCurve", g);
        wprintf(L"GammaCurve=%lu (applied DAC=%lu/2047)\n",
                (unsigned long)outCfg.GammaCurve, (unsigned long)outCfg.AppliedDac);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--ramp") == 0 && argc >= 3) {
        long ms = _wtol(argv[2]);
        KTZ8866_CONFIG outCfg;
        if (ms < 0) { ms = 0; }
        if (ms > (long)KTZ8866_MAX_RAMP_MS) { ms = (long)KTZ8866_MAX_RAMP_MS; }
        if (!DriverSetConfig(KTZ8866_CFG_FLAG_RAMP_MS, 0u, (ULONG)ms, &outCfg)) {
            fwprintf(stderr, L"Error: failed to set ramp (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        SavePrefDword(L"RampStepMs", (DWORD)ms);
        wprintf(L"RampStepMs=%lu ms (code=%lu)\n",
                (unsigned long)outCfg.RampStepMs, (unsigned long)outCfg.RampCode);
        return 0;
    }

    if (_wcsicmp(argv[1], L"--reload") == 0) {
        if (!DriverReloadRegistry()) {
            fwprintf(stderr, L"Error: failed to reload registry (Win32 error %lu)\n",
                     (unsigned long)GetLastError());
            return 1;
        }
        wprintf(L"Reloaded ktz8866 brightness/config from device registry key.\n");
        return 0;
    }

    if (_wcsicmp(argv[1], L"--restore") == 0) {
        if (!RestoreFromPrefs()) {
            fwprintf(stderr, L"Warning: no saved HKCU preferences applied (or driver unavailable).\n");
            return 1;
        }
        wprintf(L"Restored saved brightness/config from HKCU\\%ls.\n", REG_PREFS_SUBKEY);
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

    ZeroMemory(&g_App, sizeof(g_App));
    g_App.hInst = hInst;

    argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc <= 1) {
        if (argv) {
            LocalFree(argv);
        }
        return RunTrayMode(FALSE);
    }

    rc = RunCliMode(argc, argv);
    LocalFree(argv);
    return rc;
}
