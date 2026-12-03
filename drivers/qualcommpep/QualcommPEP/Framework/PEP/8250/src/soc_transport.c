#include "soc_transport.h"
#include "soc_model.h"
#include "perf_target.h"
#include "lpi.h"
#if defined(PEP_TARGET_8250)
#include "tsens.h"
#endif
#include "trace.h"
#include <arm64intr.h>
#include "soc_transport.tmh"

typedef struct cpu_channel {
    scmi_perf_domain_t firmware;
#if defined(PEP_TARGET_8250)
    volatile UCHAR* epss_base;
#endif
    volatile UCHAR* set;
    volatile UCHAR* get;
    volatile UCHAR* doorbell;
    KSPIN_LOCK lock;
    PEX_TIMER timer;
    ULONGLONG last_request;
    ULONG pending_level;
    ULONG requested_level;
    BOOLEAN pending;
    BOOLEAN requested;
    BOOLEAN issued;
} cpu_channel_t;

static cpu_channel_t channels[PERF_TARGET_DOMAINS];
static volatile UCHAR* mailbox;
static volatile UCHAR* control;
static volatile LONG state;
static volatile LONG fault;
static volatile LONG suspended;
static volatile LONG idle_paused;
static ULONG token;
static ULONGLONG affinities[PERF_TARGET_CPUS];
static KSPIN_LOCK doorbell_lock;
static ULONG timer_resolution;
static volatile LONG perf_profile = EPSS_PROFILE_BALANCED;
static volatile LONG thermal_throttle_deci_c = 850;

static ULONGLONG now100ns(VOID)
{
    ULONGLONG qpc;
    return KeQueryInterruptTimePrecise(&qpc);
}

static VOID unmap_channels(VOID)
{
    const perf_target_t* target = perf_target();
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i) {
        cpu_channel_t* c = &channels[i];
#if defined(PEP_TARGET_8250)
        PVOID epss_base;
#endif
        PVOID set, get, doorbell;
        KIRQL irql;
        KeAcquireSpinLock(&c->lock, &irql);
#if defined(PEP_TARGET_8250)
        epss_base = (PVOID)c->epss_base;
        c->epss_base = NULL;
#endif
        set = (PVOID)c->set;
        get = (PVOID)c->get;
        doorbell = (PVOID)c->doorbell;
        c->set = c->get = c->doorbell = NULL;
        KeReleaseSpinLock(&c->lock, irql);
#if defined(PEP_TARGET_8250)
        if (epss_base)
            MmUnmapIoSpace(epss_base, perf_target_epss_size(i));
        UNREFERENCED_PARAMETER(set);
        UNREFERENCED_PARAMETER(get);
        UNREFERENCED_PARAMETER(doorbell);
#else
        if (set)
            MmUnmapIoSpace(set, 4u);
        if (get)
            MmUnmapIoSpace(get, 4u);
        if (doorbell)
            MmUnmapIoSpace(doorbell, c->firmware.set_channel.doorbell_bytes);
#endif
    }
    if (mailbox)
        MmUnmapIoSpace((PVOID)mailbox, target->mailbox_bytes);
    if (control)
        MmUnmapIoSpace((PVOID)control, target->control_bytes);
    mailbox = control = NULL;
}

static PVOID map_register(uint64_t address, ULONG bytes, BOOLEAN write)
{
    PHYSICAL_ADDRESS physical;
    if (!perf_target_channel(address, bytes, write)) {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_PPM,
                    "ppm: fast channel outside platform windows address=%I64x bytes=%lu write=%u",
                    address, bytes, write);
        return NULL;
    }
    physical.QuadPart = (LONGLONG)address;
    return MmMapIoSpaceEx(physical, bytes, (write ? PAGE_READWRITE : PAGE_READONLY) | PAGE_NOCACHE);
}

