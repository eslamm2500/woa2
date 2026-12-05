/*
 * pipafg - battery miniclass for Xiaomi Pad 6 (pipa).
 *
 * Reads the PM8150B fuel gauge (FG gen4, SPMI SID 2 @0x4000) and charger (@0x1000) through the
 * SPMI PMIC arbiter v5 EE0 observer channel (read-only, same as Linux spmi-pmic-arb.c), and reports
 * them to Windows via battc.sys. Register meanings from pipa-mainline drivers/power/supply/qcom_fg.c
 * and qcom_pm8150b_charger.c. Binds to the PIPA\PM8150B_BATT child PDO created by pipapwr.
 */
#include <ntddk.h>
#include <wdf.h>
#include <batclass.h>
#include <ntstrsafe.h>

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "pipafg: " fmt "\n", __VA_ARGS__)

#define SPMI_CORE     0x0c440000ull
#define SPMI_CORE_SZ  0x1100
#define SPMI_OBS      0x0e600000ull
#define SPMI_OBS_SZ   0x10000

#define DESIGN_MWH    34300     /* energy-full-design 34.3 Wh (pipa-mainline dts) */
#define DESIGN_MV     3870      /* nominal */
#define POLL_MS       15000

#define SPMI_APID_UNCACHED (-2)
#define SPMI_APID_MISSING  (-1)

typedef struct _BATT_SAMPLE {
    BOOLEAN ok, online;
    ULONG   socPermille;   /* 0..1000 */
    ULONG   mV;
    LONG    mA;            /* positive = discharging (PMIC convention) */
    LONG    tempDeciC;
    UCHAR   chgState;      /* BATTERY_CHARGER_STATUS_1 [2:0] */
} BATT_SAMPLE;

typedef struct _BATT_CTX {
    WDFDEVICE dev;
    PVOID     classHandle;
    PUCHAR    core, obs;
    WDFTIMER  timer;
    WDFWAITLOCK waitLock;
    WDFSPINLOCK sampleLock;
    ULONG     tag;
    BOOLEAN   notifyArmed;
    BATTERY_NOTIFY notify;
    BOOLEAN   haveLastNotify;
    LONG      active;
    ULONG     ticks, ioctls;
    WDFWORKITEM ifWork;
    WDFWORKITEM sampleWork;
    BATT_SAMPLE cachedSample;
    BATT_SAMPLE lastNotifySample;
    ULONG     lastPubSocPct;
    LONG      lastPubTempDeciC;
    BOOLEAN   lastPubOnline;
    BOOLEAN   havePublished;
    LONG      sid2Apid[256];
    UNICODE_STRING battInterfaceLink;
    BOOLEAN   battInterfaceEnabled;
} BATT_CTX, *PBATT_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BATT_CTX, BattCtx)

