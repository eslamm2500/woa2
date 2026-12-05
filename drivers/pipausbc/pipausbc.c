/*
 * pipausbc.c - KMDF SPB client for Xiaomi Pad 6 (pipa) USB Type-C Mux & Redriver.
 *
 * Supports two ACPI I2C devices:
 * - ACPI\FSA04480 (\_SB.CFSA on i2c15 / QUP2 SE1 @ 0x884000, 7-bit addr 0x42):
 *   ON Semiconductor FSA4480 USB2/SBU/Audio analog switch.
 *   Receives optional ACPI Notify events from \_SB.UCP0.CCOT via ACPI_INTERFACE_STANDARD2,
 *   defers SPB I2C work safely to a PASSIVE_LEVEL WDFWORKITEM, and ensures USB D+/D- and
 *   SBU routing remain valid.
 * - ACPI\PIPA5169 (Parade PS5169 on i2c17 / QUP2 SE3 @ 0x88C000, 7-bit addr 0x28):
 *   Parade PS5169 10Gbps USB3 / DP Alt-Mode linear redriver.
 *   Reads Chip ID / revision registers (0xAD, 0xAE, 0xAF) and mode/EQ state, configures
 *   USB3 / DP Alt-Mode / safe standby switching via register 0x40.
 *
 * Synchronization: all SPB I2C transactions and hardware state updates are serialized by
 * WDFWAITLOCK at PASSIVE_LEVEL.
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <spb.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "pipausbc_ioctl.h"

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "pipausbc: " fmt "\n", __VA_ARGS__)

#define PIPAUSBC_SPB_TIMEOUT_MS         500u

/* ---------------- FSA4480 Register Map (i2c15 @ 0x42) ---------------- */
#define FSA4480_REG_DEVICE_ID           0x00u
#define FSA4480_REG_OVP_INT_MASK        0x01u
#define FSA4480_REG_OVP_INT_FLAG        0x02u
#define FSA4480_REG_OVP_STATUS          0x03u
#define FSA4480_REG_SWITCH_SETTINGS     0x04u /* Switch Enable */
#define FSA4480_REG_SWITCH_SELECT       0x05u /* Switch Control / Routing */
#define FSA4480_REG_SWITCH_STATUS0      0x06u
#define FSA4480_REG_SWITCH_STATUS1      0x07u
#define FSA4480_REG_SLOW_L              0x08u
#define FSA4480_REG_DELAY_L_AGND        0x10u
#define FSA4480_REG_FUNCTION_ENABLE     0x12u
#define FSA4480_REG_RESET               0x1Eu
#define FSA4480_MAX_REGISTER            0x1Fu

#define FSA4480_ENABLE_DEVICE           ((UCHAR)0x80u)
#define FSA4480_ENABLE_SBU1             ((UCHAR)0x40u)
#define FSA4480_ENABLE_SBU2             ((UCHAR)0x20u)
#define FSA4480_ENABLE_SBU              ((UCHAR)(FSA4480_ENABLE_SBU1 | FSA4480_ENABLE_SBU2))
#define FSA4480_ENABLE_DN_L             ((UCHAR)0x10u)
#define FSA4480_ENABLE_DP_R             ((UCHAR)0x08u)
#define FSA4480_ENABLE_USB              ((UCHAR)(FSA4480_ENABLE_DN_L | FSA4480_ENABLE_DP_R))
#define FSA4480_ENABLE_SENSE            ((UCHAR)0x04u)
#define FSA4480_ENABLE_MIC              ((UCHAR)0x02u)
#define FSA4480_ENABLE_AGND             ((UCHAR)0x01u)

#define FSA4480_SEL_SBU_REVERSE         ((UCHAR)0x60u) /* SBU1_H->SBU2, SBU2_H->SBU1 */
#define FSA4480_SEL_USB                 ((UCHAR)0x18u) /* DN_L->DN, DP_R->DP */
#define FSA4480_SEL_AUDIO_CTIA          ((UCHAR)0x01u) /* L/R audio, Sense->GSBU1, MIC->SBU1, AGND->SBU2 */
#define FSA4480_SEL_AUDIO_OMTP          ((UCHAR)0x06u) /* L/R audio, Sense->GSBU2, MIC->SBU2, AGND->SBU1 */
#define FSA4480_SEL_AUDIO_HP_ONLY       ((UCHAR)0x00u) /* L/R audio + AGND/Sense, MIC disconnected */

/* ---------------- Parade PS5169 Register Map (i2c17 @ 0x28) ---------------- */
#define PS5169_REG_MODE                 0x40u
#define PS5169_REG_EQ0                  0x50u
#define PS5169_REG_EQ1                  0x51u
#define PS5169_REG_EQ2                  0x52u
#define PS5169_REG_EQ4                  0x54u
#define PS5169_REG_EQ_DP0               0x5Du
#define PS5169_REG_EQ_DP1               0x5Eu
#define PS5169_REG_AUX_CFG              0x8Du
#define PS5169_REG_CFG_A0               0xA0u
#define PS5169_REG_CFG_A1               0xA1u
#define PS5169_REG_CHIP_ID_L            0xADu
#define PS5169_REG_CHIP_ID_H            0xAEu
#define PS5169_REG_CHIP_REV             0xAFu

#define PS5169_MODE_SAFE                ((UCHAR)0x80u) /* Clear / High-Z SuperSpeed lanes */
#define PS5169_MODE_USB_NORMAL          ((UCHAR)0xC0u) /* USB3 Normal (CC1) */
#define PS5169_MODE_USB_FLIP            ((UCHAR)0xD0u) /* USB3 Flip (CC2) */
#define PS5169_MODE_USB_DP_2LANE_NORM   ((UCHAR)0xE0u) /* USB3 + DP 2-Lane Normal */
#define PS5169_MODE_USB_DP_2LANE_FLIP   ((UCHAR)0xF0u) /* USB3 + DP 2-Lane Flip */
#define PS5169_MODE_DP_4LANE_NORM       ((UCHAR)0xA0u) /* DP 4-Lane Normal */
#define PS5169_MODE_DP_4LANE_FLIP       ((UCHAR)0xB0u) /* DP 4-Lane Flip */
#define PS5169_AUX_ENABLE               ((UCHAR)0x00u) /* Reg 0xA0: DP AUX path enabled */
#define PS5169_AUX_DISABLE              ((UCHAR)0x02u) /* Reg 0xA0: DP AUX path High-Z */
#define PS5169_HPD_LOW                  ((UCHAR)0x00u) /* Reg 0xA1: HPD deasserted */
#define PS5169_HPD_HIGH                 ((UCHAR)0x04u) /* Reg 0xA1: HPD asserted */
#define PS5169_EQ_REG_COUNT             6u

static const UCHAR g_Ps5169EqRegs[PS5169_EQ_REG_COUNT] = {
    PS5169_REG_EQ0,
    PS5169_REG_EQ1,
    PS5169_REG_EQ2,
    PS5169_REG_EQ4,
    PS5169_REG_EQ_DP0,
    PS5169_REG_EQ_DP1
};

static const GUID PIPAUSBC_GUID_DEVINTERFACE = GUID_DEVINTERFACE_PIPA_USBC_INIT;

/* GUID_ACPI_INTERFACE_STANDARD2 {e8695f63-1831-4870-a8cf-9c2f03f9dcb5} */
static const GUID PIPAUSBC_GUID_ACPI_INTERFACE_STANDARD2 = {
    0xE8695F63u, 0x1831u, 0x4870u, { 0xA8u, 0xCFu, 0x9Cu, 0x2Fu, 0x03u, 0xF9u, 0xDCu, 0xB5u }
};

typedef struct _SPB_SEQ2 {
    SPB_TRANSFER_LIST list;
    SPB_TRANSFER_LIST_ENTRY second;
} SPB_SEQ2;

typedef struct _DEV_CTX {
    WDFDEVICE device;
    PIPAUSBC_CHIP_KIND chipKind;
    LARGE_INTEGER conn;
    BOOLEAN haveConn;
    WDFIOTARGET spb;
    WDFWAITLOCK lock;
    WDFWORKITEM notifyWorkItem;
    WDFWORKITEM modeSyncWorkItem;
    ACPI_INTERFACE_STANDARD2 acpiIf;
    BOOLEAN acpiIfAcquired;
    BOOLEAN acpiNotifyRegistered;
    LONG volatile pendingNotifyCode;
    LONG volatile notifyPending;
    LONG volatile pendingSyncMode;
    LONG volatile modeSyncPending;
    LONG volatile peerActive;
    ULONG notifyCount;
    ULONG lastNotifyCode;
    ULONG chipId;
    ULONG readOkMask;
    PIPAUSBC_MODE currentMode;
    PIPAUSBC_MODE savedMode;
    ULONG enableAutoMode;
    ULONG allowRegWrite;
    NTSTATUS lastError;
    BOOLEAN hwReady;
    BOOLEAN inD0;
    BOOLEAN modeInitialized;
    BOOLEAN hasSavedSuspendState;
    BOOLEAN pendingPeerSync;
    BOOLEAN hpdAsserted;
    PIPAUSBC_AUDIO_MODE audioMode;
    UCHAR savedEqRegs[PS5169_EQ_REG_COUNT];
    UCHAR savedEqValidMask;
    UCHAR eqCustomizedMask;
    UCHAR regsSnapshot[8];
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)