#if !defined(PEP_TARGET_8250)
static int transfer(void* ctx, uint32_t message, const uint32_t* request, size_t count,
                    uint32_t* response, size_t* words)
{
    const perf_target_t* target = perf_target();
    ULONG header, length, status;
    ULONGLONG deadline;
    LARGE_INTEGER delay;
    UNREFERENCED_PARAMETER(ctx);
    if (!mailbox || !control || !response || !words || (!request && count) || count > 2u ||
        KeGetCurrentIrql() != PASSIVE_LEVEL || InterlockedCompareExchange(&fault, 0, 0))
        return 0;
    /* The HLOS channel must be free before ownership of its request buffer transfers. */
    status = READ_REGISTER_ULONG((PULONG)(mailbox + 4u));
    if (status != 1u)
        return 0;
    token = (token + 1u) & 0x3ffu;
    header = (token << 18) | (SCMI_PERF_PROTOCOL << 10) | message;
    WRITE_REGISTER_ULONG((PULONG)(mailbox + 4u), 0u);
    WRITE_REGISTER_ULONG((PULONG)(mailbox + 16u), 0u);
    WRITE_REGISTER_ULONG((PULONG)(mailbox + 20u), (ULONG)(4u + count * 4u));
    WRITE_REGISTER_ULONG((PULONG)(mailbox + 24u), header);
    for (size_t i = 0u; i < count; ++i)
        WRITE_REGISTER_ULONG((PULONG)(mailbox + 28u + i * 4u), request[i]);
    KeMemoryBarrier();
    /* The HLOS CPUCP mailbox carries the transfer identifier. */
    WRITE_REGISTER_ULONG((PULONG)(control + target->send_offset), token);
    deadline = now100ns() + 200000u;
    delay.QuadPart = -10000;
    while (!((status = READ_REGISTER_ULONG((PULONG)(mailbox + 4u))) & 1u)) {
        if (now100ns() >= deadline) {
            InterlockedExchange(&fault, 1);
            return 0;
        }
        (VOID) KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    KeMemoryBarrier();
    length = READ_REGISTER_ULONG((PULONG)(mailbox + 20u));
    if (status != 1u || READ_REGISTER_ULONG((PULONG)(mailbox + 24u)) != header || length < 8u ||
        length > target->mailbox_bytes - 24u || (length & 3u) || (length - 8u) / 4u > *words) {
        InterlockedExchange(&fault, 1);
        return 0;
    }
    if (READ_REGISTER_ULONG((PULONG)(mailbox + 28u)) != 0u)
        return 0;
    *words = (length - 8u) / 4u;
    for (size_t i = 0u; i < *words; ++i)
        response[i] = READ_REGISTER_ULONG((PULONG)(mailbox + 32u + i * 4u));
    return 1;
}
#endif

static ULONG_PTR capture_affinity(ULONG_PTR context)
{
    PROCESSOR_NUMBER number;
    ULONG cpu;
    UNREFERENCED_PARAMETER(context);
    KeGetCurrentProcessorNumberEx(&number);
    cpu = KeGetProcessorIndexFromNumber(&number);
    if (cpu < PERF_TARGET_CPUS)
        affinities[cpu] = _ReadStatusReg(ARM64_SYSREG(3, 0, 0, 0, 5));
    return 0u;
}

static int delivered(cpu_channel_t* c, ULONG* level)
{
#if defined(PEP_TARGET_8250)
    ULONG raw, idx;
    if (!c || !c->epss_base || !level || !c->firmware.valid)
        return 0;
    /* EPSS REG_DOMAIN_STATE (0x020) reports actual delivered LUT index (including LMh/thermal
     * throttling) in bits [7:0]; fall back to REG_PERF_STATE (0x320) if out of range. */
    raw = READ_REGISTER_ULONG((PULONG)(c->epss_base + EPSS_REG_DOMAIN_STATE));
    if (raw != 0xffffffffu) {
        idx = raw & 0xffu;
        if (idx < c->firmware.level_count && scmi_perf_decode_level(&c->firmware, idx, level))
            return 1;
    }
    raw = READ_REGISTER_ULONG((PULONG)(c->epss_base + EPSS_REG_PERF_STATE));
    if (raw == 0xffffffffu)
        return 0;
    idx = raw & 0xffu;
    return scmi_perf_decode_level(&c->firmware, idx, level);
#else
    return c->get &&
           scmi_perf_decode_level(&c->firmware, READ_REGISTER_ULONG((PULONG)c->get), level);
#endif
}

static int issue(cpu_channel_t* c, ULONG level)
{
#if defined(PEP_TARGET_8250)
    ULONG observed;
    ULONG wire;
    if (!c || !c->set || level >= c->firmware.level_count)
        return 0;
    wire = c->firmware.levels[level].wire_level;
    if (wire >= c->firmware.level_count || !delivered(c, &observed))
        return 0;
    WRITE_REGISTER_ULONG((PULONG)c->set, wire);
    KeMemoryBarrier();
    if ((READ_REGISTER_ULONG((PULONG)c->set) & 0xffu) != wire)
        return 0;
    c->last_request = now100ns();
    c->requested_level = level;
    c->requested = TRUE;
    c->issued = TRUE;
    c->pending = FALSE;
    return 1;
#else
    const scmi_fast_channel_t* fc = &c->firmware.set_channel;
    ULONGLONG value = 0u;
    ULONG observed;
    ULONG wire = c->firmware.levels[level].wire_level;
    if (!delivered(c, &observed))
        return 0;
    WRITE_REGISTER_ULONG((PULONG)c->set, wire);
    KeMemoryBarrier();
    if (READ_REGISTER_ULONG((PULONG)c->set) != wire)
        return 0;
    if (c->doorbell) {
        KeAcquireSpinLockAtDpcLevel(&doorbell_lock);
        if (fc->preserve_mask) {
            switch (fc->doorbell_bytes) {
                case 1u:
                    value = READ_REGISTER_UCHAR(c->doorbell);
                    break;
                case 2u:
                    value = READ_REGISTER_USHORT((PUSHORT)c->doorbell);
                    break;
                case 4u:
                    value = READ_REGISTER_ULONG((PULONG)c->doorbell);
                    break;
                case 8u:
                    value = READ_REGISTER_ULONG64((PULONG64)c->doorbell);
                    break;
                default:
                    KeReleaseSpinLockFromDpcLevel(&doorbell_lock);
                    return 0;
            }
        }
        value = (value & fc->preserve_mask) | fc->set_mask;
        switch (fc->doorbell_bytes) {
            case 1u:
                WRITE_REGISTER_UCHAR(c->doorbell, (UCHAR)value);
                break;
            case 2u:
                WRITE_REGISTER_USHORT((PUSHORT)c->doorbell, (USHORT)value);
                break;
            case 4u:
                WRITE_REGISTER_ULONG((PULONG)c->doorbell, (ULONG)value);
                break;
            case 8u:
                WRITE_REGISTER_ULONG64((PULONG64)c->doorbell, value);
                break;
            default:
                KeReleaseSpinLockFromDpcLevel(&doorbell_lock);
                return 0;
        }
        KeReleaseSpinLockFromDpcLevel(&doorbell_lock);
    }
    KeMemoryBarrier();
    c->last_request = now100ns();
    c->requested_level = level;
    c->requested = TRUE;
    c->issued = TRUE;
    c->pending = FALSE;
    return 1;
#endif
}

static VOID schedule(cpu_channel_t* c, ULONGLONG remaining)
{
    (VOID) ExSetTimer(c->timer, -(LONGLONG)(remaining ? remaining : 1u), 0, NULL);
}

static VOID deferred_request(PEX_TIMER timer, PVOID context)
{
    cpu_channel_t* c = context;
    KIRQL irql;
    ULONGLONG elapsed, interval;
    BOOLEAN failed = FALSE;
    UNREFERENCED_PARAMETER(timer);
    if (!lpi_io_enter())
        return;
    KeAcquireSpinLock(&c->lock, &irql);
    if (InterlockedCompareExchange(&state, 0, 0) == 2 &&
        !InterlockedCompareExchange(&fault, 0, 0) &&
        !InterlockedCompareExchange(&suspended, 0, 0) &&
        !InterlockedCompareExchange(&idle_paused, 0, 0) && c->pending) {
        elapsed = now100ns() - c->last_request;
        interval = (ULONGLONG)c->firmware.rate_limit_us * 10u;
        if (elapsed < interval)
            schedule(c, interval - elapsed);
        else if (!issue(c, c->pending_level))
            failed = InterlockedCompareExchange(&fault, 1, 0) == 0;
    }
    KeReleaseSpinLock(&c->lock, irql);
    lpi_io_leave();
    if (failed)
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_PPM,
                    "ppm: deferred performance request failed domain=%lu", c->firmware.id);
}

