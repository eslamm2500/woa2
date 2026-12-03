/*
 * pipagpu - boot-start helper for Xiaomi Pad 6 (pipa) GPU bring-up.
 *
 * Nothing powers the Adreno CX domain at boot, so qcsmmu8250 hangs the bus when it touches the
 * GPU SMMU (MMU1 @0x3DA0000). This driver turns on the GCC GPU clocks, GPUCC AHB/CXO, the GPU CX
 * GDSC, the 200 MHz GMU clock, and the SMMU clock vote (offsets from Linux gcc-sm8250.c /
 * gpucc-sm8250.c), persists telemetry under <service>\Status, stages a650_zap via SCM, and
 * exposes a minimal WDM control device (\Device\PipaGpu / \DosDevices\PipaGpu).
 * Proven step by step by the pipapwr GPU probe.
 */
#include <ntddk.h>
#include <ntstrsafe.h>
#include "pipagpu_ioctl.h"

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "pipagpu: " fmt "\n", __VA_ARGS__)

#define PIPAGPU_MAX_REG_CHARS 512u

DRIVER_INITIALIZE DriverEntry;
static DRIVER_UNLOAD PipaGpuUnload;

_Dispatch_type_(IRP_MJ_CREATE)
_Dispatch_type_(IRP_MJ_CLOSE)
static DRIVER_DISPATCH PipaGpuCreateClose;

_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)
static DRIVER_DISPATCH PipaGpuDeviceControl;

static KSTART_ROUTINE ZapProbeThread;

typedef struct _PIPAGPU_REG_ENTRY {
    PCWSTR Name;
    ULONG Value;
} PIPAGPU_REG_ENTRY;

static KMUTEX g_StatusMutex;
static KMUTEX g_ScmMutex;
static KMUTEX g_RegMutex;
static KEVENT g_StopEvent;

static PIPAGPU_STATUS g_Status;
static PDEVICE_OBJECT g_DeviceObject = NULL;
static BOOLEAN g_SymlinkCreated = FALSE;
static BOOLEAN g_CxEnabled = FALSE;
static PVOID g_ZapThreadObj = NULL;
static PVOID g_SmcMem = NULL;

static WCHAR g_ServicePathBuf[PIPAGPU_MAX_REG_CHARS];
static UNICODE_STRING g_ServicePathUs;
static WCHAR g_StatusKeyBuf[PIPAGPU_MAX_REG_CHARS + 16u];
static UNICODE_STRING g_StatusKeyUs;

static PUCHAR Map(ULONGLONG pa, SIZE_T len)
{
    PHYSICAL_ADDRESS a;
    a.QuadPart = (LONGLONG)pa;
    return (PUCHAR)MmMapIoSpaceEx(a, len, PAGE_READWRITE | PAGE_NOCACHE);
}

static ULONG R(PUCHAR b, ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(b + o)); }
static VOID  W(PUCHAR b, ULONG o, ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(b + o), v); }
static VOID  Set(PUCHAR b, ULONG o, ULONG bits) { W(b, o, R(b, o) | bits); KeStallExecutionProcessor(10); }

/* ---- Registry helpers (service key read & non-fatal <service>\Status writes) ---- */

static VOID SaveServiceRegistryPath(PUNICODE_STRING path)
{
    USHORT chars;

    RtlZeroMemory(g_ServicePathBuf, sizeof(g_ServicePathBuf));
    RtlZeroMemory(&g_ServicePathUs, sizeof(g_ServicePathUs));
    RtlZeroMemory(g_StatusKeyBuf, sizeof(g_StatusKeyBuf));
    RtlZeroMemory(&g_StatusKeyUs, sizeof(g_StatusKeyUs));

    if (!path || !path->Buffer || path->Length < sizeof(WCHAR)) {
        return;
    }

    chars = (USHORT)(path->Length / sizeof(WCHAR));
    while (chars > 0 && path->Buffer[chars - 1] == L'\\') {
        chars--;
    }
    if (chars == 0 || chars >= PIPAGPU_MAX_REG_CHARS) {
        LOG("reg: service path length out of range (%lu chars)", (ULONG)chars);
        return;
    }

    RtlCopyMemory(g_ServicePathBuf, path->Buffer, (SIZE_T)chars * sizeof(WCHAR));
    g_ServicePathBuf[chars] = L'\0';
    g_ServicePathUs.Buffer = g_ServicePathBuf;
    g_ServicePathUs.Length = (USHORT)(chars * sizeof(WCHAR));
    g_ServicePathUs.MaximumLength = sizeof(g_ServicePathBuf);

    if (NT_SUCCESS(RtlStringCchCopyW(g_StatusKeyBuf, RTL_NUMBER_OF(g_StatusKeyBuf), g_ServicePathBuf)) &&
        NT_SUCCESS(RtlStringCchCatW(g_StatusKeyBuf, RTL_NUMBER_OF(g_StatusKeyBuf), L"\\Status"))) {
        RtlInitUnicodeString(&g_StatusKeyUs, g_StatusKeyBuf);
    }
}

static ULONG ReadServiceDword(PCWSTR valueName, ULONG defaultValue)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    UNICODE_STRING valUs;
    NTSTATUS st;
    union {
        KEY_VALUE_PARTIAL_INFORMATION hdr;
        UCHAR bytes[FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data) + sizeof(ULONG)];
    } buf;
    ULONG retLen = 0;
    ULONG result = defaultValue;

    if (g_ServicePathUs.Length == 0 || !valueName || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return defaultValue;
    }

    InitializeObjectAttributes(&oa, &g_ServicePathUs, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwOpenKey(&hKey, KEY_READ, &oa);
    if (!NT_SUCCESS(st)) {
        LOG("reg: ZwOpenKey(%wZ) failed st=%08lX", &g_ServicePathUs, (ULONG)st);
        return defaultValue;
    }

    RtlInitUnicodeString(&valUs, valueName);
    RtlZeroMemory(&buf, sizeof(buf));
    st = ZwQueryValueKey(hKey, &valUs, KeyValuePartialInformation, &buf, sizeof(buf), &retLen);
    if (NT_SUCCESS(st)) {
        if (buf.hdr.Type == REG_DWORD && buf.hdr.DataLength == sizeof(ULONG)) {
            RtlCopyMemory(&result, buf.hdr.Data, sizeof(ULONG));
        } else {
            LOG("reg: %ws unexpected type=%lu len=%lu", valueName, buf.hdr.Type, buf.hdr.DataLength);
        }
    } else if (st != STATUS_OBJECT_NAME_NOT_FOUND) {
        LOG("reg: ZwQueryValueKey(%ws) failed st=%08lX", valueName, (ULONG)st);
    }

    ZwClose(hKey);
    return result;
}