/* Static peer registry linking FSA4480 and PS5169 instances (spinlock guards pointer/ref copy only). */
static KSPIN_LOCK g_PeerLock;
static PDEV_CTX g_FsaPeer = NULL;
static PDEV_CTX g_PsPeer = NULL;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PipaUsbcDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP PipaUsbcDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE PipaUsbcPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE PipaUsbcReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY PipaUsbcD0Entry;
EVT_WDF_DEVICE_D0_EXIT PipaUsbcD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PipaUsbcEvtIoDeviceControl;
EVT_WDF_WORKITEM PipaUsbcNotifyWorkItem;
EVT_WDF_WORKITEM PipaUsbcModeSyncWorkItem;

_IRQL_requires_max_(DISPATCH_LEVEL)
static VOID PipaUsbcAcpiNotifyCallback(
    _In_ PVOID NotificationContext,
    _In_ ULONG NotifyCode
);

static WCHAR PipaUpcaseChar(_In_ WCHAR ch)
{
    if (ch >= L'a' && ch <= L'z') {
        return (WCHAR)(ch - (L'a' - L'A'));
    }
    return ch;
}

static BOOLEAN PipaContainsInsensitive(
    _In_reads_(hayLen) const WCHAR *hay,
    _In_ SIZE_T hayLen,
    _In_ PCWSTR needle
)
{
    SIZE_T needleLen = 0;
    SIZE_T i;
    SIZE_T j;

    if (hay == NULL || needle == NULL) {
        return FALSE;
    }

    while (needle[needleLen] != L'\0') {
        needleLen++;
    }
    if (needleLen == 0 || hayLen < needleLen) {
        return FALSE;
    }

    for (i = 0; i <= hayLen - needleLen; i++) {
        BOOLEAN match = TRUE;
        for (j = 0; j < needleLen; j++) {
            if (PipaUpcaseChar(hay[i + j]) != PipaUpcaseChar(needle[j])) {
                match = FALSE;
                break;
            }
        }
        if (match) {
            return TRUE;
        }
    }
    return FALSE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static PIPAUSBC_CHIP_KIND PipaIdentifyChip(_In_ WDFDEVICE dev)
{
    WDFMEMORY mem = NULL;
    NTSTATUS st;
    size_t bytes = 0;
    const WCHAR *buf;
    size_t totalChars;
    size_t pos = 0;
    PIPAUSBC_CHIP_KIND kind = PIPAUSBC_CHIP_UNKNOWN;

    st = WdfDeviceAllocAndQueryProperty(
        dev,
        DevicePropertyHardwareID,
        PagedPool,
        WDF_NO_OBJECT_ATTRIBUTES,
        &mem);
    if (!NT_SUCCESS(st) || mem == NULL) {
        LOG("DevicePropertyHardwareID failed st=0x%08X", st);
        return PIPAUSBC_CHIP_UNKNOWN;
    }

    buf = (const WCHAR *)WdfMemoryGetBuffer(mem, &bytes);
    if (buf != NULL && bytes >= sizeof(WCHAR)) {
        totalChars = bytes / sizeof(WCHAR);
        while (pos < totalChars && buf[pos] != L'\0') {
            size_t len = 0;
            while (pos + len < totalChars && buf[pos + len] != L'\0') {
                len++;
            }
            if (PipaContainsInsensitive(&buf[pos], len, L"FSA04480") ||
                PipaContainsInsensitive(&buf[pos], len, L"VEN_FSA0&DEV_4480")) {
                kind = PIPAUSBC_CHIP_FSA4480;
                break;
            }
            if (PipaContainsInsensitive(&buf[pos], len, L"PIPA5169") ||
                PipaContainsInsensitive(&buf[pos], len, L"VEN_PIPA&DEV_5169")) {
                kind = PIPAUSBC_CHIP_PS5169;
                break;
            }
            pos += len + 1;
        }
    }

    WdfObjectDelete(mem);
    return kind;
}

static PCWSTR PipaModeName(_In_ PIPAUSBC_MODE mode)
{
    switch (mode) {
    case PIPAUSBC_MODE_SAFE:
        return L"SAFE";
    case PIPAUSBC_MODE_USB_NORMAL:
        return L"USB_NORMAL";
    case PIPAUSBC_MODE_USB_FLIP:
        return L"USB_FLIP";
    case PIPAUSBC_MODE_USB_DP_2LANE_NORMAL:
        return L"USB_DP_2LANE_NORMAL";
    case PIPAUSBC_MODE_USB_DP_2LANE_FLIP:
        return L"USB_DP_2LANE_FLIP";
    case PIPAUSBC_MODE_DP_4LANE_NORMAL:
        return L"DP_4LANE_NORMAL";
    case PIPAUSBC_MODE_DP_4LANE_FLIP:
        return L"DP_4LANE_FLIP";
    case PIPAUSBC_MODE_AUDIO_ACCESSORY:
        return L"AUDIO_ACCESSORY";
    default:
        return L"UNKNOWN";
    }
}

static PCWSTR PipaChipName(_In_ PIPAUSBC_CHIP_KIND kind)
{
    switch (kind) {
    case PIPAUSBC_CHIP_FSA4480:
        return L"FSA4480";
    case PIPAUSBC_CHIP_PS5169:
        return L"PS5169";
    default:
        return L"UNKNOWN";
    }
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaSpbReadReg(_In_ PDEV_CTX c, _In_ UCHAR reg, _Out_ UCHAR *val)
{
    SPB_SEQ2 s;
    WDF_MEMORY_DESCRIPTOR in;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR got = 0;

    *val = 0;
    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&s, sizeof(s));
    SPB_TRANSFER_LIST_INIT(&s.list, 2);
    s.list.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &reg, 1);
    s.list.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, val, 1);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &s, sizeof(s));

    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(PIPAUSBC_SPB_TIMEOUT_MS);

    return WdfIoTargetSendIoctlSynchronously(c->spb, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &in, NULL, &opts, &got);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaSpbWriteReg(_In_ PDEV_CTX c, _In_ UCHAR reg, _In_ UCHAR val)
{
    UCHAR b[2];
    WDF_MEMORY_DESCRIPTOR m;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR n = 0;

    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    b[0] = reg;
    b[1] = val;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&m, b, sizeof(b));

    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(PIPAUSBC_SPB_TIMEOUT_MS);

    return WdfIoTargetSendWriteSynchronously(c->spb, NULL, &m, NULL, &opts, &n);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static ULONG PipaQueryDwordReg(_In_ WDFDEVICE dev, _In_ PCWSTR name, _In_ ULONG defaultVal)
{
    WDFKEY k;
    UNICODE_STRING n;
    ULONG val = defaultVal;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(dev, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        RtlInitUnicodeString(&n, name);
        if (!NT_SUCCESS(WdfRegistryQueryULong(k, &n, &val))) {
            val = defaultVal;
        }
        WdfRegistryClose(k);
    }
    return val;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaSaveDwordReg(_In_ WDFDEVICE dev, _In_ PCWSTR name, _In_ ULONG val)
{
    WDFKEY k;
    UNICODE_STRING n;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(dev, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }
    RtlInitUnicodeString(&n, name);
    (VOID)WdfRegistryAssignULong(k, &n, val);
    WdfRegistryClose(k);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaSaveStringReg(_In_ WDFDEVICE dev, _In_ PCWSTR name, _In_ PCWSTR val)
{
    WDFKEY k;
    UNICODE_STRING n;
    UNICODE_STRING v;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(dev, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }
    RtlInitUnicodeString(&n, name);
    RtlInitUnicodeString(&v, val);
    (VOID)WdfRegistryAssignUnicodeString(k, &n, &v);
    WdfRegistryClose(k);
}

static VOID PipaGetSnapshotRegList(_In_ PIPAUSBC_CHIP_KIND kind, _Out_writes_(8) UCHAR *regs)
{
    static const UCHAR fsaRegs[8] = {
        FSA4480_REG_DEVICE_ID,
        FSA4480_REG_SWITCH_SETTINGS,
        FSA4480_REG_SWITCH_SELECT,
        FSA4480_REG_SWITCH_STATUS0,
        FSA4480_REG_SWITCH_STATUS1,
        FSA4480_REG_OVP_INT_FLAG,
        FSA4480_REG_OVP_STATUS,
        FSA4480_REG_FUNCTION_ENABLE
    };
    static const UCHAR psRegs[8] = {
        PS5169_REG_CHIP_ID_L,
        PS5169_REG_CHIP_ID_H,
        PS5169_REG_CHIP_REV,
        PS5169_REG_MODE,
        PS5169_REG_EQ0,
        PS5169_REG_EQ1,
        PS5169_REG_AUX_CFG,
        PS5169_REG_CFG_A0
    };
    ULONG i;

    for (i = 0; i < 8u; i++) {
        regs[i] = (kind == PIPAUSBC_CHIP_PS5169) ? psRegs[i] : fsaRegs[i];
    }
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaRefreshSnapshotLocked(_In_ PDEV_CTX c)
{
    UCHAR regs[8];
    ULONG i;
    NTSTATUS firstErr = STATUS_SUCCESS;
    NTSTATUS st;

    if (c->chipKind == PIPAUSBC_CHIP_UNKNOWN) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    PipaGetSnapshotRegList(c->chipKind, regs);
    c->readOkMask = 0;
    RtlZeroMemory(c->regsSnapshot, sizeof(c->regsSnapshot));

    for (i = 0; i < 8u; i++) {
        st = PipaSpbReadReg(c, regs[i], &c->regsSnapshot[i]);
        if (NT_SUCCESS(st)) {
            c->readOkMask |= (1u << i);
        } else if (NT_SUCCESS(firstErr)) {
            firstErr = st;
        }
    }

    if (c->chipKind == PIPAUSBC_CHIP_FSA4480) {
        c->chipId = (ULONG)c->regsSnapshot[0];
    } else {
        c->chipId = ((ULONG)c->regsSnapshot[1] << 8) | (ULONG)c->regsSnapshot[0];
    }

    c->lastError = firstErr;
    return firstErr;
}

static VOID PipaFormatRegDump(
    _In_ PIPAUSBC_CHIP_KIND kind,
    _In_reads_(8) const UCHAR *vals,
    _Out_writes_(bufChars) WCHAR *buf,
    _In_ size_t bufChars
)
{
    UCHAR regs[8];

    PipaGetSnapshotRegList(kind, regs);
    (VOID)RtlStringCchPrintfW(
        buf,
        bufChars,
        L"%02X=%02X %02X=%02X %02X=%02X %02X=%02X %02X=%02X %02X=%02X %02X=%02X %02X=%02X",
        (unsigned int)regs[0], (unsigned int)vals[0],
        (unsigned int)regs[1], (unsigned int)vals[1],
        (unsigned int)regs[2], (unsigned int)vals[2],
        (unsigned int)regs[3], (unsigned int)vals[3],
        (unsigned int)regs[4], (unsigned int)vals[4],
        (unsigned int)regs[5], (unsigned int)vals[5],
        (unsigned int)regs[6], (unsigned int)vals[6],
        (unsigned int)regs[7], (unsigned int)vals[7]);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaFlushStateToRegistry(_In_ WDFDEVICE dev, _In_ PDEV_CTX c)
{
    PIPAUSBC_CHIP_KIND kind;
    ULONG chipId;
    ULONG mode;
    ULONG okMask;
    ULONG lastNotify;
    ULONG notifyCount;
    ULONG lastErr;
    ULONG audioModeVal;
    UCHAR snap[8];
    WCHAR dump[96];

    WdfWaitLockAcquire(c->lock, NULL);
    kind = c->chipKind;
    chipId = c->chipId;
    mode = (ULONG)c->currentMode;
    okMask = c->readOkMask;
    lastNotify = c->lastNotifyCode;
    notifyCount = c->notifyCount;
    lastErr = (ULONG)c->lastError;
    audioModeVal = (ULONG)c->audioMode;
    RtlCopyMemory(snap, c->regsSnapshot, sizeof(snap));
    WdfWaitLockRelease(c->lock);

    PipaFormatRegDump(kind, snap, dump, RTL_NUMBER_OF(dump));

    PipaSaveDwordReg(dev, L"UsbCChipKind", (ULONG)kind);
    PipaSaveStringReg(dev, L"UsbCChipName", PipaChipName(kind));
    PipaSaveDwordReg(dev, L"UsbCChipId", chipId);
    PipaSaveDwordReg(dev, L"UsbCMode", mode);
    PipaSaveStringReg(dev, L"UsbCModeName", PipaModeName((PIPAUSBC_MODE)mode));
    PipaSaveStringReg(dev, L"UsbCRegDump", dump);
    PipaSaveDwordReg(dev, L"UsbCReadOkMask", okMask);
    PipaSaveDwordReg(dev, L"UsbCLastNotify", lastNotify);
    PipaSaveDwordReg(dev, L"UsbCNotifyCount", notifyCount);
    PipaSaveDwordReg(dev, L"UsbCLastError", lastErr);
    if (kind == PIPAUSBC_CHIP_FSA4480) {
        PipaSaveDwordReg(dev, L"UsbCAudioMode", audioModeVal);
    }
}

static VOID PipaGetFsa4480AudioRegs(
    _In_ PIPAUSBC_AUDIO_MODE audioMode,
    _Out_ UCHAR *enableVal,
    _Out_ UCHAR *selectVal
)
{
    switch (audioMode) {
    case PIPAUSBC_AUDIO_OMTP:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB |
                             FSA4480_ENABLE_SENSE | FSA4480_ENABLE_MIC | FSA4480_ENABLE_AGND);
        *selectVal = FSA4480_SEL_AUDIO_OMTP;
        break;
    case PIPAUSBC_AUDIO_HEADPHONES_ONLY:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB |
                             FSA4480_ENABLE_SENSE | FSA4480_ENABLE_AGND);
        *selectVal = FSA4480_SEL_AUDIO_HP_ONLY;
        break;
    case PIPAUSBC_AUDIO_CTIA:
    default:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB |
                             FSA4480_ENABLE_SENSE | FSA4480_ENABLE_MIC | FSA4480_ENABLE_AGND);
        *selectVal = FSA4480_SEL_AUDIO_CTIA;
        break;
    }
}

static VOID PipaGetFsa4480ModeRegs(_In_ PIPAUSBC_MODE mode, _Out_ UCHAR *enableVal, _Out_ UCHAR *selectVal)
{
    switch (mode) {
    case PIPAUSBC_MODE_SAFE:
        *enableVal = FSA4480_ENABLE_DEVICE;
        *selectVal = FSA4480_SEL_USB;
        break;
    case PIPAUSBC_MODE_USB_NORMAL:
    case PIPAUSBC_MODE_USB_FLIP:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB);
        *selectVal = FSA4480_SEL_USB;
        break;
    case PIPAUSBC_MODE_USB_DP_2LANE_NORMAL:
    case PIPAUSBC_MODE_DP_4LANE_NORMAL:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_SBU | FSA4480_ENABLE_USB);
        *selectVal = FSA4480_SEL_USB;
        break;
    case PIPAUSBC_MODE_USB_DP_2LANE_FLIP:
    case PIPAUSBC_MODE_DP_4LANE_FLIP:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_SBU | FSA4480_ENABLE_USB);
        *selectVal = (UCHAR)(FSA4480_SEL_USB | FSA4480_SEL_SBU_REVERSE);
        break;
    case PIPAUSBC_MODE_AUDIO_ACCESSORY:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB |
                             FSA4480_ENABLE_SENSE | FSA4480_ENABLE_MIC | FSA4480_ENABLE_AGND);
        *selectVal = FSA4480_SEL_AUDIO_CTIA;
        break;
    default:
        *enableVal = (UCHAR)(FSA4480_ENABLE_DEVICE | FSA4480_ENABLE_USB);
        *selectVal = FSA4480_SEL_USB;
        break;
    }
}

