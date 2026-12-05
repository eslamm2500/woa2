/*
 * pipabatt.c - KMDF SPB client for the TI BQ25970 / Southchip SC8551 fast-charge pump
 *              on Xiaomi Pad 6 (pipa).
 *
 * Bus: pipa i2c16 (\_SB.I2C8 repurposed -> QUP2 SE2 @ 0x888000), 7-bit address 0x66.
 * ACPI ID: ACPI\PIPA2597, optional interrupt TLMM GPIO 68 (falling edge).
 *
 * Safety & Architecture:
 * - Safe-by-default on D0: forces CHG_EN = 0 (pump switching disabled) unless
 *   EnableFastChargePump = 1 is explicitly configured in registry.
 * - Programs exact pipa DTS OVP/OCP/thermal thresholds before enabling ADC telemetry.
 * - Synchronizes all SPB I2C transactions and cached state with WDFWAITLOCK at PASSIVE_LEVEL.
 * - Optional GpioInt 68 ISR performs zero I2C at DIRQL and queues EvtInterruptWorkItem;
 *   if no interrupt resource is present in ResourcesTranslated, falls back cleanly to a
 *   self-rearming timer -> WDFWORKITEM polling path.
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <spb.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "pipabatt_ioctl.h"

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "pipabatt: " fmt "\n", __VA_ARGS__)

/* TI BQ25970 / Southchip SC8551 I2C Register Map */
#define BQ_REG_BAT_OVP          0x00u
#define BQ_REG_BAT_OVP_ALM      0x01u
#define BQ_REG_BAT_OCP          0x02u
#define BQ_REG_BAT_OCP_ALM      0x03u
#define BQ_REG_BAT_UCP_ALM      0x04u
#define BQ_REG_AC_OVP           0x05u
#define BQ_REG_BUS_OVP          0x06u
#define BQ_REG_BUS_OVP_ALM      0x07u
#define BQ_REG_BUS_OCP          0x08u
#define BQ_REG_BUS_OCP_ALM      0x09u
#define BQ_REG_CONVERTER_STATE  0x0Au
#define BQ_REG_CONTROL          0x0Bu
#define BQ_REG_CHRG_CTRL        0x0Cu
#define BQ_REG_INT_STAT         0x0Du
#define BQ_REG_INT_FLAG         0x0Eu
#define BQ_REG_INT_MASK         0x0Fu
#define BQ_REG_FLT_STAT         0x10u
#define BQ_REG_FLT_FLAG         0x11u
#define BQ_REG_FLT_MASK         0x12u
#define BQ_REG_PART_INFO        0x13u
#define BQ_REG_ADC_CTRL         0x14u
#define BQ_REG_ADC_FN_DIS       0x15u
#define BQ_REG_IBUS_ADC1        0x16u
#define BQ_REG_IBUS_ADC0        0x17u
#define BQ_REG_VBUS_ADC1        0x18u
#define BQ_REG_VBUS_ADC0        0x19u
#define BQ_REG_VAC_ADC1         0x1Au
#define BQ_REG_VAC_ADC0         0x1Bu
#define BQ_REG_VOUT_ADC1        0x1Cu
#define BQ_REG_VOUT_ADC0        0x1Du
#define BQ_REG_VBAT_ADC1        0x1Eu
#define BQ_REG_VBAT_ADC0        0x1Fu
#define BQ_REG_IBAT_ADC1        0x20u
#define BQ_REG_IBAT_ADC0        0x21u
#define BQ_REG_TSBUS_ADC1       0x22u
#define BQ_REG_TSBUS_ADC0       0x23u
#define BQ_REG_TSBAT_ADC1       0x24u
#define BQ_REG_TSBAT_ADC0       0x25u
#define BQ_REG_TDIE_ADC1        0x26u
#define BQ_REG_TDIE_ADC0        0x27u
#define BQ_REG_TSBUS_FLT        0x28u
#define BQ_REG_TSBAT_FLT        0x29u
#define BQ_REG_TDIE_ALM         0x2Au
#define BQ_REG_REG_CTRL         0x2Bu
#define BQ_REG_BUS_OVP_UCP      0x2Cu
#define SC8551_REG_CTRL_EX      0x36u

#define BQ_MAX_REG_ADDR         0x3Fu
#define BQ_ADC_BLOCK_START      BQ_REG_IBUS_ADC1
#define BQ_ADC_BLOCK_LEN        18u /* 0x16..0x27: 9 channels * 2 bytes */

/* Register bitfields */
#define BQ_BAT_OVP_DIS          ((UCHAR)0x80u)
#define BQ_BAT_OVP_MASK         ((UCHAR)0x3Fu)
#define BQ_BAT_OVP_ALM_DIS      ((UCHAR)0x80u)
#define BQ_BAT_OVP_ALM_MASK     ((UCHAR)0x3Fu)
#define BQ_BAT_OCP_DIS          ((UCHAR)0x80u)
#define BQ_BAT_OCP_ALM_DIS      ((UCHAR)0x80u)
#define BQ_BAT_UCP_ALM_DIS      ((UCHAR)0x80u)
#define BQ_AC_OVP_MASK          ((UCHAR)0x07u)
#define BQ_AC_OVP_STAT_FLAG_MSK ((UCHAR)0xC0u)
#define BQ_BUS_OVP_MASK         ((UCHAR)0x7Fu)
#define BQ_BUS_OVP_ALM_DIS      ((UCHAR)0x80u)
#define BQ_BUS_OVP_ALM_MASK     ((UCHAR)0x7Fu)
#define BQ_BUS_OCP_DIS          ((UCHAR)0x80u)
#define BQ_BUS_OCP_MASK         ((UCHAR)0x0Fu)
#define BQ_BUS_OCP_ALM_DIS      ((UCHAR)0x80u)
#define BQ_BUS_OCP_ALM_MASK     ((UCHAR)0x7Fu)

#define BQ_CTL_REG_RST          ((UCHAR)0x80u)
#define BQ_CTL_WATCHDOG_DIS     ((UCHAR)0x04u)
#define BQ_CTL_WATCHDOG_MASK    ((UCHAR)0x03u)
#define BQ_CTL_WATCHDOG_30S     ((UCHAR)0x03u)

#define BQ_CHG_EN_BIT           ((UCHAR)0x80u)
#define BQ_CHG_TSBUS_DIS        ((UCHAR)0x04u)
#define BQ_CHG_TSBAT_DIS        ((UCHAR)0x02u)
#define BQ_CHG_TDIE_DIS         ((UCHAR)0x01u)

#define BQ_INT_MASK_ADC_DONE    ((UCHAR)0x01u) /* Prevent continuous ADC from spamming GpioInt */

#define BQ_PART_ID_MASK         ((UCHAR)0x0Fu)
#define BQ_PART_ID_BQ25970      ((UCHAR)0x08u)
#define BQ_PART_ID_SC8551       ((UCHAR)0x02u)
#define BQ_PART_ID_SC8551_ALT   ((UCHAR)0x01u)

#define BQ_ADC_EN_BIT           ((UCHAR)0x80u)
#define BQ_ADC_RATE_ONESHOT     ((UCHAR)0x40u)
#define BQ_ADC_AVG_BIT          ((UCHAR)0x20u)

/* Scaling constants (TI SLUSD72 / Southchip SC8551) */
#define BQ_BAT_OVP_BASE_MV      3500u
#define BQ_BAT_OVP_STEP_MV      25u
#define BQ_BAT_OVP_MAX_MV       5075u

#define BQ_BUS_OVP_BASE_MV      6000u
#define BQ_BUS_OVP_STEP_MV      50u
#define BQ_BUS_OVP_MAX_MV       12350u

#define BQ_BUS_OCP_BASE_MA      1000u
#define BQ_BUS_OCP_STEP_MA      250u
#define BQ_BUS_OCP_MAX_MA       4750u

#define BQ_BUS_OCP_ALM_BASE_MA  0u
#define BQ_BUS_OCP_ALM_STEP_MA  50u
#define BQ_BUS_OCP_ALM_MAX_MA   6350u

#define BQ_TDIE_ALM_BASE_C      25u
#define BQ_TDIE_ALM_MAX_C       150u

#define BQ_TS_DEFAULT_4P1_PCT       ((UCHAR)0x15u) /* 4.1% per pipa DTS */
#define BQ_SPB_TIMEOUT_MS           500u
#define BQ_MIN_POLL_MS              100u
#define BQ_MAX_POLL_MS              60000u
#define BQ_WDT_MAX_POLL_MS          10000u
#define BQ_CUTBACK_DIE_TEMP_CX10    850L  /* 85.0 C die temperature cutback */
#define BQ_CUTBACK_VBAT_MV          4450u /* 4.45 V battery voltage cutback */
#define BQ_CUTBACK_BATT_TEMP_CX10   450L  /* 45.0 C battery temperature cutback */
#define BQ_TAPER_BATT_TEMP_CX10     420L  /* 42.0 C battery temperature taper */
#define BQ_TAPER_DIE_TEMP_CX10      650L  /* 65.0 C die temperature taper */
#define BQ_TAPER_SOC_PCT            80u   /* 80% SoC fast-charge taper */
#define BQ_TAPER_VBAT_FALLBACK_MV   4300u /* Fallback VBAT taper when FG SoC unavailable */
#define BQ_TAPER_SOC_OCP_MA         2500u /* Tapered BUS OCP above 80% SoC */
#define BQ_TAPER_TEMP_OCP_MA        2000u /* Tapered BUS OCP above 42 C batt / 65 C die */
#define BQ_SOC_UNKNOWN              0xFFFFFFFFu