static VOID WriteStatusDwords(const PIPAGPU_REG_ENTRY *entries, ULONG count)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    NTSTATUS st;
    ULONG i;

    if (g_StatusKeyUs.Length == 0 || !entries || count == 0 || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    KeWaitForSingleObject(&g_RegMutex, Executive, KernelMode, FALSE, NULL);
    InitializeObjectAttributes(&oa, &g_StatusKeyUs, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateKey(&hKey, KEY_WRITE, &oa, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("status reg: ZwCreateKey(%wZ) failed st=%08lX", &g_StatusKeyUs, (ULONG)st);
        KeReleaseMutex(&g_RegMutex, FALSE);
        return;
    }

    for (i = 0; i < count; i++) {
        UNICODE_STRING valUs;
        ULONG val = entries[i].Value;
        RtlInitUnicodeString(&valUs, entries[i].Name);
        st = ZwSetValueKey(hKey, &valUs, 0, REG_DWORD, &val, sizeof(val));
        if (!NT_SUCCESS(st)) {
            LOG("status reg: ZwSetValueKey(%ws) failed st=%08lX", entries[i].Name, (ULONG)st);
        }
    }

    ZwClose(hKey);
    KeReleaseMutex(&g_RegMutex, FALSE);
}

/* ---- RPMh: vote the GFX rail (ARC "gfx.lvl") through an apps-RSC active TCS ----
 * cmd-db (reserved mem 0x80820000, sm8250.dtsi aop_cmd_db_mem) gives the ARC address and level
 * table; apps RSC DRV2 @0x18220000, TCS block +0xD00, TCS stride 0x2A0, cmd stride 0x14
 * (rpmh-rsc.c, sm8250 tcs-config: ACTIVE 2 first). One write, response required, then poll. */
#pragma pack(push, 1)
typedef struct { USHORT slv, hdr_off, data_off, cnt, ver, rsvd[3]; } RSC_HDR;
typedef struct { UCHAR id[8]; ULONG prio[2]; ULONG addr; USHORT len, off; } ENT_HDR;
#pragma pack(pop)

static BOOLEAN CmdDbFind(PUCHAR db, const char *name, USHORT want, ULONG *addr, ULONG *lvl)
{
    PUCHAR data = db + 8 + 8 * sizeof(RSC_HDR) + 8;
    ULONG i, j, k;

    if (db[4] != 0xDB || db[5] != 0x30 || db[6] != 0x03 || db[7] != 0x0C) {
        LOG("cmd-db: bad magic %02X%02X%02X%02X", db[4], db[5], db[6], db[7]);
        return FALSE;
    }
    for (i = 0; i < 8; i++) {
        RSC_HDR *h = (RSC_HDR *)(db + 8 + i * sizeof(RSC_HDR));
        if (!h->cnt) {
            continue;
        }
        for (j = 0; j < h->cnt; j++) {
            ENT_HDR *e = (ENT_HDR *)(data + h->hdr_off + j * sizeof(ENT_HDR));
            for (k = 0; k < 8 && name[k] && e->id[k] == (UCHAR)name[k]; k++) {
            }
            if (k < 8 && (name[k] || e->id[k])) {
                continue;
            }
            {
                USHORT *v = (USHORT *)(data + h->data_off + e->off);
                ULONG n = e->len / 2, best = n ? n - 1 : 0;
                for (k = 0; k < n; k++) {
                    if (v[k] >= want) {
                        best = k;
                        break;
                    }
                }
                LOG("cmd-db: %s addr=%05X levels=%lu pick hlvl %lu (vlvl %u)",
                    name, e->addr, n, best, n ? v[best] : 0);
                *addr = e->addr;
                *lvl = best;
                return TRUE;
            }
        }
    }
    LOG("cmd-db: %s not found", name);
    return FALSE;
}

static VOID RpmhWrite(PUCHAR tcs, const char *name, ULONG addr, ULONG lvl)
{
    ULONG id, t;
    PUCHAR c;

    for (id = 0; id < 2; id++) {
        if (R(tcs + id * 0x2A0, 0x18)) {
            break;       /* DRV_STATUS != 0 -> idle */
        }
    }
    if (id == 2) {
        LOG("rpmh: no idle active TCS for %s", name);
        return;
    }
    c = tcs + id * 0x2A0;
    W(c, 0x30, 8 | (1u << 8) | (1u << 16));     /* MSGID: len 8, resp req, write */
    W(c, 0x34, addr);
    W(c, 0x38, lvl);
    W(c, 0x10, 1);
    W(c, 0x1C, 1);
    W(c, 0x14, 0);
    W(c, 0x14, 1u << 16);
    W(c, 0x14, (1u << 16) | (1u << 24));
    for (t = 0; t < 10000 && !(R(tcs, 0x04) & (1u << id)); t++) {
        KeStallExecutionProcessor(10);
    }
    LOG("rpmh: tcs%lu %s=%lu irq_status=%08X cmd_status=%08X (%lu0 us)%s", id, name, lvl,
        R(tcs, 0x04), R(c, 0x3C), t, t >= 10000 ? " TIMEOUT" : "");
    /* leave the TCS exactly as the PEP's RPMh survey expects a quiescent one: no enable, no
       wait-for-completion, no AMC mode, no pending IRQ (a leftover WAIT bit marks it "configured") */
    W(c, 0x1C, 0); W(c, 0x10, 0); W(c, 0x14, 0);
    W(c, 0x30, 0); W(c, 0x34, 0); W(c, 0x38, 0);
    W(tcs, 0x08, 1u << id);
    LOG("rpmh: tcs%lu after cleanup ctrl=%08X en=%08X wait=%08X status=%08X irq_en=%08X irq_st=%08X", id,
        R(c, 0x14), R(c, 0x1C), R(c, 0x10), R(c, 0x18), R(tcs, 0x00), R(tcs, 0x04));
}

static VOID VoteGfxRail(VOID)
{
    PUCHAR io = NULL, rsc = Map(0x18220000ull, 0x4000), tcs;
    PUCHAR db = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, 0x20000, 'ugpP');
    ULONG addr, lvl, t, dbpa = 0x80820000u, dblen = 0;
    {   /* AOP msg RAM dictionary (downstream "qcom,cmd-db" reg 0xC3F000C): cmd-db base, size */
        PUCHAR dict = Map(0x0C3F0000ull, 0x1000);
        if (dict) {
            dbpa = R(dict, 0xC);
            dblen = R(dict, 0x10);
            MmUnmapIoSpace(dict, 0x1000);
        }
        LOG("cmd-db: dictionary base=%08X size=%X", dbpa, dblen);
        if (!dbpa || dbpa == 0xFFFFFFFFu) {
            dbpa = 0x80820000u;
        }
    }
    io = Map(dbpa, 0x20000);
    if (!io || !rsc || !db) {
        LOG("rpmh: map/alloc failed io=%p rsc=%p", io, rsc);
        goto out;
    }
    /* copy with aligned 32-bit reads: device mappings fault on the unaligned accesses parsing needs */
    if (!dblen || dblen > 0x20000) {
        dblen = 0x20000;
    }
    RtlZeroMemory(db, 0x20000);
    for (t = 0; t < dblen; t += 4) {
        *(ULONG *)(db + t) = R(io, t);
    }
    tcs = rsc + 0xD00;
    /* MX must be >= GFX: raise MX to NOM first (ARC aggregates max, so this only raises), then GFX to SVS */
    if (CmdDbFind(db, "mx.lvl", 256, &addr, &lvl)) {
        RpmhWrite(tcs, "mx.lvl", addr, lvl);
    }
    if (CmdDbFind(db, "gfx.lvl", 128, &addr, &lvl)) {
        RpmhWrite(tcs, "gfx.lvl", addr, lvl);
    }
out:
    if (io) {
        MmUnmapIoSpace(io, 0x20000);
    }
    if (db) {
        ExFreePoolWithTag(db, 'ugpP');
    }
    if (rsc) {
        MmUnmapIoSpace(rsc, 0x4000);
    }
}

/* ---- Secure world (SCM) calls, as Linux drivers/firmware/qcom/qcom_scm-smc.c does on SM8250 ----
 * SMCCC 64-bit standard call, owner SIP: x0 = 0x42000000 | svc<<8 | cmd, x1 = arginfo, x2.. = args,
 * x6 = session (QCOM A6 quirk). Returns x0 = status (0 ok, 1 = interrupted -> resume), x1.. = results.
 * MSVC has no SMC intrinsic and no inline asm, so the 15-instruction thunk below runs from executable
 * non-paged pool (no HVCI on pipa). It loads x0..x7 from regs[], executes SMC #0, stores x0..x7 back. */