static UCHAR PipaGetPs5169ModeReg(_In_ PIPAUSBC_MODE mode)
{
    switch (mode) {
    case PIPAUSBC_MODE_SAFE:
    case PIPAUSBC_MODE_AUDIO_ACCESSORY:
        return PS5169_MODE_SAFE;
    case PIPAUSBC_MODE_USB_NORMAL:
        return PS5169_MODE_USB_NORMAL;
    case PIPAUSBC_MODE_USB_FLIP:
        return PS5169_MODE_USB_FLIP;
    case PIPAUSBC_MODE_USB_DP_2LANE_NORMAL:
        return PS5169_MODE_USB_DP_2LANE_NORM;
    case PIPAUSBC_MODE_USB_DP_2LANE_FLIP:
        return PS5169_MODE_USB_DP_2LANE_FLIP;
    case PIPAUSBC_MODE_DP_4LANE_NORMAL:
        return PS5169_MODE_DP_4LANE_NORM;
    case PIPAUSBC_MODE_DP_4LANE_FLIP:
        return PS5169_MODE_DP_4LANE_FLIP;
    default:
        return PS5169_MODE_USB_NORMAL;
    }
}

static BOOLEAN PipaIsDpMode(_In_ PIPAUSBC_MODE mode)
{
    return (BOOLEAN)(mode == PIPAUSBC_MODE_USB_DP_2LANE_NORMAL ||
                     mode == PIPAUSBC_MODE_USB_DP_2LANE_FLIP ||
                     mode == PIPAUSBC_MODE_DP_4LANE_NORMAL ||
                     mode == PIPAUSBC_MODE_DP_4LANE_FLIP);
}

static PIPAUSBC_MODE PipaInferPs5169Mode(_In_ UCHAR reg40, _In_ BOOLEAN allowSafe)
{
    switch (reg40) {
    case PS5169_MODE_SAFE:
        return allowSafe ? PIPAUSBC_MODE_SAFE : PIPAUSBC_MODE_USB_NORMAL;
    case PS5169_MODE_USB_NORMAL:
        return PIPAUSBC_MODE_USB_NORMAL;
    case PS5169_MODE_USB_FLIP:
        return PIPAUSBC_MODE_USB_FLIP;
    case PS5169_MODE_USB_DP_2LANE_NORM:
        return PIPAUSBC_MODE_USB_DP_2LANE_NORMAL;
    case PS5169_MODE_USB_DP_2LANE_FLIP:
        return PIPAUSBC_MODE_USB_DP_2LANE_FLIP;
    case PS5169_MODE_DP_4LANE_NORM:
        return PIPAUSBC_MODE_DP_4LANE_NORMAL;
    case PS5169_MODE_DP_4LANE_FLIP:
        return PIPAUSBC_MODE_DP_4LANE_FLIP;
    default:
        return PIPAUSBC_MODE_USB_NORMAL;
    }
}

