/*
 * pipahall.c - KMDF Magnetic Hall Cover (Lid) Sensor Driver for Xiaomi Pad 6 (pipa).
 *
 * Hardware (ref_linux/sm8250-xiaomi-pipa-pipamainline.dts):
 *   event-hall-sensor: TLMM GPIO 110, GPIO_ACTIVE_LOW, PullUp, 15 ms debounce, wakeup-source.
 *   Pin == 0 -> magnet near (cover closed)
 *   Pin == 1 -> magnet away (cover open)
 *
 * ACPI Contract (ACPI\PIPA0C0D, \_SB.HALL via make_pipa_k.py --pipa-hall):
 *   _CRS:
 *     GpioInt(Edge, ActiveBoth, ExclusiveAndWake, PullUp, 1500, "\_SB.GIO0", 0, ResourceConsumer) { 110 }
 *     GpioIo(Exclusive, PullUp, 0, 1500, IoRestrictionInputOnly, "\_SB.GIO0", 0, ResourceConsumer) { 110 }
 *
 * Windows Integration:
 *   Publishes GUID_DEVICE_LID ({4AFA3D52-74A7-11d0-be5e-00A0C9062857}) and services
 *   IOCTL_GET_SYS_BUTTON_CAPS / IOCTL_GET_SYS_BUTTON_EVENT directly for Windows Power Manager.
 *   Registry overrides under Services\pipahall\Parameters:
 *     EnableLidEvent (DWORD, default 1): 0 = telemetry/log only (never sends lid-close to Windows)
 *     ActiveLow      (DWORD, default 1): 1 = pin low means closed (pipa default)
 *     DebounceMs     (DWORD, default 15): software debounce window (0..500 ms)
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <poclass.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "pipahall: " fmt "\n", __VA_ARGS__)

/* Fallback GPIO IOCTL definitions (matches WDK <gpio.h>) */
#ifndef FILE_DEVICE_GPIO
#define FILE_DEVICE_GPIO            0x00000039u
#endif
#ifndef IOCTL_GPIO_READ_PINS
#define IOCTL_GPIO_READ_PINS        CTL_CODE(FILE_DEVICE_GPIO, 0x0, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

/* Fallback poclass.h definitions in case WDK headers vary */
#ifndef SYS_BUTTON_LID
#define SYS_BUTTON_LID              0x00000004u
#endif
#ifndef SYS_BUTTON_LID_OPEN
#define SYS_BUTTON_LID_OPEN         0x00010000u
#endif
#ifndef SYS_BUTTON_LID_CLOSED
#define SYS_BUTTON_LID_CLOSED       0x00020000u
#endif
#ifndef SYS_BUTTON_LID_INITIAL
#define SYS_BUTTON_LID_INITIAL      0x00040000u
#endif
#ifndef SYS_BUTTON_LID_CHANGED
#define SYS_BUTTON_LID_CHANGED      0x00080000u
#endif
#ifndef IOCTL_GET_SYS_BUTTON_CAPS
#define IOCTL_GET_SYS_BUTTON_CAPS   CTL_CODE(FILE_DEVICE_BATTERY, 0x0, METHOD_BUFFERED, FILE_READ_ACCESS)
#endif
#ifndef IOCTL_GET_SYS_BUTTON_EVENT
#define IOCTL_GET_SYS_BUTTON_EVENT  CTL_CODE(FILE_DEVICE_BATTERY, 0x1, METHOD_BUFFERED, FILE_READ_ACCESS)
#endif

#define HALL_GPIO_TIMEOUT_MS        500u
#define HALL_DEFAULT_DEBOUNCE_MS    15u
#define HALL_MAX_DEBOUNCE_MS        500u

/* GUID_DEVICE_LID {4AFA3D52-74A7-11d0-be5e-00A0C9062857} */
static const GUID PipaGuidDeviceLid = {
    0x4AFA3D52u, 0x74A7u, 0x11D0u, { 0xBEu, 0x5Eu, 0x00u, 0xA0u, 0xC9u, 0x06u, 0x28u, 0x57u }
};