BOOLEAN molokai_transport_ready(VOID)
{
    return InterlockedCompareExchange(&state, 0, 0) == 2 &&
           !InterlockedCompareExchange(&fault, 0, 0) &&
           !InterlockedCompareExchange(&suspended, 0, 0) &&
           !InterlockedCompareExchange(&idle_paused, 0, 0);
}

BOOLEAN molokai_transport_idle_begin(VOID)
{
    if (InterlockedCompareExchange(&state, 0, 0) != 2)
        return TRUE;
    /* The LPI admission fence excludes every channel reader, writer and timer callback. */
    if (InterlockedCompareExchange(&fault, 0, 0) ||
        InterlockedCompareExchange(&suspended, 0, 0))
        return FALSE;
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i)
        if (channels[i].pending)
            return FALSE;
    InterlockedExchange(&idle_paused, 1);
    return TRUE;
}

VOID molokai_transport_idle_end(VOID)
{
    /* Reconcile the next OS request with firmware after its native suspend path. */
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i)
        channels[i].requested = FALSE;
    InterlockedExchange(&idle_paused, 0);
}

VOID molokai_transport_suspend(BOOLEAN pause)
{
    KIRQL irql;
    if (InterlockedCompareExchange(&state, 0, 0) != 2)
        return;
    InterlockedExchange(&suspended, 1);
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i) {
        cpu_channel_t* c = &channels[i];
        KeAcquireSpinLock(&c->lock, &irql);
        if (c->timer)
            (VOID) ExCancelTimer(c->timer, NULL);
        c->pending = FALSE;
        c->requested = FALSE;
        KeReleaseSpinLock(&c->lock, irql);
    }
    if (!pause)
        InterlockedExchange(&suspended, 0);
}

