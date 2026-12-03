/*
 * ktz8866_ioctl.h - Public device interface and buffered IOCTL contract for ktz8866.sys
 * (Xiaomi Pad 6 / pipa Kinetic KTZ8866 I2C backlight driver).
 *
 * Usable from both kernel-mode drivers (<ntddk.h>/<wdm.h>) and user-mode tools
 * (<windows.h> + <winioctl.h>).
 */
#ifndef KTZ8866_IOCTL_H
#define KTZ8866_IOCTL_H

#define KTZ8866_NT_DEVICE_SYMLINK   L"\\DosDevices\\PipaBacklight"
#define KTZ8866_WIN32_DEVICE_PATH   L"\\\\.\\PipaBacklight"

#define KTZ8866_MAX_BRIGHTNESS      2047u
#define KTZ8866_DEFAULT_BRIGHTNESS  1009u

/* {9B8A8866-7069-4B74-9111-886650495041} */
#define GUID_DEVINTERFACE_PIPA_BACKLIGHT_INIT \
    { 0x9B8A8866u, 0x7069u, 0x4B74u, { 0x91u, 0x11u, 0x88u, 0x66u, 0x50u, 0x49u, 0x50u, 0x41u } }

#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_PIPA_BACKLIGHT,
    0x9B8A8866u, 0x7069u, 0x4B74u, 0x91u, 0x11u, 0x88u, 0x66u, 0x50u, 0x49u, 0x50u, 0x41u);
#endif

/*
 * IOCTL_KTZ8866_GET_BRIGHTNESS
 *   Output: KTZ8866_BRIGHTNESS_INFO (16 bytes) or a single ULONG (4 bytes)
 *           receiving the current applied hardware brightness (0..2047).
 */
#define IOCTL_KTZ8866_GET_BRIGHTNESS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * IOCTL_KTZ8866_SET_BRIGHTNESS
 *   Input: ULONG (0..2047). Values > 2047 are clamped to 2047.
 *          0 blanks the backlight immediately (without altering saved active brightness).
 *          1..2047 updates active brightness, persists "Brightness" in the device key,
 *          and applies according to the current console display power state.
 */
#define IOCTL_KTZ8866_SET_BRIGHTNESS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_KTZ8866_RELOAD_REGISTRY
 *   Input/Output: none. Re-reads the device key DWORD "Brightness" (1..2047,
 *                 default 1009) plus "GammaCurve" and "RampStepMs", and applies immediately.
 */
#define IOCTL_KTZ8866_RELOAD_REGISTRY \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_KTZ8866_GET_CONFIG
 *   Output: KTZ8866_CONFIG (16 bytes) reporting gamma curve enablement, requested
 *           ramp duration in ms, applied BL_CFG2 ramp code (0..15), and current DAC (0..2047).
 */
#define IOCTL_KTZ8866_GET_CONFIG \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * IOCTL_KTZ8866_SET_CONFIG
 *   Input:  KTZ8866_SET_CONFIG_INPUT (12 bytes). Updates GammaCurve and/or RampStepMs
 *           according to Flags, persists to the device registry key, and applies immediately.
 *   Output: Optional KTZ8866_CONFIG (16 bytes) receiving the resulting configuration.
 */
#define IOCTL_KTZ8866_SET_CONFIG \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)

#define KTZ8866_CFG_FLAG_GAMMA      0x00000001u
#define KTZ8866_CFG_FLAG_RAMP_MS    0x00000002u
#define KTZ8866_MAX_RAMP_MS         32768u

typedef struct _KTZ8866_BRIGHTNESS_INFO {
    ULONG Brightness;        /* Current applied logical brightness (0..2047) */
    ULONG ActiveBrightness;  /* Saved active brightness for PowerMonitorOn (1..2047) */
    ULONG MaxBrightness;     /* Always KTZ8866_MAX_BRIGHTNESS (2047) */
    ULONG DisplayState;      /* MONITOR_DISPLAY_STATE: 0=Off, 1=On, 2=Dim */
} KTZ8866_BRIGHTNESS_INFO, *PKTZ8866_BRIGHTNESS_INFO;

typedef struct _KTZ8866_CONFIG {
    ULONG GammaCurve;        /* 0 = linear, 1 = perceptual quadratic gamma curve */
    ULONG RampStepMs;        /* Requested dimming ramp duration in ms (0..32768) */
    ULONG RampCode;          /* Applied KTZ_BL_CFG2 ramp code (0..15) */
    ULONG AppliedDac;        /* Current hardware 11-bit DAC value (0..2047) */
} KTZ8866_CONFIG, *PKTZ8866_CONFIG;

typedef struct _KTZ8866_SET_CONFIG_INPUT {
    ULONG Flags;             /* Bitmask of KTZ8866_CFG_FLAG_* fields to update */
    ULONG GammaCurve;        /* 0 = linear, nonzero = perceptual quadratic gamma */
    ULONG RampStepMs;        /* Dimming ramp duration in ms (0 = instant, clamped to 32768) */
} KTZ8866_SET_CONFIG_INPUT, *PKTZ8866_SET_CONFIG_INPUT;

#endif /* KTZ8866_IOCTL_H */