typedef struct _HALL_CTX {
    WDFDEVICE device;
    WDFWAITLOCK lock;
    WDFQUEUE waitQ;
    WDFTIMER debounceTimer;
    WDFINTERRUPT irq;
    WDFIOTARGET gpioTarget;
    LARGE_INTEGER gpioConnId;
    BOOLEAN hasGpioConn;
    BOOLEAN irqConnected;
    BOOLEAN started;
    BOOLEAN lidOpen;
    BOOLEAN initialReported;
    BOOLEAN stateKnown;
    UCHAR lastRawPin;
    ULONG enableLidEvent;
    ULONG activeLow;
    ULONG debounceMs;
    ULONG pendingEvent;
    ULONG changeCount;
    LONG volatile irqEnabled;
    LONG volatile irqCount;
    NTSTATUS lastGpioStatus;
} HALL_CTX, *PHALL_CTX;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(HALL_CTX, GetHallCtx)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD HallDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE HallPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE HallReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY HallD0Entry;
EVT_WDF_DEVICE_D0_EXIT HallD0Exit;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL HallIoDeviceControl;
EVT_WDF_INTERRUPT_ISR HallIrqIsr;
EVT_WDF_INTERRUPT_WORKITEM HallIrqWorkItem;
EVT_WDF_TIMER HallDebounceTimer;

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID HallWriteStatusReg(_In_ PHALL_CTX c)
{
    WDFKEY paramsKey = NULL;
    WDFKEY statusKey = NULL;
    NTSTATUS st;
    DECLARE_CONST_UNICODE_STRING(statusSub, L"Status");
    DECLARE_CONST_UNICODE_STRING(vLidOpen, L"LidOpen");
    DECLARE_CONST_UNICODE_STRING(vRawPin, L"RawPin");
    DECLARE_CONST_UNICODE_STRING(vIrqCount, L"IrqCount");
    DECLARE_CONST_UNICODE_STRING(vChangeCount, L"ChangeCount");
    DECLARE_CONST_UNICODE_STRING(vEnableLid, L"EnableLidEvent");
    DECLARE_CONST_UNICODE_STRING(vLastSt, L"LastGpioStatus");

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    st = WdfDriverOpenParametersRegistryKey(
        WdfDeviceGetDriver(c->device), KEY_WRITE | KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &paramsKey);
    if (!NT_SUCCESS(st)) {
        return;
    }

    st = WdfRegistryCreateKey(
        paramsKey, &statusSub, KEY_SET_VALUE, REG_OPTION_NON_VOLATILE, NULL,
        WDF_NO_OBJECT_ATTRIBUTES, &statusKey);
    if (NT_SUCCESS(st)) {
        (VOID)WdfRegistryAssignULong(statusKey, &vLidOpen, c->lidOpen ? 1u : 0u);
        (VOID)WdfRegistryAssignULong(statusKey, &vRawPin, (ULONG)c->lastRawPin);
        (VOID)WdfRegistryAssignULong(statusKey, &vIrqCount, (ULONG)InterlockedCompareExchange(&c->irqCount, 0, 0));
        (VOID)WdfRegistryAssignULong(statusKey, &vChangeCount, c->changeCount);
        (VOID)WdfRegistryAssignULong(statusKey, &vEnableLid, c->enableLidEvent);
        (VOID)WdfRegistryAssignULong(statusKey, &vLastSt, (ULONG)c->lastGpioStatus);
        WdfRegistryClose(statusKey);
    }

    WdfRegistryClose(paramsKey);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID HallLoadConfig(_Inout_ PHALL_CTX c)
{
    WDFKEY paramsKey = NULL;
    NTSTATUS st;
    ULONG val = 0;

    c->enableLidEvent = 1u;
    c->activeLow = 1u;
    c->debounceMs = HALL_DEFAULT_DEBOUNCE_MS;

    st = WdfDriverOpenParametersRegistryKey(
        WdfDeviceGetDriver(c->device), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &paramsKey);
    if (!NT_SUCCESS(st)) {
        return;
    }

    {
        DECLARE_CONST_UNICODE_STRING(name, L"EnableLidEvent");
        if (NT_SUCCESS(WdfRegistryQueryULong(paramsKey, &name, &val))) {
            c->enableLidEvent = (val != 0u) ? 1u : 0u;
        }
    }
    {
        DECLARE_CONST_UNICODE_STRING(name, L"ActiveLow");
        if (NT_SUCCESS(WdfRegistryQueryULong(paramsKey, &name, &val))) {
            c->activeLow = (val != 0u) ? 1u : 0u;
        }
    }
    {
        DECLARE_CONST_UNICODE_STRING(name, L"DebounceMs");
        if (NT_SUCCESS(WdfRegistryQueryULong(paramsKey, &name, &val))) {
            c->debounceMs = (val > HALL_MAX_DEBOUNCE_MS) ? HALL_MAX_DEBOUNCE_MS : val;
        }
    }

    WdfRegistryClose(paramsKey);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS HallOpenGpioTarget(_Inout_ PHALL_CTX c)
{
    WCHAR pathBuf[RESOURCE_HUB_PATH_CHARS];
    UNICODE_STRING pathUs;
    WDF_IO_TARGET_OPEN_PARAMS openParams;
    NTSTATUS st;

    if (!c->hasGpioConn) {
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (c->gpioTarget != NULL) {
        return STATUS_SUCCESS;
    }

    RtlInitEmptyUnicodeString(&pathUs, pathBuf, sizeof(pathBuf));
    st = RESOURCE_HUB_CREATE_PATH_FROM_ID(&pathUs, c->gpioConnId.LowPart, c->gpioConnId.HighPart);
    if (!NT_SUCCESS(st)) {
        LOG("RESOURCE_HUB_CREATE_PATH_FROM_ID failed st=0x%08X", st);
        return st;
    }

    st = WdfIoTargetCreate(c->device, WDF_NO_OBJECT_ATTRIBUTES, &c->gpioTarget);
    if (!NT_SUCCESS(st)) {
        LOG("WdfIoTargetCreate failed st=0x%08X", st);
        return st;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&openParams, &pathUs, FILE_GENERIC_READ);
    openParams.ShareAccess = FILE_SHARE_READ | FILE_SHARE_WRITE;

    st = WdfIoTargetOpen(c->gpioTarget, &openParams);
    if (!NT_SUCCESS(st)) {
        LOG("WdfIoTargetOpen(%wZ) failed st=0x%08X", &pathUs, st);
        WdfObjectDelete(c->gpioTarget);
        c->gpioTarget = NULL;
        return st;
    }

    LOG("opened GPIO target %wZ", &pathUs);
    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS HallReadPinLocked(_Inout_ PHALL_CTX c, _Out_ UCHAR *pinOut)
{
    WDF_MEMORY_DESCRIPTOR outDesc;
    WDF_REQUEST_SEND_OPTIONS opts;
    UCHAR val = 1u;
    ULONG_PTR bytesRet = 0;
    NTSTATUS st;

    *pinOut = 1u;

    if (c->gpioTarget == NULL) {
        c->lastGpioStatus = STATUS_DEVICE_NOT_READY;
        return STATUS_DEVICE_NOT_READY;
    }

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, &val, sizeof(val));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(HALL_GPIO_TIMEOUT_MS);

    st = WdfIoTargetSendIoctlSynchronously(
        c->gpioTarget, NULL, IOCTL_GPIO_READ_PINS, NULL, &outDesc, &opts, &bytesRet);
    c->lastGpioStatus = st;
    if (NT_SUCCESS(st)) {
        *pinOut = (UCHAR)(val & 1u);
        c->lastRawPin = *pinOut;
    }
    return st;
}

/* Caller holds c->lock at PASSIVE_LEVEL. Pops a pended IOCTL_GET_SYS_BUTTON_EVENT for completion outside c->lock. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID HallQueueOrPopEventLocked(
    _Inout_ PHALL_CTX c,
    _In_ ULONG eventFlags,
    _Out_ WDFREQUEST *reqOut,
    _Out_ ULONG *evOut
)
{
    WDFREQUEST req = NULL;
    NTSTATUS st;

    *reqOut = NULL;
    *evOut = 0u;

    st = WdfIoQueueRetrieveNextRequest(c->waitQ, &req);
    if (NT_SUCCESS(st) && req != NULL) {
        c->pendingEvent = 0u;
        *reqOut = req;
        *evOut = eventFlags;
    } else {
        c->pendingEvent = eventFlags;
    }
}

/* Must be called OUTSIDE c->lock so synchronous IRP re-submission cannot deadlock. */
static VOID HallCompleteEventRequest(_In_opt_ WDFREQUEST req, _In_ ULONG eventFlags)
{
    PULONG outBuf = NULL;
    size_t outLen = 0;
    NTSTATUS bufSt;

    if (req == NULL) {
        return;
    }
    bufSt = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), (PVOID *)&outBuf, &outLen);
    if (NT_SUCCESS(bufSt) && outBuf != NULL) {
        *outBuf = eventFlags;
        WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, sizeof(ULONG));
    } else {
        WdfRequestComplete(req, STATUS_BUFFER_TOO_SMALL);
    }
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID HallSampleAndReportLocked(
    _Inout_ PHALL_CTX c,
    _In_ BOOLEAN isInitial,
    _Out_ WDFREQUEST *reqOut,
    _Out_ ULONG *evOut
)
{
    UCHAR pinVal = 1u;
    BOOLEAN newOpen;
    NTSTATUS st;

    *reqOut = NULL;
    *evOut = 0u;

    st = HallReadPinLocked(c, &pinVal);
    if (!NT_SUCCESS(st)) {
        if (isInitial && !c->stateKnown) {
            /* Fail-safe: assume lid is open if GPIO read fails at boot so tablet never sleeps on boot. */
            c->lidOpen = TRUE;
            c->stateKnown = TRUE;
            LOG("initial GPIO read failed st=0x%08X; assuming lid OPEN", st);
        } else {
            LOG("GPIO read failed st=0x%08X", st);
        }
        HallWriteStatusReg(c);
        return;
    }

    newOpen = (c->activeLow != 0u) ? (pinVal != 0u) : (pinVal == 0u);

    if (!c->stateKnown) {
        c->lidOpen = newOpen;
        c->stateKnown = TRUE;
        LOG("initial lid state: %s (pin=%u, activeLow=%lu, enableLidEvent=%lu)",
            c->lidOpen ? "OPEN" : "CLOSED", (ULONG)pinVal, c->activeLow, c->enableLidEvent);
        HallWriteStatusReg(c);
        return;
    }

    if (newOpen != c->lidOpen) {
        ULONG ev;
        c->lidOpen = newOpen;
        c->changeCount++;
        LOG("lid state changed -> %s (pin=%u, changes=%lu, irqs=%ld)",
            c->lidOpen ? "OPEN" : "CLOSED", (ULONG)pinVal, c->changeCount,
            InterlockedCompareExchange(&c->irqCount, 0, 0));

        if (c->enableLidEvent != 0u) {
            ev = SYS_BUTTON_LID | SYS_BUTTON_LID_CHANGED |
                 (c->lidOpen ? SYS_BUTTON_LID_OPEN : SYS_BUTTON_LID_CLOSED);
            HallQueueOrPopEventLocked(c, ev, reqOut, evOut);
        }
        HallWriteStatusReg(c);
    }
}

_Use_decl_annotations_
VOID HallDebounceTimer(WDFTIMER timer)
{
    PHALL_CTX c = GetHallCtx(WdfTimerGetParentObject(timer));
    WDFREQUEST reqToComplete = NULL;
    ULONG evToComplete = 0u;

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->started) {
        HallSampleAndReportLocked(c, FALSE, &reqToComplete, &evToComplete);
    }
    WdfWaitLockRelease(c->lock);

    HallCompleteEventRequest(reqToComplete, evToComplete);
}

