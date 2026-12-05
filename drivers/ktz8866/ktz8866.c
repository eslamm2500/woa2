/*
 * ktz8866.c - KMDF SPB client for the Kinetic KTZ8866 backlight on Xiaomi Pad 6 (pipa).
 * Bus: pipa i2c11 (\_SB.IC10, QUP1 SE3), 7-bit address 0x11 (from the stock DTB).
 *
 * Register map: Linux drivers/video/backlight/ktz8866.c.
 *
 * Features:
 * - Reads and logs chip registers at D0 (DbgPrint + device registry key "Ktz*").
 *   Does NOT re-initialize LCD bias rails (reg 0x09); UEFI already enabled them and
 *   keeping bias untouched avoids glitching Novatek NT36532 in-cell touch on screen off/wake.
 * - Configures smooth dimming ramp bits in BL_CFG2 (reg 0x03) on D0 entry (preserving lower
 *   control bits and bit 7) via optional REG_DWORD RampStepMs (default 512 ms -> code 9).
 * - Optional REG_DWORD GammaCurve (default 1) applies a perceptual quadratic curve over
 *   logical 1..2047 -> hardware DAC 1..2047 while preserving 0=off and 2047=max.
 * - Uses 500 ms synchronous SPB I2C timeouts so an I2C stall never wedges power callbacks.
 * - Subscribes to GUID_CONSOLE_DISPLAY_STATE via PoRegisterPowerSettingCallback:
 *   PowerMonitorOff (0): saves active brightness, zeroes 0x04/0x05 and clears BL_EN (bit 6 of 0x08).
 *   PowerMonitorOn  (1): restores saved active brightness (1..2047, default 1009 from registry).
 *   PowerMonitorDim (2): dims to min(active, max(64, active / 4)).
 * - Implements EvtDeviceD0Exit to cleanly switch backlight off on suspend/D3 (keeping 0x09 untouched).
 * - Exposes \DosDevices\PipaBacklight and GUID_DEVINTERFACE_PIPA_BACKLIGHT for runtime
 *   buffered IOCTL brightness query/set/registry-reload synchronized with WDFWAITLOCK.
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <spb.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "ktz8866_ioctl.h"

#define KTZ_DEVICE_ID           0x01u
#define KTZ_BL_CFG1             0x02u
#define KTZ_BL_CFG2             0x03u
#define KTZ_BRT_LSB             0x04u
#define KTZ_BRT_MSB             0x05u
#define KTZ_BL_EN               0x08u
#define KTZ_BIAS_CFG1           0x09u
#define KTZ_FLAG                0x0Fu

#define KTZ_BL_CFG2_RSVD_BIT    ((UCHAR)0x80u) /* bit 7 of reg 0x03 must remain 1 */
#define KTZ_BL_CFG2_RAMP_MASK   ((UCHAR)0x78u) /* bits [6:3] of reg 0x03: LED current ramp */
#define KTZ_BL_CFG2_LOWER_MASK  ((UCHAR)0x07u) /* bits [2:0] of reg 0x03: PWM hysteresis */
#define KTZ_BL_CFG2_RAMP_SHIFT  3u
#define KTZ_BL_CFG2_RAMP_MAX    15u

#define KTZ_BL_EN_BIT           ((UCHAR)0x40u) /* bit 6 of reg 0x08: master BL boost/sink enable */
#define KTZ_BL_SINKS_MASK       ((UCHAR)0x3Fu) /* bits [5:0] of reg 0x08: LED current sinks */
#define KTZ_DEFAULT_SINKS       ((UCHAR)0x1Fu) /* 5 LED sinks enabled on pipa */

#define KTZ_MAX_BRT             KTZ8866_MAX_BRIGHTNESS
#define KTZ_DEFAULT_BRT         KTZ8866_DEFAULT_BRIGHTNESS
#define KTZ_DIM_MIN_BRT         64u
#define KTZ_SPB_TIMEOUT_MS      500
#define KTZ_DEFAULT_GAMMA_CURVE 1u
#define KTZ_DEFAULT_RAMP_MS     512u
#define KTZ_DEFAULT_SYNC_WINBRT 1u
#define KTZ_WINBRT_MIN_FLOOR    20u

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "ktz8866: " fmt "\n", __VA_ARGS__)

/* GUID_CONSOLE_DISPLAY_STATE {6fe69556-704a-47a0-8f24-c28d936fda47} */
static const GUID KTZ_GUID_CONSOLE_DISPLAY_STATE = {
    0x6FE69556u, 0x704Au, 0x47A0u, { 0x8Fu, 0x24u, 0xC2u, 0x8Du, 0x93u, 0x6Fu, 0xDAu, 0x47u }
};

/* GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS {aded5e82-b909-4619-9949-f5d71dac0bcb} */
static const GUID KTZ_GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS = {
    0xADED5E82u, 0xB909u, 0x4619u, { 0x99u, 0x49u, 0xF5u, 0xD7u, 0x1Du, 0xACu, 0x0Bu, 0xCBu }
};

static const GUID KTZ_GUID_DEVINTERFACE_BACKLIGHT = GUID_DEVINTERFACE_PIPA_BACKLIGHT_INIT;

typedef struct _DEV_CTX {
    LARGE_INTEGER conn;
    BOOLEAN haveConn;
    WDFIOTARGET spb;
    WDFWAITLOCK lock;
    PVOID volatile powerCbHandle;
    PVOID volatile brightnessCbHandle;
    ULONG activeBrightness;
    ULONG currentBrightness;
    ULONG currentDac;
    ULONG displayState;
    ULONG rampStepMs;
    UCHAR rampCode;
    UCHAR blSinks;
    BOOLEAN blSinksKnown;
    BOOLEAN hwReady;
    BOOLEAN inD0;
    BOOLEAN userBlanked;
    BOOLEAN gammaCurve;
    BOOLEAN syncWindowsBrightness;
    BOOLEAN initialWinBrtSeen;
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD KtzDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP KtzDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE KtzPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE KtzRelease;
EVT_WDF_DEVICE_D0_ENTRY KtzD0Entry;
EVT_WDF_DEVICE_D0_EXIT KtzD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL KtzEvtIoDeviceControl;
POWER_SETTING_CALLBACK KtzPowerSettingCallback;

typedef struct _SEQ2 {
    SPB_TRANSFER_LIST list;
    SPB_TRANSFER_LIST_ENTRY second;
} SEQ2;

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS KtzRead(_In_ PDEV_CTX c, _In_ UCHAR reg, _Out_ UCHAR *val)
{
    SEQ2 s;
    WDF_MEMORY_DESCRIPTOR in;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR got = 0;

    *val = 0;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&s, sizeof(s));
    SPB_TRANSFER_LIST_INIT(&s.list, 2);
    s.list.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionToDevice, 0, &reg, 1);
    s.list.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(SpbTransferDirectionFromDevice, 0, val, 1);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &s, sizeof(s));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opt.Timeout = WDF_REL_TIMEOUT_IN_MS(KTZ_SPB_TIMEOUT_MS);
    return WdfIoTargetSendIoctlSynchronously(c->spb, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &in, NULL, &opt, &got);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS KtzWrite(_In_ PDEV_CTX c, _In_ UCHAR reg, _In_ UCHAR val)
{
    UCHAR b[2];
    WDF_MEMORY_DESCRIPTOR m;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR n = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    b[0] = reg;
    b[1] = val;
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&m, b, sizeof(b));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opt.Timeout = WDF_REL_TIMEOUT_IN_MS(KTZ_SPB_TIMEOUT_MS);
    return WdfIoTargetSendWriteSynchronously(c->spb, NULL, &m, NULL, &opt, &n);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID KtzSaveDword(_In_ WDFDEVICE d, _In_ PCWSTR name, _In_ ULONG v)
{
    WDFKEY k;
    UNICODE_STRING n;

    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(d, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }
    RtlInitUnicodeString(&n, name);
    (VOID)WdfRegistryAssignULong(k, &n, v);
    WdfRegistryClose(k);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static ULONG KtzQueryDwordReg(_In_ WDFDEVICE d, _In_ PCWSTR name, _In_ ULONG defVal)
{
    WDFKEY k;
    UNICODE_STRING n;
    ULONG val = defVal;

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(d, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        RtlInitUnicodeString(&n, name);
        if (!NT_SUCCESS(WdfRegistryQueryULong(k, &n, &val))) {
            val = defVal;
        }
        WdfRegistryClose(k);
    }
    return val;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static ULONG KtzQueryBrightnessReg(_In_ WDFDEVICE d)
{
    ULONG want = KtzQueryDwordReg(d, L"Brightness", KTZ_DEFAULT_BRT);

    if (want > KTZ_MAX_BRT) {
        want = KTZ_MAX_BRT;
    }
    if (want == 0) {
        want = 1; /* never blank the panel from registry startup */
    }
    return want;
}

static UCHAR KtzRampMsToCode(_In_ ULONG rampMs)
{
    UCHAR code;
    ULONG stepMs;

    if (rampMs == 0u) {
        return 0u;
    }
    code = 1u;
    stepMs = 2u;
    while (stepMs < rampMs && code < KTZ_BL_CFG2_RAMP_MAX) {
        stepMs <<= 1;
        code++;
    }
    return code;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID KtzLoadTunables(
    _In_ WDFDEVICE d,
    _Out_ BOOLEAN *gammaOut,
    _Out_ ULONG *rampMsOut,
    _Out_ UCHAR *rampCodeOut
)
{
    ULONG gammaRaw = KtzQueryDwordReg(d, L"GammaCurve", KTZ_DEFAULT_GAMMA_CURVE);
    ULONG rampMs = KtzQueryDwordReg(d, L"RampStepMs", KTZ_DEFAULT_RAMP_MS);

    *gammaOut = (gammaRaw != 0u) ? TRUE : FALSE;
    *rampMsOut = rampMs;
    *rampCodeOut = KtzRampMsToCode(rampMs);
}

static ULONG KtzMapBrightnessToDac(_In_ const DEV_CTX *c, _In_ ULONG brightness)
{
    ULONG dac;

    if (brightness == 0u) {
        return 0u;
    }
    if (brightness >= KTZ_MAX_BRT) {
        return KTZ_MAX_BRT;
    }
    if (!c->gammaCurve) {
        return brightness;
    }

    /* Perceptual quadratic mapping across 1..2047 while keeping 0=off and 2047=max. */
    dac = (ULONG)(((ULONGLONG)brightness * (ULONGLONG)brightness + (KTZ_MAX_BRT / 2u)) / KTZ_MAX_BRT);
    if (dac == 0u) {
        dac = 1u;
    } else if (dac > KTZ_MAX_BRT) {
        dac = KTZ_MAX_BRT;
    }
    return dac;
}

static ULONG KtzComputeDimBrightness(_In_ ULONG active)
{
    ULONG dim;

    if (active == 0) {
        return 0;
    }
    dim = active / 4u;
    if (dim < KTZ_DIM_MIN_BRT) {
        dim = KTZ_DIM_MIN_BRT;
    }
    if (dim > active) {
        dim = active;
    }
    return dim;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID KtzEnsureBlSinksLocked(_In_ PDEV_CTX c)
{
    UCHAR en = 0;

    if (c->blSinksKnown) {
        return;
    }
    if (NT_SUCCESS(KtzRead(c, KTZ_BL_EN, &en)) && (UCHAR)(en & KTZ_BL_SINKS_MASK) != 0) {
        c->blSinks = (UCHAR)(en & KTZ_BL_SINKS_MASK);
    } else {
        c->blSinks = KTZ_DEFAULT_SINKS;
    }
    c->blSinksKnown = TRUE;
}

/* Caller holds c->lock at PASSIVE_LEVEL. Preserves lower control bits and leaves reg 0x09 untouched. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS KtzConfigureRampLocked(
    _In_ PDEV_CTX c,
    _In_ BOOLEAN haveCfg2,
    _In_ UCHAR curCfg2,
    _Out_ UCHAR *appliedCfg2
)
{
    NTSTATUS st = STATUS_SUCCESS;
    UCHAR cfg2 = curCfg2;
    UCHAR targetCfg2;

    *appliedCfg2 = curCfg2;
    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (!haveCfg2) {
        st = KtzRead(c, KTZ_BL_CFG2, &cfg2);
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }

    targetCfg2 = (UCHAR)(KTZ_BL_CFG2_RSVD_BIT |
        (((UCHAR)(c->rampCode & 0x0Fu)) << KTZ_BL_CFG2_RAMP_SHIFT) |
        (cfg2 & KTZ_BL_CFG2_LOWER_MASK));
    *appliedCfg2 = targetCfg2;

    if (targetCfg2 != cfg2) {
        st = KtzWrite(c, KTZ_BL_CFG2, targetCfg2);
        if (!NT_SUCCESS(st)) {
            *appliedCfg2 = cfg2;
            return st;
        }
        LOG("BL_CFG2 updated 0x%02X -> 0x%02X (rampMs=%lu code=%lu)",
            cfg2, targetCfg2, c->rampStepMs, (ULONG)c->rampCode);
    }
    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS KtzSetHardwareLocked(_In_ PDEV_CTX c, _In_ ULONG brightness, _In_ BOOLEAN enable)
{
    NTSTATUS st;
    UCHAR blEnVal;

    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    KtzEnsureBlSinksLocked(c);

    if (enable && brightness > 0) {
        ULONG dac;

        if (brightness > KTZ_MAX_BRT) {
            brightness = KTZ_MAX_BRT;
        }
        dac = KtzMapBrightnessToDac(c, brightness);
        /* Write 11-bit brightness before asserting BL_EN so wake does not flash. */
        st = KtzWrite(c, KTZ_BRT_LSB, (UCHAR)(dac & 0x7u));
        if (!NT_SUCCESS(st)) {
            return st;
        }
        st = KtzWrite(c, KTZ_BRT_MSB, (UCHAR)((dac >> 3) & 0xFFu));
        if (!NT_SUCCESS(st)) {
            return st;
        }
        blEnVal = (UCHAR)(c->blSinks | KTZ_BL_EN_BIT);
        st = KtzWrite(c, KTZ_BL_EN, blEnVal);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        c->currentBrightness = brightness;
        c->currentDac = dac;
        return STATUS_SUCCESS;
    }

    /* Zero 11-bit brightness and gate BL_EN bit 6; leave reg 0x09 LCD bias untouched. */
    st = KtzWrite(c, KTZ_BRT_LSB, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = KtzWrite(c, KTZ_BRT_MSB, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    blEnVal = (UCHAR)(c->blSinks & (UCHAR)(~KTZ_BL_EN_BIT));
    st = KtzWrite(c, KTZ_BL_EN, blEnVal);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    c->currentBrightness = 0;
    c->currentDac = 0;
    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS KtzApplyDisplayStateLocked(_In_ PDEV_CTX c)
{
    ULONG target;

    if (!c->inD0) {
        return STATUS_SUCCESS;
    }

    if (c->displayState == (ULONG)PowerMonitorOff || c->userBlanked) {
        return KtzSetHardwareLocked(c, 0, FALSE);
    }

    if (c->displayState == (ULONG)PowerMonitorDim) {
        target = KtzComputeDimBrightness(c->activeBrightness);
        return KtzSetHardwareLocked(c, target, target > 0);
    }

    target = c->activeBrightness;
    if (target == 0) {
        target = KTZ_DEFAULT_BRT;
    }
    return KtzSetHardwareLocked(c, target, TRUE);
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, KtzDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS KtzDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES lockAttrs;
    WDF_OBJECT_ATTRIBUTES queueAttrs;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE dev;
    PDEV_CTX c;
    NTSTATUS st;
    DECLARE_CONST_UNICODE_STRING(symLink, KTZ8866_NT_DEVICE_SYMLINK);

    UNREFERENCED_PARAMETER(drv);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = KtzPrepare;
    pnp.EvtDeviceReleaseHardware = KtzRelease;
    pnp.EvtDeviceD0Entry = KtzD0Entry;
    pnp.EvtDeviceD0Exit = KtzD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, DEV_CTX);
    devAttrs.EvtCleanupCallback = KtzDeviceCleanup;
    devAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfDeviceCreate(&init, &devAttrs, &dev);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    c = GetCtx(dev);
    c->activeBrightness = KTZ_DEFAULT_BRT;
    c->displayState = (ULONG)PowerMonitorOn;
    c->blSinks = KTZ_DEFAULT_SINKS;
    c->gammaCurve = (KTZ_DEFAULT_GAMMA_CURVE != 0u) ? TRUE : FALSE;
    c->syncWindowsBrightness = (KTZ_DEFAULT_SYNC_WINBRT != 0u) ? TRUE : FALSE;
    c->initialWinBrtSeen = FALSE;
    c->rampStepMs = KTZ_DEFAULT_RAMP_MS;
    c->rampCode = KtzRampMsToCode(KTZ_DEFAULT_RAMP_MS);

    WDF_OBJECT_ATTRIBUTES_INIT(&lockAttrs);
    lockAttrs.ParentObject = dev;
    st = WdfWaitLockCreate(&lockAttrs, &c->lock);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWaitLockCreate failed st=0x%08X", st);
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchSequential);
    qc.EvtIoDeviceControl = KtzEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&queueAttrs);
    queueAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &queueAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) {
        LOG("WdfIoQueueCreate failed st=0x%08X", st);
        return st;
    }

    st = WdfDeviceCreateSymbolicLink(dev, &symLink);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateSymbolicLink failed st=0x%08X", st);
    }

    st = WdfDeviceCreateDeviceInterface(dev, &KTZ_GUID_DEVINTERFACE_BACKLIGHT, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateDeviceInterface failed st=0x%08X", st);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID KtzDeviceCleanup(WDFOBJECT obj)
{
    WDFDEVICE dev = (WDFDEVICE)obj;
    PDEV_CTX c = GetCtx(dev);
    PVOID cbHandle;
    PVOID brtHandle;

    cbHandle = InterlockedExchangePointer(&c->powerCbHandle, NULL);
    if (cbHandle && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        PoUnregisterPowerSettingCallback(cbHandle);
    }
    brtHandle = InterlockedExchangePointer(&c->brightnessCbHandle, NULL);
    if (brtHandle && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        PoUnregisterPowerSettingCallback(brtHandle);
    }
}

_Use_decl_annotations_
NTSTATUS KtzPrepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    ULONG i;
    ULONG initBrt;
    BOOLEAN gammaCurve;
    BOOLEAN syncWinBrt;
    ULONG rampStepMs;
    UCHAR rampCode;
    NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_IO_TARGET_OPEN_PARAMS op;
    UNICODE_STRING path;
    PVOID cbHandle = NULL;
    DECLARE_UNICODE_STRING_SIZE(buf, RESOURCE_HUB_PATH_SIZE);

    UNREFERENCED_PARAMETER(raw);

    c->haveConn = FALSE;
    c->blSinksKnown = FALSE;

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
        LOG("no I2C connection resource");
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
    LOG("open SPB target st=0x%08X", st);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(c->spb);
        c->spb = NULL;
        return st;
    }

    initBrt = KtzQueryBrightnessReg(dev);
    KtzLoadTunables(dev, &gammaCurve, &rampStepMs, &rampCode);
    syncWinBrt = (KtzQueryDwordReg(dev, L"SyncWindowsBrightness", KTZ_DEFAULT_SYNC_WINBRT) != 0u) ? TRUE : FALSE;

    WdfWaitLockAcquire(c->lock, NULL);
    c->inD0 = FALSE;
    c->activeBrightness = initBrt;
    c->currentBrightness = initBrt;
    c->displayState = (ULONG)PowerMonitorOn;
    c->userBlanked = FALSE;
    c->gammaCurve = gammaCurve;
    c->syncWindowsBrightness = syncWinBrt;
    c->initialWinBrtSeen = FALSE;
    c->rampStepMs = rampStepMs;
    c->rampCode = rampCode;
    c->hwReady = TRUE;
    WdfWaitLockRelease(c->lock);

    /* Never hold c->lock across PoRegisterPowerSettingCallback: it immediately
     * invokes KtzPowerSettingCallback synchronously on the calling thread. */
    if (!c->powerCbHandle) {
        st = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(dev),
            &KTZ_GUID_CONSOLE_DISPLAY_STATE,
            KtzPowerSettingCallback,
            dev,
            &cbHandle);
        if (NT_SUCCESS(st)) {
            PVOID prev = InterlockedCompareExchangePointer(&c->powerCbHandle, cbHandle, NULL);
            if (prev != NULL && cbHandle != NULL) {
                PoUnregisterPowerSettingCallback(cbHandle);
            }
        } else {
            LOG("PoRegisterPowerSettingCallback(DISPLAY_STATE) failed st=0x%08X", st);
        }
    }

    if (!c->brightnessCbHandle) {
        PVOID brtHandle = NULL;
        st = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(dev),
            &KTZ_GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS,
            KtzPowerSettingCallback,
            dev,
            &brtHandle);
        if (NT_SUCCESS(st)) {
            PVOID prev = InterlockedCompareExchangePointer(&c->brightnessCbHandle, brtHandle, NULL);
            if (prev != NULL && brtHandle != NULL) {
                PoUnregisterPowerSettingCallback(brtHandle);
            }
        } else {
            LOG("PoRegisterPowerSettingCallback(MONITOR_BRIGHTNESS) failed st=0x%08X", st);
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS KtzRelease(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    PVOID cbHandle;
    WDFIOTARGET spb;

    UNREFERENCED_PARAMETER(xl);

    /* Unregister without holding c->lock so an in-flight callback can finish cleanly. */
    cbHandle = InterlockedExchangePointer(&c->powerCbHandle, NULL);
    if (cbHandle) {
        PoUnregisterPowerSettingCallback(cbHandle);
    }
    cbHandle = InterlockedExchangePointer(&c->brightnessCbHandle, NULL);
    if (cbHandle) {
        PoUnregisterPowerSettingCallback(cbHandle);
    }

    WdfWaitLockAcquire(c->lock, NULL);
    c->inD0 = FALSE;
    c->hwReady = FALSE;
    spb = c->spb;
    c->spb = NULL;
    WdfWaitLockRelease(c->lock);

    if (spb) {
        WdfIoTargetClose(spb);
        WdfObjectDelete(spb);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS KtzD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PDEV_CTX c = GetCtx(dev);
    static const UCHAR regs[] = {
        KTZ_DEVICE_ID, KTZ_BL_CFG1, KTZ_BL_CFG2, KTZ_BRT_LSB,
        KTZ_BRT_MSB, KTZ_BL_EN, KTZ_BIAS_CFG1, KTZ_FLAG
    };
    UCHAR v[sizeof(regs)] = { 0 };
    UCHAR cfg2Applied = 0;
    BOOLEAN gammaCurve;
    ULONG i, okmask = 0, packed = 0;
    NTSTATUS st, first = STATUS_SUCCESS, setSt;

    UNREFERENCED_PARAMETER(prev);

    WdfWaitLockAcquire(c->lock, NULL);
    c->inD0 = TRUE;

    for (i = 0; i < sizeof(regs); i++) {
        st = KtzRead(c, regs[i], &v[i]);
        if (NT_SUCCESS(st)) {
            okmask |= 1u << i;
            if (regs[i] == KTZ_BL_EN && (UCHAR)(v[i] & KTZ_BL_SINKS_MASK) != 0) {
                c->blSinks = (UCHAR)(v[i] & KTZ_BL_SINKS_MASK);
                c->blSinksKnown = TRUE;
            }
        } else if (NT_SUCCESS(first)) {
            first = st;
        }
        LOG("reg 0x%02X = 0x%02X st=0x%08X", regs[i], v[i], st);
    }

    if ((okmask & (1u << 2)) != 0u) {
        (VOID)KtzConfigureRampLocked(c, TRUE, v[2], &cfg2Applied);
    } else {
        cfg2Applied = v[2];
    }

    packed = ((ULONG)v[4] << 3) | (v[3] & 7u);
    setSt = KtzApplyDisplayStateLocked(c);
    gammaCurve = c->gammaCurve;

    WdfWaitLockRelease(c->lock);

    KtzSaveDword(dev, L"KtzReadOkMask", okmask);
    KtzSaveDword(dev, L"KtzFirstError", (ULONG)first);
    KtzSaveDword(dev, L"KtzDeviceId", v[0]);
    KtzSaveDword(dev, L"KtzBlCfg2", cfg2Applied);
    KtzSaveDword(dev, L"KtzBlEn", v[5]);
    KtzSaveDword(dev, L"KtzBrightnessNow", packed);
    KtzSaveDword(dev, L"KtzGammaCurve", gammaCurve ? 1u : 0u);
    KtzSaveDword(dev, L"KtzLastSetStatus", (ULONG)setSt);
    LOG("id=0x%02X cfg2=0x%02X bl_en=0x%02X brightness=%lu gamma=%u okmask=0x%02X apply=0x%08X",
        v[0], cfg2Applied, v[5], packed, gammaCurve ? 1u : 0u, okmask, setSt);

    return STATUS_SUCCESS; /* never fail start: a dead I2C read must not take the device down */
}

_Use_decl_annotations_
NTSTATUS KtzD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    PDEV_CTX c = GetCtx(dev);
    NTSTATUS st = STATUS_SUCCESS;

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->hwReady && c->spb != NULL) {
        /* Switch backlight off on D0 exit while keeping reg 0x09 LCD bias untouched. */
        st = KtzSetHardwareLocked(c, 0u, FALSE);
    }
    c->inD0 = FALSE;
    WdfWaitLockRelease(c->lock);

    LOG("D0 exit -> D%d st=0x%08X", (int)target - 1, st);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS KtzPowerSettingCallback(
    LPCGUID SettingGuid,
    PVOID Value,
    ULONG ValueLength,
    PVOID Context
)
{
    WDFDEVICE dev = (WDFDEVICE)Context;
    PDEV_CTX c;
    ULONG newState;
    ULONG curBrt;
    ULONG activeBrt;
    NTSTATUS st;

    if (!dev || !SettingGuid || !Value || ValueLength < sizeof(ULONG)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (RtlCompareMemory(SettingGuid, &KTZ_GUID_VIDEO_CURRENT_MONITOR_BRIGHTNESS, sizeof(GUID)) == sizeof(GUID)) {
        ULONG pct;
        ULONG want;
        BOOLEAN doPersist = FALSE;

        if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
            return STATUS_INVALID_DEVICE_STATE;
        }
        c = GetCtx(dev);
        pct = *(const ULONG *)Value;
        if (pct > 100u) {
            pct = 100u;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->initialWinBrtSeen) {
            /* Skip the synchronous registration echo so boot-persisted Brightness stays intact. */
            c->initialWinBrtSeen = TRUE;
            WdfWaitLockRelease(c->lock);
            return STATUS_SUCCESS;
        }
        if (!c->syncWindowsBrightness || !c->hwReady || !c->spb) {
            WdfWaitLockRelease(c->lock);
            return STATUS_SUCCESS;
        }
        if (pct == 0u) {
            want = KTZ_WINBRT_MIN_FLOOR;
        } else if (pct >= 100u) {
            want = KTZ_MAX_BRT;
        } else {
            want = (ULONG)(((ULONGLONG)pct * (ULONGLONG)KTZ_MAX_BRT + 50u) / 100u);
            if (want < KTZ_WINBRT_MIN_FLOOR) {
                want = KTZ_WINBRT_MIN_FLOOR;
            }
        }
        c->userBlanked = FALSE;
        c->activeBrightness = want;
        st = KtzApplyDisplayStateLocked(c);
        doPersist = NT_SUCCESS(st) ? TRUE : FALSE;
        WdfWaitLockRelease(c->lock);

        if (doPersist) {
            KtzSaveDword(dev, L"Brightness", want);
        }
        LOG("win brightness -> %lu%% raw=%lu st=0x%08X", pct, want, st);
        return STATUS_SUCCESS;
    }

    if (RtlCompareMemory(SettingGuid, &KTZ_GUID_CONSOLE_DISPLAY_STATE, sizeof(GUID)) != sizeof(GUID)) {
        return STATUS_SUCCESS;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    c = GetCtx(dev);
    newState = *(const ULONG *)Value;

    WdfWaitLockAcquire(c->lock, NULL);
    /* Preserve active brightness before dimming/sleep; never overwrite it with 0 or dim level. */
    if (c->displayState == (ULONG)PowerMonitorOn && !c->userBlanked && c->currentBrightness > 0) {
        c->activeBrightness = c->currentBrightness;
    }
    if (c->displayState == (ULONG)PowerMonitorOff &&
        (newState == (ULONG)PowerMonitorOn || newState == (ULONG)PowerMonitorDim)) {
        c->userBlanked = FALSE;
    }
    c->displayState = newState;
    st = KtzApplyDisplayStateLocked(c);
    curBrt = c->currentBrightness;
    activeBrt = c->activeBrightness;
    WdfWaitLockRelease(c->lock);

    LOG("display state -> %lu brt=%lu active=%lu st=0x%08X", newState, curBrt, activeBrt, st);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID KtzEvtIoDeviceControl(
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

    UNREFERENCED_PARAMETER(inputBufferLength);

    switch (ioControlCode) {
    case IOCTL_KTZ8866_GET_BRIGHTNESS: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        KTZ8866_BRIGHTNESS_INFO snap;

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            WdfWaitLockRelease(c->lock);
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        snap.Brightness = c->currentBrightness;
        snap.ActiveBrightness = c->activeBrightness;
        snap.MaxBrightness = KTZ_MAX_BRT;
        snap.DisplayState = c->displayState;
        WdfWaitLockRelease(c->lock);

        if (outputBufferLength >= sizeof(KTZ8866_BRIGHTNESS_INFO)) {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(KTZ8866_BRIGHTNESS_INFO), &outBuf, &outLen);
            if (NT_SUCCESS(st) && outLen >= sizeof(snap)) {
                RtlCopyMemory(outBuf, &snap, sizeof(snap));
                info = sizeof(snap);
            }
        } else if (outputBufferLength == sizeof(ULONG)) {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(ULONG), &outBuf, &outLen);
            if (NT_SUCCESS(st) && outLen >= sizeof(ULONG)) {
                *(ULONG *)outBuf = snap.Brightness;
                info = sizeof(ULONG);
            }
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    }

    case IOCTL_KTZ8866_SET_BRIGHTNESS: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        ULONG want;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        want = *(const ULONG *)inBuf;
        if (want > KTZ_MAX_BRT) {
            want = KTZ_MAX_BRT;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            st = STATUS_DEVICE_NOT_READY;
        } else if (want == 0) {
            c->userBlanked = TRUE;
            st = KtzSetHardwareLocked(c, 0, FALSE);
        } else {
            c->userBlanked = FALSE;
            c->activeBrightness = want;
            st = KtzApplyDisplayStateLocked(c);
        }
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st) && want > 0) {
            KtzSaveDword(dev, L"Brightness", want);
        } else if (!NT_SUCCESS(st)) {
            LOG("IOCTL set brightness=%lu failed st=0x%08X", want, st);
        }
        break;
    }

    case IOCTL_KTZ8866_RELOAD_REGISTRY: {
        ULONG want = KtzQueryBrightnessReg(dev);
        BOOLEAN gammaCurve;
        ULONG rampStepMs;
        UCHAR rampCode;
        UCHAR cfg2Applied = 0;

        KtzLoadTunables(dev, &gammaCurve, &rampStepMs, &rampCode);

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            c->gammaCurve = gammaCurve;
            c->rampStepMs = rampStepMs;
            c->rampCode = rampCode;
            (VOID)KtzConfigureRampLocked(c, FALSE, 0u, &cfg2Applied);
            c->userBlanked = FALSE;
            c->activeBrightness = want;
            st = KtzApplyDisplayStateLocked(c);
        }
        WdfWaitLockRelease(c->lock);

        if (!NT_SUCCESS(st)) {
            LOG("IOCTL reload brightness=%lu failed st=0x%08X", want, st);
        }
        break;
    }

    case IOCTL_KTZ8866_GET_CONFIG: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        KTZ8866_CONFIG cfg;

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            WdfWaitLockRelease(c->lock);
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        cfg.GammaCurve = c->gammaCurve ? 1u : 0u;
        cfg.RampStepMs = c->rampStepMs;
        cfg.RampCode = (ULONG)c->rampCode;
        cfg.AppliedDac = c->currentDac;
        WdfWaitLockRelease(c->lock);

        if (outputBufferLength >= sizeof(KTZ8866_CONFIG)) {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(KTZ8866_CONFIG), &outBuf, &outLen);
            if (NT_SUCCESS(st) && outLen >= sizeof(cfg)) {
                RtlCopyMemory(outBuf, &cfg, sizeof(cfg));
                info = sizeof(cfg);
            }
        } else {
            st = STATUS_BUFFER_TOO_SMALL;
        }
        break;
    }

    case IOCTL_KTZ8866_SET_CONFIG: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        KTZ8866_SET_CONFIG_INPUT reqCfg;
        KTZ8866_CONFIG outCfg;
        BOOLEAN updateGamma = FALSE;
        BOOLEAN updateRamp = FALSE;
        BOOLEAN newGamma = FALSE;
        ULONG newRampMs = 0;
        UCHAR newRampCode = 0;
        UCHAR cfg2Applied = 0;
        BOOLEAN cfg2Written = FALSE;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(KTZ8866_SET_CONFIG_INPUT), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(KTZ8866_SET_CONFIG_INPUT)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        RtlCopyMemory(&reqCfg, inBuf, sizeof(reqCfg));
        if ((reqCfg.Flags & (KTZ8866_CFG_FLAG_GAMMA | KTZ8866_CFG_FLAG_RAMP_MS)) == 0u) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        updateGamma = ((reqCfg.Flags & KTZ8866_CFG_FLAG_GAMMA) != 0u) ? TRUE : FALSE;
        updateRamp = ((reqCfg.Flags & KTZ8866_CFG_FLAG_RAMP_MS) != 0u) ? TRUE : FALSE;
        if (updateGamma) {
            newGamma = (reqCfg.GammaCurve != 0u) ? TRUE : FALSE;
        }
        if (updateRamp) {
            newRampMs = reqCfg.RampStepMs;
            if (newRampMs > KTZ8866_MAX_RAMP_MS) {
                newRampMs = KTZ8866_MAX_RAMP_MS;
            }
            newRampCode = KtzRampMsToCode(newRampMs);
        }

        st = STATUS_SUCCESS;
        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            if (updateRamp) {
                ULONG prevRampMs = c->rampStepMs;
                UCHAR prevRampCode = c->rampCode;
                c->rampStepMs = newRampMs;
                c->rampCode = newRampCode;
                st = KtzConfigureRampLocked(c, FALSE, 0u, &cfg2Applied);
                if (NT_SUCCESS(st)) {
                    cfg2Written = TRUE;
                } else {
                    c->rampStepMs = prevRampMs;
                    c->rampCode = prevRampCode;
                }
            }
            if (NT_SUCCESS(st) && updateGamma) {
                BOOLEAN prevGamma = c->gammaCurve;
                c->gammaCurve = newGamma;
                st = KtzApplyDisplayStateLocked(c);
                if (!NT_SUCCESS(st)) {
                    c->gammaCurve = prevGamma;
                }
            }
            outCfg.GammaCurve = c->gammaCurve ? 1u : 0u;
            outCfg.RampStepMs = c->rampStepMs;
            outCfg.RampCode = (ULONG)c->rampCode;
            outCfg.AppliedDac = c->currentDac;
        }
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st)) {
            if (updateGamma) {
                KtzSaveDword(dev, L"GammaCurve", outCfg.GammaCurve);
                KtzSaveDword(dev, L"KtzGammaCurve", outCfg.GammaCurve);
            }
            if (updateRamp) {
                KtzSaveDword(dev, L"RampStepMs", outCfg.RampStepMs);
                if (cfg2Written) {
                    KtzSaveDword(dev, L"KtzBlCfg2", cfg2Applied);
                }
            }
            if (outputBufferLength >= sizeof(KTZ8866_CONFIG)) {
                PVOID outBuf = NULL;
                size_t outLen = 0;
                if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(KTZ8866_CONFIG), &outBuf, &outLen)) &&
                    outLen >= sizeof(outCfg)) {
                    RtlCopyMemory(outBuf, &outCfg, sizeof(outCfg));
                    info = sizeof(outCfg);
                }
            }
        } else {
            LOG("IOCTL set config flags=0x%08X failed st=0x%08X", reqCfg.Flags, st);
        }
        break;
    }

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(request, st, info);
}