static const GUID PIPABATT_GUID_DEVINTERFACE = GUID_DEVINTERFACE_PIPA_BATT_INIT;

typedef struct _DEV_CTX {
    WDFDEVICE device;
    LARGE_INTEGER conn;
    BOOLEAN haveConn;
    WDFIOTARGET spb;
    WDFWAITLOCK lock;
    WDFINTERRUPT interrupt;
    BOOLEAN irqConnected;
    WDFTIMER pollTimer;
    WDFWORKITEM pollWorkItem;
    volatile LONG pollingActive;
    volatile LONG irqCount;
    BOOLEAN hwReady;
    BOOLEAN hwInitialized;
    BOOLEAN enableFastChargePump;
    ULONG pollIntervalMs;
    PIPABATT_TELEMETRY telemetry;
    WCHAR chipName[16];
    ULONG lastLoggedFaults;
    ULONG lastLoggedAlerts;
    BOOLEAN hasLoggedTelemetry;
    ULONG chargeLimitPct;
    ULONG chargeLimitBypass;
    BOOLEAN chargeLimitActive;
    ULONG policyState;
    ULONG fgSocPct;
    LONG fgBattTempCx10;
    BOOLEAN haveFgTelemetry;
    ULONG secondaryPumpMask;
    ULONG effectiveBusOcpMa;
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)

typedef struct _SEQ2 {
    SPB_TRANSFER_LIST list;
    SPB_TRANSFER_LIST_ENTRY second;
} SEQ2;

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PipaBattDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE PipaBattPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE PipaBattRelease;
EVT_WDF_DEVICE_D0_ENTRY PipaBattD0Entry;
EVT_WDF_DEVICE_D0_EXIT PipaBattD0Exit;
EVT_WDF_INTERRUPT_ISR PipaBattEvtInterruptIsr;
EVT_WDF_INTERRUPT_WORKITEM PipaBattEvtInterruptWorkItem;
EVT_WDF_TIMER PipaBattEvtTimer;
EVT_WDF_WORKITEM PipaBattPollWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PipaBattEvtIoDeviceControl;

static USHORT Be16(_In_ UCHAR msb, _In_ UCHAR lsb)
{
    return (USHORT)(((USHORT)msb << 8) | (USHORT)lsb);
}

static ULONG ClampUlong(_In_ ULONG val, _In_ ULONG lo, _In_ ULONG hi)
{
    if (val < lo) {
        return lo;
    }
    if (val > hi) {
        return hi;
    }
    return val;
}