/* DIRQL-safe ISR (also valid at PASSIVE_LEVEL when PassiveHandling=TRUE). */
_Use_decl_annotations_
BOOLEAN HallIrqIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PHALL_CTX c = GetHallCtx(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(MessageID);

    if (InterlockedCompareExchange(&c->irqEnabled, 0, 0) == 0) {
        return TRUE;
    }

    (VOID)InterlockedIncrement(&c->irqCount);
    (VOID)WdfInterruptQueueWorkItemForIsr(Interrupt);
    return TRUE;
}

_Use_decl_annotations_
VOID HallIrqWorkItem(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PHALL_CTX c = GetHallCtx(WdfInterruptGetDevice(Interrupt));
    WDFREQUEST reqToComplete = NULL;
    ULONG evToComplete = 0u;

    UNREFERENCED_PARAMETER(AssociatedObject);

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->started && InterlockedCompareExchange(&c->irqEnabled, 0, 0) != 0) {
        if (c->debounceMs > 0u && c->debounceTimer != NULL) {
            (VOID)WdfTimerStart(c->debounceTimer, WDF_REL_TIMEOUT_IN_MS(c->debounceMs));
        } else {
            HallSampleAndReportLocked(c, FALSE, &reqToComplete, &evToComplete);
        }
    }
    WdfWaitLockRelease(c->lock);

    HallCompleteEventRequest(reqToComplete, evToComplete);
}