static PIPAUSBC_MODE PipaInferFsa4480Mode(
    _In_ UCHAR r04,
    _In_ UCHAR r05,
    _In_ ULONG readOkMask,
    _In_ BOOLEAN allowSafe
)
{
    if ((readOkMask & 0x06u) != 0x06u) {
        return PIPAUSBC_MODE_USB_NORMAL;
    }
    if ((r04 & (FSA4480_ENABLE_SENSE | FSA4480_ENABLE_MIC | FSA4480_ENABLE_AGND)) != 0u) {
        return PIPAUSBC_MODE_AUDIO_ACCESSORY;
    }
    if ((r04 & FSA4480_ENABLE_SBU) == FSA4480_ENABLE_SBU) {
        return ((r05 & FSA4480_SEL_SBU_REVERSE) != 0u)
            ? PIPAUSBC_MODE_USB_DP_2LANE_FLIP
            : PIPAUSBC_MODE_USB_DP_2LANE_NORMAL;
    }
    if (allowSafe && (r04 & FSA4480_ENABLE_USB) == 0u) {
        return PIPAUSBC_MODE_SAFE;
    }
    return PIPAUSBC_MODE_USB_NORMAL;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaSavePs5169EqRegsLocked(_Inout_ PDEV_CTX c)
{
    ULONG i;
    UCHAR val;
    NTSTATUS st;

    if (c->chipKind != PIPAUSBC_CHIP_PS5169 || !c->hwReady || c->spb == NULL) {
        return;
    }

    for (i = 0; i < PS5169_EQ_REG_COUNT; i++) {
        UCHAR bit = (UCHAR)(1u << i);
        val = 0u;
        st = PipaSpbReadReg(c, g_Ps5169EqRegs[i], &val);
        if (NT_SUCCESS(st)) {
            if (val != 0u || (c->eqCustomizedMask & bit) != 0u) {
                c->savedEqRegs[i] = val;
                c->savedEqValidMask |= bit;
            } else {
                c->savedEqRegs[i] = 0u;
                c->savedEqValidMask &= (UCHAR)(~bit);
            }
        }
    }
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaRestorePs5169EqRegsLocked(_Inout_ PDEV_CTX c)
{
    ULONG i;
    NTSTATUS firstErr = STATUS_SUCCESS;
    NTSTATUS st;
    UCHAR cur;

    if (c->chipKind != PIPAUSBC_CHIP_PS5169 || !c->hwReady || c->spb == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    for (i = 0; i < PS5169_EQ_REG_COUNT; i++) {
        UCHAR bit = (UCHAR)(1u << i);
        if ((c->savedEqValidMask & bit) == 0u) {
            continue;
        }
        if (c->savedEqRegs[i] == 0u && (c->eqCustomizedMask & bit) == 0u) {
            continue;
        }

        cur = 0u;
        if (!NT_SUCCESS(PipaSpbReadReg(c, g_Ps5169EqRegs[i], &cur)) || cur != c->savedEqRegs[i]) {
            st = PipaSpbWriteReg(c, g_Ps5169EqRegs[i], c->savedEqRegs[i]);
            if (!NT_SUCCESS(st) && NT_SUCCESS(firstErr)) {
                firstErr = st;
            }
        }
    }

    return firstErr;
}

static VOID PipaUsbcRegisterPeer(_In_ PDEV_CTX c)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&g_PeerLock, &oldIrql);
    (VOID)InterlockedExchange(&c->peerActive, 1);
    if (c->chipKind == PIPAUSBC_CHIP_FSA4480) {
        g_FsaPeer = c;
    } else if (c->chipKind == PIPAUSBC_CHIP_PS5169) {
        g_PsPeer = c;
    }
    KeReleaseSpinLock(&g_PeerLock, oldIrql);
}

static VOID PipaUsbcUnregisterPeer(_In_ PDEV_CTX c)
{
    KIRQL oldIrql;

    KeAcquireSpinLock(&g_PeerLock, &oldIrql);
    (VOID)InterlockedExchange(&c->peerActive, 0);
    if (g_FsaPeer == c) {
        g_FsaPeer = NULL;
    }
    if (g_PsPeer == c) {
        g_PsPeer = NULL;
    }
    KeReleaseSpinLock(&g_PeerLock, oldIrql);
}

/* Caller holds no locks and runs at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaUsbcSignalPeerModeSync(_In_ PIPAUSBC_MODE mode)
{
    KIRQL oldIrql;
    WDFDEVICE peerDev = NULL;
    PDEV_CTX peer;

    if ((ULONG)mode >= (ULONG)PIPAUSBC_MODE_MAX) {
        return;
    }

    KeAcquireSpinLock(&g_PeerLock, &oldIrql);
    peer = g_PsPeer;
    if (peer != NULL &&
        InterlockedCompareExchange(&peer->peerActive, 0, 0) != 0 &&
        peer->device != NULL &&
        peer->modeSyncWorkItem != NULL) {
        peerDev = peer->device;
        WdfObjectReference(peerDev);
    }
    KeReleaseSpinLock(&g_PeerLock, oldIrql);

    if (peerDev != NULL) {
        peer = GetCtx(peerDev);
        (VOID)InterlockedExchange(&peer->pendingSyncMode, (LONG)mode);
        (VOID)InterlockedExchange(&peer->modeSyncPending, 1);
        WdfWorkItemEnqueue(peer->modeSyncWorkItem);
        WdfObjectDereference(peerDev);
    }
}

/* Caller holds no locks and runs at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN PipaUsbcQueryFsaPeerMode(_Out_ PIPAUSBC_MODE *modeOut)
{
    KIRQL oldIrql;
    WDFDEVICE peerDev = NULL;
    PDEV_CTX peer;
    BOOLEAN haveMode = FALSE;

    *modeOut = PIPAUSBC_MODE_USB_NORMAL;

    KeAcquireSpinLock(&g_PeerLock, &oldIrql);
    peer = g_FsaPeer;
    if (peer != NULL &&
        InterlockedCompareExchange(&peer->peerActive, 0, 0) != 0 &&
        peer->device != NULL) {
        peerDev = peer->device;
        WdfObjectReference(peerDev);
    }
    KeReleaseSpinLock(&g_PeerLock, oldIrql);

    if (peerDev != NULL) {
        peer = GetCtx(peerDev);
        WdfWaitLockAcquire(peer->lock, NULL);
        if (peer->modeInitialized && (ULONG)peer->currentMode < (ULONG)PIPAUSBC_MODE_MAX) {
            *modeOut = peer->currentMode;
            haveMode = TRUE;
        }
        WdfWaitLockRelease(peer->lock);
        WdfObjectDereference(peerDev);
    }

    return haveMode;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaApplyModeLocked(_In_ PDEV_CTX c, _In_ PIPAUSBC_MODE mode)
{
    NTSTATUS st = STATUS_SUCCESS;

    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }
    if ((ULONG)mode >= (ULONG)PIPAUSBC_MODE_MAX) {
        return STATUS_INVALID_PARAMETER;
    }

    if (c->chipKind == PIPAUSBC_CHIP_FSA4480) {
        UCHAR en = 0;
        UCHAR sel = 0;
        UCHAR curEn = 0;
        UCHAR curSel = 0;
        BOOLEAN haveCur;

        if (mode == PIPAUSBC_MODE_AUDIO_ACCESSORY) {
            PIPAUSBC_AUDIO_MODE am = (c->audioMode != PIPAUSBC_AUDIO_OFF) ? c->audioMode : PIPAUSBC_AUDIO_CTIA;
            PipaGetFsa4480AudioRegs(am, &en, &sel);
        } else {
            PipaGetFsa4480ModeRegs(mode, &en, &sel);
        }
        haveCur = NT_SUCCESS(PipaSpbReadReg(c, FSA4480_REG_SWITCH_SETTINGS, &curEn)) &&
                  NT_SUCCESS(PipaSpbReadReg(c, FSA4480_REG_SWITCH_SELECT, &curSel));

        /* Break-before-make only when switch routing or enable bits actually change. */
        if (!haveCur || curEn != en || curSel != sel) {
            st = PipaSpbWriteReg(c, FSA4480_REG_SWITCH_SETTINGS, FSA4480_ENABLE_DEVICE);
            if (!NT_SUCCESS(st)) {
                c->lastError = st;
                return st;
            }
            st = PipaSpbWriteReg(c, FSA4480_REG_SWITCH_SELECT, sel);
            if (!NT_SUCCESS(st)) {
                c->lastError = st;
                return st;
            }
            if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                LARGE_INTEGER d; d.QuadPart = -550LL;
                (VOID)KeDelayExecutionThread(KernelMode, FALSE, &d);
            } else {
                KeStallExecutionProcessor(50);
            }
            st = PipaSpbWriteReg(c, FSA4480_REG_SWITCH_SETTINGS, en);
            if (!NT_SUCCESS(st)) {
                c->lastError = st;
                return st;
            }
        }
    } else if (c->chipKind == PIPAUSBC_CHIP_PS5169) {
        UCHAR target40 = PipaGetPs5169ModeReg(mode);
        UCHAR targetA0 = PipaIsDpMode(mode) ? PS5169_AUX_ENABLE : PS5169_AUX_DISABLE;
        UCHAR targetA1 = PipaIsDpMode(mode) ? PS5169_HPD_HIGH : PS5169_HPD_LOW;
        UCHAR cur40 = 0;
        UCHAR curA0 = 0;
        UCHAR curA1 = 0;
        BOOLEAN haveCur40 = NT_SUCCESS(PipaSpbReadReg(c, PS5169_REG_MODE, &cur40));
        BOOLEAN haveCurA0 = NT_SUCCESS(PipaSpbReadReg(c, PS5169_REG_CFG_A0, &curA0));
        BOOLEAN haveCurA1 = NT_SUCCESS(PipaSpbReadReg(c, PS5169_REG_CFG_A1, &curA1));

        /* Break-before-make when switching between active USB3 / DP 2-lane / DP 4-lane / flip modes */
        if (!haveCur40 || cur40 != target40) {
            if (!haveCur40 || cur40 != PS5169_MODE_SAFE) {
                (VOID)PipaSpbWriteReg(c, PS5169_REG_CFG_A1, PS5169_HPD_LOW);
                st = PipaSpbWriteReg(c, PS5169_REG_MODE, PS5169_MODE_SAFE);
                if (!NT_SUCCESS(st)) {
                    c->lastError = st;
                    return st;
                }
                if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                    LARGE_INTEGER d; d.QuadPart = -1000LL;
                    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &d);
                } else {
                    KeStallExecutionProcessor(50);
                }
            }

            st = PipaSpbWriteReg(c, PS5169_REG_CFG_A0, targetA0);
            if (!NT_SUCCESS(st)) {
                c->lastError = st;
                return st;
            }

            if (target40 != PS5169_MODE_SAFE) {
                st = PipaSpbWriteReg(c, PS5169_REG_MODE, target40);
                if (!NT_SUCCESS(st)) {
                    c->lastError = st;
                    return st;
                }
            }

            st = PipaSpbWriteReg(c, PS5169_REG_CFG_A1, targetA1);
            if (!NT_SUCCESS(st)) {
                c->lastError = st;
                return st;
            }
        } else {
            /* Keep AUX and HPD aligned even when mode register 0x40 already matches */
            if (!haveCurA0 || curA0 != targetA0) {
                st = PipaSpbWriteReg(c, PS5169_REG_CFG_A0, targetA0);
                if (!NT_SUCCESS(st)) {
                    c->lastError = st;
                    return st;
                }
            }
            if (!haveCurA1 || curA1 != targetA1) {
                st = PipaSpbWriteReg(c, PS5169_REG_CFG_A1, targetA1);
                if (!NT_SUCCESS(st)) {
                    c->lastError = st;
                    return st;
                }
            }
        }
        c->hpdAsserted = PipaIsDpMode(mode);
    } else {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    c->currentMode = mode;
    c->modeInitialized = TRUE;
    c->lastError = STATUS_SUCCESS;
    (VOID)PipaRefreshSnapshotLocked(c);
    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaSetPs5169HpdLocked(_In_ PDEV_CTX c, _In_ PIPAUSBC_HPD_STATE hpdState)
{
    NTSTATUS st;
    LARGE_INTEGER delay;

    if (c->chipKind != PIPAUSBC_CHIP_PS5169) {
        return STATUS_NOT_SUPPORTED;
    }
    if (!c->hwReady || c->spb == NULL || !c->inD0) {
        return STATUS_DEVICE_NOT_READY;
    }

    switch (hpdState) {
    case PIPAUSBC_HPD_LOW:
        st = PipaSpbWriteReg(c, PS5169_REG_CFG_A1, PS5169_HPD_LOW);
        if (NT_SUCCESS(st)) {
            c->hpdAsserted = FALSE;
        }
        break;
    case PIPAUSBC_HPD_HIGH:
        if (!PipaIsDpMode(c->currentMode)) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        st = PipaSpbWriteReg(c, PS5169_REG_CFG_A0, PS5169_AUX_ENABLE);
        if (NT_SUCCESS(st)) {
            st = PipaSpbWriteReg(c, PS5169_REG_CFG_A1, PS5169_HPD_HIGH);
        }
        if (NT_SUCCESS(st)) {
            c->hpdAsserted = TRUE;
        }
        break;
    case PIPAUSBC_HPD_IRQ_PULSE:
        if (!PipaIsDpMode(c->currentMode)) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        st = PipaSpbWriteReg(c, PS5169_REG_CFG_A1, PS5169_HPD_LOW);
        if (!NT_SUCCESS(st)) {
            break;
        }
        if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
            delay.QuadPart = -10000LL; /* 1 ms IRQ_HPD pulse (DP spec: 0.5..1.0 ms) */
            (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
        } else {
            KeStallExecutionProcessor(50);
        }
        st = PipaSpbWriteReg(c, PS5169_REG_CFG_A1, PS5169_HPD_HIGH);
        if (NT_SUCCESS(st)) {
            c->hpdAsserted = TRUE;
        }
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    c->lastError = st;
    if (NT_SUCCESS(st)) {
        (VOID)PipaRefreshSnapshotLocked(c);
    }
    return st;
}

static BOOLEAN PipaIsRegReadable(_In_ PIPAUSBC_CHIP_KIND kind, _In_ UCHAR reg)
{
    if (kind == PIPAUSBC_CHIP_FSA4480) {
        return (BOOLEAN)(reg <= FSA4480_MAX_REGISTER);
    }
    if (kind == PIPAUSBC_CHIP_PS5169) {
        return TRUE;
    }
    return FALSE;
}

static BOOLEAN PipaIsRegWritable(_In_ PIPAUSBC_CHIP_KIND kind, _In_ UCHAR reg, _In_ UCHAR val)
{
    if (kind == PIPAUSBC_CHIP_FSA4480) {
        if (reg == FSA4480_REG_SWITCH_SELECT) {
            /* Bit 7 of SWITCH_SELECT is reserved ("Do Not Use"). */
            return (BOOLEAN)((val & 0x80u) == 0u);
        }
        if (reg == FSA4480_REG_OVP_INT_MASK ||
            reg == FSA4480_REG_SWITCH_SETTINGS ||
            reg == FSA4480_REG_FUNCTION_ENABLE ||
            (reg >= FSA4480_REG_SLOW_L && reg <= FSA4480_REG_DELAY_L_AGND)) {
            return TRUE;
        }
        return FALSE;
    }

    if (kind == PIPAUSBC_CHIP_PS5169) {
        switch (reg) {
        case PS5169_REG_MODE:
        case PS5169_REG_EQ0:
        case PS5169_REG_EQ1:
        case PS5169_REG_EQ2:
        case PS5169_REG_EQ4:
        case PS5169_REG_EQ_DP0:
        case PS5169_REG_EQ_DP1:
        case PS5169_REG_AUX_CFG:
        case PS5169_REG_CFG_A0:
        case PS5169_REG_CFG_A1:
            return TRUE;
        default:
            return FALSE;
        }
    }

    return FALSE;
}

static BOOLEAN PipaMapAcpiNotifyToMode(_In_ ULONG notifyCode, _Out_ PIPAUSBC_MODE *modeOut)
{
    switch (notifyCode) {
    case 0x00u:
    case 0x80u:
    case 0x01u:
    case 0x81u:
        *modeOut = PIPAUSBC_MODE_USB_NORMAL;
        return TRUE;
    case 0x02u:
    case 0x82u:
        *modeOut = PIPAUSBC_MODE_USB_FLIP;
        return TRUE;
    case 0x03u:
    case 0x83u:
        *modeOut = PIPAUSBC_MODE_USB_DP_2LANE_NORMAL;
        return TRUE;
    case 0x04u:
    case 0x84u:
        *modeOut = PIPAUSBC_MODE_USB_DP_2LANE_FLIP;
        return TRUE;
    case 0x05u:
    case 0x85u:
        *modeOut = PIPAUSBC_MODE_DP_4LANE_NORMAL;
        return TRUE;
    case 0x06u:
    case 0x86u:
        *modeOut = PIPAUSBC_MODE_DP_4LANE_FLIP;
        return TRUE;
    case 0x07u:
    case 0x87u:
        *modeOut = PIPAUSBC_MODE_AUDIO_ACCESSORY;
        return TRUE;
    default:
        *modeOut = PIPAUSBC_MODE_USB_NORMAL;
        return FALSE;
    }
}

_IRQL_requires_max_(DISPATCH_LEVEL)
static VOID PipaUsbcAcpiNotifyCallback(
    _In_ PVOID NotificationContext,
    _In_ ULONG NotifyCode
)
{
    PDEV_CTX c = (PDEV_CTX)NotificationContext;

    if (c == NULL || c->notifyWorkItem == NULL) {
        return;
    }

    InterlockedExchange(&c->pendingNotifyCode, (LONG)NotifyCode);
    InterlockedExchange(&c->notifyPending, 1);
    WdfWorkItemEnqueue(c->notifyWorkItem);
}

_Use_decl_annotations_
VOID PipaUsbcModeSyncWorkItem(WDFWORKITEM workItem)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(workItem);
    PDEV_CTX c = GetCtx(dev);
    PIPAUSBC_MODE targetMode;
    NTSTATUS st = STATUS_SUCCESS;
    BOOLEAN applied = FALSE;
    BOOLEAN autoEnabled = FALSE;

    if (InterlockedExchange(&c->modeSyncPending, 0) == 0) {
        return;
    }
    targetMode = (PIPAUSBC_MODE)InterlockedCompareExchange(&c->pendingSyncMode, 0, 0);
    if ((ULONG)targetMode >= (ULONG)PIPAUSBC_MODE_MAX) {
        return;
    }

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->chipKind == PIPAUSBC_CHIP_PS5169 &&
        (c->enableAutoMode != 0u ||
         targetMode == PIPAUSBC_MODE_AUDIO_ACCESSORY ||
         targetMode == PIPAUSBC_MODE_SAFE)) {
        autoEnabled = TRUE;
        if (!c->inD0 || !c->hwReady || c->spb == NULL) {
            c->currentMode = targetMode;
            c->modeInitialized = TRUE;
            if (c->hasSavedSuspendState) {
                c->savedMode = targetMode;
            }
            st = STATUS_DEVICE_NOT_READY;
        } else {
            st = PipaApplyModeLocked(c, targetMode);
            applied = TRUE;
        }
    }
    WdfWaitLockRelease(c->lock);

    if (applied) {
        PipaFlushStateToRegistry(dev, c);
    }
    if (autoEnabled) {
        LOG("peer modeSync target=%lu (%ws) applied=%u st=0x%08X",
            (ULONG)targetMode, PipaModeName(targetMode), (unsigned int)applied, st);
    }
}