static VOID PipaBattSetDefaultLimits(_Out_ PPIPABATT_LIMITS lim)
{
    lim->BatOvpMv = PIPABATT_DEFAULT_BAT_OVP_MV;
    lim->BatOvpAlarmMv = PIPABATT_DEFAULT_BAT_OVP_ALARM_MV;
    lim->BusOvpMv = PIPABATT_DEFAULT_BUS_OVP_MV;
    lim->BusOvpAlarmMv = PIPABATT_DEFAULT_BUS_OVP_ALARM_MV;
    lim->BusOcpMa = PIPABATT_DEFAULT_BUS_OCP_MA;
    lim->BusOcpAlarmMa = PIPABATT_DEFAULT_BUS_OCP_ALARM_MA;
    lim->DieThermC = PIPABATT_DEFAULT_DIE_THERM_C;
    lim->AcOvpV = PIPABATT_DEFAULT_AC_OVP_V;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattReadBlock(
    _In_ PDEV_CTX c,
    _In_ UCHAR startReg,
    _Out_writes_bytes_(len) UCHAR *buf,
    _In_ ULONG len
)
{
    SEQ2 s;
    WDF_MEMORY_DESCRIPTOR in;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR got = 0;

    if (!buf || len == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(buf, len);

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!c->hwReady || !c->spb) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&s, sizeof(s));
    SPB_TRANSFER_LIST_INIT(&s.list, 2);
    s.list.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionToDevice, 0, &startReg, 1);
    s.list.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionFromDevice, 0, buf, len);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &s, sizeof(s));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opt, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opt.Timeout = WDF_REL_TIMEOUT_IN_MS(BQ_SPB_TIMEOUT_MS);
    return WdfIoTargetSendIoctlSynchronously(
        c->spb, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &in, NULL, &opt, &got);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattReadReg(_In_ PDEV_CTX c, _In_ UCHAR reg, _Out_ UCHAR *val)
{
    return PipaBattReadBlock(c, reg, val, 1);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattWriteReg(_In_ PDEV_CTX c, _In_ UCHAR reg, _In_ UCHAR val)
{
    UCHAR b[2];
    WDF_MEMORY_DESCRIPTOR m;
    WDF_REQUEST_SEND_OPTIONS opt;
    ULONG_PTR written = 0;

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
    opt.Timeout = WDF_REL_TIMEOUT_IN_MS(BQ_SPB_TIMEOUT_MS);
    return WdfIoTargetSendWriteSynchronously(c->spb, NULL, &m, NULL, &opt, &written);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattUpdateBits(_In_ PDEV_CTX c, _In_ UCHAR reg, _In_ UCHAR mask, _In_ UCHAR val)
{
    UCHAR cur = 0;
    UCHAR next;
    NTSTATUS st;

    st = PipaBattReadReg(c, reg, &cur);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    next = (UCHAR)((cur & (UCHAR)(~mask)) | (val & mask));
    if (next == cur) {
        return STATUS_SUCCESS;
    }
    return PipaBattWriteReg(c, reg, next);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaBattSleepMs(_In_ ULONG ms)
{
    LARGE_INTEGER delay;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    delay.QuadPart = -10000LL * (LONGLONG)ms;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static ULONG PipaBattQueryRegDwordWithFallback(
    _In_ WDFDEVICE dev,
    _In_ PCWSTR name,
    _In_ ULONG defaultVal,
    _In_ BOOLEAN orServiceParam
)
{
    WDFKEY k;
    UNICODE_STRING u;
    ULONG devVal = defaultVal;
    ULONG svcVal = defaultVal;
    BOOLEAN haveDev = FALSE;
    BOOLEAN haveSvc = FALSE;

    RtlInitUnicodeString(&u, name);

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            dev, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &u, &devVal))) {
            haveDev = TRUE;
        }
        WdfRegistryClose(k);
    }

    if (orServiceParam &&
        NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(dev), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &u, &svcVal))) {
            haveSvc = TRUE;
        }
        WdfRegistryClose(k);
    }

    if (orServiceParam) {
        if ((haveDev && devVal != 0) || (haveSvc && svcVal != 0)) {
            return 1u;
        }
        return 0u;
    }
    return haveDev ? devVal : defaultVal;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaBattSaveTelemetryRegistry(
    _In_ WDFDEVICE dev,
    _In_ const PIPABATT_TELEMETRY *t,
    _In_ PCWSTR chipName
)
{
    WDFKEY k;
    UNICODE_STRING u;
    size_t cbName = 0;
    struct {
        PCWSTR name;
        ULONG value;
    } dwords[] = {
        { L"ChgChipId",       t->PartId },
        { L"ChgPumpEnabled",  t->PumpEnabled },
        { L"BattVbusMv",      t->VbusMv },
        { L"BattIbusMa",      (ULONG)t->IbusMa },
        { L"BattVbatMv",      t->VbatMv },
        { L"BattIbatMa",      (ULONG)t->IbatMa },
        { L"BattVoutMv",      t->VoutMv },
        { L"BattDieTempCx10", (ULONG)t->DieTempCx10 },
        { L"ChgFaultFlags",   t->FaultFlags },
        { L"ChgAlertFlags",   t->AlertFlags },
        { L"ChgIrqCount",     t->IrqCount },
        { L"ChgLastStatus",   t->LastI2cStatus }
    };
    ULONG i;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(
            dev, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }

    if (chipName && NT_SUCCESS(RtlStringCbLengthW(chipName, 32, &cbName))) {
        RtlInitUnicodeString(&u, L"ChgChipName");
        (VOID)WdfRegistryAssignValue(k, &u, REG_SZ, (ULONG)(cbName + sizeof(WCHAR)), (PVOID)chipName);
    }

    for (i = 0; i < RTL_NUMBER_OF(dwords); i++) {
        RtlInitUnicodeString(&u, dwords[i].name);
        (VOID)WdfRegistryAssignULong(k, &u, dwords[i].value);
    }

    WdfRegistryClose(k);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN PipaBattReadFgTelemetryRegistry(_Out_ ULONG *socPctOut, _Out_ LONG *tempCx10Out)
{
    WDFKEY k = NULL;
    UNICODE_STRING keyPath;
    UNICODE_STRING uSoc;
    UNICODE_STRING uTemp;
    ULONG socVal = 0u;
    ULONG tempVal = 0u;
    BOOLEAN ok = FALSE;

    *socPctOut = BQ_SOC_UNKNOWN;
    *tempCx10Out = 0L;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return FALSE;
    }

    RtlInitUnicodeString(&keyPath, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\pipafg\\Parameters");
    if (!NT_SUCCESS(WdfRegistryOpenKey(NULL, &keyPath, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return FALSE;
    }

    RtlInitUnicodeString(&uSoc, L"FgSocPct");
    if (NT_SUCCESS(WdfRegistryQueryULong(k, &uSoc, &socVal)) && socVal <= 100u) {
        *socPctOut = socVal;
        ok = TRUE;
    }
    RtlInitUnicodeString(&uTemp, L"FgTempCx10");
    if (NT_SUCCESS(WdfRegistryQueryULong(k, &uTemp, &tempVal))) {
        LONG t = (LONG)tempVal;
        if (t >= -400L && t <= 1250L) {
            *tempCx10Out = t;
        }
    }

    WdfRegistryClose(k);
    return ok;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaBattSavePolicyRegistry(
    _In_ WDFDEVICE dev,
    _In_ const PIPABATT_CHARGE_STATUS *st
)
{
    WDFKEY k;
    UNICODE_STRING u;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(dev), KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }

    RtlInitUnicodeString(&u, L"ChargeLimitPct");    (VOID)WdfRegistryAssignULong(k, &u, st->ChargeLimitPct);
    RtlInitUnicodeString(&u, L"ChargeLimitBypass"); (VOID)WdfRegistryAssignULong(k, &u, st->BypassMode);
    RtlInitUnicodeString(&u, L"ChargeLimitActive"); (VOID)WdfRegistryAssignULong(k, &u, st->LimitActive);
    RtlInitUnicodeString(&u, L"ChargePolicyState"); (VOID)WdfRegistryAssignULong(k, &u, st->PolicyState);
    RtlInitUnicodeString(&u, L"EffectiveBusOcpMa"); (VOID)WdfRegistryAssignULong(k, &u, st->EffectiveBusOcpMa);
    WdfRegistryClose(k);
}

static VOID PipaBattFillChargeStatusLocked(_In_ const DEV_CTX *c, _Out_ PPIPABATT_CHARGE_STATUS out)
{
    RtlZeroMemory(out, sizeof(*out));
    out->StructSize = sizeof(PIPABATT_CHARGE_STATUS);
    out->ChargeLimitPct = c->chargeLimitPct;
    out->BypassMode = c->chargeLimitBypass;
    out->LimitActive = c->chargeLimitActive ? 1u : 0u;
    out->PolicyState = c->policyState;
    out->SocPct = c->haveFgTelemetry ? c->fgSocPct : BQ_SOC_UNKNOWN;
    out->BattTempCx10 = c->haveFgTelemetry ? c->fgBattTempCx10 : c->telemetry.DieTempCx10;
    out->PumpEnabled = c->telemetry.PumpEnabled;
    out->SecondaryPumpMask = c->secondaryPumpMask;
    out->EffectiveBusOcpMa = c->effectiveBusOcpMa;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattProgramLimitsLocked(_In_ PDEV_CTX c, _In_ const PIPABATT_LIMITS *req, _Out_ PPIPABATT_LIMITS applied)
{
    PIPABATT_LIMITS lim;
    UCHAR batOvpCode;
    UCHAR batOvpAlmCode;
    UCHAR busOvpCode;
    UCHAR busOvpAlmCode;
    UCHAR busOcpCode;
    UCHAR busOcpAlmCode;
    UCHAR tdieCode;
    UCHAR acOvpCode;
    NTSTATUS st;

    lim = *req;
    lim.BatOvpMv = ClampUlong(lim.BatOvpMv, BQ_BAT_OVP_BASE_MV, BQ_BAT_OVP_MAX_MV);
    lim.BatOvpAlarmMv = ClampUlong(lim.BatOvpAlarmMv, BQ_BAT_OVP_BASE_MV, BQ_BAT_OVP_MAX_MV);
    lim.BusOvpMv = ClampUlong(lim.BusOvpMv, BQ_BUS_OVP_BASE_MV, BQ_BUS_OVP_MAX_MV);
    lim.BusOvpAlarmMv = ClampUlong(lim.BusOvpAlarmMv, BQ_BUS_OVP_BASE_MV, BQ_BUS_OVP_MAX_MV);
    lim.BusOcpMa = ClampUlong(lim.BusOcpMa, BQ_BUS_OCP_BASE_MA, BQ_BUS_OCP_MAX_MA);
    lim.BusOcpAlarmMa = ClampUlong(lim.BusOcpAlarmMa, BQ_BUS_OCP_ALM_BASE_MA, BQ_BUS_OCP_ALM_MAX_MA);
    lim.DieThermC = ClampUlong(lim.DieThermC, BQ_TDIE_ALM_BASE_C, BQ_TDIE_ALM_MAX_C);

    /* Quantize fault thresholds first and keep alarm thresholds <= fault thresholds */
    batOvpCode = (UCHAR)((lim.BatOvpMv - BQ_BAT_OVP_BASE_MV) / BQ_BAT_OVP_STEP_MV);
    lim.BatOvpMv = BQ_BAT_OVP_BASE_MV + ((ULONG)batOvpCode * BQ_BAT_OVP_STEP_MV);
    if (lim.BatOvpAlarmMv > lim.BatOvpMv) {
        lim.BatOvpAlarmMv = lim.BatOvpMv;
    }
    batOvpAlmCode = (UCHAR)((lim.BatOvpAlarmMv - BQ_BAT_OVP_BASE_MV) / BQ_BAT_OVP_STEP_MV);

    busOvpCode = (UCHAR)((lim.BusOvpMv - BQ_BUS_OVP_BASE_MV) / BQ_BUS_OVP_STEP_MV);
    lim.BusOvpMv = BQ_BUS_OVP_BASE_MV + ((ULONG)busOvpCode * BQ_BUS_OVP_STEP_MV);
    if (lim.BusOvpAlarmMv > lim.BusOvpMv) {
        lim.BusOvpAlarmMv = lim.BusOvpMv;
    }
    busOvpAlmCode = (UCHAR)((lim.BusOvpAlarmMv - BQ_BUS_OVP_BASE_MV) / BQ_BUS_OVP_STEP_MV);

    busOcpCode = (UCHAR)((lim.BusOcpMa - BQ_BUS_OCP_BASE_MA) / BQ_BUS_OCP_STEP_MA);
    lim.BusOcpMa = BQ_BUS_OCP_BASE_MA + ((ULONG)busOcpCode * BQ_BUS_OCP_STEP_MA);
    if (lim.BusOcpAlarmMa > lim.BusOcpMa) {
        lim.BusOcpAlarmMa = lim.BusOcpMa;
    }
    busOcpAlmCode = (UCHAR)((lim.BusOcpAlarmMa - BQ_BUS_OCP_ALM_BASE_MA) / BQ_BUS_OCP_ALM_STEP_MA);
    tdieCode = (UCHAR)((lim.DieThermC - BQ_TDIE_ALM_BASE_C) * 2u);

    if (lim.AcOvpV <= 7u) {
        acOvpCode = 7u; /* 6.5 V mode */
        lim.AcOvpV = 7u;
    } else {
        lim.AcOvpV = ClampUlong(lim.AcOvpV, 11u, 17u);
        acOvpCode = (UCHAR)(lim.AcOvpV - 11u);
    }

    /* Update applied copy with exact quantized values */
    lim.BatOvpAlarmMv = BQ_BAT_OVP_BASE_MV + ((ULONG)batOvpAlmCode * BQ_BAT_OVP_STEP_MV);
    lim.BusOvpAlarmMv = BQ_BUS_OVP_BASE_MV + ((ULONG)busOvpAlmCode * BQ_BUS_OVP_STEP_MV);
    lim.BusOcpAlarmMa = BQ_BUS_OCP_ALM_BASE_MA + ((ULONG)busOcpAlmCode * BQ_BUS_OCP_ALM_STEP_MA);
    lim.DieThermC = BQ_TDIE_ALM_BASE_C + ((ULONG)tdieCode / 2u);

    /* BAT_OVP enabled; BAT_OVP_ALM / BAT_OCP / BAT_OCP_ALM / BAT_UCP_ALM disabled per pipa DTS */
    st = PipaBattWriteReg(c, BQ_REG_BAT_OVP, (UCHAR)(batOvpCode & BQ_BAT_OVP_MASK));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BAT_OVP_ALM, (UCHAR)(BQ_BAT_OVP_ALM_DIS | (batOvpAlmCode & BQ_BAT_OVP_ALM_MASK)));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BAT_OCP, (UCHAR)(BQ_BAT_OCP_DIS | 0x3Cu));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BAT_OCP_ALM, (UCHAR)(BQ_BAT_OCP_ALM_DIS | 0x37u));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BAT_UCP_ALM, (UCHAR)(BQ_BAT_UCP_ALM_DIS | 0x28u));
    if (!NT_SUCCESS(st)) {
        return st;
    }

    st = PipaBattUpdateBits(c, BQ_REG_AC_OVP, BQ_AC_OVP_MASK, acOvpCode);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BUS_OVP, (UCHAR)(busOvpCode & BQ_BUS_OVP_MASK));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BUS_OVP_ALM, (UCHAR)(busOvpAlmCode & BQ_BUS_OVP_ALM_MASK));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BUS_OCP, (UCHAR)(busOcpCode & BQ_BUS_OCP_MASK));
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_BUS_OCP_ALM, (UCHAR)(busOcpAlmCode & BQ_BUS_OCP_ALM_MASK));
    if (!NT_SUCCESS(st)) {
        return st;
    }

    st = PipaBattWriteReg(c, BQ_REG_TSBUS_FLT, BQ_TS_DEFAULT_4P1_PCT);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_TSBAT_FLT, BQ_TS_DEFAULT_4P1_PCT);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_TDIE_ALM, tdieCode);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    *applied = lim;
    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. Unconditionally writes BQ_REG_CONTROL to reset WDT. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattKickWatchdogLocked(_In_ PDEV_CTX c)
{
    UCHAR cur = 0u;
    UCHAR next;
    NTSTATUS st;

    st = PipaBattReadReg(c, BQ_REG_CONTROL, &cur);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    next = (UCHAR)((cur & (UCHAR)(~(BQ_CTL_REG_RST | BQ_CTL_WATCHDOG_DIS | BQ_CTL_WATCHDOG_MASK))) |
                   BQ_CTL_WATCHDOG_30S);
    return PipaBattWriteReg(c, BQ_REG_CONTROL, next);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattProgramSafetyLocked(_In_ PDEV_CTX c, _In_ BOOLEAN enableWatchdog)
{
    if (enableWatchdog) {
        return PipaBattKickWatchdogLocked(c);
    }
    return PipaBattUpdateBits(
        c,
        BQ_REG_CONTROL,
        (UCHAR)(BQ_CTL_WATCHDOG_DIS | BQ_CTL_WATCHDOG_MASK),
        BQ_CTL_WATCHDOG_DIS);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattSetPumpLocked(_In_ PDEV_CTX c, _In_ BOOLEAN enable)
{
    UCHAR chgVal;
    NTSTATUS st;

    /* Standalone mode + hardware thermistors disabled per pipa DTS; toggle only CHG_EN */
    chgVal = (UCHAR)(BQ_CHG_TSBUS_DIS | BQ_CHG_TSBAT_DIS | BQ_CHG_TDIE_DIS);
    if (enable) {
        chgVal |= BQ_CHG_EN_BIT;

        /* Arm 30s hardware watchdog before enabling switching */
        st = PipaBattProgramSafetyLocked(c, TRUE);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        st = PipaBattWriteReg(c, BQ_REG_CHRG_CTRL, chgVal);
        if (!NT_SUCCESS(st)) {
            (VOID)PipaBattProgramSafetyLocked(c, FALSE);
            return st;
        }
    } else {
        /* Stop pump switching first, then disable hardware watchdog in monitor-only mode */
        st = PipaBattWriteReg(c, BQ_REG_CHRG_CTRL, chgVal);
        if (!NT_SUCCESS(st)) {
            return st;
        }
        c->telemetry.PumpEnabled = 0u;
        st = PipaBattProgramSafetyLocked(c, FALSE);
        if (!NT_SUCCESS(st)) {
            return st;
        }
    }

    c->telemetry.PumpEnabled = enable ? 1u : 0u;
    return STATUS_SUCCESS;
}

/* Forward declaration for init pre-enable safety check. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattRefreshTelemetryLocked(_In_ PDEV_CTX c);

/* Caller holds c->lock at PASSIVE_LEVEL. */
static BOOLEAN PipaBattIsSafeToPumpLocked(_In_ const DEV_CTX *c)
{
    if (c->telemetry.DieTempCx10 >= BQ_CUTBACK_DIE_TEMP_CX10) {
        return FALSE;
    }
    if (c->telemetry.VbatMv >= BQ_CUTBACK_VBAT_MV) {
        return FALSE;
    }
    /* Active hardware fault in FLT_STAT (0x10) or AC_OVP_STAT (0x05 bit 7) */
    if ((c->telemetry.FaultFlags & 0xFFu) != 0u ||
        ((c->telemetry.AlertFlags >> 16) & 0x80u) != 0u) {
        return FALSE;
    }
    return TRUE;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattInitHardwareLocked(_In_ PDEV_CTX c)
{
    UCHAR partRaw = 0;
    UCHAR partNibble;
    NTSTATUS st;
    NTSTATUS telSt;
    PIPABATT_LIMITS desired;
    PIPABATT_LIMITS applied;

    c->hwInitialized = FALSE;

    st = PipaBattReadReg(c, BQ_REG_PART_INFO, &partRaw);
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        (VOID)RtlStringCchCopyW(c->chipName, RTL_NUMBER_OF(c->chipName), L"UNREACHABLE");
        LOG("PART_INFO (0x13) read failed st=0x%08X", st);
        return st;
    }

    c->telemetry.PartId = (ULONG)partRaw;
    partNibble = (UCHAR)(partRaw & BQ_PART_ID_MASK);
    if (partNibble == BQ_PART_ID_SC8551 || partNibble == BQ_PART_ID_SC8551_ALT) {
        c->telemetry.IsSc8551 = 1u;
        (VOID)RtlStringCchCopyW(c->chipName, RTL_NUMBER_OF(c->chipName), L"SC8551");
    } else if (partNibble == BQ_PART_ID_BQ25970) {
        c->telemetry.IsSc8551 = 0u;
        (VOID)RtlStringCchCopyW(c->chipName, RTL_NUMBER_OF(c->chipName), L"BQ25970");
    } else {
        c->telemetry.IsSc8551 = 0u;
        (VOID)RtlStringCchCopyW(c->chipName, RTL_NUMBER_OF(c->chipName), L"BQ2597X");
    }

    /* Ensure CHG_EN is cleared and reset registers to a clean baseline on D0 init */
    st = PipaBattWriteReg(c, BQ_REG_CONTROL, BQ_CTL_REG_RST);
    if (NT_SUCCESS(st)) {
        PipaBattSleepMs(5);
    }
    (VOID)PipaBattSetPumpLocked(c, FALSE);

    desired = c->telemetry.Limits;
    applied = desired;
    st = PipaBattProgramLimitsLocked(c, &desired, &applied);
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        LOG("ProgramLimits failed st=0x%08X", st);
        return st;
    }
    c->telemetry.Limits = applied;
    c->effectiveBusOcpMa = applied.BusOcpMa;

    /* Mask continuous ADC_DONE IRQ so GpioInt 68 only fires on alarms/faults */
    st = PipaBattWriteReg(c, BQ_REG_INT_MASK, BQ_INT_MASK_ADC_DONE);
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_FLT_MASK, 0x00u);
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        return st;
    }

    /* Enable all 9 ADC telemetry channels in continuous mode with averaging */
    st = PipaBattWriteReg(c, BQ_REG_ADC_FN_DIS, 0x00u);
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        return st;
    }
    st = PipaBattWriteReg(c, BQ_REG_ADC_CTRL, (UCHAR)(BQ_ADC_EN_BIT | BQ_ADC_AVG_BIT));
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        return st;
    }

    /* Allow first ADC conversion cycle to settle before evaluating safety pre-checks */
    PipaBattSleepMs(15);
    telSt = PipaBattRefreshTelemetryLocked(c);

    /* Safe-by-default: only enable fast-charge pump if opted in AND live telemetry passes safety gates */
    if (c->enableFastChargePump) {
        if (NT_SUCCESS(telSt) && PipaBattIsSafeToPumpLocked(c)) {
            st = PipaBattSetPumpLocked(c, TRUE);
        } else {
            st = PipaBattSetPumpLocked(c, FALSE);
            LOG("init: fast-charge pump deferred by safety gate (telSt=0x%08X vbat=%lu tdie=%ld flt=0x%06X alt=0x%06X)",
                telSt, c->telemetry.VbatMv, c->telemetry.DieTempCx10,
                c->telemetry.FaultFlags, c->telemetry.AlertFlags);
        }
    } else {
        st = PipaBattSetPumpLocked(c, FALSE);
    }

    c->hwInitialized = TRUE;
    c->telemetry.LastI2cStatus = (ULONG)st;

    LOG("init chip=%ws part=0x%02X sc8551=%lu pump=%lu busOvp=%lu busOcp=%lu batOvp=%lu st=0x%08X",
        c->chipName, c->telemetry.PartId, c->telemetry.IsSc8551,
        c->telemetry.PumpEnabled, applied.BusOvpMv, applied.BusOcpMa, applied.BatOvpMv, st);

    return st;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattRefreshTelemetryLocked(_In_ PDEV_CTX c)
{
    UCHAR statBlock[9] = { 0 }; /* 0x0A..0x12 */
    UCHAR acOvp = 0;
    UCHAR adc[BQ_ADC_BLOCK_LEN] = { 0 };
    NTSTATUS st;
    USHORT raw;

    st = PipaBattReadBlock(c, BQ_REG_CONVERTER_STATE, statBlock, sizeof(statBlock));
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        return st;
    }
    (VOID)PipaBattReadReg(c, BQ_REG_AC_OVP, &acOvp);

    st = PipaBattReadBlock(c, BQ_ADC_BLOCK_START, adc, sizeof(adc));
    if (!NT_SUCCESS(st)) {
        c->telemetry.LastI2cStatus = (ULONG)st;
        return st;
    }

    /* Refresh PumpEnabled from hardware CHRG_CTRL (0x0C) bit 7 */
    c->telemetry.PumpEnabled = (statBlock[2] & BQ_CHG_EN_BIT) ? 1u : 0u;

    /* Pack FaultFlags: [23:16]=CONVERTER_STATE (0x0A), [15:8]=FLT_FLAG (0x11), [7:0]=FLT_STAT (0x10) */
    c->telemetry.FaultFlags =
        ((ULONG)statBlock[0] << 16) |
        ((ULONG)statBlock[7] << 8) |
        (ULONG)statBlock[6];

    /* Pack AlertFlags: [23:16]=AC_OVP stat/flag (0x05), [15:8]=INT_FLAG (0x0E), [7:0]=INT_STAT (0x0D) */
    c->telemetry.AlertFlags =
        ((ULONG)(acOvp & BQ_AC_OVP_STAT_FLAG_MSK) << 16) |
        ((ULONG)statBlock[4] << 8) |
        (ULONG)statBlock[3];

    /* 16-bit big-endian ADC registers (0x16..0x27) */
    c->telemetry.IbusMa = (LONG)(SHORT)Be16(adc[0], adc[1]);
    raw = Be16(adc[2], adc[3]);
    c->telemetry.VbusMv = (raw & 0x8000u) ? 0u : (ULONG)raw;
    raw = Be16(adc[4], adc[5]);
    c->telemetry.VacMv = (raw & 0x8000u) ? 0u : (ULONG)raw;
    raw = Be16(adc[6], adc[7]);
    c->telemetry.VoutMv = (raw & 0x8000u) ? 0u : (ULONG)raw;
    raw = Be16(adc[8], adc[9]);
    c->telemetry.VbatMv = (raw & 0x8000u) ? 0u : (ULONG)raw;
    c->telemetry.IbatMa = (LONG)(SHORT)Be16(adc[10], adc[11]);
    c->telemetry.TsBusRaw = (ULONG)Be16(adc[12], adc[13]);
    c->telemetry.TsBatRaw = (ULONG)Be16(adc[14], adc[15]);
    c->telemetry.DieTempCx10 = (LONG)(SHORT)Be16(adc[16], adc[17]) * 5L;

    c->telemetry.IrqCount = (ULONG)InterlockedCompareExchange(&c->irqCount, 0, 0);
    c->telemetry.PollCount++;
    c->telemetry.LastI2cStatus = (ULONG)STATUS_SUCCESS;

    if (!c->hasLoggedTelemetry ||
        c->telemetry.FaultFlags != c->lastLoggedFaults ||
        (c->telemetry.AlertFlags & 0xFFFF00u) != (c->lastLoggedAlerts & 0xFFFF00u)) {
        LOG("telemetry vbus=%lu mV ibus=%ld mA vbat=%lu mV ibat=%ld mA vout=%lu mV tdie=%ld.%ld C pump=%lu flt=0x%06X alt=0x%06X irq=%lu",
            c->telemetry.VbusMv, c->telemetry.IbusMa, c->telemetry.VbatMv, c->telemetry.IbatMa,
            c->telemetry.VoutMv, c->telemetry.DieTempCx10 / 10L,
            (c->telemetry.DieTempCx10 < 0 ? -c->telemetry.DieTempCx10 : c->telemetry.DieTempCx10) % 10L,
            c->telemetry.PumpEnabled, c->telemetry.FaultFlags, c->telemetry.AlertFlags, c->telemetry.IrqCount);
        c->hasLoggedTelemetry = TRUE;
        c->lastLoggedFaults = c->telemetry.FaultFlags;
        c->lastLoggedAlerts = c->telemetry.AlertFlags;
    }

    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN PipaBattCheckPumpCutbackLocked(_In_ PDEV_CTX c)
{
    NTSTATUS cutSt;
    LONG tdieAbs;

    if (c->telemetry.PumpEnabled == 0u) {
        return FALSE;
    }

    if (!PipaBattIsSafeToPumpLocked(c)) {
        cutSt = PipaBattSetPumpLocked(c, FALSE);
        tdieAbs = (c->telemetry.DieTempCx10 < 0) ? -c->telemetry.DieTempCx10 : c->telemetry.DieTempCx10;
        LOG("SAFETY CUTBACK: disabling pump (DieTemp=%ld.%ld C Vbat=%lu mV flt=0x%06X alt=0x%06X) st=0x%08X",
            c->telemetry.DieTempCx10 / 10L,
            tdieAbs % 10L,
            c->telemetry.VbatMv,
            c->telemetry.FaultFlags,
            c->telemetry.AlertFlags,
            cutSt);
        c->telemetry.LastI2cStatus = (ULONG)cutSt;
        return TRUE;
    }

    return FALSE;
}