_Use_decl_annotations_
VOID HallIoDeviceControl(
    WDFQUEUE Queue,
    WDFREQUEST Request,
    size_t OutputBufferLength,
    size_t InputBufferLength,
    ULONG IoControlCode
)
{
    PHALL_CTX c = GetHallCtx(WdfIoQueueGetDevice(Queue));
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(InputBufferLength);

    switch (IoControlCode) {
    case IOCTL_GET_SYS_BUTTON_CAPS: {
        PULONG outBuf = NULL;
        size_t outLen = 0;

        if (OutputBufferLength < sizeof(ULONG)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        st = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID *)&outBuf, &outLen);
        if (NT_SUCCESS(st) && outBuf != NULL) {
            *outBuf = SYS_BUTTON_LID;
            info = sizeof(ULONG);
        }
        break;
    }

    case IOCTL_GET_SYS_BUTTON_EVENT: {
        PULONG outBuf = NULL;
        size_t outLen = 0;
        ULONG evToSend = 0u;
        BOOLEAN completeNow = FALSE;

        if (OutputBufferLength < sizeof(ULONG)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->initialReported) {
            BOOLEAN reportOpen = (c->enableLidEvent != 0u) ? c->lidOpen : TRUE;
            c->initialReported = TRUE;
            c->pendingEvent = 0u;
            evToSend = SYS_BUTTON_LID | SYS_BUTTON_LID_INITIAL |
                       (reportOpen ? SYS_BUTTON_LID_OPEN : SYS_BUTTON_LID_CLOSED);
            completeNow = TRUE;
        } else if (c->pendingEvent != 0u) {
            evToSend = c->pendingEvent;
            c->pendingEvent = 0u;
            completeNow = TRUE;
        } else {
            st = WdfRequestForwardToIoQueue(Request, c->waitQ);
            WdfWaitLockRelease(c->lock);
            if (NT_SUCCESS(st)) {
                return;
            }
            WdfRequestComplete(Request, st);
            return;
        }
        WdfWaitLockRelease(c->lock);

        if (completeNow) {
            st = WdfRequestRetrieveOutputBuffer(Request, sizeof(ULONG), (PVOID *)&outBuf, &outLen);
            if (NT_SUCCESS(st) && outBuf != NULL) {
                *outBuf = evToSend;
                info = sizeof(ULONG);
            }
        }
        break;
    }

    default:
        st = STATUS_NOT_SUPPORTED;
        break;
    }

    WdfRequestCompleteWithInformation(Request, st, info);
}