static ULONG RR(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  RW(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }

static PUCHAR MapPhys(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS a; a.QuadPart = (LONGLONG)pa;
    return (PUCHAR)MmMapIoSpaceEx(a, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static LONG SpmiApidScan(PBATT_CTX c, USHORT ppid)
{
    ULONG n, v;
    for (n = 0; 0x900 + 4 * n < SPMI_CORE_SZ; n++) {
        v = RR(c->core, 0x900 + 4 * n);
        if (v && ((v >> 8) & 0xFFF) == ppid) return (LONG)n;
    }
    return SPMI_APID_MISSING;
}

static VOID CacheSid2Apids(PBATT_CTX c)
{
    static const UCHAR pages[] = { 0x40, 0x41, 0x42, 0x10, 0x13 };
    ULONG i;
    for (i = 0; i < RTL_NUMBER_OF(c->sid2Apid); i++) {
        c->sid2Apid[i] = SPMI_APID_UNCACHED;
    }
    for (i = 0; i < RTL_NUMBER_OF(pages); i++) {
        USHORT ppid = (USHORT)((2u << 8) | pages[i]);
        c->sid2Apid[pages[i]] = SpmiApidScan(c, ppid);
    }
    LOG("cached SID 2 APIDs: 0x240=%ld 0x241=%ld 0x242=%ld 0x210=%ld 0x213=%ld",
        c->sid2Apid[0x40], c->sid2Apid[0x41], c->sid2Apid[0x42], c->sid2Apid[0x10], c->sid2Apid[0x13]);
}

static LONG SpmiApid(PBATT_CTX c, USHORT ppid)
{
    if ((ppid >> 8) == 2u) {
        LONG cached = c->sid2Apid[ppid & 0xFFu];
        if (cached != SPMI_APID_UNCACHED) {
            return cached;
        }
        cached = SpmiApidScan(c, ppid);
        c->sid2Apid[ppid & 0xFFu] = cached;
        return cached;
    }
    return SpmiApidScan(c, ppid);
}

static NTSTATUS SpmiRead(PBATT_CTX c, UCHAR sid, USHORT addr, UCHAR *buf, ULONG len)
{
    LONG apid = SpmiApid(c, (USHORT)((sid << 8) | (addr >> 8)));
    ULONG off, st = 0, i, d, t;
    if (apid < 0 || len < 1 || len > 4) return STATUS_NOT_FOUND;
    off = 0x80 * (ULONG)apid;
    RW(c->obs, off + 0x00, (15u << 27) | ((addr & 0xFFu) << 4) | (len - 1));
    for (t = 0; t < 1000; t++) { st = RR(c->obs, off + 0x08); if (st) break; KeStallExecutionProcessor(1); }
    if (!(st & 1) || (st & 0xE)) return STATUS_IO_DEVICE_ERROR;
    d = RR(c->obs, off + 0x18);
    for (i = 0; i < len; i++) buf[i] = (UCHAR)(d >> (8 * i));
    return STATUS_SUCCESS;
}

static NTSTATUS SpmiReadRetry(PBATT_CTX c, UCHAR sid, USHORT addr, UCHAR *buf, ULONG len, ULONG maxAttempts)
{
    NTSTATUS st = STATUS_IO_DEVICE_ERROR;
    ULONG r;
    for (r = 0; r < maxAttempts && !NT_SUCCESS(st); r++) {
        if (r) {
            if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
                LARGE_INTEGER d; d.QuadPart = -1500LL;
                KeDelayExecutionThread(KernelMode, FALSE, &d);
            } else {
                KeStallExecutionProcessor(50);
            }
        }
        st = SpmiRead(c, sid, addr, buf, len);
    }
    return st;
}

static VOID SampleHardwareLocked(PBATT_CTX c, BATT_SAMPLE *s)
{
    UCHAR b[4] = { 0 };
    NTSTATUS st;
    ULONG raw;
    BATT_SAMPLE prev;

    WdfSpinLockAcquire(c->sampleLock);
    prev = c->cachedSample;
    WdfSpinLockRelease(c->sampleLock);

    RtlZeroMemory(s, sizeof(*s));
    st = SpmiReadRetry(c, 2, 0x4009, b, 2, 5);                   /* BATT_MONOTONIC_SOC; shared SPMI bus */
    if (NT_SUCCESS(st)) {
        raw = b[0] < b[1] ? b[0] : b[1];
        s->socPermille = raw <= 1 ? 0 : ((raw - 1) * 1000 + 126) / 253;
        if (s->socPermille > 1000) s->socPermille = 1000;
        s->ok = TRUE;
    }
    if (NT_SUCCESS(SpmiReadRetry(c, 2, 0x41A0, b, 2, 3)))        /* voltage, 122.07 uV/LSB */
        s->mV = (ULONG)(((ULONGLONG)(b[1] << 8 | b[0]) * 122070) / 1000000);
    else if (prev.ok)
        s->mV = prev.mV;

    if (NT_SUCCESS(SpmiReadRetry(c, 2, 0x41A2, b, 2, 3)))        /* current, 488.281 uA/LSB, + = discharge */
        s->mA = (LONG)(((LONGLONG)(SHORT)(b[1] << 8 | b[0]) * 488281) / 1000000);
    else if (prev.ok)
        s->mA = prev.mA;

    if (NT_SUCCESS(SpmiReadRetry(c, 2, 0x4288, b, 2, 3))) {      /* ADC_RR batt temp, degC */
        LONG tDeciC = (LONG)(SHORT)(b[1] << 8 | b[0]) * 10;
        if (tDeciC >= -400 && tDeciC <= 1250) {
            s->tempDeciC = tDeciC;
        } else if (prev.ok) {
            s->tempDeciC = prev.tempDeciC;
        }
    } else if (prev.ok) {
        s->tempDeciC = prev.tempDeciC;
    }

    if (NT_SUCCESS(SpmiReadRetry(c, 2, 0x1310, b, 1, 3)))        /* USBIN_INT_RT_STS: plugin bit4 */
        s->online = (b[0] & 0x10) != 0;
    else if (prev.ok)
        s->online = prev.online;

    if (NT_SUCCESS(SpmiReadRetry(c, 2, 0x1006, b, 1, 3)))
        s->chgState = b[0] & 7;
    else if (prev.ok)
        s->chgState = prev.chgState;
}

static VOID GetCachedSample(PBATT_CTX c, BATT_SAMPLE *s)
{
    WdfSpinLockAcquire(c->sampleLock);
    *s = c->cachedSample;
    WdfSpinLockRelease(c->sampleLock);
}

static VOID Sample(PBATT_CTX c, BATT_SAMPLE *s)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !c->core || !c->obs) {
        GetCachedSample(c, s);
        return;
    }
    WdfWaitLockAcquire(c->waitLock, NULL);
    if (c->core && c->obs) {
        SampleHardwareLocked(c, s);
        WdfSpinLockAcquire(c->sampleLock);
        c->cachedSample = *s;
        WdfSpinLockRelease(c->sampleLock);
    } else {
        GetCachedSample(c, s);
    }
    WdfWaitLockRelease(c->waitLock);
}