/* Caller holds c->lock at PASSIVE_LEVEL. Applies SoC/temperature taper curve and 80% Charge Limit. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaBattApplyPolicyLocked(_In_ PDEV_CTX c)
{
    ULONG targetOcp;
    ULONG newPolicy = PIPABATT_POLICY_NORMAL;
    UCHAR busOcpCode;

    /* Evaluate ChargeLimitPct with 3% hysteresis when FG SoC is available */
    if (c->chargeLimitPct >= PIPABATT_CHARGE_LIMIT_MIN_PCT &&
        c->chargeLimitPct < PIPABATT_CHARGE_LIMIT_MAX_PCT &&
        c->haveFgTelemetry) {
        if (!c->chargeLimitActive && c->fgSocPct >= c->chargeLimitPct) {
            c->chargeLimitActive = TRUE;
        } else if (c->chargeLimitActive &&
                   (c->fgSocPct + PIPABATT_CHARGE_LIMIT_HYST_PCT) <= c->chargeLimitPct) {
            c->chargeLimitActive = FALSE;
        }
    } else {
        c->chargeLimitActive = FALSE;
    }

    /* 1. Hard safety cutback (die >= 85 C, Vbat >= 4.45 V, batt >= 45 C, or active HW fault) */
    if (!PipaBattIsSafeToPumpLocked(c) ||
        (c->haveFgTelemetry && c->fgBattTempCx10 >= BQ_CUTBACK_BATT_TEMP_CX10)) {
        newPolicy = PIPABATT_POLICY_SAFETY_CUTBACK;
        if (c->telemetry.PumpEnabled != 0u) {
            (VOID)PipaBattSetPumpLocked(c, FALSE);
            LOG("POLICY SAFETY CUTBACK: vbat=%lu tdie=%ld tbatt=%ld flt=0x%06X",
                c->telemetry.VbatMv, c->telemetry.DieTempCx10,
                c->haveFgTelemetry ? c->fgBattTempCx10 : 0L, c->telemetry.FaultFlags);
        }
        c->policyState = newPolicy;
        return;
    }

    /* 2. Charge Limit hold/bypass mode */
    if (c->chargeLimitActive && c->chargeLimitBypass != 0u) {
        newPolicy = PIPABATT_POLICY_LIMIT_HOLD;
        if (c->telemetry.PumpEnabled != 0u) {
            (VOID)PipaBattSetPumpLocked(c, FALSE);
            LOG("POLICY CHARGE LIMIT HOLD: soc=%lu%% >= limit=%lu%% (pump paused)",
                c->fgSocPct, c->chargeLimitPct);
        }
        c->policyState = newPolicy;
        return;
    }

    /* 3. Automated temperature + SoC taper curve on BUS_OCP */
    targetOcp = c->telemetry.Limits.BusOcpMa;
    if ((c->haveFgTelemetry && c->fgBattTempCx10 >= BQ_TAPER_BATT_TEMP_CX10) ||
        c->telemetry.DieTempCx10 >= BQ_TAPER_DIE_TEMP_CX10) {
        newPolicy = PIPABATT_POLICY_TAPER_TEMP;
        if (targetOcp > BQ_TAPER_TEMP_OCP_MA) {
            targetOcp = BQ_TAPER_TEMP_OCP_MA;
        }
    } else if ((c->haveFgTelemetry && c->fgSocPct >= BQ_TAPER_SOC_PCT) ||
               (!c->haveFgTelemetry && c->telemetry.VbatMv >= BQ_TAPER_VBAT_FALLBACK_MV) ||
               c->chargeLimitActive) {
        newPolicy = PIPABATT_POLICY_TAPER_SOC;
        if (targetOcp > BQ_TAPER_SOC_OCP_MA) {
            targetOcp = BQ_TAPER_SOC_OCP_MA;
        }
    } else {
        newPolicy = PIPABATT_POLICY_NORMAL;
    }

    targetOcp = ClampUlong(targetOcp, BQ_BUS_OCP_BASE_MA, BQ_BUS_OCP_MAX_MA);
    busOcpCode = (UCHAR)((targetOcp - BQ_BUS_OCP_BASE_MA) / BQ_BUS_OCP_STEP_MA);
    targetOcp = BQ_BUS_OCP_BASE_MA + ((ULONG)busOcpCode * BQ_BUS_OCP_STEP_MA);

    if (c->hwInitialized && c->hwReady && c->spb && targetOcp != c->effectiveBusOcpMa) {
        if (NT_SUCCESS(PipaBattWriteReg(c, BQ_REG_BUS_OCP, (UCHAR)(busOcpCode & BQ_BUS_OCP_MASK)))) {
            c->effectiveBusOcpMa = targetOcp;
        }
    }
    c->policyState = newPolicy;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaBattPollOnce(_In_ PDEV_CTX c, _Out_opt_ ULONG *pollMsOut)
{
    NTSTATUS st;
    PIPABATT_TELEMETRY snap;
    PIPABATT_CHARGE_STATUS polSnap;
    WCHAR chipCopy[16];
    ULONG pollMs = 0u;
    ULONG fgSoc = BQ_SOC_UNKNOWN;
    LONG fgTemp = 0L;
    BOOLEAN haveFg;

    haveFg = PipaBattReadFgTelemetryRegistry(&fgSoc, &fgTemp);

    WdfWaitLockAcquire(c->lock, NULL);
    if (haveFg) {
        c->fgSocPct = fgSoc;
        c->fgBattTempCx10 = fgTemp;
        c->haveFgTelemetry = TRUE;
    }
    pollMs = c->pollIntervalMs;
    if (!c->hwReady || !c->spb) {
        WdfWaitLockRelease(c->lock);
        if (pollMsOut != NULL) {
            *pollMsOut = pollMs;
        }
        return STATUS_DEVICE_NOT_READY;
    }
    if (!c->hwInitialized) {
        st = PipaBattInitHardwareLocked(c);
        if (!NT_SUCCESS(st)) {
            snap = c->telemetry;
            RtlCopyMemory(chipCopy, c->chipName, sizeof(chipCopy));
            WdfWaitLockRelease(c->lock);
            if (pollMsOut != NULL) {
                *pollMsOut = pollMs;
            }
            PipaBattSaveTelemetryRegistry(c->device, &snap, chipCopy);
            return st;
        }
    }
    st = PipaBattRefreshTelemetryLocked(c);
    if (NT_SUCCESS(st)) {
        PipaBattApplyPolicyLocked(c);
        if (c->telemetry.PumpEnabled != 0u) {
            if (!PipaBattCheckPumpCutbackLocked(c)) {
                (VOID)PipaBattKickWatchdogLocked(c);
            }
        }
    }
    pollMs = c->pollIntervalMs;
    snap = c->telemetry;
    PipaBattFillChargeStatusLocked(c, &polSnap);
    RtlCopyMemory(chipCopy, c->chipName, sizeof(chipCopy));
    WdfWaitLockRelease(c->lock);

    if (pollMsOut != NULL) {
        *pollMsOut = pollMs;
    }
    PipaBattSaveTelemetryRegistry(c->device, &snap, chipCopy);
    PipaBattSavePolicyRegistry(c->device, &polSnap);
    return st;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, PipaBattDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS PipaBattDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES objAttrs;
    WDF_IO_QUEUE_CONFIG qc;
    WDF_TIMER_CONFIG tc;
    WDF_WORKITEM_CONFIG wic;
    WDFDEVICE dev;
    PDEV_CTX c;
    NTSTATUS st;
    DECLARE_CONST_UNICODE_STRING(symLink, PIPABATT_NT_DEVICE_SYMLINK);

    UNREFERENCED_PARAMETER(drv);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_UNKNOWN);
    WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PipaBattPrepare;
    pnp.EvtDeviceReleaseHardware = PipaBattRelease;
    pnp.EvtDeviceD0Entry = PipaBattD0Entry;
    pnp.EvtDeviceD0Exit = PipaBattD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, DEV_CTX);
    devAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfDeviceCreate(&init, &devAttrs, &dev);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    c = GetCtx(dev);
    c->device = dev;
    c->pollIntervalMs = PIPABATT_DEFAULT_POLL_MS;
    c->telemetry.StructSize = sizeof(PIPABATT_TELEMETRY);
    PipaBattSetDefaultLimits(&c->telemetry.Limits);
    (VOID)RtlStringCchCopyW(c->chipName, RTL_NUMBER_OF(c->chipName), L"UNKNOWN");

    WDF_OBJECT_ATTRIBUTES_INIT(&objAttrs);
    objAttrs.ParentObject = dev;
    st = WdfWaitLockCreate(&objAttrs, &c->lock);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWaitLockCreate failed st=0x%08X", st);
        return st;
    }

    /* Self-rearming timer queues a PASSIVE_LEVEL workitem so SPB I2C never runs at DISPATCH_LEVEL */
    WDF_WORKITEM_CONFIG_INIT(&wic, PipaBattPollWorkItem);
    wic.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&objAttrs);
    objAttrs.ParentObject = dev;
    st = WdfWorkItemCreate(&wic, &objAttrs, &c->pollWorkItem);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWorkItemCreate failed st=0x%08X", st);
        return st;
    }

    WDF_TIMER_CONFIG_INIT(&tc, PipaBattEvtTimer);
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&objAttrs);
    objAttrs.ParentObject = dev;
    objAttrs.ExecutionLevel = WdfExecutionLevelDispatch;
    st = WdfTimerCreate(&tc, &objAttrs, &c->pollTimer);
    if (!NT_SUCCESS(st)) {
        LOG("WdfTimerCreate failed st=0x%08X", st);
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchSequential);
    qc.EvtIoDeviceControl = PipaBattEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&objAttrs);
    objAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &objAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) {
        LOG("WdfIoQueueCreate failed st=0x%08X", st);
        return st;
    }

    st = WdfDeviceCreateSymbolicLink(dev, &symLink);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateSymbolicLink failed st=0x%08X", st);
    }

    st = WdfDeviceCreateDeviceInterface(dev, &PIPABATT_GUID_DEVINTERFACE, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateDeviceInterface failed st=0x%08X", st);
    }

    /* WdfInterruptCreate is deferred to PipaBattPrepare (explicit raw/translated, opt-in via EnableGpioIrq):
     * a DeviceAdd-time create auto-binds the GPIO 68 GpioInt and fails power-up with 0xC000009E. */

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaBattPrepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    ULONG i;
    ULONG count;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqRaw = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqXl = NULL;
    NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_IO_TARGET_OPEN_PARAMS op;
    UNICODE_STRING path;
    ULONG enablePump;
    ULONG pollMs;
    DECLARE_UNICODE_STRING_SIZE(buf, RESOURCE_HUB_PATH_SIZE);

    c->haveConn = FALSE;
    c->irqConnected = FALSE;

    count = WdfCmResourceListGetCount(xl);
    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xl, i);
        if (r->Type == CmResourceTypeConnection &&
            r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C) {
            c->conn.LowPart = r->u.Connection.IdLowPart;
            c->conn.HighPart = r->u.Connection.IdHighPart;
            c->haveConn = TRUE;
        } else if (r->Type == CmResourceTypeInterrupt && irqXl == NULL) {
            irqXl = r;
            irqRaw = WdfCmResourceListGetDescriptor(raw, i);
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

    if (irqXl != NULL && irqRaw != NULL) {
        ULONG enableGpioIrq = PipaBattQueryRegDwordWithFallback(dev, L"EnableGpioIrq", 0u, FALSE);
        if (enableGpioIrq == 0u) {
            LOG("GpioInt disabled by default (EnableGpioIrq=0); using timer polling mode");
        } else if (c->interrupt != NULL) {
            c->irqConnected = TRUE;
            LOG("bound optional IRQ (vec=0x%lX)", irqXl->u.Interrupt.Vector);
        } else {
            WDF_INTERRUPT_CONFIG ic;
            WDF_INTERRUPT_CONFIG_INIT(&ic, PipaBattEvtInterruptIsr, NULL);
            ic.InterruptRaw = irqRaw;
            ic.InterruptTranslated = irqXl;
            ic.AutomaticSerialization = FALSE;
            ic.PassiveHandling = TRUE;
            ic.EvtInterruptWorkItem = PipaBattEvtInterruptWorkItem;
            st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->interrupt);
            if (NT_SUCCESS(st)) {
                c->irqConnected = TRUE;
                LOG("connected optional IRQ (vec=0x%lX)", irqXl->u.Interrupt.Vector);
            } else {
                c->interrupt = NULL;
                LOG("WdfInterruptCreate failed st=0x%08X; using timer polling fallback", st);
            }
        }
    } else {
        c->irqConnected = FALSE;
        LOG("no interrupt resource in _CRS; using timer polling mode");
    }

    enablePump = PipaBattQueryRegDwordWithFallback(dev, L"EnableFastChargePump", 0u, TRUE);
    pollMs = PipaBattQueryRegDwordWithFallback(dev, L"PollIntervalMs", PIPABATT_DEFAULT_POLL_MS, FALSE);
    if (pollMs != 0u) {
        pollMs = ClampUlong(pollMs, BQ_MIN_POLL_MS, BQ_MAX_POLL_MS);
    }
    if (enablePump != 0u) {
        if (pollMs == 0u) {
            pollMs = PIPABATT_DEFAULT_POLL_MS;
        } else if (pollMs > BQ_WDT_MAX_POLL_MS) {
            pollMs = BQ_WDT_MAX_POLL_MS;
        }
    }

    {
        ULONG limitPct = 0u;
        ULONG limitBypass = 1u;
        ULONG secMask = 0u;
        WDFKEY svcKey = NULL;
        UNICODE_STRING uName;

        if (NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
                WdfDeviceGetDriver(dev), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &svcKey))) {
            RtlInitUnicodeString(&uName, L"ChargeLimitPct");
            (VOID)WdfRegistryQueryULong(svcKey, &uName, &limitPct);
            RtlInitUnicodeString(&uName, L"ChargeLimitBypass");
            (VOID)WdfRegistryQueryULong(svcKey, &uName, &limitBypass);
            RtlInitUnicodeString(&uName, L"SecondaryPumpMask");
            (VOID)WdfRegistryQueryULong(svcKey, &uName, &secMask);
            WdfRegistryClose(svcKey);
        }
        if (limitPct != 0u && (limitPct < PIPABATT_CHARGE_LIMIT_MIN_PCT || limitPct > PIPABATT_CHARGE_LIMIT_MAX_PCT)) {
            limitPct = ClampUlong(limitPct, PIPABATT_CHARGE_LIMIT_MIN_PCT, PIPABATT_CHARGE_LIMIT_MAX_PCT);
        }

        WdfWaitLockAcquire(c->lock, NULL);
        c->enableFastChargePump = (enablePump != 0u) ? TRUE : FALSE;
        c->pollIntervalMs = pollMs;
        c->chargeLimitPct = limitPct;
        c->chargeLimitBypass = (limitBypass != 0u) ? 1u : 0u;
        c->secondaryPumpMask = (secMask & (PIPABATT_SECPUMP_SMB1390_10 | PIPABATT_SECPUMP_SMB1390_18 | PIPABATT_SECPUMP_HL6111R_25));
        c->effectiveBusOcpMa = c->telemetry.Limits.BusOcpMa;
        c->hwReady = TRUE;
        WdfWaitLockRelease(c->lock);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaBattRelease(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    WDFIOTARGET spb;

    UNREFERENCED_PARAMETER(xl);

    (VOID)InterlockedExchange(&c->pollingActive, 0);
    (VOID)WdfTimerStop(c->pollTimer, TRUE);
    WdfWorkItemFlush(c->pollWorkItem);
    (VOID)WdfTimerStop(c->pollTimer, TRUE);

    WdfWaitLockAcquire(c->lock, NULL);
    c->hwReady = FALSE;
    c->hwInitialized = FALSE;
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
NTSTATUS PipaBattD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PDEV_CTX c = GetCtx(dev);
    PIPABATT_TELEMETRY snap;
    WCHAR chipCopy[16];
    ULONG pollMs;

    UNREFERENCED_PARAMETER(prev);

    WdfWaitLockAcquire(c->lock, NULL);
    (VOID)PipaBattInitHardwareLocked(c);
    snap = c->telemetry;
    pollMs = c->pollIntervalMs;
    RtlCopyMemory(chipCopy, c->chipName, sizeof(chipCopy));
    WdfWaitLockRelease(c->lock);

    PipaBattSaveTelemetryRegistry(dev, &snap, chipCopy);

    if (pollMs > 0) {
        (VOID)InterlockedExchange(&c->pollingActive, 1);
        (VOID)WdfTimerStart(c->pollTimer, WDF_REL_TIMEOUT_IN_MS(pollMs));
    }

    return STATUS_SUCCESS; /* never fail D0 entry if I2C NACKs so diagnostics remain accessible */
}