_Use_decl_annotations_
NTSTATUS HallPrepareHardware(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PHALL_CTX c = GetHallCtx(dev);
    ULONG count;
    ULONG i;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqRaw = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqXl = NULL;
    NTSTATUS st;

    HallLoadConfig(c);

    count = WdfCmResourceListGetCount(xl);
    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xl, i);
        if (r->Type == CmResourceTypeConnection &&
            r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO &&
            !c->hasGpioConn) {
            c->gpioConnId.LowPart = r->u.Connection.IdLowPart;
            c->gpioConnId.HighPart = r->u.Connection.IdHighPart;
            c->hasGpioConn = TRUE;
            LOG("found GPIO IO connection id=0x%08lX:%08lX",
                (ULONG)c->gpioConnId.HighPart, c->gpioConnId.LowPart);
        } else if (r->Type == CmResourceTypeInterrupt && irqXl == NULL) {
            irqXl = r;
            irqRaw = WdfCmResourceListGetDescriptor(raw, i);
        }
    }

    if (c->hasGpioConn) {
        st = HallOpenGpioTarget(c);
        if (!NT_SUCCESS(st)) {
            LOG("GPIO target open failed st=0x%08X (lid state reads unavailable)", st);
        }
    } else {
        LOG("no GpioIo resource in _CRS; lid state reads unavailable");
    }

    if (irqXl != NULL && irqRaw != NULL) {
        if (c->irq == NULL) {
            WDF_INTERRUPT_CONFIG ic;
            WDF_INTERRUPT_CONFIG_INIT(&ic, HallIrqIsr, NULL);
            ic.InterruptRaw = irqRaw;
            ic.InterruptTranslated = irqXl;
            ic.AutomaticSerialization = FALSE;
            ic.PassiveHandling = TRUE;
            ic.EvtInterruptWorkItem = HallIrqWorkItem;
            st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->irq);
            if (!NT_SUCCESS(st)) {
                ic.PassiveHandling = FALSE;
                st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->irq);
            }
            if (NT_SUCCESS(st)) {
                c->irqConnected = TRUE;
                LOG("connected Hall IRQ vec=0x%lX passive=%lu",
                    irqXl->u.Interrupt.Vector, (ULONG)ic.PassiveHandling);
            } else {
                LOG("WdfInterruptCreate failed st=0x%08X", st);
            }
        } else {
            c->irqConnected = TRUE;
        }
    } else {
        LOG("no GpioInt resource in _CRS");
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS HallReleaseHardware(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PHALL_CTX c = GetHallCtx(dev);

    UNREFERENCED_PARAMETER(xl);

    (VOID)InterlockedExchange(&c->irqEnabled, 0);

    WdfWaitLockAcquire(c->lock, NULL);
    c->started = FALSE;
    c->irqConnected = FALSE;
    WdfWaitLockRelease(c->lock);

    if (c->debounceTimer != NULL) {
        WdfTimerStop(c->debounceTimer, TRUE);
    }
    if (c->waitQ != NULL) {
        WdfIoQueuePurgeSynchronously(c->waitQ);
    }
    if (c->gpioTarget != NULL) {
        WdfIoTargetClose(c->gpioTarget);
        WdfObjectDelete(c->gpioTarget);
        c->gpioTarget = NULL;
    }
    c->hasGpioConn = FALSE;
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS HallD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PHALL_CTX c = GetHallCtx(dev);
    WDFREQUEST reqToComplete = NULL;
    ULONG evToComplete = 0u;

    LOG("D0 entry (from D%d)", (int)prev - 1);

    WdfWaitLockAcquire(c->lock, NULL);
    c->started = TRUE;
    HallSampleAndReportLocked(c, !c->stateKnown, &reqToComplete, &evToComplete);
    if (c->irqConnected) {
        (VOID)InterlockedExchange(&c->irqEnabled, 1);
    }
    WdfWaitLockRelease(c->lock);

    HallCompleteEventRequest(reqToComplete, evToComplete);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS HallD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    PHALL_CTX c = GetHallCtx(dev);

    LOG("D0 exit -> D%d", (int)target - 1);

    (VOID)InterlockedExchange(&c->irqEnabled, 0);

    WdfWaitLockAcquire(c->lock, NULL);
    c->started = FALSE;
    WdfWaitLockRelease(c->lock);

    if (c->debounceTimer != NULL) {
        WdfTimerStop(c->debounceTimer, TRUE);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS HallDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG qc;
    WDF_TIMER_CONFIG tc;
    WDF_OBJECT_ATTRIBUTES ta;
    WDFDEVICE dev;
    WDFQUEUE defQ;
    PHALL_CTX c;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(drv);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = HallPrepareHardware;
    pnp.EvtDeviceReleaseHardware = HallReleaseHardware;
    pnp.EvtDeviceD0Entry = HallD0Entry;
    pnp.EvtDeviceD0Exit = HallD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, HALL_CTX);
    st = WdfDeviceCreate(&init, &attrs, &dev);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    c = GetHallCtx(dev);
    c->device = dev;
    c->lidOpen = TRUE;
    c->lastRawPin = 1u;
    c->enableLidEvent = 1u;
    c->activeLow = 1u;
    c->debounceMs = HALL_DEFAULT_DEBOUNCE_MS;

    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = dev;
    st = WdfWaitLockCreate(&attrs, &c->lock);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWaitLockCreate failed st=0x%08X", st);
        return st;
    }

    WDF_TIMER_CONFIG_INIT(&tc, HallDebounceTimer);
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&ta);
    ta.ParentObject = dev;
    ta.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfTimerCreate(&tc, &ta, &c->debounceTimer);
    if (!NT_SUCCESS(st)) {
        LOG("WdfTimerCreate failed st=0x%08X", st);
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
    qc.EvtIoDeviceControl = HallIoDeviceControl;
    qc.PowerManaged = WdfFalse;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &attrs, &defQ);
    if (!NT_SUCCESS(st)) {
        LOG("default queue create failed st=0x%08X", st);
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT(&qc, WdfIoQueueDispatchManual);
    qc.PowerManaged = WdfFalse;
    st = WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, &c->waitQ);
    if (!NT_SUCCESS(st)) {
        LOG("wait queue create failed st=0x%08X", st);
        return st;
    }

    st = WdfDeviceCreateDeviceInterface(dev, &PipaGuidDeviceLid, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateDeviceInterface(GUID_DEVICE_LID) failed st=0x%08X", st);
        return st;
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regPath)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, HallDeviceAdd);
    return WdfDriverCreate(drv, regPath, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}