#if defined(PEP_TARGET_8250)
static int epss_discover_domain(ULONG domain, volatile UCHAR* base, scmi_perf_domain_t* out)
{
    ULONG enable, i, prev_freq = 0u, perf_state;
    if (!base || !out || domain >= PERF_TARGET_DOMAINS)
        return 0;
    RtlZeroMemory(out, sizeof(*out));
    enable = READ_REGISTER_ULONG((PULONG)(base + EPSS_REG_ENABLE));
    if (enable == 0xffffffffu || (enable & 1u) == 0u) {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_PPM,
                    "ppm: epss domain=%lu disabled or unreadable enable=0x%08lX", domain, enable);
        return 0;
    }
    out->id = domain;
    out->version = 0x40000u;
    out->rate_limit_us = 1000u;
    out->transition_latency_us = 200u;
    for (i = 0u; i < EPSS_LUT_MAX_ENTRIES && out->level_count < SCMI_PERF_MAX_LEVELS; ++i) {
        ULONG raw = READ_REGISTER_ULONG((PULONG)(base + EPSS_REG_FREQ_LUT + i * EPSS_LUT_ROW_SIZE));
        ULONG src, l_val;
        ULONGLONG freq_hz;
        if (raw == 0xffffffffu)
            return 0;
        if (raw == 0u) {
            if (i == 0u)
                return 0;
            break;
        }
        src = (raw >> 30) & 3u;
        l_val = raw & 0xffu;
        if (src == 0u) {
            freq_hz = EPSS_ALT_RATE_HZ;
        } else {
            if (!l_val)
                break;
            freq_hz = (ULONGLONG)l_val * (ULONGLONG)EPSS_XO_RATE_HZ;
        }
        if (freq_hz < EPSS_XO_RATE_HZ || freq_hz > EPSS_MAX_VALID_HZ)
            return 0;
        if (i > 0u && (ULONG)freq_hz == prev_freq)
            break;
        if (i > 0u && (ULONG)freq_hz < prev_freq)
            return 0;
        out->levels[out->level_count].performance = out->level_count + 1u;
        out->levels[out->level_count].wire_level = i;
        out->levels[out->level_count].frequency_hz = (ULONG)freq_hz;
        out->levels[out->level_count].latency_us = 200u;
        prev_freq = (ULONG)freq_hz;
        ++out->level_count;
    }
    if (out->level_count < 2u)
        return 0;
    perf_state = READ_REGISTER_ULONG((PULONG)(base + EPSS_REG_PERF_STATE));
    if (perf_state == 0xffffffffu || (perf_state & 0xffu) >= out->level_count) {
        TraceEvents(TRACE_LEVEL_WARNING, TRACE_PPM,
                    "ppm: epss domain=%lu invalid perf_state=0x%08lX levels=%lu", domain,
                    perf_state, out->level_count);
        return 0;
    }
    out->sustained_hz = out->levels[out->level_count - 1u].frequency_hz;
    out->sustained_performance = out->levels[out->level_count - 1u].performance;
    out->set_channel.address = perf_target_epss_base(domain) + EPSS_REG_PERF_STATE;
    out->get_channel.address = perf_target_epss_base(domain) + EPSS_REG_DOMAIN_STATE;
    out->valid = 1u;
    return 1;
}
#endif