_Use_decl_annotations_
VOID PipaUsbcNotifyWorkItem(WDFWORKITEM workItem)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(workItem);
    PDEV_CTX c = GetCtx(dev);
    ULONG code;
    PIPAUSBC_MODE targetMode = PIPAUSBC_MODE_USB_NORMAL;
    PIPAUSBC_MODE syncMode = PIPAUSBC_MODE_USB_NORMAL;
    BOOLEAN mapped;
    BOOLEAN syncPeer = FALSE;
    NTSTATUS st = STATUS_SUCCESS;

    if (InterlockedExchange(&c->notifyPending, 0) == 0) {
        return;
    }
    code = (ULONG)InterlockedCompareExchange(&c->pendingNotifyCode, 0, 0);
    mapped = PipaMapAcpiNotifyToMode(code, &targetMode);

    WdfWaitLockAcquire(c->lock, NULL);
    c->notifyCount++;
    c->lastNotifyCode = code;
    if (c->hwReady && c->spb && c->inD0) {
        if (c->enableAutoMode != 0u && c->chipKind == PIPAUSBC_CHIP_FSA4480 && mapped) {
            st = PipaApplyModeLocked(c, targetMode);
            if (NT_SUCCESS(st)) {
                syncMode = c->currentMode;
                syncPeer = TRUE;
            }
        } else {
            st = PipaRefreshSnapshotLocked(c);
        }
    } else {
        if (c->enableAutoMode != 0u && c->chipKind == PIPAUSBC_CHIP_FSA4480 && mapped) {
            c->currentMode = targetMode;
            c->modeInitialized = TRUE;
            c->pendingPeerSync = TRUE;
        }
        st = STATUS_DEVICE_NOT_READY;
    }
    WdfWaitLockRelease(c->lock);

    PipaFlushStateToRegistry(dev, c);
    if (syncPeer) {
        PipaUsbcSignalPeerModeSync(syncMode);
    }
    LOG("ACPI notify 0x%02lX mapped=%u mode=%lu st=0x%08X",
        code, (unsigned int)mapped, (ULONG)targetMode, st);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;

    KeInitializeSpinLock(&g_PeerLock);
    WDF_DRIVER_CONFIG_INIT(&cfg, PipaUsbcDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS PipaUsbcDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES wiAttrs;
    WDF_OBJECT_ATTRIBUTES queueAttrs;
    WDF_WORKITEM_CONFIG wiCfg;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE dev;
    PDEV_CTX c;
    NTSTATUS st;
    DECLARE_CONST_UNICODE_STRING(symMain, PIPAUSBC_NT_DEVICE_SYMLINK);
    DECLARE_CONST_UNICODE_STRING(symFsa, PIPAUSBC_NT_FSA_SYMLINK);
    DECLARE_CONST_UNICODE_STRING(symPs, PIPAUSBC_NT_PS_SYMLINK);

    UNREFERENCED_PARAMETER(drv);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_PIPAUSBC);
    WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PipaUsbcPrepareHardware;
    pnp.EvtDeviceReleaseHardware = PipaUsbcReleaseHardware;
    pnp.EvtDeviceD0Entry = PipaUsbcD0Entry;
    pnp.EvtDeviceD0Exit = PipaUsbcD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, DEV_CTX);
    devAttrs.EvtCleanupCallback = PipaUsbcDeviceCleanup;
    devAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfDeviceCreate(&init, &devAttrs, &dev);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    c = GetCtx(dev);
    c->device = dev;
    c->chipKind = PipaIdentifyChip(dev);
    c->currentMode = PIPAUSBC_MODE_USB_NORMAL;
    c->savedMode = PIPAUSBC_MODE_USB_NORMAL;
    c->lastNotifyCode = PIPAUSBC_NO_NOTIFY;
    c->enableAutoMode = 1u;
    c->allowRegWrite = 1u;
    c->lastError = STATUS_SUCCESS;

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = dev;
    st = WdfWaitLockCreate(&lockAttrs, &c->lock);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWaitLockCreate failed st=0x%08X", st);
        return st;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, PipaUsbcNotifyWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = dev;
    st = WdfWorkItemCreate(&wiCfg, &wiAttrs, &c->notifyWorkItem);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWorkItemCreate(notify) failed st=0x%08X", st);
        return st;
    }

    WDF_WORKITEM_CONFIG_INIT(&wiCfg, PipaUsbcModeSyncWorkItem);
    wiCfg.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&wiAttrs);
    wiAttrs.ParentObject = dev;
    st = WdfWorkItemCreate(&wiCfg, &wiAttrs, &c->modeSyncWorkItem);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWorkItemCreate(modeSync) failed st=0x%08X", st);
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchSequential);
    qc.EvtIoDeviceControl = PipaUsbcEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttrs);
    queueAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &queueAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) {
        LOG("WdfIoQueueCreate failed st=0x%08X", st);
        return st;
    }

    if (c->chipKind == PIPAUSBC_CHIP_FSA4480) {
        st = WdfDeviceCreateSymbolicLink(dev, &symFsa);
        if (!NT_SUCCESS(st)) {
            LOG("CreateSymbolicLink(PipaUsbCFsa) st=0x%08X", st);
        }
    } else if (c->chipKind == PIPAUSBC_CHIP_PS5169) {
        st = WdfDeviceCreateSymbolicLink(dev, &symPs);
        if (!NT_SUCCESS(st)) {
            LOG("CreateSymbolicLink(PipaUsbCPs) st=0x%08X", st);
        }
    }

    st = WdfDeviceCreateSymbolicLink(dev, &symMain);
    if (!NT_SUCCESS(st)) {
        /* Second device instance leaves the shared primary symlink to the first instance. */
        LOG("CreateSymbolicLink(PipaUsbC) chip=%ws st=0x%08X", PipaChipName(c->chipKind), st);
    }

    st = WdfDeviceCreateDeviceInterface(dev, &PIPAUSBC_GUID_DEVINTERFACE, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateDeviceInterface failed st=0x%08X", st);
    }

    LOG("DeviceAdd chip=%ws (%lu)", PipaChipName(c->chipKind), (ULONG)c->chipKind);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID PipaUsbcDeviceCleanup(WDFOBJECT obj)
{
    WDFDEVICE dev = (WDFDEVICE)obj;
    PDEV_CTX c = GetCtx(dev);

    PipaUsbcUnregisterPeer(c);

    if (c->acpiNotifyRegistered && c->acpiIf.UnregisterForDeviceNotifications != NULL) {
        c->acpiIf.UnregisterForDeviceNotifications(c->acpiIf.Context);
        c->acpiNotifyRegistered = FALSE;
    }
    if (c->acpiIfAcquired && c->acpiIf.InterfaceDereference != NULL) {
        c->acpiIf.InterfaceDereference(c->acpiIf.Context);
        c->acpiIfAcquired = FALSE;
    }
}