static VOID FillBatteryStatus(const BATT_SAMPLE *s, PBATTERY_STATUS bs)
{
    RtlZeroMemory(bs, sizeof(*bs));
    if (!s->ok) {
        bs->Capacity = BATTERY_UNKNOWN_CAPACITY;
        bs->Voltage = BATTERY_UNKNOWN_VOLTAGE;
        bs->Rate = BATTERY_UNKNOWN_RATE;
        return;
    }
    if (s->online) {
        bs->PowerState = BATTERY_POWER_ON_LINE;
        if (s->chgState <= 4 && s->mA < 0) bs->PowerState |= BATTERY_CHARGING;   /* trickle..taper and current flowing in */
    } else {
        bs->PowerState = BATTERY_DISCHARGING;
    }
    bs->Capacity = (ULONG)((ULONGLONG)s->socPermille * DESIGN_MWH / 1000);
    bs->Voltage  = s->mV ? s->mV : BATTERY_UNKNOWN_VOLTAGE;
    bs->Rate     = (LONG)(-(LONGLONG)s->mA * (LONGLONG)(s->mV ? s->mV : DESIGN_MV) / 1000);   /* mW, + = charging */
}

static BOOLEAN ShouldNotifyStatusChange(
    const BATT_SAMPLE *prev,
    const BATT_SAMPLE *cur,
    BOOLEAN notifyArmed,
    const BATTERY_NOTIFY *notify
)
{
    ULONG socDiff;
    BATTERY_STATUS curBs;

    if (prev->ok != cur->ok) return TRUE;
    if (prev->online != cur->online) return TRUE;
    if (prev->chgState != cur->chgState) return TRUE;
    if (cur->ok && prev->ok) {
        socDiff = (cur->socPermille >= prev->socPermille)
            ? (cur->socPermille - prev->socPermille)
            : (prev->socPermille - cur->socPermille);
        if (socDiff >= 5u) return TRUE;
    }
    if (notifyArmed && cur->ok) {
        FillBatteryStatus(cur, &curBs);
        if (curBs.PowerState != notify->PowerState) return TRUE;
        if (notify->LowCapacity != BATTERY_UNKNOWN_CAPACITY && curBs.Capacity < notify->LowCapacity) return TRUE;
        if (notify->HighCapacity != BATTERY_UNKNOWN_CAPACITY && curBs.Capacity > notify->HighCapacity) return TRUE;
    }
    return FALSE;
}

