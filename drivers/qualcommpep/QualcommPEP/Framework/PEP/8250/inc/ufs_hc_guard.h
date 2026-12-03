#pragma once
/* SM8250 UFSHCI (0x01D84000) hardware-state guard for safe F-state and D-state gating.
 * Prevents gating UFS clocks/rails mid-transfer or while Hibern8/UIC transitions are active,
 * and enforces post-restore stabilization + UPMCRS=5 fault latching. */

#include <ntddk.h>

#define UFS_8250_HC_PHYS_BASE 0x01D84000LL
#define UFS_8250_HC_MAP_BYTES 0x100u

#define UFSHCI_REG_IE 0x24u
#define UFSHCI_REG_HCS 0x30u
#define UFSHCI_REG_HCE 0x34u
#define UFSHCI_REG_UTRLDBR 0x58u
#define UFSHCI_REG_UTMRLDBR 0x78u

#define UFSHCI_HCE_ENABLE 0x1u
#define UFSHCI_HCS_UCRDY (1u << 3)
#define UFSHCI_HCS_UPMCRS(hcs) (((hcs) >> 8) & 0x7u)
#define UFSHCI_UPMCRS_PWR_BUSY 3u
#define UFSHCI_UPMCRS_PWR_FATAL_ERROR 5u

typedef struct ufs_hc_snapshot {
    ULONG hce;
    ULONG hcs;
    ULONG ie;
    ULONG utrldbr;
    ULONG utmrldbr;
    BOOLEAN mapped;
} ufs_hc_snapshot_t;

static __inline VOID ufs_hc_read_snapshot(_Out_ ufs_hc_snapshot_t* out)
{
    PHYSICAL_ADDRESS pa;
    PUCHAR base;

    RtlZeroMemory(out, sizeof(*out));
    pa.QuadPart = UFS_8250_HC_PHYS_BASE;
    base = (PUCHAR)MmMapIoSpaceEx(pa, UFS_8250_HC_MAP_BYTES, PAGE_READONLY | PAGE_NOCACHE);
    if (!base)
        return;
    KeMemoryBarrier();
    out->hce = READ_REGISTER_ULONG((volatile ULONG*)(base + UFSHCI_REG_HCE));
    out->hcs = READ_REGISTER_ULONG((volatile ULONG*)(base + UFSHCI_REG_HCS));
    out->ie = READ_REGISTER_ULONG((volatile ULONG*)(base + UFSHCI_REG_IE));
    out->utrldbr = READ_REGISTER_ULONG((volatile ULONG*)(base + UFSHCI_REG_UTRLDBR));
    out->utmrldbr = READ_REGISTER_ULONG((volatile ULONG*)(base + UFSHCI_REG_UTMRLDBR));
    out->mapped = TRUE;
    MmUnmapIoSpace(base, UFS_8250_HC_MAP_BYTES);
}

static __inline VOID ufs_hc_delay_us(_In_ ULONG delay_us)
{
    if (!delay_us)
        return;
    if (delay_us > 10000u)
        delay_us = 10000u;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER interval;
        interval.QuadPart = -(LONGLONG)delay_us * 10LL;
        (VOID) KeDelayExecutionThread(KernelMode, FALSE, &interval);
    } else {
        KeStallExecutionProcessor(delay_us > 50u ? 50u : delay_us);
    }
}

static __inline BOOLEAN ufs_hc_safe_to_gate_fstate(_Out_ ufs_hc_snapshot_t* out)
{
    ULONG attempt;
    ULONG upmcrs;

    for (attempt = 0u; attempt < 40u; ++attempt) {
        ufs_hc_read_snapshot(out);
        if (!out->mapped || out->hce == 0xffffffffu)
            return FALSE;
        if ((out->hce & UFSHCI_HCE_ENABLE) == 0u)
            return TRUE;
        if (out->utrldbr != 0u || out->utmrldbr != 0u)
            return FALSE;
        upmcrs = UFSHCI_HCS_UPMCRS(out->hcs);
        if (upmcrs == UFSHCI_UPMCRS_PWR_FATAL_ERROR)
            return FALSE;
        if ((out->hcs & UFSHCI_HCS_UCRDY) != 0u && upmcrs != UFSHCI_UPMCRS_PWR_BUSY)
            return TRUE;
        ufs_hc_delay_us(50u);
    }
    return FALSE;
}

static __inline BOOLEAN ufs_hc_safe_to_gate_dstate(_In_ BOOLEAN allow_while_hce,
                                                   _Out_ ufs_hc_snapshot_t* out)
{
    if (!ufs_hc_safe_to_gate_fstate(out))
        return FALSE;
    /* Dropping VCC/VCCQ (LDO17_A/LDO6_A) while HCE=1 leaves storufs in UPMCRS=5 on resume. */
    if ((out->hce & UFSHCI_HCE_ENABLE) != 0u && !allow_while_hce)
        return FALSE;
    return TRUE;
}

static __inline BOOLEAN ufs_hc_post_restore_healthy(_In_ ULONG settle_delay_us,
                                                    _Out_ ufs_hc_snapshot_t* out)
{
    ufs_hc_delay_us(settle_delay_us);
    ufs_hc_read_snapshot(out);
    if (!out->mapped || out->hce == 0xffffffffu)
        return FALSE;
    if ((out->hce & UFSHCI_HCE_ENABLE) != 0u) {
        if (UFSHCI_HCS_UPMCRS(out->hcs) == UFSHCI_UPMCRS_PWR_FATAL_ERROR || out->ie == 0u)
            return FALSE;
    }
    return TRUE;
}