static NTSTATUS init_channels(VOID)
{
#if !defined(PEP_TARGET_8250)
    const perf_target_t* target = perf_target();
    scmi_perf_io_t io = {NULL, transfer};
    PHYSICAL_ADDRESS physical;
#endif
    ULONG maximum, current;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL ||
        KeQueryActiveProcessorCountEx(ALL_PROCESSOR_GROUPS) != PERF_TARGET_CPUS)
        return STATUS_NOT_SUPPORTED;
#if defined(PEP_TARGET_8250)
    /* Secondary safety gate: allows disabling EPSS even if CpuPerformanceEnable=1. */
    if (registry_query_u_long(L"EnableEpssDvfs", 1u) == 0u)
        return STATUS_NOT_SUPPORTED;
    {
        ULONG prof = registry_query_u_long(L"CpuPerfProfile", EPSS_PROFILE_BALANCED);
        if (prof > EPSS_PROFILE_TURBO)
            prof = EPSS_PROFILE_BALANCED;
        InterlockedExchange(&perf_profile, (LONG)prof);
        InterlockedExchange(&thermal_throttle_deci_c,
                            (LONG)registry_query_u_long(L"TsensThermalThrottleDeciC", 850u));
    }
#endif
    if (InterlockedCompareExchange(&state, 1, 0) != 0)
        return molokai_transport_ready() ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
    molokai_model_reset();
    KeInitializeSpinLock(&doorbell_lock);
    ExQueryTimerResolution(&maximum, &timer_resolution, &current);
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i)
        KeInitializeSpinLock(&channels[i].lock);
    /* Check physical affinities before touching any DVFS MMIO registers. */
    KeIpiGenericCall(capture_affinity, 0u);
    for (ULONG cpu = 0u; cpu < PERF_TARGET_CPUS; ++cpu) {
        uint32_t domain, core;
        if (!perf_target_core(affinities[cpu], &domain, &core))
            goto fail;
        for (ULONG other = 0u; other < cpu; ++other)
            if (affinities[other] == affinities[cpu])
                goto fail;
    }
#if defined(PEP_TARGET_8250)
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i) {
        cpu_channel_t* c = &channels[i];
        ULONG level;
        uint64_t base_pa = perf_target_epss_base(i);
        ULONG size = perf_target_epss_size(i);
        c->epss_base = map_register(base_pa, size, TRUE);
        if (!c->epss_base) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        if (!epss_discover_domain(i, c->epss_base, &c->firmware))
            goto fail;
        c->set = c->epss_base + EPSS_REG_PERF_STATE;
        c->get = c->epss_base + EPSS_REG_DOMAIN_STATE;
        if (!delivered(c, &level) || !molokai_model_bind(i, &c->firmware))
            goto fail;
        if (c->firmware.rate_limit_us) {
            c->timer = ExAllocateTimer(deferred_request, c, EX_TIMER_HIGH_RESOLUTION);
            if (!c->timer) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                goto fail;
            }
        }
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_PPM,
                    "ppm: epss domain=%lu base=%I64x levels=%lu min=%luHz max=%luHz cur_idx=%lu",
                    i, base_pa, c->firmware.level_count, c->firmware.levels[0].frequency_hz,
                    c->firmware.levels[c->firmware.level_count - 1u].frequency_hz, level);
    }