/* ---------------- battery class callbacks ---------------- */

static NTSTATUS QueryTag(PVOID ctx, PULONG tag)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    if (c->tag == BATTERY_TAG_INVALID) return STATUS_NO_SUCH_DEVICE;
    *tag = c->tag;
    return STATUS_SUCCESS;
}

static NTSTATUS CopyOut(PVOID buf, ULONG bufLen, PVOID src, ULONG srcLen, PULONG ret)
{
    *ret = srcLen;
    if (bufLen < srcLen) return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(buf, src, srcLen);
    return STATUS_SUCCESS;
}

static NTSTATUS QueryInformation(PVOID ctx, ULONG tag, BATTERY_QUERY_INFORMATION_LEVEL level, LONG atRate,
                                 PVOID buf, ULONG bufLen, PULONG ret)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    BATT_SAMPLE s;
    UNREFERENCED_PARAMETER(atRate);
    *ret = 0;
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    switch (level) {
    case BatteryInformation: {
        BATTERY_INFORMATION bi;
        RtlZeroMemory(&bi, sizeof(bi));
        bi.Capabilities = BATTERY_SYSTEM_BATTERY;
        RtlCopyMemory(bi.Chemistry, "LION", 4);
        bi.Technology = 1;                       /* rechargeable */
        bi.DesignedCapacity = DESIGN_MWH;
        bi.FullChargedCapacity = DESIGN_MWH;
        bi.DefaultAlert1 = DESIGN_MWH * 7 / 100;
        bi.DefaultAlert2 = DESIGN_MWH * 4 / 100;
        bi.CriticalBias = 0;
        bi.CycleCount = 0;
        return CopyOut(buf, bufLen, &bi, sizeof(bi), ret);
    }
    case BatteryTemperature: {
        ULONG k;                                  /* tenths of a Kelvin */
        LONG deciK;
        Sample(c, &s);
        if (!s.ok) return STATUS_DEVICE_NOT_READY;
        deciK = s.tempDeciC + 2731;
        if (deciK < 0) deciK = 0;
        k = (ULONG)deciK;
        return CopyOut(buf, bufLen, &k, sizeof(k), ret);
    }
    case BatteryDeviceName:       { static const WCHAR n[] = L"pipa Battery";   return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryManufactureName:  { static const WCHAR n[] = L"Xiaomi";         return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryUniqueID:         { static const WCHAR n[] = L"PIPA-PM8150B-FG"; return CopyOut(buf, bufLen, (PVOID)n, sizeof(n), ret); }
    case BatteryGranularityInformation: {
        BATTERY_REPORTING_SCALE sc = { DESIGN_MWH, DESIGN_MWH / 1000 + 1 };
        return CopyOut(buf, bufLen, &sc, sizeof(sc), ret);
    }
    case BatteryEstimatedTime: {
        ULONG t = BATTERY_UNKNOWN_TIME;
        Sample(c, &s);
        if (s.ok && !s.online && s.mA > 20 && s.mV) {
            /* remaining mWh / discharge mW * 3600 */
            ULONGLONG mWh = (ULONGLONG)s.socPermille * DESIGN_MWH / 1000, mW = (ULONGLONG)s.mA * s.mV / 1000;
            if (mW) t = (ULONG)(mWh * 3600 / mW);
        }
        return CopyOut(buf, bufLen, &t, sizeof(t), ret);
    }
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
}

static NTSTATUS QueryStatus(PVOID ctx, ULONG tag, PBATTERY_STATUS bs)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    BATT_SAMPLE s;
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    Sample(c, &s);
    FillBatteryStatus(&s, bs);
    { static ULONG n; if (n++ < 3) LOG("QueryStatus soc=%lu online=%u mA=%ld", s.socPermille, s.online, s.mA); }
    return STATUS_SUCCESS;
}

static NTSTATUS SetStatusNotify(PVOID ctx, ULONG tag, PBATTERY_NOTIFY n)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    if (tag != c->tag) return STATUS_NO_SUCH_DEVICE;
    if (!n) return STATUS_INVALID_PARAMETER;
    WdfSpinLockAcquire(c->sampleLock);
    c->notify = *n;
    c->notifyArmed = TRUE;
    WdfSpinLockRelease(c->sampleLock);
    return STATUS_SUCCESS;
}