static const ULONG g_SmcThunk[] = {
    0xa9be7bfd, /* stp x29,x30,[sp,#-32]! */  0xf9000bf3, /* str x19,[sp,#16] */  0xaa0003f3, /* mov x19,x0 */
    0xa9400660, 0xa9410e62, 0xa9421664, 0xa9431e66,   /* ldp x0..x7,[x19..] */
    0xd4000003, /* smc #0 */
    0xa9000660, 0xa9010e62, 0xa9021664, 0xa9031e66,   /* stp x0..x7,[x19..] */
    0xf9400bf3, /* ldr x19,[sp,#16] */  0xa8c27bfd, /* ldp x29,x30,[sp],#32 */  0xd65f03c0 /* ret */
};
typedef VOID (*SMC_FN)(ULONG64 *regs);
typedef NTSTATUS (NTAPI *FLUSH_ICACHE_FN)(HANDLE, PVOID, SIZE_T);   /* resolved at run time: a missing import would stop pipagpu loading */

#define SCM_SVC_BOOT 0x01u
#define SCM_SVC_PIL  0x02u
#define SCM_SVC_INFO 0x06u
#define VIDEO_PAS_ID 9u
#define GPU_PAS_ID   13u

static VOID InitSmcThunk(VOID)
{
    UNICODE_STRING fn;
    union {
        PVOID ptr;
        FLUSH_ICACHE_FN fn;
    } fl;

    if (g_SmcMem) {
        return;
    }
    g_SmcMem = ExAllocatePool2(POOL_FLAG_NON_PAGED_EXECUTE, sizeof(g_SmcThunk), 'cgpP');
    if (!g_SmcMem) {
        LOG("scm: no executable pool");
        return;
    }
    RtlCopyMemory(g_SmcMem, g_SmcThunk, sizeof(g_SmcThunk));
    RtlInitUnicodeString(&fn, L"ZwFlushInstructionCache");
    fl.ptr = MmGetSystemRoutineAddress(&fn);
    KeMemoryBarrier();
    if (fl.fn) {
        (VOID)fl.fn(NtCurrentProcess(), g_SmcMem, sizeof(g_SmcThunk));
    } else {
        LOG("scm: ZwFlushInstructionCache not found (fresh pool, continuing)");
    }
}

/* returns x0 (SCM status); *r1 = x1 */
static LONG64 Scm(ULONG svc, ULONG cmd, ULONG arginfo, ULONG64 a0, ULONG64 a1, ULONG64 a2, ULONG64 *r1)
{
    ULONG64 regs[8];
    ULONG busy = 0;
    union {
        PVOID ptr;
        SMC_FN fn;
    } smc;

    if (!g_SmcMem) {
        return -1000;
    }
    smc.ptr = g_SmcMem;

    for (;;) {
        RtlZeroMemory(regs, sizeof(regs));
        regs[0] = 0x42000000ull | ((ULONG64)svc << 8) | (ULONG64)cmd;
        regs[1] = arginfo;
        regs[2] = a0;
        regs[3] = a1;
        regs[4] = a2;
        smc.fn(regs);
        while (regs[0] == 1) {           /* QCOM_SCM_INTERRUPTED: resume with the session TZ returned in x6 */
            ULONG64 x6 = regs[6];
            regs[0] = 1;
            regs[1] = arginfo;
            regs[2] = a0;
            regs[3] = a1;
            regs[4] = a2;
            regs[5] = 0;
            regs[6] = x6;
            regs[7] = 0;
            smc.fn(regs);
        }
        if ((LONG64)regs[0] == -12 && busy++ < 20) {   /* QCOM_SCM_V2_EBUSY */
            LARGE_INTEGER d;
            d.QuadPart = -300000;
            KeDelayExecutionThread(KernelMode, FALSE, &d);
            continue;
        }
        break;
    }
    if (r1) {
        *r1 = regs[1];
    }
    return (LONG64)regs[0];
}

static ULONG ScmToCombinedDword(LONG64 s, ULONG64 r)
{
    if (s != 0) {
        LONG32 s32 = (LONG32)s;
        return (s32 != 0) ? (ULONG)s32 : 0xFFFFFFFFu;
    }
    if (r != 0) {
        ULONG r32 = (ULONG)(r & 0xFFFFFFFFull);
        return (r32 != 0) ? r32 : 1u;
    }
    return 0u;
}

static ULONG ScmStatusToDword(LONG64 s)
{
    LONG32 s32 = (LONG32)s;
    if (s != 0 && s32 == 0) {
        return 0xFFFFFFFFu;
    }
    return (ULONG)s32;
}

static ULONG ScmResToDword(ULONG64 r)
{
    ULONG r32 = (ULONG)(r & 0xFFFFFFFFull);
    if (r != 0 && r32 == 0) {
        return 1u;
    }
    return r32;
}

static BOOLEAN ScmAvail(ULONG svc, ULONG cmd)
{
    ULONG64 r = 0;
    LONG64 st = Scm(SCM_SVC_INFO, 0x01, 1, 0x02000000ull | ((ULONG64)svc << 8) | (ULONG64)cmd, 0, 0, &r);
    LOG("scm: is_call_available(svc %02X cmd %02X) st=%lld res=%llu", svc, cmd, st, r);
    return st == 0 && r != 0;
}

static NTSTATUS ReadFileAll(PCWSTR path, PUCHAR *out, ULONG *len)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK io;
    HANDLE h;
    NTSTATUS st;
    FILE_STANDARD_INFORMATION fi;

    *out = NULL;
    *len = 0;
    RtlInitUnicodeString(&us, path);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    st = ZwQueryInformationFile(h, &io, &fi, sizeof(fi), FileStandardInformation);
    if (NT_SUCCESS(st) && (fi.EndOfFile.QuadPart == 0 || fi.EndOfFile.QuadPart > 0x100000)) {
        st = STATUS_INVALID_IMAGE_FORMAT;
    }
    if (NT_SUCCESS(st)) {
        *len = fi.EndOfFile.LowPart;
        *out = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, *len, 'zgpP');
        if (!*out) {
            st = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            st = ZwReadFile(h, NULL, NULL, NULL, &io, *out, *len, NULL, NULL);
        }
        if (!NT_SUCCESS(st) && *out) {
            ExFreePoolWithTag(*out, 'zgpP');
            *out = NULL;
        }
    }
    ZwClose(h);
    return st;
}

/* Zap shader loader, split like Linux qcom_mdt_load() + adreno zap_shader_load_mdt():
 *  here (boot, GPU powered down): PAS_INIT_IMAGE (authenticates the metadata: ELF header + hash segment),
 *    PAS_MEM_SETUP for the reserved zap region, copy the loadable segments (a650_zap.bNN) into it.
 *    Stage 1 (2026-11-29 11:41) proved SMC from Windows works and TZ accepts pipa's Xiaomi-signed metadata.
 *  in qcdxkm8250 / IOCTL_PIPAGPU_AUTH_ZAP: PAS_AUTH_AND_RESET(13) once the GMU has the GPU powered,
 *    as Linux a6xx_hw_init does; SET_REMOTE_STATE(resume) if the image is already up.
 * The metadata buffer is never freed (TZ may refer to it until auth). */
#define ZAP_REGION_PA 0x8681A000ull   /* sm8250.dtsi gpu_mem, inside the UEFI "PIL Reserved" range */
#define ZAP_REGION_SZ 0x2000u