_Use_decl_annotations_
NTSTATUS PipaUsbcPrepareHardware(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    ULONG i;
    ULONG autoMode;
    ULONG allowWrite;
    NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_IO_TARGET_OPEN_PARAMS op;
    UNICODE_STRING path;
    ACPI_INTERFACE_STANDARD2 acpiIf;
    DECLARE_UNICODE_STRING_SIZE(buf, RESOURCE_HUB_PATH_SIZE);

    UNREFERENCED_PARAMETER(raw);

    if (c->chipKind == PIPAUSBC_CHIP_UNKNOWN) {
        c->chipKind = PipaIdentifyChip(dev);
    }
    if (c->chipKind == PIPAUSBC_CHIP_UNKNOWN) {
        LOG("unknown ACPI Hardware ID");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    c->haveConn = FALSE;
    for (i = 0; i < WdfCmResourceListGetCount(xl); i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xl, i);
        if (r->Type == CmResourceTypeConnection &&
            r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            c->conn.LowPart = r->u.Connection.IdLowPart;
            c->conn.HighPart = r->u.Connection.IdHighPart;
            c->haveConn = TRUE;
            break;
        }
    }
    if (!c->haveConn) {
        LOG("chip=%ws: no I2C connection resource", PipaChipName(c->chipKind));
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    st = RESOURCE_HUB_CREATE_PATH_FROM_ID(&buf, c->conn.LowPart, c->conn.HighPart);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    path = buf;
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = dev;
    st = WdfIoTargetCreate(dev, &a, &c->spb);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&op, &path, GENERIC_READ | GENERIC_WRITE);
    st = WdfIoTargetOpen(c->spb, &op);
    LOG("chip=%ws open SPB target st=0x%08X", PipaChipName(c->chipKind), st);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(c->spb);
        c->spb = NULL;
        return st;
    }

    autoMode = PipaQueryDwordReg(dev, L"EnableAutoMode", 1u);
    allowWrite = PipaQueryDwordReg(dev, L"AllowRegWrite", 1u);

    WdfWaitLockAcquire(c->lock, NULL);
    c->enableAutoMode = (autoMode != 0u) ? 1u : 0u;
    c->allowRegWrite = (allowWrite != 0u) ? 1u : 0u;
    c->hwReady = TRUE;
    c->lastError = STATUS_SUCCESS;
    WdfWaitLockRelease(c->lock);

    /* Register optional ACPI Notify handler for CFSA (UCP0.CCOT -> Notify(\_SB.CFSA, ...)). */
    if (c->chipKind == PIPAUSBC_CHIP_FSA4480 && !c->acpiIfAcquired) {
        RtlZeroMemory(&acpiIf, sizeof(acpiIf));
        st = WdfFdoQueryForInterface(
            dev,
            &PIPAUSBC_GUID_ACPI_INTERFACE_STANDARD2,
            (PINTERFACE)&acpiIf,
            sizeof(acpiIf),
            1,
            NULL);
        if (NT_SUCCESS(st)) {
            if (acpiIf.RegisterForDeviceNotifications != NULL) {
                st = acpiIf.RegisterForDeviceNotifications(
                    acpiIf.Context,
                    PipaUsbcAcpiNotifyCallback,
                    c);
                if (NT_SUCCESS(st)) {
                    c->acpiIf = acpiIf;
                    c->acpiIfAcquired = TRUE;
                    c->acpiNotifyRegistered = TRUE;
                    LOG("registered ACPI Notify handler for %ws", PipaChipName(c->chipKind));
                } else {
                    LOG("RegisterForDeviceNotifications failed st=0x%08X", st);
                    if (acpiIf.InterfaceDereference != NULL) {
                        acpiIf.InterfaceDereference(acpiIf.Context);
                    }
                }
            } else if (acpiIf.InterfaceDereference != NULL) {
                acpiIf.InterfaceDereference(acpiIf.Context);
            }
        } else {
            LOG("ACPI_INTERFACE_STANDARD2 unavailable for %ws st=0x%08X", PipaChipName(c->chipKind), st);
        }
    }

    PipaUsbcRegisterPeer(c);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaUsbcReleaseHardware(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    WDFIOTARGET spb;

    UNREFERENCED_PARAMETER(xl);

    PipaUsbcUnregisterPeer(c);

    if (c->acpiNotifyRegistered && c->acpiIf.UnregisterForDeviceNotifications != NULL) {
        c->acpiIf.UnregisterForDeviceNotifications(c->acpiIf.Context);
        c->acpiNotifyRegistered = FALSE;
    }
    if (c->acpiIfAcquired && c->acpiIf.InterfaceDereference != NULL) {
        c->acpiIf.InterfaceDereference(c->acpiIf.Context);
        c->acpiIfAcquired = FALSE;
    }

    if (c->notifyWorkItem != NULL) {
        WdfWorkItemFlush(c->notifyWorkItem);
    }
    if (c->modeSyncWorkItem != NULL) {
        WdfWorkItemFlush(c->modeSyncWorkItem);
    }

    WdfWaitLockAcquire(c->lock, NULL);
    c->hwReady = FALSE;
    c->inD0 = FALSE;
    spb = c->spb;
    c->spb = NULL;
    WdfWaitLockRelease(c->lock);

    if (spb != NULL) {
        WdfIoTargetClose(spb);
        WdfObjectDelete(spb);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaUsbcD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PDEV_CTX c = GetCtx(dev);
    NTSTATUS snapSt;
    NTSTATUS eqSt = STATUS_SUCCESS;
    NTSTATUS applySt = STATUS_SUCCESS;
    PIPAUSBC_MODE initMode = PIPAUSBC_MODE_USB_NORMAL;
    PIPAUSBC_MODE peerMode = PIPAUSBC_MODE_USB_NORMAL;
    PIPAUSBC_MODE syncMode = PIPAUSBC_MODE_USB_NORMAL;
    BOOLEAN havePeerMode = FALSE;
    BOOLEAN wasInitialized;
    BOOLEAN syncPeer = FALSE;
    PIPAUSBC_CHIP_KIND kind;
    ULONG chipId;
    ULONG modeVal;
    ULONG okMask;

    UNREFERENCED_PARAMETER(prev);

    if (c->chipKind == PIPAUSBC_CHIP_PS5169) {
        havePeerMode = PipaUsbcQueryFsaPeerMode(&peerMode);
    }

    WdfWaitLockAcquire(c->lock, NULL);

    c->inD0 = TRUE;
    wasInitialized = c->modeInitialized;
    snapSt = PipaRefreshSnapshotLocked(c);

    if (c->chipKind == PIPAUSBC_CHIP_PS5169 && c->hasSavedSuspendState) {
        c->currentMode = c->savedMode;
        c->modeInitialized = TRUE;
        if (c->hwReady && c->spb != NULL) {
            eqSt = PipaRestorePs5169EqRegsLocked(c);
            applySt = PipaApplyModeLocked(c, c->currentMode);
            if (NT_SUCCESS(applySt)) {
                c->hasSavedSuspendState = FALSE;
            }
        } else {
            applySt = STATUS_DEVICE_NOT_READY;
        }
        if (!NT_SUCCESS(eqSt) && NT_SUCCESS(applySt)) {
            c->lastError = eqSt;
        }
    } else if (c->chipKind == PIPAUSBC_CHIP_FSA4480 && c->hasSavedSuspendState) {
        /* If an ACPI Notify updated currentMode while in D3 (pendingPeerSync), keep it; else restore savedMode */
        if (!c->pendingPeerSync) {
            c->currentMode = c->savedMode;
        }
        c->modeInitialized = TRUE;
        if (c->hwReady && c->spb != NULL) {
            applySt = PipaApplyModeLocked(c, c->currentMode);
            if (NT_SUCCESS(applySt)) {
                c->hasSavedSuspendState = FALSE;
            }
        } else {
            applySt = STATUS_DEVICE_NOT_READY;
        }
        if (c->enableAutoMode != 0u && c->pendingPeerSync && NT_SUCCESS(applySt)) {
            c->pendingPeerSync = FALSE;
            syncMode = c->currentMode;
            syncPeer = TRUE;
        }
    } else {
        if (!c->modeInitialized) {
            if (c->chipKind == PIPAUSBC_CHIP_FSA4480) {
                initMode = PipaInferFsa4480Mode(
                    c->regsSnapshot[1],
                    c->regsSnapshot[2],
                    c->readOkMask,
                    FALSE);
            } else if (c->chipKind == PIPAUSBC_CHIP_PS5169) {
                if (c->enableAutoMode != 0u && havePeerMode) {
                    initMode = peerMode;
                } else if ((c->readOkMask & (1u << 3)) != 0u) {
                    initMode = PipaInferPs5169Mode(c->regsSnapshot[3], FALSE);
                } else {
                    initMode = PIPAUSBC_MODE_USB_NORMAL;
                }
            }

            c->currentMode = initMode;
            c->modeInitialized = TRUE;
        }

        if (c->enableAutoMode != 0u && NT_SUCCESS(snapSt)) {
            applySt = PipaApplyModeLocked(c, c->currentMode);
        }

        if (c->chipKind == PIPAUSBC_CHIP_FSA4480 &&
            c->enableAutoMode != 0u &&
            c->modeInitialized &&
            (!wasInitialized || c->pendingPeerSync)) {
            c->pendingPeerSync = FALSE;
            syncMode = c->currentMode;
            syncPeer = TRUE;
        }
    }

    kind = c->chipKind;
    chipId = c->chipId;
    modeVal = (ULONG)c->currentMode;
    okMask = c->readOkMask;

    WdfWaitLockRelease(c->lock);

    PipaFlushStateToRegistry(dev, c);
    if (syncPeer) {
        PipaUsbcSignalPeerModeSync(syncMode);
    }

    LOG("D0Entry chip=%ws id=0x%04lX mode=%lu okmask=0x%02lX snapSt=0x%08X eqSt=0x%08X applySt=0x%08X",
        PipaChipName(kind),
        chipId,
        modeVal,
        okMask,
        snapSt,
        eqSt,
        applySt);

    return STATUS_SUCCESS; /* never fail start on transient I2C errors so diagnostics stay readable */
}

_Use_decl_annotations_
NTSTATUS PipaUsbcD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE targetState)
{
    PDEV_CTX c = GetCtx(dev);
    PIPAUSBC_CHIP_KIND kind;
    PIPAUSBC_MODE savedMode;
    NTSTATUS st = STATUS_SUCCESS;

    WdfWaitLockAcquire(c->lock, NULL);
    c->inD0 = FALSE;
    kind = c->chipKind;
    if (kind == PIPAUSBC_CHIP_PS5169 && c->hwReady && c->spb != NULL) {
        if (!c->modeInitialized) {
            UCHAR cur40 = 0u;
            if (NT_SUCCESS(PipaSpbReadReg(c, PS5169_REG_MODE, &cur40))) {
                c->currentMode = PipaInferPs5169Mode(cur40, FALSE);
            }
            c->modeInitialized = TRUE;
        }
        c->savedMode = c->currentMode;
        c->hasSavedSuspendState = TRUE;
        PipaSavePs5169EqRegsLocked(c);
        (VOID)PipaSpbWriteReg(c, PS5169_REG_CFG_A1, PS5169_HPD_LOW);
        (VOID)PipaSpbWriteReg(c, PS5169_REG_CFG_A0, PS5169_AUX_DISABLE);
        st = PipaSpbWriteReg(c, PS5169_REG_MODE, PS5169_MODE_SAFE);
        c->hpdAsserted = FALSE;
        c->lastError = st;
    } else if (kind == PIPAUSBC_CHIP_FSA4480 && c->modeInitialized) {
        c->savedMode = c->currentMode;
        c->hasSavedSuspendState = TRUE;
    }
    savedMode = c->savedMode;
    WdfWaitLockRelease(c->lock);

    if (c->notifyWorkItem != NULL) {
        WdfWorkItemFlush(c->notifyWorkItem);
    }
    if (c->modeSyncWorkItem != NULL) {
        WdfWorkItemFlush(c->modeSyncWorkItem);
    }

    LOG("D0Exit chip=%ws target=%d savedMode=%lu st=0x%08X",
        PipaChipName(kind),
        (int)targetState,
        (ULONG)savedMode,
        st);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID PipaUsbcEvtIoDeviceControl(
    WDFQUEUE queue,
    WDFREQUEST request,
    size_t outputBufferLength,
    size_t inputBufferLength,
    ULONG ioControlCode
)
{
    WDFDEVICE dev = WdfIoQueueGetDevice(queue);
    PDEV_CTX c = GetCtx(dev);
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    size_t info = 0;

    UNREFERENCED_PARAMETER(outputBufferLength);
    UNREFERENCED_PARAMETER(inputBufferLength);

    switch (ioControlCode) {
    case IOCTL_PIPAUSBC_GET_STATUS: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPAUSBC_STATUS snap;

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAUSBC_STATUS), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPAUSBC_STATUS)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        RtlZeroMemory(&snap, sizeof(snap));
        WdfWaitLockAcquire(c->lock, NULL);
        if (c->hwReady && c->spb != NULL) {
            (VOID)PipaRefreshSnapshotLocked(c);
        }
        snap.ChipKind = (ULONG)c->chipKind;
        snap.ChipId = c->chipId;
        snap.Mode = (ULONG)c->currentMode;
        snap.LastNotifyCode = c->lastNotifyCode;
        snap.NotifyCount = c->notifyCount;
        snap.EnableAutoMode = c->enableAutoMode;
        snap.HwReady = c->hwReady ? 1u : 0u;
        snap.LastError = (ULONG)c->lastError;
        RtlCopyMemory(snap.Regs, c->regsSnapshot, sizeof(snap.Regs));
        WdfWaitLockRelease(c->lock);

        RtlCopyMemory(outBuf, &snap, sizeof(snap));
        info = sizeof(snap);
        st = STATUS_SUCCESS;
        break;
    }

    case IOCTL_PIPAUSBC_SET_MODE: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        ULONG want;
        BOOLEAN syncPeer = FALSE;
        PIPAUSBC_MODE syncMode = PIPAUSBC_MODE_USB_NORMAL;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        want = *(const ULONG *)inBuf;
        if (want >= (ULONG)PIPAUSBC_MODE_MAX) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        st = PipaApplyModeLocked(c, (PIPAUSBC_MODE)want);
        if (NT_SUCCESS(st) && c->chipKind == PIPAUSBC_CHIP_FSA4480 && c->enableAutoMode != 0u) {
            syncMode = c->currentMode;
            syncPeer = TRUE;
        }
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st)) {
            PipaFlushStateToRegistry(dev, c);
            if (syncPeer) {
                PipaUsbcSignalPeerModeSync(syncMode);
            }
        } else {
            LOG("IOCTL set mode=%lu failed st=0x%08X", want, st);
        }
        break;
    }

    case IOCTL_PIPAUSBC_READ_REG: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        PIPAUSBC_REG_IO req;
        PIPAUSBC_REG_IO rsp;
        UCHAR val = 0;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(PIPAUSBC_REG_IO), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(PIPAUSBC_REG_IO)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        req = *(const PIPAUSBC_REG_IO *)inBuf;

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAUSBC_REG_IO), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPAUSBC_REG_IO)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (!PipaIsRegReadable(c->chipKind, req.Reg)) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            st = PipaSpbReadReg(c, req.Reg, &val);
            c->lastError = st;
        }
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st)) {
            RtlZeroMemory(&rsp, sizeof(rsp));
            rsp.Reg = req.Reg;
            rsp.Value = val;
            RtlCopyMemory(outBuf, &rsp, sizeof(rsp));
            info = sizeof(rsp);
        }
        break;
    }

    case IOCTL_PIPAUSBC_WRITE_REG: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        PIPAUSBC_REG_IO req;
        BOOLEAN syncPeer = FALSE;
        PIPAUSBC_MODE syncMode = PIPAUSBC_MODE_USB_NORMAL;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(PIPAUSBC_REG_IO), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(PIPAUSBC_REG_IO)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        req = *(const PIPAUSBC_REG_IO *)inBuf;

        WdfWaitLockAcquire(c->lock, NULL);
        if (c->allowRegWrite == 0u) {
            st = STATUS_ACCESS_DENIED;
        } else if (!PipaIsRegWritable(c->chipKind, req.Reg, req.Value)) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            st = PipaSpbWriteReg(c, req.Reg, req.Value);
            c->lastError = st;
            if (NT_SUCCESS(st)) {
                (VOID)PipaRefreshSnapshotLocked(c);
                if (c->chipKind == PIPAUSBC_CHIP_PS5169) {
                    if (req.Reg == PS5169_REG_MODE) {
                        c->currentMode = PipaInferPs5169Mode(req.Value, TRUE);
                        c->modeInitialized = TRUE;
                    } else if (req.Reg == PS5169_REG_CFG_A1) {
                        c->hpdAsserted = ((req.Value & PS5169_HPD_HIGH) != 0u) ? TRUE : FALSE;
                    } else {
                        ULONG eqIdx;
                        for (eqIdx = 0; eqIdx < PS5169_EQ_REG_COUNT; eqIdx++) {
                            if (req.Reg == g_Ps5169EqRegs[eqIdx]) {
                                UCHAR bit = (UCHAR)(1u << eqIdx);
                                c->savedEqRegs[eqIdx] = req.Value;
                                c->eqCustomizedMask |= bit;
                                c->savedEqValidMask |= bit;
                                break;
                            }
                        }
                    }
                } else if (c->chipKind == PIPAUSBC_CHIP_FSA4480 && c->enableAutoMode != 0u) {
                    if (req.Reg == FSA4480_REG_SWITCH_SETTINGS ||
                        req.Reg == FSA4480_REG_SWITCH_SELECT) {
                        PIPAUSBC_MODE prevMode = c->currentMode;
                        PIPAUSBC_MODE inferred = PipaInferFsa4480Mode(
                            c->regsSnapshot[1],
                            c->regsSnapshot[2],
                            c->readOkMask,
                            TRUE);
                        /* Preserve 4-lane DP if SBU stays enabled with matching orientation */
                        if (prevMode == PIPAUSBC_MODE_DP_4LANE_NORMAL &&
                            inferred == PIPAUSBC_MODE_USB_DP_2LANE_NORMAL) {
                            inferred = PIPAUSBC_MODE_DP_4LANE_NORMAL;
                        } else if (prevMode == PIPAUSBC_MODE_DP_4LANE_FLIP &&
                                   inferred == PIPAUSBC_MODE_USB_DP_2LANE_FLIP) {
                            inferred = PIPAUSBC_MODE_DP_4LANE_FLIP;
                        }
                        c->currentMode = inferred;
                        c->modeInitialized = TRUE;
                        syncMode = c->currentMode;
                        syncPeer = TRUE;
                    }
                }
            }
        }
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st)) {
            PipaFlushStateToRegistry(dev, c);
            if (syncPeer) {
                PipaUsbcSignalPeerModeSync(syncMode);
            }
        } else {
            LOG("IOCTL write reg=0x%02X val=0x%02X failed st=0x%08X",
                (unsigned int)req.Reg, (unsigned int)req.Value, st);
        }
        break;
    }

    case IOCTL_PIPAUSBC_SET_HPD: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        ULONG hpdState;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        hpdState = *(const ULONG *)inBuf;

        WdfWaitLockAcquire(c->lock, NULL);
        st = PipaSetPs5169HpdLocked(c, (PIPAUSBC_HPD_STATE)hpdState);
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st)) {
            PipaFlushStateToRegistry(dev, c);
        } else {
            LOG("IOCTL set HPD=%lu failed st=0x%08X", hpdState, st);
        }
        break;
    }

    case IOCTL_PIPAUSBC_SET_AUDIO_MODE: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        ULONG reqAudio;
        PIPAUSBC_MODE targetMode;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        reqAudio = *(const ULONG *)inBuf;
        if (reqAudio >= (ULONG)PIPAUSBC_AUDIO_MODE_MAX) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        if (c->chipKind != PIPAUSBC_CHIP_FSA4480) {
            st = STATUS_NOT_SUPPORTED;
            break;
        }

        targetMode = (reqAudio == (ULONG)PIPAUSBC_AUDIO_OFF)
            ? PIPAUSBC_MODE_USB_NORMAL
            : PIPAUSBC_MODE_AUDIO_ACCESSORY;

        /* Isolate peer PS5169 into SAFE before engaging analog audio switches */
        if (targetMode == PIPAUSBC_MODE_AUDIO_ACCESSORY) {
            PipaUsbcSignalPeerModeSync(PIPAUSBC_MODE_AUDIO_ACCESSORY);
        }

        WdfWaitLockAcquire(c->lock, NULL);
        c->audioMode = (PIPAUSBC_AUDIO_MODE)reqAudio;
        st = PipaApplyModeLocked(c, targetMode);
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st)) {
            PipaFlushStateToRegistry(dev, c);
            if (targetMode != PIPAUSBC_MODE_AUDIO_ACCESSORY) {
                PipaUsbcSignalPeerModeSync(targetMode);
            }
            LOG("IOCTL set audioMode=%lu -> mode=%ws", reqAudio, PipaModeName(targetMode));
        } else {
            LOG("IOCTL set audioMode=%lu failed st=0x%08X", reqAudio, st);
        }
        break;
    }

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(request, st, info);
}