#else
    physical.QuadPart = target->mailbox;
    mailbox = MmMapIoSpaceEx(physical, target->mailbox_bytes, PAGE_READWRITE | PAGE_NOCACHE);
    physical.QuadPart = target->control;
    control = MmMapIoSpaceEx(physical, target->control_bytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (!mailbox || !control) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i) {
        cpu_channel_t* c = &channels[i];
        ULONG level;
        if (!scmi_perf_discover(&io, i, &c->firmware))
            goto fail;
        c->set = map_register(c->firmware.set_channel.address, 4u, TRUE);
        c->get = map_register(c->firmware.get_channel.address, 4u, FALSE);
        if (c->firmware.set_channel.doorbell_bytes)
            c->doorbell = map_register(c->firmware.set_channel.doorbell,
                                       c->firmware.set_channel.doorbell_bytes, TRUE);
        if (!c->set || !c->get || (c->firmware.set_channel.doorbell_bytes && !c->doorbell) ||
            !delivered(c, &level) || !molokai_model_bind(i, &c->firmware))
            goto fail;
        if (c->firmware.rate_limit_us) {
            c->timer = ExAllocateTimer(deferred_request, c, EX_TIMER_HIGH_RESOLUTION);
            if (!c->timer) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                goto fail;
            }
        }
        TraceEvents(TRACE_LEVEL_INFORMATION, TRACE_PPM,
                    "ppm: domain=%lu levels=%lu set=%I64x get=%I64x rate-us=%lu", i,
                    c->firmware.level_count, c->firmware.set_channel.address,
                    c->firmware.get_channel.address, c->firmware.rate_limit_us);
    }
#endif
    for (ULONG cpu = 0u; cpu < PERF_TARGET_CPUS; ++cpu) {
        uint32_t domain, core;
        if (!perf_target_core(affinities[cpu], &domain, &core) ||
            !molokai_model_bind_cpu(cpu, domain, core))
            goto fail;
    }
    InterlockedExchange(&state, 2);
    return STATUS_SUCCESS;
fail:
    InterlockedExchange(&state, 3);
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i)
        if (channels[i].timer) {
            (VOID) ExDeleteTimer(channels[i].timer, TRUE, TRUE, NULL);
            channels[i].timer = NULL;
        }
    unmap_channels();
    TraceEvents(TRACE_LEVEL_WARNING, TRACE_PPM, "ppm: discovery failed status=%08X fault=%ld",
                status, InterlockedCompareExchange(&fault, 0, 0));
    return status;
}

static VOID release_channels(VOID)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || InterlockedCompareExchange(&state, 3, 2) != 2)
        return;
    for (ULONG i = 0u; i < PERF_TARGET_DOMAINS; ++i) {
        cpu_channel_t* c = &channels[i];
        KIRQL irql;
        KeAcquireSpinLock(&c->lock, &irql);
        c->pending = FALSE;
        if (c->timer)
            (VOID) ExCancelTimer(c->timer, NULL);
        KeReleaseSpinLock(&c->lock, irql);
        if (c->timer) {
            (VOID) ExDeleteTimer(c->timer, TRUE, TRUE, NULL);
            c->timer = NULL;
        }
    }
    unmap_channels();
}

NTSTATUS molokai_transport_init(VOID)
{
    NTSTATUS result;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return STATUS_INVALID_DEVICE_STATE;
    lpi_io_acquire();
    result = init_channels();
    lpi_io_leave();
    return result;
}

VOID molokai_transport_deinit(VOID)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    lpi_io_acquire();
    release_channels();
    lpi_io_leave();
}