static ULONG ZapLoadSegments(PUCHAR mdt, ULONG mlen, ULONG *memSetupStatus)
{
    /* ELF32 (the a650_zap header is ELFCLASS32): e_phoff @28, e_phentsize @42, e_phnum @44;
       phdr: type, offset, vaddr, paddr, filesz, memsz, flags, align */
    ULONG phoff, phent, phnum, i, minpa = 0xFFFFFFFFu, maxpa = 0, n = 0;
    PUCHAR reg;
    LONG64 s;
    ULONG64 r = 0;

    *memSetupStatus = PIPAGPU_STATUS_NOT_RUN;
    if (mlen < 52 || mdt[4] != 1) {
        LOG("zap: not ELF32");
        return 0;
    }
    phoff = *(ULONG *)(mdt + 28);
    phent = *(USHORT *)(mdt + 42);
    phnum = *(USHORT *)(mdt + 44);
    if (phent < 32 || phoff > mlen || phnum > (mlen - phoff) / phent) {
        LOG("zap: bad phdrs");
        return 0;
    }
    for (i = 0; i < phnum; i++) {
        ULONG *ph = (ULONG *)(mdt + phoff + i * phent);
        if (ph[0] != 1 || ((ph[6] >> 24) & 7u) == 2u) {
            continue;      /* PT_LOAD, not the hash segment */
        }
        if (ph[5] > 0xFFFFFFFFu - ph[3]) {
            LOG("zap: segment %lu paddr+memsz overflow", i);
            return 0;
        }
        if (ph[3] < minpa) {
            minpa = ph[3];
        }
        if (ph[3] + ph[5] > maxpa) {
            maxpa = ph[3] + ph[5];
        }
    }
    if (maxpa <= minpa) {
        LOG("zap: no loadable segment");
        return 0;
    }
    maxpa = (maxpa + 0xFFFu) & ~0xFFFu;
    if (maxpa - minpa > ZAP_REGION_SZ) {
        LOG("zap: image %X > region", maxpa - minpa);
        return 0;
    }
    s = Scm(SCM_SVC_PIL, 0x02, 3, GPU_PAS_ID, ZAP_REGION_PA, (ULONG64)(maxpa - minpa), &r);
    *memSetupStatus = ScmToCombinedDword(s, r);
    LOG("zap: PAS_MEM_SETUP(13, %llX, %X) st=%lld res=%llu", ZAP_REGION_PA, maxpa - minpa, s, r);
    if (s != 0 || r != 0) {
        return 0;
    }
    reg = Map(ZAP_REGION_PA, ZAP_REGION_SZ);
    if (!reg) {
        LOG("zap: cannot map region");
        return 0;
    }
    RtlZeroMemory(reg, maxpa - minpa);
    for (i = 0; i < phnum; i++) {
        ULONG *ph = (ULONG *)(mdt + phoff + i * phent);
        WCHAR segPath[64];
        PUCHAR seg = NULL;
        ULONG slen = 0;
        NTSTATUS st;

        if (ph[0] != 1 || ((ph[6] >> 24) & 7u) == 2u || !ph[4]) {
            continue;
        }
        if (!NT_SUCCESS(RtlStringCchPrintfW(segPath, RTL_NUMBER_OF(segPath),
                                            L"\\SystemRoot\\System32\\drivers\\a650_zap.b%02lu", i))) {
            MmUnmapIoSpace(reg, ZAP_REGION_SZ);
            return 0;
        }
        st = ReadFileAll(segPath, &seg, &slen);
        if (!NT_SUCCESS(st) || slen < ph[4]) {
            LOG("zap: segment %lu st=%08lX len=%lu need %lu", i, (ULONG)st, slen, ph[4]);
            if (seg) {
                ExFreePoolWithTag(seg, 'zgpP');
            }
            MmUnmapIoSpace(reg, ZAP_REGION_SZ);
            return 0;
        }
        RtlCopyMemory(reg + (ph[3] - minpa), seg, ph[4]);
        LOG("zap: segment %lu (%lu bytes) -> %llX", i, ph[4], ZAP_REGION_PA + (ph[3] - minpa));
        ExFreePoolWithTag(seg, 'zgpP');
        n++;
    }
    KeMemoryBarrier();
    MmUnmapIoSpace(reg, ZAP_REGION_SZ);
    LOG("zap: %lu segment(s) staged; qcdx or IOCTL_PIPAGPU_AUTH_ZAP will call PAS_AUTH_AND_RESET(13)", n);
    return n;
}

