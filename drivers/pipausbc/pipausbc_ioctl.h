/*
 * pipausbc_ioctl.h - Public device interface and buffered IOCTL contract for pipausbc.sys
 * (Xiaomi Pad 6 / pipa Type-C Mux FSA4480 & USB3/DP Redriver PS5169 driver).
 *
 * Usable from both kernel-mode drivers (<ntddk.h>/<wdm.h>) and user-mode tools
 * (<windows.h> + <winioctl.h>).
 */
#ifndef PIPAUSBC_IOCTL_H
#define PIPAUSBC_IOCTL_H

#define FILE_DEVICE_PIPAUSBC            0x8421u

#define PIPAUSBC_NT_DEVICE_SYMLINK      L"\\DosDevices\\PipaUsbC"
#define PIPAUSBC_NT_FSA_SYMLINK         L"\\DosDevices\\PipaUsbCFsa"
#define PIPAUSBC_NT_PS_SYMLINK          L"\\DosDevices\\PipaUsbCPs"
#define PIPAUSBC_WIN32_DEVICE_PATH      L"\\\\.\\PipaUsbC"
#define PIPAUSBC_WIN32_FSA_PATH         L"\\\\.\\PipaUsbCFsa"
#define PIPAUSBC_WIN32_PS_PATH          L"\\\\.\\PipaUsbCPs"

/* {A4485169-7069-4B74-9201-504950415543} */
#define GUID_DEVINTERFACE_PIPA_USBC_INIT \
    { 0xA4485169u, 0x7069u, 0x4B74u, { 0x92u, 0x01u, 0x50u, 0x49u, 0x50u, 0x41u, 0x55u, 0x43u } }

#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_PIPA_USBC,
    0xA4485169u, 0x7069u, 0x4B74u, 0x92u, 0x01u, 0x50u, 0x49u, 0x50u, 0x41u, 0x55u, 0x43u);
#endif

typedef enum _PIPAUSBC_CHIP_KIND {
    PIPAUSBC_CHIP_UNKNOWN = 0,
    PIPAUSBC_CHIP_FSA4480 = 1,
    PIPAUSBC_CHIP_PS5169  = 2
} PIPAUSBC_CHIP_KIND;

typedef enum _PIPAUSBC_MODE {
    PIPAUSBC_MODE_SAFE               = 0,
    PIPAUSBC_MODE_USB_NORMAL         = 1,
    PIPAUSBC_MODE_USB_FLIP           = 2,
    PIPAUSBC_MODE_USB_DP_2LANE_NORMAL = 3,
    PIPAUSBC_MODE_USB_DP_2LANE_FLIP  = 4,
    PIPAUSBC_MODE_DP_4LANE_NORMAL    = 5,
    PIPAUSBC_MODE_DP_4LANE_FLIP      = 6,
    PIPAUSBC_MODE_AUDIO_ACCESSORY    = 7,
    PIPAUSBC_MODE_MAX                = 8
} PIPAUSBC_MODE;

/*
 * IOCTL_PIPAUSBC_GET_STATUS
 *   Output: PIPAUSBC_STATUS (40 bytes)
 */
#define IOCTL_PIPAUSBC_GET_STATUS \
    CTL_CODE(FILE_DEVICE_PIPAUSBC, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * IOCTL_PIPAUSBC_SET_MODE
 *   Input: PIPAUSBC_SET_MODE_REQUEST or ULONG containing a PIPAUSBC_MODE value (0..7).
 */
#define IOCTL_PIPAUSBC_SET_MODE \
    CTL_CODE(FILE_DEVICE_PIPAUSBC, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_PIPAUSBC_READ_REG
 *   Input:  PIPAUSBC_REG_IO (Reg field specifies 8-bit register offset)
 *   Output: PIPAUSBC_REG_IO (Value field populated with byte read)
 */
#define IOCTL_PIPAUSBC_READ_REG \
    CTL_CODE(FILE_DEVICE_PIPAUSBC, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * IOCTL_PIPAUSBC_WRITE_REG
 *   Input: PIPAUSBC_REG_IO (Reg and Value fields; gated to validated control registers)
 */
#define IOCTL_PIPAUSBC_WRITE_REG \
    CTL_CODE(FILE_DEVICE_PIPAUSBC, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_PIPAUSBC_SET_HPD
 *   Input: ULONG (PIPAUSBC_HPD_STATE: 0=low, 1=high, 2=IRQ_HPD pulse) on PS5169.
 */
#define IOCTL_PIPAUSBC_SET_HPD \
    CTL_CODE(FILE_DEVICE_PIPAUSBC, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef enum _PIPAUSBC_HPD_STATE {
    PIPAUSBC_HPD_LOW       = 0,
    PIPAUSBC_HPD_HIGH      = 1,
    PIPAUSBC_HPD_IRQ_PULSE = 2
} PIPAUSBC_HPD_STATE;

/*
 * IOCTL_PIPAUSBC_SET_AUDIO_MODE
 *   Input: ULONG (PIPAUSBC_AUDIO_MODE: 0=off/USB, 1=CTIA, 2=OMTP, 3=headphones-only) on FSA4480.
 *   Automatically isolates peer PS5169 into SAFE standby while analog audio is active.
 */
#define IOCTL_PIPAUSBC_SET_AUDIO_MODE \
    CTL_CODE(FILE_DEVICE_PIPAUSBC, 0x805, METHOD_BUFFERED, FILE_WRITE_ACCESS)

typedef enum _PIPAUSBC_AUDIO_MODE {
    PIPAUSBC_AUDIO_OFF             = 0,
    PIPAUSBC_AUDIO_CTIA            = 1,
    PIPAUSBC_AUDIO_OMTP            = 2,
    PIPAUSBC_AUDIO_HEADPHONES_ONLY = 3,
    PIPAUSBC_AUDIO_MODE_MAX        = 4
} PIPAUSBC_AUDIO_MODE;

#define PIPAUSBC_NO_NOTIFY 0xFFFFFFFFu

typedef struct _PIPAUSBC_STATUS {
    ULONG ChipKind;        /* PIPAUSBC_CHIP_KIND */
    ULONG ChipId;          /* FSA4480 reg 0x00, or PS5169 (reg 0xAE << 8) | reg 0xAD */
    ULONG Mode;            /* Current PIPAUSBC_MODE */
    ULONG LastNotifyCode;  /* Last ACPI Notify code, or PIPAUSBC_NO_NOTIFY */
    ULONG NotifyCount;     /* Total ACPI Notify callbacks observed */
    ULONG EnableAutoMode;  /* Device HW key EnableAutoMode (default 1) */
    ULONG HwReady;         /* 1 when SPB I2C target is open and ready */
    ULONG LastError;       /* Last NTSTATUS error from hardware/SPB I2C */
    UCHAR Regs[8];         /* Snapshot of key device registers */
} PIPAUSBC_STATUS, *PPIPAUSBC_STATUS;

typedef struct _PIPAUSBC_SET_MODE_REQUEST {
    ULONG Mode;            /* PIPAUSBC_MODE */
} PIPAUSBC_SET_MODE_REQUEST, *PPIPAUSBC_SET_MODE_REQUEST;

typedef struct _PIPAUSBC_REG_IO {
    UCHAR Reg;             /* 8-bit register offset */
    UCHAR Value;           /* Register value */
    UCHAR Reserved[2];     /* Must be zero */
} PIPAUSBC_REG_IO, *PPIPAUSBC_REG_IO;

#endif /* PIPAUSBC_IOCTL_H */