_Use_decl_annotations_
NTSTATUS PipaBattD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE targetState)
{
    PDEV_CTX c = GetCtx(dev);

    UNREFERENCED_PARAMETER(targetState);

    (VOID)InterlockedExchange(&c->pollingActive, 0);
    (VOID)WdfTimerStop(c->pollTimer, TRUE);
    WdfWorkItemFlush(c->pollWorkItem);
    (VOID)WdfTimerStop(c->pollTimer, TRUE);

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->hwReady && c->spb) {
        if (c->telemetry.PumpEnabled != 0) {
            (VOID)PipaBattSetPumpLocked(c, FALSE);
        }
        /* Stop continuous ADC conversions in D3/S0ix to save power; re-enabled on D0Entry */
        (VOID)PipaBattWriteReg(c, BQ_REG_ADC_CTRL, 0x00u);
    }
    c->hwInitialized = FALSE;
    WdfWaitLockRelease(c->lock);

    return STATUS_SUCCESS;
}

/* Never perform SPB I2C here: may run at DIRQL when PassiveHandling fallback is active. */
_Use_decl_annotations_
BOOLEAN PipaBattEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEV_CTX c = GetCtx(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(MessageID);

    if (!c->hwReady) {
        return FALSE;
    }

    (VOID)InterlockedIncrement(&c->irqCount);
    (VOID)WdfInterruptQueueWorkItemForIsr(Interrupt);
    return TRUE;
}