static NTSTATUS DisableStatusNotify(PVOID ctx)
{
    PBATT_CTX c = (PBATT_CTX)ctx;
    WdfSpinLockAcquire(c->sampleLock);
    c->notifyArmed = FALSE;
    WdfSpinLockRelease(c->sampleLock);
    return STATUS_SUCCESS;
}

static NTSTATUS SetInformation(PVOID ctx, ULONG tag, BATTERY_SET_INFORMATION_LEVEL level, PVOID buf)
{
    UNREFERENCED_PARAMETER(ctx); UNREFERENCED_PARAMETER(tag); UNREFERENCED_PARAMETER(level); UNREFERENCED_PARAMETER(buf);
    return STATUS_NOT_SUPPORTED;
}

/* ---------------- WDF plumbing ---------------- */

EVT_WDF_DRIVER_DEVICE_ADD BattDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE BattPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE BattRelease;
EVT_WDF_DEVICE_D0_ENTRY BattD0Entry;
EVT_WDF_DEVICE_D0_EXIT BattD0Exit;
EVT_WDF_TIMER BattTimer;
EVT_WDF_WORKITEM BattSampleWork;
EVT_WDFDEVICE_WDM_IRP_PREPROCESS BattIoctlPre;

static const GUID PipaGuidBattery = { 0x72631e54, 0x78a4, 0x11d0, { 0xbc, 0xf7, 0x00, 0xaa, 0x00, 0xb7, 0xb3, 0x2a } };   /* GUID_DEVICE_BATTERY */
static ULONG DumpInterfaces(PBATT_CTX c)
{
    PWSTR list = NULL, p; NTSTATUS st; ULONG n = 0;
    st = IoGetDeviceInterfaces(&PipaGuidBattery, NULL, 0, &list);
    LOG("GUID_DEVICE_BATTERY interfaces st=%08X, ioctls so far %lu", st, c->ioctls);
    if (NT_SUCCESS(st) && list) {
        for (p = list; *p; p += wcslen(p) + 1) { LOG("  [%lu] %ws", n, p); n++; }
        if (!n) LOG("  (none enabled)");
        ExFreePool(list);
    }
    return n;
}

/* battc registered nothing visible: publish GUID_DEVICE_BATTERY on our PDO ourselves so the power manager opens us */
EVT_WDF_WORKITEM BattIfWork;
VOID BattIfWork(WDFWORKITEM w)
{
    PBATT_CTX c = BattCtx(WdfWorkItemGetParentObject(w));
    UNICODE_STRING link; NTSTATUS st;
    if (DumpInterfaces(c)) return;
    if (c->battInterfaceLink.Buffer != NULL) return;
    st = IoRegisterDeviceInterface(WdfDeviceWdmGetPhysicalDevice(c->dev), &PipaGuidBattery, NULL, &link);
    LOG("IoRegisterDeviceInterface st=%08X", st);
    if (NT_SUCCESS(st)) {
        st = IoSetDeviceInterfaceState(&link, TRUE);
        LOG("IoSetDeviceInterfaceState %wZ st=%08X", &link, st);
        if (NT_SUCCESS(st)) {
            c->battInterfaceLink = link;
            c->battInterfaceEnabled = TRUE;
        } else {
            RtlFreeUnicodeString(&link);
        }
    }
    DumpInterfaces(c);
}