ULONG molokai_transport_latency(ULONG domain)
{
    const scmi_perf_domain_t* d = molokai_transport_domain(domain);
    /* Include firmware rate limiting and one high-resolution timer tick. */
    return d ? d->transition_latency_us * 10u +
                   (d->rate_limit_us ? d->rate_limit_us * 10u + timer_resolution : 0u)
             : 0u;
}

const scmi_perf_domain_t* molokai_transport_domain(ULONG domain)
{
    return molokai_transport_ready() && domain < PERF_TARGET_DOMAINS ? &channels[domain].firmware
                                                                     : NULL;
}

NTSTATUS molokai_transport_get_level(ULONG domain, ULONG* level)
{
    cpu_channel_t* c;
    KIRQL irql;
    BOOLEAN valid;
    if (!level || domain >= PERF_TARGET_DOMAINS || KeGetCurrentIrql() > DISPATCH_LEVEL ||
        !molokai_transport_ready() || !lpi_io_enter())
        return STATUS_DEVICE_NOT_READY;
    c = &channels[domain];
    KeAcquireSpinLock(&c->lock, &irql);
    valid = molokai_transport_ready() && delivered(c, level);
    KeReleaseSpinLock(&c->lock, irql);
    lpi_io_leave();
    return valid ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY;
}

NTSTATUS molokai_transport_set_level(ULONG domain, ULONG level)
{
    cpu_channel_t* c;
    KIRQL irql;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    ULONGLONG elapsed, interval;
    BOOLEAN failed = FALSE;
    if (domain >= PERF_TARGET_DOMAINS || KeGetCurrentIrql() > DISPATCH_LEVEL ||
        !molokai_transport_ready() || !lpi_io_enter())
        return status;
    c = &channels[domain];
    KeAcquireSpinLock(&c->lock, &irql);
    if (!molokai_transport_ready() || level >= c->firmware.level_count)
        goto done;
#if defined(PEP_TARGET_8250)
    {
        ULONG prof = (ULONG)InterlockedCompareExchange(&perf_profile, 0, 0);
        LONG limit = InterlockedCompareExchange(&thermal_throttle_deci_c, 0, 0);
        ULONG cap_hz;
        if (limit > 0 && (tsens_get_domain_temp_deci_c(domain) >= limit ||
                          tsens_get_max_soc_deci_c() >= limit + 70))
            prof = EPSS_PROFILE_ECO;
        cap_hz = perf_target_profile_ceiling_hz(domain, prof);
        while (level > 0u && c->firmware.levels[level].frequency_hz > cap_hz)
            --level;
    }
#endif
    if (c->requested && c->requested_level == level && !c->pending) {
        ULONG hw_set = READ_REGISTER_ULONG((PULONG)c->set);
#if defined(PEP_TARGET_8250)
        hw_set &= 0xffu;
#endif
        if (hw_set == c->firmware.levels[level].wire_level) {
            status = STATUS_SUCCESS;
            goto done;
        }
    }
    elapsed = now100ns() - c->last_request;
    interval = (ULONGLONG)c->firmware.rate_limit_us * 10u;
    if (c->issued && elapsed < interval) {
        c->pending_level = level;
        c->pending = TRUE;
        schedule(c, interval - elapsed);
        status = STATUS_PENDING;
    } else if (issue(c, level)) {
        status = STATUS_SUCCESS;
    } else {
        failed = InterlockedCompareExchange(&fault, 1, 0) == 0;
    }
done:
    KeReleaseSpinLock(&c->lock, irql);
    lpi_io_leave();
    if (failed)
        TraceEvents(TRACE_LEVEL_ERROR, TRACE_PPM,
                    "ppm: performance request failed domain=%lu level=%lu", domain, level);
    return status;
}

VOID molokai_transport_set_profile(_In_ ULONG profile)
{
    if (profile > EPSS_PROFILE_TURBO)
        profile = EPSS_PROFILE_BALANCED;
    InterlockedExchange(&perf_profile, (LONG)profile);
}

ULONG molokai_transport_get_profile(VOID)
{
    return (ULONG)InterlockedCompareExchange(&perf_profile, 0, 0);
}