_Use_decl_annotations_
VOID PipaBattEvtInterruptWorkItem(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PDEV_CTX c = GetCtx(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(AssociatedObject);

    (VOID)PipaBattPollOnce(c, NULL);
}

_Use_decl_annotations_
VOID PipaBattEvtTimer(WDFTIMER Timer)
{
    PDEV_CTX c = GetCtx((WDFDEVICE)WdfTimerGetParentObject(Timer));

    if (InterlockedCompareExchange(&c->pollingActive, 0, 0) != 0) {
        WdfWorkItemEnqueue(c->pollWorkItem);
    }
}

_Use_decl_annotations_
VOID PipaBattPollWorkItem(WDFWORKITEM WorkItem)
{
    PDEV_CTX c = GetCtx((WDFDEVICE)WdfWorkItemGetParentObject(WorkItem));
    ULONG pollMs = 0u;

    (VOID)PipaBattPollOnce(c, &pollMs);

    if (InterlockedCompareExchange(&c->pollingActive, 0, 0) != 0 && pollMs > 0u) {
        (VOID)WdfTimerStart(c->pollTimer, WDF_REL_TIMEOUT_IN_MS(pollMs));
    }
}

_Use_decl_annotations_
VOID PipaBattEvtIoDeviceControl(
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
    case IOCTL_PIPABATT_GET_TELEMETRY: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPABATT_TELEMETRY snap;
        WCHAR chipCopy[16];

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPABATT_TELEMETRY), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPABATT_TELEMETRY)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            WdfWaitLockRelease(c->lock);
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        if (!c->hwInitialized) {
            (VOID)PipaBattInitHardwareLocked(c);
        }
        if (NT_SUCCESS(PipaBattRefreshTelemetryLocked(c)) && c->telemetry.PumpEnabled != 0u) {
            (VOID)PipaBattCheckPumpCutbackLocked(c);
        }
        snap = c->telemetry;
        RtlCopyMemory(chipCopy, c->chipName, sizeof(chipCopy));
        WdfWaitLockRelease(c->lock);

        PipaBattSaveTelemetryRegistry(dev, &snap, chipCopy);
        RtlCopyMemory(outBuf, &snap, sizeof(snap));
        info = sizeof(snap);
        st = STATUS_SUCCESS;
        break;
    }

    case IOCTL_PIPABATT_READ_REG: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        ULONG reg = 0;
        UCHAR val = 0;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(UCHAR), &inBuf, &inLen);
        if (!NT_SUCCESS(st)) {
            break;
        }
        if (inLen >= sizeof(ULONG)) {
            reg = *(const ULONG *)inBuf;
        } else {
            reg = (ULONG)(*(const UCHAR *)inBuf);
        }
        if (reg > BQ_MAX_REG_ADDR) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        st = PipaBattReadReg(c, (UCHAR)reg, &val);
        WdfWaitLockRelease(c->lock);
        if (!NT_SUCCESS(st)) {
            break;
        }

        if (outputBufferLength >= sizeof(PIPABATT_REG_ACCESS)) {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPABATT_REG_ACCESS), &outBuf, &outLen);
            if (NT_SUCCESS(st) && outLen >= sizeof(PIPABATT_REG_ACCESS)) {
                PPIPABATT_REG_ACCESS rsp = (PPIPABATT_REG_ACCESS)outBuf;
                rsp->Reg = reg;
                rsp->Value = (ULONG)val;
                info = sizeof(PIPABATT_REG_ACCESS);
            }
        } else if (outputBufferLength >= sizeof(ULONG)) {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(ULONG), &outBuf, &outLen);
            if (NT_SUCCESS(st) && outLen >= sizeof(ULONG)) {
                *(ULONG *)outBuf = (ULONG)val;
                info = sizeof(ULONG);
            }
        } else {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(UCHAR), &outBuf, &outLen);
            if (NT_SUCCESS(st) && outLen >= sizeof(UCHAR)) {
                *(UCHAR *)outBuf = val;
                info = sizeof(UCHAR);
            }
        }
        break;
    }

    case IOCTL_PIPABATT_SET_PUMP: {
        PVOID inBuf = NULL;
        size_t inLen = 0;
        BOOLEAN enable;
        ULONG startTimerMs = 0u;
        PIPABATT_TELEMETRY snap;
        WCHAR chipCopy[16];

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        enable = (*(const ULONG *)inBuf != 0u) ? TRUE : FALSE;

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            WdfWaitLockRelease(c->lock);
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        if (!c->hwInitialized) {
            st = PipaBattInitHardwareLocked(c);
            if (!NT_SUCCESS(st)) {
                snap = c->telemetry;
                RtlCopyMemory(chipCopy, c->chipName, sizeof(chipCopy));
                WdfWaitLockRelease(c->lock);
                PipaBattSaveTelemetryRegistry(dev, &snap, chipCopy);
                break;
            }
        }
        if (enable) {
            /* Pre-check live telemetry before toggling CHG_EN so we never pulse into a fault/hot/full battery */
            st = PipaBattRefreshTelemetryLocked(c);
            if (NT_SUCCESS(st)) {
                if (!PipaBattIsSafeToPumpLocked(c) ||
                    c->fgBattTempCx10 >= 450 ||
                    (c->chargeLimitActive && !c->chargeLimitBypass)) {
                    LOG("IOCTL set pump=1 blocked by safety gate (vbat=%lu tdie=%ld tfg=%ld lim=%u flt=0x%06X alt=0x%06X)",
                        c->telemetry.VbatMv, c->telemetry.DieTempCx10, c->fgBattTempCx10,
                        (ULONG)c->chargeLimitActive, c->telemetry.FaultFlags, c->telemetry.AlertFlags);
                    st = STATUS_DEVICE_BUSY;
                } else {
                    st = PipaBattSetPumpLocked(c, TRUE);
                    if (NT_SUCCESS(st)) {
                        c->enableFastChargePump = TRUE;
                    }
                }
            }
        } else {
            st = PipaBattSetPumpLocked(c, FALSE);
            if (NT_SUCCESS(st)) {
                c->enableFastChargePump = FALSE;
            }
        }
        if (NT_SUCCESS(st)) {
            if (NT_SUCCESS(PipaBattRefreshTelemetryLocked(c)) && enable) {
                if (PipaBattCheckPumpCutbackLocked(c)) {
                    st = STATUS_DEVICE_BUSY;
                }
            }
            if (c->telemetry.PumpEnabled != 0u) {
                if (c->pollIntervalMs == 0u) {
                    c->pollIntervalMs = PIPABATT_DEFAULT_POLL_MS;
                } else if (c->pollIntervalMs > BQ_WDT_MAX_POLL_MS) {
                    c->pollIntervalMs = BQ_WDT_MAX_POLL_MS;
                }
                startTimerMs = c->pollIntervalMs;
            }
        }
        snap = c->telemetry;
        RtlCopyMemory(chipCopy, c->chipName, sizeof(chipCopy));
        WdfWaitLockRelease(c->lock);

        if (startTimerMs > 0u) {
            /* Always restart timer so a longer monitor-only interval is immediately shortened for the 30s WDT */
            (VOID)InterlockedExchange(&c->pollingActive, 1);
            (VOID)WdfTimerStart(c->pollTimer, WDF_REL_TIMEOUT_IN_MS(startTimerMs));
        }

        PipaBattSaveTelemetryRegistry(dev, &snap, chipCopy);
        LOG("IOCTL set pump=%u st=0x%08X", (ULONG)enable, st);
        break;
    }

    case IOCTL_PIPABATT_SET_LIMITS: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        PIPABATT_LIMITS reqLim;
        PIPABATT_LIMITS applied;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(PIPABATT_LIMITS), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(PIPABATT_LIMITS)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        RtlCopyMemory(&reqLim, inBuf, sizeof(reqLim));

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || !c->spb) {
            WdfWaitLockRelease(c->lock);
            st = STATUS_DEVICE_NOT_READY;
            break;
        }
        {
            BOOLEAN wasEnabled = (c->telemetry.PumpEnabled != 0u) ? TRUE : FALSE;
            if (wasEnabled) {
                (VOID)PipaBattSetPumpLocked(c, FALSE);
            }
            st = PipaBattProgramLimitsLocked(c, &reqLim, &applied);
            if (NT_SUCCESS(st)) {
                c->telemetry.Limits = applied;
    c->effectiveBusOcpMa = applied.BusOcpMa;
                if (wasEnabled &&
                    NT_SUCCESS(PipaBattRefreshTelemetryLocked(c)) &&
                    PipaBattIsSafeToPumpLocked(c)) {
                    (VOID)PipaBattSetPumpLocked(c, TRUE);
                }
                (VOID)PipaBattApplyPolicyLocked(c);
            }
        }
        WdfWaitLockRelease(c->lock);

        if (NT_SUCCESS(st) && outputBufferLength >= sizeof(PIPABATT_LIMITS)) {
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(PIPABATT_LIMITS), &outBuf, &outLen)) &&
                outLen >= sizeof(PIPABATT_LIMITS)) {
                RtlCopyMemory(outBuf, &applied, sizeof(applied));
                info = sizeof(PIPABATT_LIMITS);
            }
        }
        break;
    }

    case IOCTL_PIPABATT_SET_CHARGE_LIMIT: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        ULONG reqLimit = 0u;
        ULONG reqBypass = 1u;
        PIPABATT_CHARGE_STATUS polSnap;
        ULONG fgSoc = BQ_SOC_UNKNOWN;
        LONG fgTemp = 0L;
        BOOLEAN haveFg;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }
        if (inLen >= sizeof(PIPABATT_CHARGE_LIMIT_REQ)) {
            const PIPABATT_CHARGE_LIMIT_REQ *req = (const PIPABATT_CHARGE_LIMIT_REQ *)inBuf;
            reqLimit = req->LimitPct;
            reqBypass = (req->BypassMode != 0u) ? 1u : 0u;
        } else {
            reqLimit = *(const ULONG *)inBuf;
            reqBypass = 1u;
        }

        if (reqLimit != PIPABATT_CHARGE_LIMIT_DISABLED &&
            (reqLimit < PIPABATT_CHARGE_LIMIT_MIN_PCT || reqLimit > PIPABATT_CHARGE_LIMIT_MAX_PCT)) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        haveFg = PipaBattReadFgTelemetryRegistry(&fgSoc, &fgTemp);

        WdfWaitLockAcquire(c->lock, NULL);
        if (haveFg) {
            c->fgSocPct = fgSoc;
            c->fgBattTempCx10 = fgTemp;
            c->haveFgTelemetry = TRUE;
        }
        c->chargeLimitPct = reqLimit;
        c->chargeLimitBypass = reqBypass;
        if (reqLimit == PIPABATT_CHARGE_LIMIT_DISABLED || reqLimit == PIPABATT_CHARGE_LIMIT_MAX_PCT) {
            c->chargeLimitActive = FALSE;
        }
        if (c->hwReady && c->spb && c->hwInitialized) {
            (VOID)PipaBattRefreshTelemetryLocked(c);
        }
        PipaBattApplyPolicyLocked(c);
        PipaBattFillChargeStatusLocked(c, &polSnap);
        WdfWaitLockRelease(c->lock);

        PipaBattSavePolicyRegistry(dev, &polSnap);

        if (outputBufferLength >= sizeof(PIPABATT_CHARGE_STATUS)) {
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(PIPABATT_CHARGE_STATUS), &outBuf, &outLen)) &&
                outLen >= sizeof(PIPABATT_CHARGE_STATUS)) {
                RtlCopyMemory(outBuf, &polSnap, sizeof(polSnap));
                info = sizeof(polSnap);
            }
        }
        LOG("IOCTL set chargeLimit=%lu%% bypass=%lu active=%lu policy=%lu",
            polSnap.ChargeLimitPct, polSnap.BypassMode, polSnap.LimitActive, polSnap.PolicyState);
        st = STATUS_SUCCESS;
        break;
    }

    case IOCTL_PIPABATT_GET_STATUS: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPABATT_CHARGE_STATUS polSnap;
        ULONG fgSoc = BQ_SOC_UNKNOWN;
        LONG fgTemp = 0L;
        BOOLEAN haveFg;

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPABATT_CHARGE_STATUS), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPABATT_CHARGE_STATUS)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        haveFg = PipaBattReadFgTelemetryRegistry(&fgSoc, &fgTemp);

        WdfWaitLockAcquire(c->lock, NULL);
        if (haveFg) {
            c->fgSocPct = fgSoc;
            c->fgBattTempCx10 = fgTemp;
            c->haveFgTelemetry = TRUE;
        }
        PipaBattFillChargeStatusLocked(c, &polSnap);
        WdfWaitLockRelease(c->lock);

        RtlCopyMemory(outBuf, &polSnap, sizeof(polSnap));
        info = sizeof(polSnap);
        st = STATUS_SUCCESS;
        break;
    }

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(request, st, info);
}