static VOID PublishFgTelemetryRegistry(PBATT_CTX c, const BATT_SAMPLE *s)
{
    WDFKEY k;
    UNICODE_STRING u;
    ULONG socPct;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL || !s->ok) return;
    socPct = (s->socPermille + 5u) / 10u;
    if (socPct > 100u) socPct = 100u;

    if (c->havePublished &&
        c->lastPubSocPct == socPct &&
        c->lastPubTempDeciC == s->tempDeciC &&
        c->lastPubOnline == s->online) {
        return;
    }

    if (!NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(c->dev), KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }

    RtlInitUnicodeString(&u, L"FgSocPct");   (VOID)WdfRegistryAssignULong(k, &u, socPct);
    RtlInitUnicodeString(&u, L"FgTempCx10"); (VOID)WdfRegistryAssignULong(k, &u, (ULONG)s->tempDeciC);
    RtlInitUnicodeString(&u, L"FgOnline");   (VOID)WdfRegistryAssignULong(k, &u, s->online ? 1u : 0u);
    RtlInitUnicodeString(&u, L"FgVbatMv");   (VOID)WdfRegistryAssignULong(k, &u, s->mV);
    RtlInitUnicodeString(&u, L"FgIbatMa");   (VOID)WdfRegistryAssignULong(k, &u, (ULONG)s->mA);
    WdfRegistryClose(k);

    c->lastPubSocPct = socPct;
    c->lastPubTempDeciC = s->tempDeciC;
    c->lastPubOnline = s->online;
    c->havePublished = TRUE;
}

VOID BattSampleWork(WDFWORKITEM w)
{
    PBATT_CTX c = BattCtx(WdfWorkItemGetParentObject(w));
    BATT_SAMPLE cur, prev;
    BATTERY_NOTIFY notifyCopy;
    BOOLEAN notifyArmedCopy;
    BOOLEAN doNotify = FALSE;

    if (InterlockedCompareExchange(&c->active, 0, 0) == 0) return;
    if (!c->core || !c->obs) return;

    Sample(c, &cur);
    PublishFgTelemetryRegistry(c, &cur);

    WdfSpinLockAcquire(c->sampleLock);
    notifyArmedCopy = c->notifyArmed;
    notifyCopy = c->notify;
    if (!c->haveLastNotify) {
        c->lastNotifySample = cur;
        c->haveLastNotify = TRUE;
        doNotify = TRUE;
    } else {
        prev = c->lastNotifySample;
        doNotify = ShouldNotifyStatusChange(&prev, &cur, notifyArmedCopy, &notifyCopy);
        if (doNotify) {
            c->lastNotifySample = cur;
        }
    }
    WdfSpinLockRelease(c->sampleLock);

    if (doNotify && c->classHandle && InterlockedCompareExchange(&c->active, 0, 0) != 0) {
        BatteryClassStatusNotify(c->classHandle);
    }
}

VOID BattTimer(WDFTIMER t)
{
    PBATT_CTX c = BattCtx(WdfTimerGetParentObject(t));
    if (InterlockedCompareExchange(&c->active, 0, 0) == 0) return;
    if (c->sampleWork) WdfWorkItemEnqueue(c->sampleWork);
    if (c->ticks++ == 0 && c->ifWork) WdfWorkItemEnqueue(c->ifWork);   /* ~2 s after start */
}