_Use_decl_annotations_
static VOID ZapProbeThread(PVOID ctx)
{
    PUCHAR mdt = NULL, meta = NULL;
    ULONG mlen = 0, i;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    PHYSICAL_ADDRESS lo, hi, bnd, pa;
    ULONG64 r = 0, rVenus = 0;
    LONG64 s, sVenus;
    ULONG scmPasSupported = 0;
    ULONG venusPasSupported = 0;
    ULONG zapMdtStatus = PIPAGPU_STATUS_NOT_RUN;
    ULONG zapMdtSize = 0;
    ULONG zapInitStatus = PIPAGPU_STATUS_NOT_RUN;
    ULONG zapMemSetupStatus = PIPAGPU_STATUS_NOT_RUN;
    ULONG zapSegmentsLoaded = 0;
    PIPAGPU_REG_ENTRY regEntries[7];

    UNREFERENCED_PARAMETER(ctx);

    if (!g_SmcMem) {
        LOG("scm: thunk unavailable");
        goto out;
    }

    KeWaitForSingleObject(&g_ScmMutex, Executive, KernelMode, FALSE, NULL);
    LOG("scm: probing secure world (SMC) ...");
    (VOID)ScmAvail(SCM_SVC_INFO, 0x01);
    (VOID)ScmAvail(SCM_SVC_PIL, 0x01);        /* PAS_INIT_IMAGE */
    (VOID)ScmAvail(SCM_SVC_PIL, 0x02);        /* PAS_MEM_SETUP */
    (VOID)ScmAvail(SCM_SVC_PIL, 0x05);        /* PAS_AUTH_AND_RESET */
    (VOID)ScmAvail(SCM_SVC_BOOT, 0x0a);       /* SET_REMOTE_STATE */
    s = Scm(SCM_SVC_PIL, 0x07, 1, GPU_PAS_ID, 0, 0, &r);
    sVenus = Scm(SCM_SVC_PIL, 0x07, 1, VIDEO_PAS_ID, 0, 0, &rVenus);
    KeReleaseMutex(&g_ScmMutex, FALSE);

    scmPasSupported = (s == 0 && r != 0) ? ScmResToDword(r) : 0u;
    venusPasSupported = (sVenus == 0 && rVenus != 0) ? ScmResToDword(rVenus) : 0u;
    LOG("scm: pas_is_supported(13/gpu) st=%lld res=%llu; pas_is_supported(9/venus) st=%lld res=%llu",
        s, r, sVenus, rVenus);

    KeWaitForSingleObject(&g_StatusMutex, Executive, KernelMode, FALSE, NULL);
    g_Status.ScmPasSupported = scmPasSupported;
    KeReleaseMutex(&g_StatusMutex, FALSE);
    regEntries[0].Name = L"ScmPasSupported";   regEntries[0].Value = scmPasSupported;
    regEntries[1].Name = L"VenusPasSupported"; regEntries[1].Value = venusPasSupported;
    WriteStatusDwords(regEntries, 2);

    for (i = 0; i < 120; i++) {         /* the boot volume is not readable yet when boot drivers start */
        LARGE_INTEGER d;
        d.QuadPart = -10000000LL;
        st = ReadFileAll(L"\\SystemRoot\\System32\\drivers\\a650_zap.mdt", &mdt, &mlen);
        if (NT_SUCCESS(st) || (st != STATUS_OBJECT_PATH_NOT_FOUND && st != STATUS_DEVICE_NOT_READY &&
                               st != STATUS_OBJECT_NAME_NOT_FOUND && st != STATUS_NO_SUCH_DEVICE)) {
            break;
        }
        if (st == STATUS_OBJECT_NAME_NOT_FOUND && i > 30) {
            break;
        }
        if (KeWaitForSingleObject(&g_StopEvent, Executive, KernelMode, FALSE, &d) == STATUS_SUCCESS) {
            st = STATUS_CANCELLED;
            break;
        }
    }
    zapMdtStatus = (ULONG)st;
    zapMdtSize = NT_SUCCESS(st) ? mlen : 0u;
    LOG("zap: a650_zap.mdt st=%08lX len=%lu (after %lu s)", (ULONG)st, mlen, i);

    KeWaitForSingleObject(&g_StatusMutex, Executive, KernelMode, FALSE, NULL);
    g_Status.ZapMdtStatus = zapMdtStatus;
    g_Status.ZapMdtSize = zapMdtSize;
    KeReleaseMutex(&g_StatusMutex, FALSE);
    regEntries[0].Name = L"ZapMdtStatus"; regEntries[0].Value = zapMdtStatus;
    regEntries[1].Name = L"ZapMdtSize";   regEntries[1].Value = zapMdtSize;
    WriteStatusDwords(regEntries, 2);

    if (!NT_SUCCESS(st)) {
        goto out;
    }

    lo.QuadPart = 0;
    hi.QuadPart = 0xFFFFFFFF;
    bnd.QuadPart = 0;
    meta = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(mlen, lo, hi, bnd, MmNonCached);
    if (!meta) {
        LOG("zap: no contiguous memory");
        zapInitStatus = (ULONG)STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    RtlCopyMemory(meta, mdt, mlen);
    KeMemoryBarrier();
    pa = MmGetPhysicalAddress(meta);

    KeWaitForSingleObject(&g_ScmMutex, Executive, KernelMode, FALSE, NULL);
    s = Scm(SCM_SVC_PIL, 0x01, 0x82 /* ARGS(2, VAL, RW) */, GPU_PAS_ID, (ULONG64)pa.QuadPart, 0, &r);
    zapInitStatus = ScmToCombinedDword(s, r);
    LOG("zap: PAS_INIT_IMAGE(13, meta pa %llX len %lu) st=%lld res=%llu  -> %s", (ULONG64)pa.QuadPart, mlen, s, r,
        (s == 0 && r == 0) ? "ACCEPTED (signature ok)" : "rejected");
    if (s == 0 && r == 0) {
        zapSegmentsLoaded = ZapLoadSegments(mdt, mlen, &zapMemSetupStatus);
        meta = NULL; /* keep the metadata for TZ */
    }
    KeReleaseMutex(&g_ScmMutex, FALSE);

out:
    KeWaitForSingleObject(&g_StatusMutex, Executive, KernelMode, FALSE, NULL);
    g_Status.ScmPasSupported = scmPasSupported;
    g_Status.ZapMdtStatus = zapMdtStatus;
    g_Status.ZapMdtSize = zapMdtSize;
    g_Status.ZapInitStatus = zapInitStatus;
    g_Status.ZapMemSetupStatus = zapMemSetupStatus;
    g_Status.ZapSegmentsLoaded = zapSegmentsLoaded;
    KeReleaseMutex(&g_StatusMutex, FALSE);

    regEntries[0].Name = L"ScmPasSupported";   regEntries[0].Value = scmPasSupported;
    regEntries[1].Name = L"VenusPasSupported"; regEntries[1].Value = venusPasSupported;
    regEntries[2].Name = L"ZapMdtStatus";      regEntries[2].Value = zapMdtStatus;
    regEntries[3].Name = L"ZapMdtSize";        regEntries[3].Value = zapMdtSize;
    regEntries[4].Name = L"ZapInitStatus";     regEntries[4].Value = zapInitStatus;
    regEntries[5].Name = L"ZapMemSetupStatus"; regEntries[5].Value = zapMemSetupStatus;
    regEntries[6].Name = L"ZapSegmentsLoaded"; regEntries[6].Value = zapSegmentsLoaded;
    WriteStatusDwords(regEntries, RTL_NUMBER_OF(regEntries));

    if (meta) {
        MmFreeContiguousMemorySpecifyCache(meta, mlen, MmNonCached);
    }
    if (mdt) {
        ExFreePoolWithTag(mdt, 'zgpP');
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- Minimal WDM device interface (\Device\PipaGpu & \DosDevices\PipaGpu) ---- */

_Use_decl_annotations_
static NTSTATUS PipaGpuCreateClose(PDEVICE_OBJECT dev, PIRP irp)
{
    UNREFERENCED_PARAMETER(dev);
    irp->IoStatus.Status = STATUS_SUCCESS;
    irp->IoStatus.Information = 0;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
static NTSTATUS PipaGpuDeviceControl(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(irp);
    ULONG code = irpSp->Parameters.DeviceIoControl.IoControlCode;
    ULONG outLen = irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID sysBuf = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    UNREFERENCED_PARAMETER(dev);

    switch (code) {
    case IOCTL_PIPAGPU_GET_STATUS:
        if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
            st = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        if (!sysBuf || (SIZE_T)outLen < sizeof(PIPAGPU_STATUS)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            PIPAGPU_STATUS snap;
            PIPAGPU_REG_ENTRY liveEntries[6];
            ULONG liveCount = 0;
            ULONG liveCxGdscr = 0, liveGxGdscr = 0, liveCxHwCtrl = 0;
            ULONG liveFalIntf = 0, liveFalNextIntf = 0, liveGmuGen7 = 0;
            BOOLEAN gotGpucc = FALSE, gotGmuCx = FALSE;
            PUCHAR gpuccLive, gmuCxLive;

            /* Live readback of GPUCC and (when CX is powered) GMU-CX registers; never touch 0x03D00000 here */
            gpuccLive = Map(0x03D90000ull, 0x2000);
            if (gpuccLive) {
                liveCxGdscr = R(gpuccLive, 0x106C);
                liveGxGdscr = R(gpuccLive, 0x100C);
                liveCxHwCtrl = R(gpuccLive, 0x1540);
                MmUnmapIoSpace(gpuccLive, 0x2000);
                gotGpucc = TRUE;
            } else {
                LOG("get_status: live gpucc map failed");
            }

            if (g_CxEnabled && gotGpucc &&
                (((liveCxGdscr & 0x80000000u) != 0u) || ((liveCxHwCtrl & 0x80000000u) != 0u))) {
                gmuCxLive = Map(0x03D7E000ull, 0x1000);
                if (gmuCxLive) {
                    liveFalIntf = R(gmuCxLive, 0x3C0);
                    liveFalNextIntf = R(gmuCxLive, 0x3C4);
                    liveGmuGen7 = R(gmuCxLive, 0x730);
                    MmUnmapIoSpace(gmuCxLive, 0x1000);
                    gotGmuCx = TRUE;
                } else {
                    LOG("get_status: live gmu-cx map failed");
                }
            }

            KeWaitForSingleObject(&g_StatusMutex, Executive, KernelMode, FALSE, NULL);
            if (gotGpucc) {
                g_Status.CxGdscrAfter = liveCxGdscr;
                g_Status.GxGdscr = liveGxGdscr;
                g_Status.CxHwCtrl = liveCxHwCtrl;
                liveEntries[liveCount].Name = L"CxGdscrAfter"; liveEntries[liveCount].Value = liveCxGdscr; liveCount++;
                liveEntries[liveCount].Name = L"GxGdscr";      liveEntries[liveCount].Value = liveGxGdscr; liveCount++;
                liveEntries[liveCount].Name = L"CxHwCtrl";     liveEntries[liveCount].Value = liveCxHwCtrl; liveCount++;
            }
            if (gotGmuCx) {
                g_Status.FalIntf = liveFalIntf;
                g_Status.FalNextIntf = liveFalNextIntf;
                g_Status.GmuGeneral7 = liveGmuGen7;
                liveEntries[liveCount].Name = L"FalIntf";     liveEntries[liveCount].Value = liveFalIntf; liveCount++;
                liveEntries[liveCount].Name = L"FalNextIntf"; liveEntries[liveCount].Value = liveFalNextIntf; liveCount++;
                liveEntries[liveCount].Name = L"GmuGeneral7"; liveEntries[liveCount].Value = liveGmuGen7; liveCount++;
            }
            snap = g_Status;
            KeReleaseMutex(&g_StatusMutex, FALSE);

            if (liveCount > 0) {
                WriteStatusDwords(liveEntries, liveCount);
            }

            RtlCopyMemory(sysBuf, &snap, sizeof(snap));
            info = sizeof(snap);
            st = STATUS_SUCCESS;
        }
        break;

    case IOCTL_PIPAGPU_AUTH_ZAP:
        if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
            st = STATUS_INVALID_DEVICE_STATE;
            break;
        }
        if (!sysBuf || (SIZE_T)outLen < sizeof(PIPAGPU_AUTH_ZAP_RESULT)) {
            st = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        {
            ULONG64 rAuth = 0, rRem = 0;
            LONG64 sAuth = 0, sRem = 0;
            PIPAGPU_AUTH_ZAP_RESULT res;
            PIPAGPU_REG_ENTRY regs[4];

            KeWaitForSingleObject(&g_ScmMutex, Executive, KernelMode, FALSE, NULL);
            sAuth = Scm(SCM_SVC_PIL, 0x05, 1, GPU_PAS_ID, 0, 0, &rAuth);
            sRem = Scm(SCM_SVC_BOOT, 0x0A, 2, 0, GPU_PAS_ID, 0, &rRem);
            KeReleaseMutex(&g_ScmMutex, FALSE);

            LOG("zap: PAS_AUTH_AND_RESET(13) st=%lld res=%llu; SET_REMOTE_STATE(0,13) st=%lld res=%llu",
                sAuth, rAuth, sRem, rRem);

            RtlZeroMemory(&res, sizeof(res));
            res.StructSize = sizeof(res);
            res.ZapAuthStatus = ScmStatusToDword(sAuth);
            res.ZapAuthRes = ScmResToDword(rAuth);
            res.ZapRemoteStateStatus = ScmStatusToDword(sRem);
            res.ZapRemoteStateRes = ScmResToDword(rRem);

            KeWaitForSingleObject(&g_StatusMutex, Executive, KernelMode, FALSE, NULL);
            g_Status.ZapAuthStatus = res.ZapAuthStatus;
            g_Status.ZapAuthRes = res.ZapAuthRes;
            g_Status.ZapRemoteStateStatus = res.ZapRemoteStateStatus;
            g_Status.ZapRemoteStateRes = res.ZapRemoteStateRes;
            KeReleaseMutex(&g_StatusMutex, FALSE);

            regs[0].Name = L"ZapAuthStatus";        regs[0].Value = res.ZapAuthStatus;
            regs[1].Name = L"ZapAuthRes";           regs[1].Value = res.ZapAuthRes;
            regs[2].Name = L"ZapRemoteStateStatus"; regs[2].Value = res.ZapRemoteStateStatus;
            regs[3].Name = L"ZapRemoteStateRes";    regs[3].Value = res.ZapRemoteStateRes;
            WriteStatusDwords(regs, RTL_NUMBER_OF(regs));

            RtlCopyMemory(sysBuf, &res, sizeof(res));
            info = sizeof(res);
            st = STATUS_SUCCESS;
        }
        break;

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    irp->IoStatus.Status = st;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return st;
}

static VOID CreatePipaGpuDevice(PDRIVER_OBJECT drv)
{
    UNICODE_STRING devName, symName;
    PDEVICE_OBJECT devObj = NULL;
    NTSTATUS st;

    RtlInitUnicodeString(&devName, PIPAGPU_NT_DEVICE_NAME);
    RtlInitUnicodeString(&symName, PIPAGPU_NT_DEVICE_SYMLINK);

    st = IoCreateDevice(drv, 0, &devName, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &devObj);
    if (!NT_SUCCESS(st)) {
        LOG("IoCreateDevice(%wZ) failed st=%08lX (continuing)", &devName, (ULONG)st);
        return;
    }

    st = IoCreateSymbolicLink(&symName, &devName);
    if (!NT_SUCCESS(st)) {
        LOG("IoCreateSymbolicLink(%wZ) failed st=%08lX (deleting device, continuing)", &symName, (ULONG)st);
        IoDeleteDevice(devObj);
        return;
    }

    devObj->Flags |= DO_BUFFERED_IO;
    devObj->Flags &= ~DO_DEVICE_INITIALIZING;
    g_DeviceObject = devObj;
    g_SymlinkCreated = TRUE;
    LOG("device interface ready: %wZ -> %wZ", &symName, &devName);
}

_Use_decl_annotations_
static VOID PipaGpuUnload(PDRIVER_OBJECT drv)
{
    UNICODE_STRING symName;

    UNREFERENCED_PARAMETER(drv);

    if (g_SymlinkCreated) {
        RtlInitUnicodeString(&symName, PIPAGPU_NT_DEVICE_SYMLINK);
        (VOID)IoDeleteSymbolicLink(&symName);
        g_SymlinkCreated = FALSE;
    }
    if (g_DeviceObject) {
        IoDeleteDevice(g_DeviceObject);
        g_DeviceObject = NULL;
    }

    KeSetEvent(&g_StopEvent, IO_NO_INCREMENT, FALSE);
    if (g_ZapThreadObj) {
        KeWaitForSingleObject(g_ZapThreadObj, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(g_ZapThreadObj);
        g_ZapThreadObj = NULL;
    }

    if (g_SmcMem) {
        ExFreePoolWithTag(g_SmcMem, 'cgpP');
        g_SmcMem = NULL;
    }
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    PUCHAR gcc71, gcc52, gpucc, smmu;
    ULONG t, cxWait, forceGxOn;
    ULONG cxBefore = 0, cxAfter = 0, cxHwCtrl = 0;
    ULONG gmuRcgCmd = 0, gmuCxCbcr = 0;
    ULONG smmuScr0 = 0, smmuIdr0 = 0;
    ULONG mdssHwVer = 0, mdpHwVer = 0;
    ULONG dispGdscr = 0, dispMdpCbcr = 0;
    ULONG gxGdscr = 0;
    ULONG falIntf = 0, falNextIntf = 0, gmuGen7 = 0;

    g_CxEnabled = FALSE;
    KeInitializeMutex(&g_StatusMutex, 0);
    KeInitializeMutex(&g_ScmMutex, 0);
    KeInitializeMutex(&g_RegMutex, 0);
    KeInitializeEvent(&g_StopEvent, NotificationEvent, FALSE);

    SaveServiceRegistryPath(path);

    RtlZeroMemory(&g_Status, sizeof(g_Status));
    g_Status.Magic = PIPAGPU_STATUS_MAGIC;
    g_Status.StructSize = sizeof(g_Status);
    g_Status.ZapMdtStatus = PIPAGPU_STATUS_NOT_RUN;
    g_Status.ZapInitStatus = PIPAGPU_STATUS_NOT_RUN;
    g_Status.ZapMemSetupStatus = PIPAGPU_STATUS_NOT_RUN;
    g_Status.ZapAuthStatus = PIPAGPU_STATUS_NOT_RUN;
    g_Status.ZapAuthRes = PIPAGPU_STATUS_NOT_RUN;
    g_Status.ZapRemoteStateStatus = PIPAGPU_STATUS_NOT_RUN;
    g_Status.ZapRemoteStateRes = PIPAGPU_STATUS_NOT_RUN;

    forceGxOn = ReadServiceDword(L"ForceGxOn", 0u);
    g_Status.ForceGxOn = forceGxOn;
    LOG("ForceGxOn=%lu", forceGxOn);

    drv->DriverUnload = PipaGpuUnload;
    drv->MajorFunction[IRP_MJ_CREATE] = PipaGpuCreateClose;
    drv->MajorFunction[IRP_MJ_CLOSE] = PipaGpuCreateClose;
    drv->MajorFunction[IRP_MJ_DEVICE_CONTROL] = PipaGpuDeviceControl;

    gcc71 = Map(0x00171000ull, 0x1000);
    gcc52 = Map(0x00152000ull, 0x1000);
    gpucc = Map(0x03D90000ull, 0x9000);
    smmu  = Map(0x03DA0000ull, 0x1000);
    if (!gcc71 || !gcc52 || !gpucc || !smmu) {
        PIPAGPU_REG_ENTRY forceEntry;
        LOG("map failed (gcc71=%p gcc52=%p gpucc=%p smmu=%p)", gcc71, gcc52, gpucc, smmu);
        if (gcc71) { MmUnmapIoSpace(gcc71, 0x1000); }
        if (gcc52) { MmUnmapIoSpace(gcc52, 0x1000); }
        if (gpucc) { MmUnmapIoSpace(gpucc, 0x9000); }
        if (smmu)  { MmUnmapIoSpace(smmu,  0x1000); }
        forceEntry.Name = L"ForceGxOn";
        forceEntry.Value = forceGxOn;
        WriteStatusDwords(&forceEntry, 1);
        InitSmcThunk();
        CreatePipaGpuDevice(drv);
        return STATUS_SUCCESS;
    }

    Set(gcc71, 0x004, 1);                          /* gcc_gpu_cfg_ahb_clk */
    Set(gcc52, 0x000, (1u << 15) | (1u << 16));    /* gcc_gpu_gpll0(_div)_clk_src votes */
    Set(gcc71, 0x00C, 1);                          /* gcc_gpu_memnoc_gfx_clk */
    Set(gcc71, 0x018, 1);                          /* gcc_gpu_snoc_dvm_gfx_clk */
    Set(gpucc, 0x1078, 1);                         /* gpu_cc_ahb_clk */
    Set(gpucc, 0x109C, 1);                         /* gpu_cc_cxo_clk */

    cxBefore = R(gpucc, 0x106C);
    W(gpucc, 0x106C, cxBefore & ~1u);              /* GPU CX GDSC: clear SW_COLLAPSE */
    for (cxWait = 0; cxWait < 1000 && !(R(gpucc, 0x1540) & 0x80000000u); cxWait++) {
        KeStallExecutionProcessor(10);
    }
    Set(gpucc, 0x5000, 1);                         /* gpu_cc_hlos1_vote_gpu_smmu_clk */
    /* (after the CX GDSC is up, or the branch registers do not hold) remaining GPUCC CX branches fed by AHB/CXO (gpucc-sm8250.c): the GPU SMMU's implementation
       page (0x3DA6000) stalled qcsmmu's write with only the above on */
    Set(gpucc, 0x107C, 1);                         /* gpu_cc_crc_ahb_clk */
    Set(gpucc, 0x1088, 1);                         /* gpu_cc_cx_apb_clk */
    Set(gpucc, 0x108C, 1);                         /* gpu_cc_cx_snoc_dvm_clk */
    Set(gpucc, 0x1004, 1);                         /* gpu_cc_cxo_aon_clk */
    g_CxEnabled = TRUE;
    LOG("CX branches: crc_ahb=%08X cx_apb=%08X cx_snoc_dvm=%08X cxo_aon=%08X",
        R(gpucc, 0x107C), R(gpucc, 0x1088), R(gpucc, 0x108C), R(gpucc, 0x1004));

    {   /* GMU clock (gpucc-sm8250.c): gpu_cc_gmu_clk_src RCG @0x1120 = 200 MHz from GPLL0_OUT_MAIN_DIV
           (src sel 6, div 1.5 -> field 2), then gpu_cc_cx_gmu_clk @0x1098. qcdx's adapter start hangs a CPU
           on a register access after the SMMU step; an unclocked GMU is the prime suspect. */
        ULONG c0 = R(gpucc, 0x1120), f0 = R(gpucc, 0x1124), b0 = R(gpucc, 0x1098);
        W(gpucc, 0x1124, (f0 & ~0x71Fu) | (6u << 8) | 2u);
        W(gpucc, 0x1120, R(gpucc, 0x1120) | 1u);                         /* CMD_RCGR UPDATE */
        for (t = 0; t < 500 && (R(gpucc, 0x1120) & 1u); t++) {
            KeStallExecutionProcessor(1);
        }
        Set(gpucc, 0x1098, 1);                                            /* gpu_cc_cx_gmu_clk */
        for (t = 0; t < 500 && (R(gpucc, 0x1098) & 0x80000000u); t++) {
            KeStallExecutionProcessor(1);
        }
        gmuRcgCmd = R(gpucc, 0x1120);
        gmuCxCbcr = R(gpucc, 0x1098);
        LOG("gmu clk: rcg cmd %08X->%08X cfg %08X->%08X  cx_gmu %08X->%08X (%lu us)",
            c0, gmuRcgCmd, f0, R(gpucc, 0x1124), b0, gmuCxCbcr, t);
    }

    cxAfter = R(gpucc, 0x106C);
    cxHwCtrl = R(gpucc, 0x1540);
    smmuScr0 = R(smmu, 0);
    smmuIdr0 = R(smmu, 0x20);
    /* 0x3DA6000 (GPU SMMU "implementation defined 1" page) is NOT readable from HLOS: a read hangs the CPU */
    LOG("GPU CX on: gdscr %08X -> %08X hw_ctrl %08X (%lu0 us); gpu smmu sCR0=%08X IDR0=%08X",
        cxBefore, cxAfter, cxHwCtrl, cxWait, smmuScr0, smmuIdr0);

    {   /* qcdx rejects the display controller version it reads (table entry 0x3a): log what the
           hardware reports. MDSS is running (UEFI framebuffer), so these reads are safe. */
        PUCHAR mdss = Map(0x0AE00000ull, 0x2000);
        if (mdss) {
            mdssHwVer = R(mdss, 0x0);
            mdpHwVer = R(mdss, 0x1000);
            LOG("mdss: HW_VERSION=%08X  mdp HW_VERSION=%08X", mdssHwVer, mdpHwVer);
            MmUnmapIoSpace(mdss, 0x2000);
        }
        if (mdssHwVer != 0u) {
            /* Read-only DISPCC snapshot (dispcc-sm8250.c: mdp_clk=+0x200C, mdss_gdsc=+0x3000). */
            PUCHAR dispcc = Map(0x0AF00000ull, 0x4000);
            if (dispcc) {
                dispMdpCbcr = R(dispcc, 0x200C);
                dispGdscr = R(dispcc, 0x3000);
                LOG("dispcc: mdss_gdsc=%08X  mdp_cbcr=%08X", dispGdscr, dispMdpCbcr);
                MmUnmapIoSpace(dispcc, 0x4000);
            }
        }
    }

    if (forceGxOn != 0) {
        ULONG gx0;
        VoteGfxRail();
        /* GX GDSC (GPU_CC_GX_GDSCR 0x100C, CFG 0x1010, clamp 0x1508 - gpucc-sm8250.c gpu_gx_gdsc).
           Never touches GPU core registers itself. */
        gx0 = R(gpucc, 0x100C);
        W(gpucc, 0x1508, R(gpucc, 0x1508) & ~1u);               /* deassert GMEM clamp (CLAMP_IO) */
        W(gpucc, 0x1508, R(gpucc, 0x1508) | 0x10u);
        KeStallExecutionProcessor(1);                           /* AON_RESET: GMEM reset pulse */
        W(gpucc, 0x1508, R(gpucc, 0x1508) & ~0x10u);
        W(gpucc, 0x100C, gx0 & ~1u);
        for (t = 0; t < 1000 && !(R(gpucc, 0x100C) & 0x80000000u) && !(R(gpucc, 0x1010) & 0x10000u); t++) {
            KeStallExecutionProcessor(10);
        }
        if ((R(gpucc, 0x100C) & 0x80000000u) || (R(gpucc, 0x1010) & 0x10000u)) {
            LOG("GX ON: gdscr %08X -> %08X cfg %08X clamp %08X (%lu0 us)",
                gx0, R(gpucc, 0x100C), R(gpucc, 0x1010), R(gpucc, 0x1508), t);
        } else {
            W(gpucc, 0x100C, gx0);                               /* give up: restore collapse + clamp */
            W(gpucc, 0x1508, R(gpucc, 0x1508) | 1u);
            LOG("GX did not power up: gdscr %08X cfg %08X (%lu0 us) - restored",
                R(gpucc, 0x100C), R(gpucc, 0x1010), t);
        }
    } else {
        LOG("GX left collapsed, no MX/GFX vote (ForceGxOn=0): gx_gdscr=%08X", R(gpucc, 0x100C));
    }

    {   /* Probe ladder (2026-11-26): qcdx's adapter start freezes a core on a register access. Read one register in
           each GPU block, safest first, logging BEFORE each read, so the last line in the KD log names the block
           that does not answer. */
        PUCHAR gmu, gpu;
        Set(gcc71, 0x154, 1);                         /* gcc_ddrss_gpu_axi_clk (Linux a650 GMU "axi" clock) */
        if (forceGxOn != 0) {
            Set(gpucc, 0x1064, 1);                    /* gpu_cc_gx_gmu_clk (GX domain, needs GX GDSC on) */
            for (t = 0; t < 500 && (R(gpucc, 0x1064) & 0x80000000u); t++) {
                KeStallExecutionProcessor(1);
            }
        } else {
            t = 0;
        }
        gxGdscr = R(gpucc, 0x100C);
        LOG("probe: ddrss_gpu_axi[71154]=%08X (%lu us)", R(gcc71, 0x154), t);
        LOG("probe: gx_gmu_clk[1064]=%08X cx_gmu_clk[1098]=%08X gx_gdscr=%08X",
            R(gpucc, 0x1064), R(gpucc, 0x1098), gxGdscr);
        gmu = Map(0x03D6A000ull, 0x1000);
        if (gmu) {
            LOG("probe: GMU 0x3D6A000 read...");
            LOG("probe: GMU +0=%08X +4=%08X", R(gmu, 0), R(gmu, 4));
            MmUnmapIoSpace(gmu, 0x1000);
        }
        gpu = (forceGxOn != 0 && (gxGdscr & 0x80000000u) != 0u) ? Map(0x03D00000ull, 0x1000) : NULL;   /* GX off: GPU core regs would hang */
        if (gpu) {
            LOG("probe: GPU core 0x3D00000 read...");
            LOG("probe: GPU +0=%08X +4=%08X", R(gpu, 0), R(gpu, 4));
            MmUnmapIoSpace(gpu, 0x1000);
        }
        {   /* a650 FAL10 vote veto (Linux a6xx_gmu_fw_start writes 1 to both GPU_GMU_CX_GMU_CX_FAL_INTF and
               ..._FALNEXT_INTF for the a650 family). qcdx (8cx build) writes only one of them. */
            PUCHAR fal = Map(0x03D7E000ull, 0x1000);
            if (fal) {
                W(fal, 0x3C0, 1);
                W(fal, 0x3C4, 1);
                falIntf = R(fal, 0x3C0);
                falNextIntf = R(fal, 0x3C4);
                LOG("probe: FAL_INTF=%08X FALNEXT_INTF=%08X", falIntf, falNextIntf);
                MmUnmapIoSpace(fal, 0x1000);
            }
        }
        {   /* GMU_GENERAL_7 (0x1f9cc -> 0x3D7E730) = 1: TCM retention, written by Linux a6xx_gmu_fw_start for
               a6xx (non-a7xx) before a6xx_rpmh_start. qcdx's model-0x71 path writes the a7xx CX_MISC variant instead. */
            PUCHAR g = Map(0x03D7E000ull, 0x1000);
            if (g) {
                W(g, 0x730, 1);
                gmuGen7 = R(g, 0x730);
                LOG("probe: GMU_GENERAL_7=%08X", gmuGen7);
                MmUnmapIoSpace(g, 0x1000);
            }
        }
        /* (2026-11-28) Reading the GPU PDC TCS area past 0xB295514 raised an external abort (WHEA 0x124):
           that part of the PDC is access-protected (AOP-owned), consistent with Linux 'pdc_in_aop' on a650. */
        LOG("probe: done");
    }

    MmUnmapIoSpace(gcc71, 0x1000);
    MmUnmapIoSpace(gcc52, 0x1000);
    MmUnmapIoSpace(gpucc, 0x9000);
    MmUnmapIoSpace(smmu,  0x1000);

    KeWaitForSingleObject(&g_StatusMutex, Executive, KernelMode, FALSE, NULL);
    g_Status.CxGdscrBefore = cxBefore;
    g_Status.CxGdscrAfter = cxAfter;
    g_Status.CxHwCtrl = cxHwCtrl;
    g_Status.GmuClkRcgCmd = gmuRcgCmd;
    g_Status.GmuClkCxCbcr = gmuCxCbcr;
    g_Status.SmmuScr0 = smmuScr0;
    g_Status.SmmuIdr0 = smmuIdr0;
    g_Status.MdssHwVersion = mdssHwVer;
    g_Status.MdpHwVersion = mdpHwVer;
    g_Status.GxGdscr = gxGdscr;
    g_Status.ForceGxOn = forceGxOn;
    g_Status.FalIntf = falIntf;
    g_Status.FalNextIntf = falNextIntf;
    g_Status.GmuGeneral7 = gmuGen7;
    KeReleaseMutex(&g_StatusMutex, FALSE);

    {
        PIPAGPU_REG_ENTRY bootEntries[16];
        bootEntries[0].Name  = L"CxGdscrBefore";  bootEntries[0].Value  = cxBefore;
        bootEntries[1].Name  = L"CxGdscrAfter";   bootEntries[1].Value  = cxAfter;
        bootEntries[2].Name  = L"CxHwCtrl";       bootEntries[2].Value  = cxHwCtrl;
        bootEntries[3].Name  = L"GmuClkRcgCmd";   bootEntries[3].Value  = gmuRcgCmd;
        bootEntries[4].Name  = L"GmuClkCxCbcr";   bootEntries[4].Value  = gmuCxCbcr;
        bootEntries[5].Name  = L"SmmuScr0";       bootEntries[5].Value  = smmuScr0;
        bootEntries[6].Name  = L"SmmuIdr0";       bootEntries[6].Value  = smmuIdr0;
        bootEntries[7].Name  = L"MdssHwVersion";  bootEntries[7].Value  = mdssHwVer;
        bootEntries[8].Name  = L"MdpHwVersion";   bootEntries[8].Value  = mdpHwVer;
        bootEntries[9].Name  = L"DispGdscr";      bootEntries[9].Value  = dispGdscr;
        bootEntries[10].Name = L"DispMdpCbcr";    bootEntries[10].Value = dispMdpCbcr;
        bootEntries[11].Name = L"GxGdscr";        bootEntries[11].Value = gxGdscr;
        bootEntries[12].Name = L"ForceGxOn";      bootEntries[12].Value = forceGxOn;
        bootEntries[13].Name = L"FalIntf";        bootEntries[13].Value = falIntf;
        bootEntries[14].Name = L"FalNextIntf";    bootEntries[14].Value = falNextIntf;
        bootEntries[15].Name = L"GmuGeneral7";    bootEntries[15].Value = gmuGen7;
        WriteStatusDwords(bootEntries, RTL_NUMBER_OF(bootEntries));
    }

    InitSmcThunk();
    CreatePipaGpuDevice(drv);

    {
        HANDLE th = NULL;
        NTSTATUS thSt = PsCreateSystemThread(&th, THREAD_ALL_ACCESS, NULL, NULL, NULL, ZapProbeThread, NULL);
        if (NT_SUCCESS(thSt)) {
            PVOID thrObj = NULL;
            if (NT_SUCCESS(ObReferenceObjectByHandle(th, SYNCHRONIZE, *PsThreadType, KernelMode, &thrObj, NULL))) {
                g_ZapThreadObj = thrObj;
            }
            ZwClose(th);
        } else {
            LOG("zap: thread create failed st=%08lX", (ULONG)thSt);
        }
    }

    return STATUS_SUCCESS;
}