NTSTATUS BattIoctlPre(WDFDEVICE dev, PIRP irp)
{
    PBATT_CTX c = BattCtx(dev);
    NTSTATUS st;
    if (c->classHandle) {
        c->ioctls++;
        { static ULONG n; if (n++ < 3) LOG("ioctl %08lX", IoGetCurrentIrpStackLocation(irp)->Parameters.DeviceIoControl.IoControlCode); }
        st = BatteryClassIoctl(c->classHandle, irp);
        if (st != STATUS_NOT_SUPPORTED) return st;   /* battc completed it */
    }
    IoSkipCurrentIrpStackLocation(irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(dev, irp);
}

NTSTATUS BattPrepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xlat)
{
    PBATT_CTX c = BattCtx(dev);
    BATTERY_MINIPORT_INFO mi;
    BATT_SAMPLE s;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(raw); UNREFERENCED_PARAMETER(xlat);
    if (!c->core) c->core = MapPhys(SPMI_CORE, SPMI_CORE_SZ);
    if (!c->obs)  c->obs  = MapPhys(SPMI_OBS, SPMI_OBS_SZ);
    if (!c->core || !c->obs) { LOG("map failed"); return STATUS_INSUFFICIENT_RESOURCES; }
    LOG("spmi arb version %08X (kdquick)", RR(c->core, 0));
    CacheSid2Apids(c);
    Sample(c, &s);
    PublishFgTelemetryRegistry(c, &s);
    WdfSpinLockAcquire(c->sampleLock);
    c->lastNotifySample = s;
    c->haveLastNotify = TRUE;
    WdfSpinLockRelease(c->sampleLock);
    LOG("ok=%u soc=%lu.%lu%% %lu mV %ld mA %ld.%ld C online=%u chg=%u", s.ok, s.socPermille / 10, s.socPermille % 10,
        s.mV, s.mA, s.tempDeciC / 10, s.tempDeciC % 10, s.online, s.chgState);
    if (!s.ok) LOG("first SOC read failed - starting anyway, later polls will update");
    c->tag = 1;
    if (!c->classHandle) {
        RtlZeroMemory(&mi, sizeof(mi));
        mi.MajorVersion = BATTERY_CLASS_MAJOR_VERSION;
        mi.MinorVersion = BATTERY_CLASS_MINOR_VERSION;
        mi.Context = c;
        mi.QueryTag = QueryTag;
        mi.QueryInformation = QueryInformation;
        mi.SetInformation = SetInformation;
        mi.QueryStatus = QueryStatus;
        mi.SetStatusNotify = SetStatusNotify;
        mi.DisableStatusNotify = DisableStatusNotify;
        mi.Pdo = WdfDeviceWdmGetPhysicalDevice(dev);
        mi.DeviceName = NULL;
        st = BatteryClassInitializeDevice(&mi, &c->classHandle);
        LOG("BatteryClassInitializeDevice st=%08X", st);
        if (!NT_SUCCESS(st)) { c->classHandle = NULL; return st; }
    }
    DumpInterfaces(c);
    (VOID)InterlockedExchange(&c->active, 1);
    (VOID)WdfTimerStart(c->timer, WDF_REL_TIMEOUT_IN_MS(2000));
    return STATUS_SUCCESS;
}

NTSTATUS BattD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PBATT_CTX c = BattCtx(dev);
    (VOID)InterlockedExchange(&c->active, 1);
    if (prev != WdfPowerDeviceD3Final) {
        /* Force one fresh post-sleep notification even if SoC changed by < 0.5% */
        WdfSpinLockAcquire(c->sampleLock);
        c->haveLastNotify = FALSE;
        WdfSpinLockRelease(c->sampleLock);
        if (c->sampleWork) WdfWorkItemEnqueue(c->sampleWork);
        if (c->timer) (VOID)WdfTimerStart(c->timer, WDF_REL_TIMEOUT_IN_MS(POLL_MS));
    }
    return STATUS_SUCCESS;
}

NTSTATUS BattD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE targetState)
{
    PBATT_CTX c = BattCtx(dev);
    BOOLEAN passive = (KeGetCurrentIrql() == PASSIVE_LEVEL) ? TRUE : FALSE;
    UNREFERENCED_PARAMETER(targetState);
    (VOID)InterlockedExchange(&c->active, 0);
    if (c->timer) (VOID)WdfTimerStop(c->timer, passive);
    if (passive && c->sampleWork) WdfWorkItemFlush(c->sampleWork);
    return STATUS_SUCCESS;
}

NTSTATUS BattRelease(WDFDEVICE dev, WDFCMRESLIST xlat)
{
    PBATT_CTX c = BattCtx(dev);
    BOOLEAN passive = (KeGetCurrentIrql() == PASSIVE_LEVEL) ? TRUE : FALSE;
    PUCHAR coreMap, obsMap;
    UNREFERENCED_PARAMETER(xlat);
    (VOID)InterlockedExchange(&c->active, 0);
    if (c->timer) (VOID)WdfTimerStop(c->timer, passive);
    if (passive) {
        if (c->sampleWork) WdfWorkItemFlush(c->sampleWork);
        if (c->ifWork) WdfWorkItemFlush(c->ifWork);
    }
    if (c->battInterfaceLink.Buffer != NULL) {
        if (c->battInterfaceEnabled) {
            (VOID)IoSetDeviceInterfaceState(&c->battInterfaceLink, FALSE);
            c->battInterfaceEnabled = FALSE;
        }
        RtlFreeUnicodeString(&c->battInterfaceLink);
        RtlZeroMemory(&c->battInterfaceLink, sizeof(c->battInterfaceLink));
    }
    if (c->classHandle) { BatteryClassUnload(c->classHandle); c->classHandle = NULL; }
    if (passive) WdfWaitLockAcquire(c->waitLock, NULL);
    coreMap = c->core; c->core = NULL;
    obsMap  = c->obs;  c->obs  = NULL;
    if (passive) WdfWaitLockRelease(c->waitLock);
    if (coreMap) MmUnmapIoSpace(coreMap, SPMI_CORE_SZ);
    if (obsMap)  MmUnmapIoSpace(obsMap, SPMI_OBS_SZ);
    return STATUS_SUCCESS;
}

NTSTATUS BattDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES a;
    WDF_TIMER_CONFIG tc;
    WDF_WORKITEM_CONFIG wc;
    WDFDEVICE dev;
    PBATT_CTX c;
    NTSTATUS st;
    UNREFERENCED_PARAMETER(drv);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_BATTERY);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = BattPrepare;
    pnp.EvtDeviceReleaseHardware = BattRelease;
    pnp.EvtDeviceD0Entry = BattD0Entry;
    pnp.EvtDeviceD0Exit = BattD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    st = WdfDeviceInitAssignWdmIrpPreprocessCallback(init, BattIoctlPre, IRP_MJ_DEVICE_CONTROL, NULL, 0);   /* no minor-function filter: IOCTL IRPs have minor 0 */
    if (!NT_SUCCESS(st)) return st;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, BATT_CTX);
    a.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(st)) return st;
    c = BattCtx(dev);
    c->dev = dev;
    c->tag = BATTERY_TAG_INVALID;

    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfWaitLockCreate(&a, &c->waitLock);
    if (!NT_SUCCESS(st)) return st;

    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfSpinLockCreate(&a, &c->sampleLock);
    if (!NT_SUCCESS(st)) return st;

    WDF_TIMER_CONFIG_INIT_PERIODIC(&tc, BattTimer, POLL_MS);
    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = dev;   /* DISPATCH: KMDF rejects periodic passive timers (C00000BB) */
    a.ExecutionLevel = WdfExecutionLevelDispatch;
    tc.AutomaticSerialization = FALSE;
    st = WdfTimerCreate(&tc, &a, &c->timer);
    if (!NT_SUCCESS(st)) return st;

    WDF_WORKITEM_CONFIG_INIT(&wc, BattIfWork);
    wc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfWorkItemCreate(&wc, &a, &c->ifWork);
    if (!NT_SUCCESS(st)) return st;

    WDF_WORKITEM_CONFIG_INIT(&wc, BattSampleWork);
    wc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&a); a.ParentObject = dev;
    st = WdfWorkItemCreate(&wc, &a, &c->sampleWork);
    LOG("device add st=%08X", st);
    return st;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, BattDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
