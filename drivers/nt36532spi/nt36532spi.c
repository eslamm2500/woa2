/*
 * nt36532spi.c - pipa touch SPI, stage 1: own GENI SPI (FIFO, polled) on QUP0 SE4 + NT36532 probe.
 *
 * The Kona qcspi8250.sys cannot be used on pipa: in AddDevice it maps a hard-coded 0x03900000
 * (SM8150-style TLMM tile), which on SM8250 is unpowered LPASS space -> CPU stall + watchdog.
 *
 * This driver binds to ACPI\QCOM250F (\_SB.SPI4, repurposed to SE4 @0x990000 by make_pipa_k.py
 * --pipa-spi4). QualcommPEP handles the device's clocks, bus votes and pins (gpio8-11 qup4) on D0.
 * Register programming follows Linux drivers/spi/spi-geni-qcom.c + drivers/soc/qcom/qcom-geni-se.c.
 *
 * Stage 2+: NT36532 is flash-less. At D0 the driver loads the touch firmware from
 * \SystemRoot\System32\drivers\nt36532_{csot,tianma}.bin (copied there by phase10, never shipped
 * in the repo), downloads it (port of pipa-mainline nt36xxx_fw_update.c, hw-CRC + cascade path),
 * waits for the FW reset state, reads FW info, then exposes a 10-contact parallel HID touchscreen
 * under mshidkmdf. Subscribes to GUID_CONSOLE_DISPLAY_STATE to pause touch & release down
 * contacts on PowerMonitorOff and verify/re-bring-up firmware via a workitem on PowerMonitorOn,
 * computes real HID scan time from KeQueryInterruptTime(), and runs interrupt-driven touch on
 * GPIO 39 GpioInt when present in _CRS (with slow ESD/lift watchdog and automatic fallback to
 * timer polling when GpioInt is absent or PollFallbackOnly=1).
 */
#include <ntddk.h>
#include <wdf.h>
#include <hidport.h>

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "nt365: " fmt "\n", __VA_ARGS__)

/* GENI common */
#define GENI_FORCE_DEFAULT_REG   0x020
#define GENI_OUTPUT_CTRL         0x024
#define GENI_CGC_CTRL            0x028
#define GENI_STATUS              0x040
#define GENI_SER_M_CLK_CFG       0x048
#define GENI_SER_S_CLK_CFG       0x04C
#define GENI_FW_REVISION_RO      0x068
#define GENI_CLK_SEL             0x07C
#define SE_GENI_BYTE_GRAN        0x254
#define SE_GENI_DMA_MODE_EN      0x258
#define SE_GENI_TX_PACKING_CFG0  0x260
#define SE_GENI_TX_PACKING_CFG1  0x264
#define SE_GENI_RX_PACKING_CFG0  0x284
#define SE_GENI_RX_PACKING_CFG1  0x288
#define SE_GENI_M_CMD0           0x600
#define SE_GENI_M_CMD_CTRL_REG   0x604
#define SE_GENI_M_IRQ_STATUS     0x610
#define SE_GENI_M_IRQ_EN         0x614
#define SE_GENI_M_IRQ_CLEAR      0x618
#define SE_GENI_S_IRQ_CLEAR      0x648
#define SE_GENI_TX_FIFOn         0x700
#define SE_GENI_RX_FIFOn         0x780
#define SE_GENI_TX_FIFO_STATUS   0x800
#define SE_GENI_RX_FIFO_STATUS   0x804
#define SE_GENI_TX_WATERMARK_REG 0x80C
#define SE_GENI_RX_WATERMARK_REG 0x810
#define SE_GENI_RX_RFR_WATERMARK_REG 0x814
#define SE_GSI_EVENT_EN          0xE18
#define SE_IRQ_EN                0xE1C
#define SE_HW_PARAM_0            0xE24
#define SE_DMA_GENERAL_CFG       0xE30
#define SE_DMA_TX_IRQ_CLR        0xC44
#define SE_DMA_RX_IRQ_CLR        0xD44
/* SPI */
#define SE_SPI_CPHA              0x224
#define SE_SPI_LOOPBACK          0x22C
#define SE_SPI_CPOL              0x230
#define SE_SPI_DEMUX_OUTPUT_INV  0x24C
#define SE_SPI_DEMUX_SEL         0x250
#define SE_SPI_TRANS_CFG         0x25C
#define SE_SPI_WORD_LEN          0x268
#define SE_SPI_TX_TRANS_LEN      0x26C
#define SE_SPI_RX_TRANS_LEN      0x270
#define SE_SPI_PRE_POST_CMD_DLY  0x274

#define M_CMD_DONE        (1u << 0)
#define M_CMD_ERR_MASK    (0x3Eu)        /* overrun, illegal, failure, cancel, abort */
#define M_RX_FIFO_WM      (1u << 26)
#define M_RX_FIFO_LAST    (1u << 27)
#define M_TX_FIFO_WM      (1u << 30)
#define SPI_FULL_DUPLEX   3u
#define RX_FIFO_WC_MSK    0x01FFFFFFu
#define RX_LAST           (1u << 31)
#define RX_LAST_BYTE_VALID_SHIFT 28
#define SPI_TX_ONLY       1u
#define TX_FIFO_WC_MSK    0x0FFFFFFFu
#define FIFO_DEPTH        16u
#define NVT_CHUNK         1024u          /* bytes per page-set when writing SRAM */
#define MAX_RD            128u
#define QUP_SE4_GSIV      0x27Du         /* SPI4 controller GIC SPI in DSDT, not touch GPIO39 IRQ */

#define NVT_HOST_CMD_DT2W    0x13u          /* Enter low-power wakeup gesture mode */
#define NVT_GESTURE_DT2W_ID  0x0Cu          /* Double-tap wakeup gesture ID */
#define DEFAULT_PALM_THRESH  80u            /* Default NT36532 d[p+5] palm area threshold (0 = off) */

/* GUID_CONSOLE_DISPLAY_STATE {6fe69556-704a-47a0-8f24-c28d936fda47} */
static const GUID NT_GUID_CONSOLE_DISPLAY_STATE = {
    0x6FE69556u, 0x704Au, 0x47A0u, { 0x8Fu, 0x24u, 0xC2u, 0x8Du, 0x93u, 0x6Fu, 0xDAu, 0x47u }
};

typedef struct _DEV_CTX {
    PUCHAR se;
    ULONG seLen;
    WDFWAITLOCK ioLock;
    WDFWORKITEM bringUpWork;
    WDFINTERRUPT irq;
    PVOID volatile powerCbHandle;
    BOOLEAN inited;
    BOOLEAN fwOk;
    BOOLEAN started;
    BOOLEAN irqConnected;
    BOOLEAN irqActiveSeen;
    BOOLEAN forcePollOnly;
    BOOLEAN enableDt2w;
    BOOLEAN dt2wArmed;
    BOOLEAN needBringUpAfterDt2w;
    ULONG palmAreaThreshold;
    LONG volatile irqEnabled;
    ULONGLONG lastIrqTime;
    LONGLONG lastDt2wWake;
    volatile BOOLEAN displayOff;
    volatile BOOLEAN polling;
    WDFTIMER poll;
    ULONG lastFingers;
    ULONG logBudget;
    USHORT absX, absY;
    WDFQUEUE readQ;
    USHORT scan;
    ULONGLONG lastScanTime;
    BOOLEAN sentUp;
    UCHAR lastCid[10];
    UCHAR down[10]; USHORT lx[10], ly[10];   /* per-contact state: every contact that goes away gets a tip=0 report */
    ULONG hbLift;
    ULONG hbPolls, hbReads, hbFail, hbReports, hbDropped, hbTouch, hbPalm, hbDt2w;
    LONG volatile hbIrq;
    ULONG rdFailLogCount;
    LARGE_INTEGER lastHbTime;
    ULONG deadPolls, recoveries;      /* touch drop-out recovery (2026-11-28) */
    LONGLONG lastRecover;
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)
static VOID BringUp(_Inout_ PDEV_CTX c);

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD NtDeviceAdd;
EVT_WDF_OBJECT_CONTEXT_CLEANUP NtDeviceCleanup;
EVT_WDF_DEVICE_PREPARE_HARDWARE NtPrepare;
EVT_WDF_DEVICE_RELEASE_HARDWARE NtRelease;
EVT_WDF_DEVICE_D0_ENTRY NtD0Entry;
EVT_WDF_DEVICE_D0_EXIT NtD0Exit;
EVT_WDF_TIMER NtPoll;
EVT_WDF_WORKITEM NtBringUpWorkItem;
EVT_WDF_INTERRUPT_ISR NtIrqIsr;
EVT_WDF_INTERRUPT_WORKITEM NtIrqWorkItem;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL NtIoctl;
POWER_SETTING_CALLBACK NtPowerSettingCallback;

static __forceinline ULONG rd(_In_ PDEV_CTX c, _In_ ULONG o) { return READ_REGISTER_ULONG((volatile ULONG *)(c->se + o)); }

static __forceinline VOID wr(_In_ PDEV_CTX c, _In_ ULONG o, _In_ ULONG v) { WRITE_REGISTER_ULONG((volatile ULONG *)(c->se + o), v); }

static VOID GeniPacking8(_In_ PDEV_CTX c)
{
    ULONG cfg[4] = { 0 }, i, idx = 7, cfg0, cfg1;
    for (i = 0; i < 4; i++) {
        cfg[i] = (idx << 5) | (1u << 4) | (7u << 1);
        idx = ((i + 1) * 8) + 7;
    }
    cfg[3] |= 1u;
    cfg0 = cfg[0] | (cfg[1] << 10);
    cfg1 = cfg[2] | (cfg[3] << 10);
    wr(c, SE_GENI_TX_PACKING_CFG0, cfg0); wr(c, SE_GENI_TX_PACKING_CFG1, cfg1);
    wr(c, SE_GENI_RX_PACKING_CFG0, cfg0); wr(c, SE_GENI_RX_PACKING_CFG1, cfg1);
    wr(c, SE_GENI_BYTE_GRAN, 0);  /* bpw / 16 */
}

static NTSTATUS GeniInit(_In_ PDEV_CTX c)
{
    ULONG fw = rd(c, GENI_FW_REVISION_RO), proto = (fw >> 8) & 0xFF, hw0 = rd(c, SE_HW_PARAM_0);
    LOG("SE fw_rev=%08X proto=%lu hw_param0=%08X tx_fifo_depth=%lu status=%08X", fw, proto, hw0, (hw0 >> 16) & 0x3F, rd(c, GENI_STATUS));
    if (proto != 1) { LOG("SE is not loaded with SPI firmware - refusing"); return STATUS_DEVICE_CONFIGURATION_ERROR; }
    /* geni_se_io_init */
    wr(c, GENI_CGC_CTRL, rd(c, GENI_CGC_CTRL) | 0x7F);
    wr(c, SE_DMA_GENERAL_CFG, rd(c, SE_DMA_GENERAL_CFG) | 0xFu /* DMA_RX|DMA_TX_CLK_CGC_ON, DMA_AHB_SLV_CFG_ON, AHB_SEC_SLV_CLK_CGC_ON */);
    wr(c, GENI_OUTPUT_CTRL, 0x7F);
    wr(c, GENI_FORCE_DEFAULT_REG, 1);
    /* irq clear + FIFO mode */
    wr(c, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF); wr(c, SE_GENI_S_IRQ_CLEAR, 0xFFFFFFFF);
    wr(c, SE_DMA_TX_IRQ_CLR, 0xFFFFFFFF); wr(c, SE_DMA_RX_IRQ_CLR, 0xFFFFFFFF);
    wr(c, SE_GENI_RX_WATERMARK_REG, 1);
    wr(c, SE_GENI_RX_RFR_WATERMARK_REG, 14);
    wr(c, SE_GSI_EVENT_EN, 0);
    wr(c, SE_GENI_DMA_MODE_EN, rd(c, SE_GENI_DMA_MODE_EN) & ~1u);
    wr(c, SE_IRQ_EN, rd(c, SE_IRQ_EN) | (1u << 2) | (1u << 3));
    wr(c, SE_GENI_M_IRQ_EN, rd(c, SE_GENI_M_IRQ_EN) | M_CMD_DONE | M_CMD_ERR_MASK | M_RX_FIFO_WM | M_RX_FIFO_LAST | M_TX_FIFO_WM);
    /* SPI mode 0, 8-bit words, CS0, no loopback */
    wr(c, SE_SPI_LOOPBACK, 0);
    wr(c, SE_SPI_DEMUX_SEL, 0);
    wr(c, SE_SPI_DEMUX_OUTPUT_INV, 0);
    wr(c, SE_SPI_CPHA, 0);
    wr(c, SE_SPI_CPOL, 0);
    wr(c, SE_SPI_WORD_LEN, 8 - 4);
    wr(c, SE_SPI_TRANS_CFG, rd(c, SE_SPI_TRANS_CFG) & ~(1u << 1));  /* no CS toggle between words */
    wr(c, SE_SPI_PRE_POST_CMD_DLY, 0);
    GeniPacking8(c);
    /* clock: DFS level 0 (XO 19.2 MHz), divider 2 */
    wr(c, GENI_CLK_SEL, 0);
    wr(c, GENI_SER_M_CLK_CFG, (2u << 4) | 1u);   /* 19.2 MHz / 2 = 9.6 MHz (Android uses 9.6) */
    wr(c, GENI_SER_S_CLK_CFG, (2u << 4) | 1u);
    LOG("SE init done: m_clk=%08X trans_cfg=%08X word_len=%08X", rd(c, GENI_SER_M_CLK_CFG), rd(c, SE_SPI_TRANS_CFG), rd(c, SE_SPI_WORD_LEN));
    return STATUS_SUCCESS;
}

/* Streaming polled transfer of any length. rx == NULL -> TX only. CS held for the whole transfer. */
static NTSTATUS GeniXfer(_In_ PDEV_CTX c, _In_reads_bytes_(len) const UCHAR *tx, _Out_writes_bytes_opt_(len) UCHAR *rx, _In_ ULONG len)
{
    ULONG txw = 0, words = (len + 3) / 4, got = 0, st, spin = 0;
    if (len == 0) return STATUS_INVALID_PARAMETER;
    wr(c, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
    wr(c, SE_SPI_TX_TRANS_LEN, len);
    wr(c, SE_SPI_RX_TRANS_LEN, rx ? len : 0);
    wr(c, SE_GENI_M_CMD0, ((rx ? SPI_FULL_DUPLEX : SPI_TX_ONLY) << 27));
    for (;;) {
        /* top up TX FIFO */
        while (txw < words && (rd(c, SE_GENI_TX_FIFO_STATUS) & TX_FIFO_WC_MSK) < FIFO_DEPTH - 1) {
            ULONG w = 0, b;
            for (b = 0; b < 4 && txw * 4 + b < len; b++) w |= (ULONG)tx[txw * 4 + b] << (8 * b);
            wr(c, SE_GENI_TX_FIFOn, w); txw++;
        }
        st = rd(c, SE_GENI_M_IRQ_STATUS);
        if (rx) {
            ULONG wc = rd(c, SE_GENI_RX_FIFO_STATUS) & RX_FIFO_WC_MSK, k;
            for (k = 0; k < wc; k++) {
                ULONG w = rd(c, SE_GENI_RX_FIFOn), b;
                for (b = 0; b < 4 && got < len; b++, got++) rx[got] = (UCHAR)(w >> (8 * b));
            }
            if (st & (M_RX_FIFO_WM | M_RX_FIFO_LAST)) wr(c, SE_GENI_M_IRQ_CLEAR, st & (M_RX_FIFO_WM | M_RX_FIFO_LAST));
        }
        if (st & M_TX_FIFO_WM) wr(c, SE_GENI_M_IRQ_CLEAR, M_TX_FIFO_WM);
        if (st & M_CMD_ERR_MASK) { LOG("xfer error m_irq=%08X len=%lu", st, len); wr(c, SE_GENI_M_IRQ_CLEAR, st); return STATUS_IO_DEVICE_ERROR; }
        if ((st & M_CMD_DONE) && txw >= words && (!rx || got >= len)) { wr(c, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF); return STATUS_SUCCESS; }
        if (++spin > 2000000) break;
        KeStallExecutionProcessor(1);
    }
    LOG("xfer timeout len=%lu txw=%lu got=%lu m_irq=%08X rx=%08X tx=%08X", len, txw, got,
        rd(c, SE_GENI_M_IRQ_STATUS), rd(c, SE_GENI_RX_FIFO_STATUS), rd(c, SE_GENI_TX_FIFO_STATUS));
    wr(c, SE_GENI_M_CMD_CTRL_REG, 1u << 2);
    KeStallExecutionProcessor(100);
    wr(c, SE_GENI_M_IRQ_CLEAR, 0xFFFFFFFF);
    return STATUS_IO_TIMEOUT;
}

/* ---------------- Novatek SPI protocol (pipa-mainline nt36xxx.c) ---------------- */
static NTSTATUS NvtSetPage(_In_ PDEV_CTX c, _In_ ULONG addr)
{
    UCHAR tx[3];

    tx[0] = (UCHAR)(0xFFu | 0x80u);
    tx[1] = (UCHAR)((addr >> 15) & 0xFFu);
    tx[2] = (UCHAR)((addr >> 7) & 0xFFu);
    return GeniXfer(c, tx, NULL, 3);
}
/* write n bytes at the current page, offset (addr & 0x7F) */
static NTSTATUS NvtWriteRaw(_In_ PDEV_CTX c, _In_ ULONG addr, _In_reads_bytes_(n) const UCHAR *d, _In_ ULONG n, _Out_writes_bytes_(n + 1) UCHAR *scratch)
{
    scratch[0] = (UCHAR)((addr & 0x7F) | 0x80);
    RtlCopyMemory(scratch + 1, d, n);
    return GeniXfer(c, scratch, NULL, n + 1);
}
static NTSTATUS NvtWriteAddr(_In_ PDEV_CTX c, _In_ ULONG addr, _In_ UCHAR v)
{
    UCHAR s[2]; NTSTATUS st = NvtSetPage(c, addr);
    return NT_SUCCESS(st) ? NvtWriteRaw(c, addr, &v, 1, s) : st;
}
/* read n bytes at the current page: cmd, dummy, data */
static NTSTATUS NvtReadRaw(_In_ PDEV_CTX c, _In_ ULONG addr, _Out_writes_bytes_(n) UCHAR *out, _In_ ULONG n)
{
    UCHAR tx[MAX_RD + 2] = { 0 }, rx[MAX_RD + 2] = { 0 }; NTSTATUS st;
    if (n > MAX_RD) return STATUS_INVALID_PARAMETER;
    tx[0] = (UCHAR)(addr & 0x7F);
    st = GeniXfer(c, tx, rx, n + 2);
    if (NT_SUCCESS(st)) RtlCopyMemory(out, rx + 2, n);
    return st;
}
static NTSTATUS NvtRead(_In_ PDEV_CTX c, _In_ ULONG addr, _Out_writes_bytes_(n) UCHAR *out, _In_ ULONG n)
{
    NTSTATUS st = NvtSetPage(c, addr);
    return NT_SUCCESS(st) ? NvtReadRaw(c, addr, out, n) : st;
}

/* NT36532 cascade map + hw info (nt36xxx_mem_map.h) */
#define SWRST_N8_ADDR        0x03F0FE      /* pipa DT novatek,swrst-n8-addr */
#define EVENT_BUF_ADDR       0x125800
#define EV_HOST_CMD          0x50
#define EV_RESET_COMPLETE    0x60
#define EV_FWINFO            0x78
#define BOOT_RDY_ADDR        0x1FB50D
#define TX_AUTO_COPY_EN      0x1FC925
#define ILM_LENGTH_ADDR      0x1FB518
#define DLM_LENGTH_ADDR      0x1FB530
#define ILM_DES_ADDR         0x1FB528
#define DLM_DES_ADDR         0x1FB52C
#define G_ILM_CHECKSUM_ADDR  0x1FB500
#define G_DLM_CHECKSUM_ADDR  0x1FB504
#define R_ILM_CHECKSUM_ADDR  0x1FB520
#define R_DLM_CHECKSUM_ADDR  0x1FB524
#define BLD_ILM_DLM_CRC_ADDR 0x1FB533
#define RESET_STATE_INIT     0xA0
#define RESET_STATE_REK      0xA1
#define RESET_STATE_MAX      0xAF

typedef struct { ULONG bin, sram, size, crc; } BINMAP;
#define MAX_PART 32

static ULONG W32(_In_reads_bytes_(4) const UCHAR *p)
{
    return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

/* nvt_bin_header_parser (hw_crc variant) */
static ULONG ParseHeader(_In_reads_bytes_(fwsize) const UCHAR *fw, _In_ ULONG fwsize, _Out_writes_(MAX_PART) BINMAP *m, _Out_ BOOLEAN *cascade)
{
    ULONG end = W32(fw), pos, info = 0, ovly = 0, parts, list, ilmdlm = 2;
    BOOLEAN findHdr = FALSE;
    *cascade = (fw[0x20] & 0x02) ? TRUE : FALSE;
    if (*cascade) { for (pos = 0x30; pos < end / 2; pos += 0x10) info++; info++; }
    else { for (pos = 0x30; pos < end; pos += 0x10) info++; }
    if (fw[0x28] & 0x10) ovly = fw[0x28] & 0x0F;
    parts = ilmdlm + ovly + info;
    LOG("fw header: end=0x%lX cascade=%d info=%lu ovly=%lu partitions=%lu", end, *cascade, info, ovly, parts);
    if (parts > MAX_PART) return 0;
    for (list = 0; list < parts; list++) {
        if (list < ilmdlm) {
            m[list].bin = W32(&fw[list * 12]); m[list].sram = W32(&fw[4 + list * 12]);
            m[list].size = W32(&fw[8 + list * 12]); m[list].crc = W32(&fw[0x18 + list * 4]);
        } else if (list < ilmdlm + info) {
            if (!findHdr) pos = 0x30 + 0x10 * (list - ilmdlm);
            else if (*cascade) pos = end - 0x10;
            m[list].sram = W32(&fw[pos]); m[list].size = W32(&fw[pos + 4]);
            m[list].bin = W32(&fw[pos + 8]); m[list].crc = W32(&fw[pos + 12]);
            if (m[list].bin < end && m[list].size != 0) findHdr = TRUE;
        } else {
            pos = m[1].bin + 0x10 * (list - ilmdlm - info);
            m[list].sram = W32(&fw[pos]); m[list].size = W32(&fw[pos + 4]);
            m[list].bin = W32(&fw[pos + 8]); m[list].crc = W32(&fw[pos + 12]);
        }
        if (m[list].bin + m[list].size > fwsize) { LOG("partition %lu out of range", list); return 0; }
    }
    return parts;
}

static VOID SetCrcBank(_In_ PDEV_CTX c, _In_ ULONG des, _In_ ULONG sram, _In_ ULONG lenA, _In_ ULONG size, _In_ ULONG gck, _In_ ULONG crc)
{
    UCHAR s[8], d[4];
    (VOID)NvtSetPage(c, des);
    d[0] = (UCHAR)sram; d[1] = (UCHAR)(sram >> 8); d[2] = (UCHAR)(sram >> 16); (VOID)NvtWriteRaw(c, des, d, 3, s);
    d[0] = (UCHAR)size; d[1] = (UCHAR)(size >> 8); d[2] = (UCHAR)(size >> 16); (VOID)NvtWriteRaw(c, lenA, d, 3, s);
    d[0] = (UCHAR)crc; d[1] = (UCHAR)(crc >> 8); d[2] = (UCHAR)(crc >> 16); d[3] = (UCHAR)(crc >> 24); (VOID)NvtWriteRaw(c, gck, d, 4, s);
}

static NTSTATUS WriteSram(_In_ PDEV_CTX c, _In_ const UCHAR *fw, _In_ ULONG sram, _In_ ULONG size, _In_ ULONG bin, _Out_writes_bytes_(NVT_CHUNK + 1) UCHAR *scratch)
{
    NTSTATUS st = STATUS_SUCCESS;
    while (size) {
        ULONG n = size < NVT_CHUNK ? size : NVT_CHUNK;
        st = NvtSetPage(c, sram);
        if (NT_SUCCESS(st)) st = NvtWriteRaw(c, sram, fw + bin, n, scratch);
        if (!NT_SUCCESS(st)) return st;
        sram += n; bin += n; size -= n;
    }
    return st;
}

static VOID DelayMs(_In_ ULONG ms)
{
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER d;
        d.QuadPart = -10000LL * (LONGLONG)ms;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
    } else {
        ULONG i;
        for (i = 0; i < ms * 20u; i++) {
            KeStallExecutionProcessor(50);
        }
    }
}

static NTSTATUS CheckResetState(_In_ PDEV_CTX c, _In_ UCHAR want, _In_ ULONG tries)
{
    UCHAR b[6] = { 0 }; ULONG i;
    for (i = 0; i < tries; i++) {
        (VOID)NvtRead(c, EVENT_BUF_ADDR | EV_RESET_COMPLETE, b, 5);
        if (b[0] >= want && b[0] <= RESET_STATE_MAX) { LOG("reset state 0x%02X (want >= 0x%02X) after %lu", b[0], want, i); return STATUS_SUCCESS; }
        DelayMs(10);
    }
    LOG("reset state timeout: %02X %02X %02X %02X %02X (want 0x%02X)", b[0], b[1], b[2], b[3], b[4], want);
    return STATUS_IO_TIMEOUT;
}

/* nvt_download_firmware_hw_crc (cascade) */
static NTSTATUS Download(_In_ PDEV_CTX c, _In_reads_bytes_(fwsize) const UCHAR *fw, _In_ ULONG fwsize)
{
    BINMAP m[MAX_PART] = { 0 }; BOOLEAN casc; ULONG parts, i, tries; NTSTATUS st = STATUS_UNSUCCESSFUL;
    UCHAR *scratch; UCHAR b[8] = { 0 };
    LARGE_INTEGER t0, t1, f;
    parts = ParseHeader(fw, fwsize, m, &casc);
    if (!parts) return STATUS_INVALID_IMAGE_FORMAT;
    scratch = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, NVT_CHUNK + 8, 'TN36');
    if (!scratch) return STATUS_INSUFFICIENT_RESOURCES;
    for (tries = 0; tries < 3; tries++) {
        t0 = KeQueryPerformanceCounter(&f);
        (VOID)NvtWriteAddr(c, SWRST_N8_ADDR, 0x69);          /* bootloader reset */
        DelayMs(5);
        SetCrcBank(c, ILM_DES_ADDR, m[0].sram, ILM_LENGTH_ADDR, m[0].size, G_ILM_CHECKSUM_ADDR, m[0].crc);
        SetCrcBank(c, DLM_DES_ADDR, m[1].sram, DLM_LENGTH_ADDR, m[1].size, G_DLM_CHECKSUM_ADDR, m[1].crc);
        if (casc) (VOID)NvtWriteAddr(c, TX_AUTO_COPY_EN, 0x56); /* CHECK_TX_AUTO_COPY_EN */
        for (i = 0, st = STATUS_SUCCESS; i < parts && NT_SUCCESS(st); i++)
            if (m[i].size) st = WriteSram(c, fw, m[i].sram, m[i].size + 1, m[i].bin, scratch);
        if (!NT_SUCCESS(st)) { LOG("write firmware failed %08X", st); continue; }
        if (casc) {
            for (i = 0; i < 200; i++) { (VOID)NvtRead(c, TX_AUTO_COPY_EN, b, 1); if (b[0] == 0) break; DelayMs(1); }
            LOG("auto copy wait i=%lu val=%02X", i, b[0]);
        }
        /* nvt_fw_crc_enable + nvt_boot_ready */
        (VOID)NvtSetPage(c, EVENT_BUF_ADDR);
        b[0] = 0x00; (VOID)NvtWriteRaw(c, EV_RESET_COMPLETE, b, 1, scratch);
        b[0] = 0xAE; (VOID)NvtWriteRaw(c, EV_HOST_CMD, b, 1, scratch);
        (VOID)NvtWriteAddr(c, BOOT_RDY_ADDR, 1);
        DelayMs(5);
        t1 = KeQueryPerformanceCounter(NULL);
        LOG("download pass %lu took %lu ms", tries, (ULONG)((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart));
        st = CheckResetState(c, RESET_STATE_INIT, 10);
        if (NT_SUCCESS(st)) break;
        {   /* nvt_read_bld_hw_crc */
            UCHAR g[4] = { 0 }, r[4] = { 0 };
            (VOID)NvtRead(c, BLD_ILM_DLM_CRC_ADDR, b, 1);
            (VOID)NvtRead(c, G_ILM_CHECKSUM_ADDR, g, 4); (VOID)NvtRead(c, R_ILM_CHECKSUM_ADDR, r, 4);
            LOG("crc flag=%02X ilm bin=%08lX golden=%08lX result=%08lX", b[0], m[0].crc, W32(g), W32(r));
            (VOID)NvtRead(c, G_DLM_CHECKSUM_ADDR, g, 4); (VOID)NvtRead(c, R_DLM_CHECKSUM_ADDR, r, 4);
            LOG("dlm bin=%08lX golden=%08lX result=%08lX", m[1].crc, W32(g), W32(r));
        }
    }
    ExFreePool(scratch);
    return st;
}

static NTSTATUS LoadFile(_In_ PCWSTR path, _Outptr_result_bytebuffer_(*len) UCHAR **buf, _Out_ ULONG *len)
{
    UNICODE_STRING us; OBJECT_ATTRIBUTES oa; IO_STATUS_BLOCK io; HANDLE h; NTSTATUS st;
    FILE_STANDARD_INFORMATION fsi;
    *buf = NULL;
    *len = 0;
    RtlInitUnicodeString(&us, path);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                      FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    if (!NT_SUCCESS(st)) return st;
    st = ZwQueryInformationFile(h, &io, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st) && (fsi.EndOfFile.QuadPart < 0x1000 || fsi.EndOfFile.QuadPart > 0x100000)) st = STATUS_INVALID_IMAGE_FORMAT;
    if (NT_SUCCESS(st)) {
        *len = fsi.EndOfFile.LowPart;
        *buf = (UCHAR *)ExAllocatePool2(POOL_FLAG_PAGED, *len, 'WF36');
        if (!*buf) st = STATUS_INSUFFICIENT_RESOURCES;
        else {
            st = ZwReadFile(h, NULL, NULL, NULL, &io, *buf, *len, NULL, NULL);
            if (!NT_SUCCESS(st)) { ExFreePool(*buf); *buf = NULL; }
        }
    }
    ZwClose(h);
    return st;
}

/* event buffer: 1 + 6*10 fingers (+pressure at 1+98+i), pen 14 bytes after 65 */
#define POINT_DATA_LEN 65
#define PEN_DATA_LEN   14

/* ---------------- HID multi-touch (mshidkmdf shim; we are its lower filter) ----------------
 * Parallel-mode touch screen: 10 contacts per report. Coordinates are the controller's native
 * portrait space (x 0..17999, y 0..28799 = 1800x2880 * 10). Panel ~14.8 x 23.7 cm. */
#define MAX_CONTACTS 10
#define RID_TOUCH    1
#define RID_MAXCOUNT 2
#define RID_SYSWAKE  3
#define LX 17999
#define LY 28799
#define PX 1480     /* 0.01 cm */
#define PY 2370
#pragma pack(push, 1)
typedef struct { UCHAR tip; UCHAR cid; USHORT x; USHORT y; } CONTACT;
typedef struct { UCHAR rid; CONTACT c[MAX_CONTACTS]; USHORT scan; UCHAR count; } TOUCH_REPORT;
typedef struct { UCHAR rid; UCHAR wake; } SYSWAKE_REPORT;
#pragma pack(pop)

#define FINGER_COLL \
    0x05,0x0D, 0x09,0x22, 0xA1,0x02, \
      0x09,0x42, 0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x01, 0x81,0x02, \
      0x95,0x07, 0x81,0x03, \
      0x09,0x51, 0x75,0x08, 0x95,0x01, 0x25,0x0F, 0x81,0x02, \
      0x05,0x01, 0x75,0x10, 0x55,0x0E, 0x65,0x11, \
      0x09,0x30, 0x26,(LX & 0xFF),(LX >> 8), 0x46,(PX & 0xFF),(PX >> 8), 0x81,0x02, \
      0x09,0x31, 0x26,(LY & 0xFF),(LY >> 8), 0x46,(PY & 0xFF),(PY >> 8), 0x81,0x02, \
      0x55,0x00, 0x65,0x00, 0x35,0x00, 0x45,0x00, \
    0xC0
static const UCHAR g_ReportDesc[] = {
    0x05,0x0D, 0x09,0x04, 0xA1,0x01, 0x85,RID_TOUCH,
    FINGER_COLL, FINGER_COLL, FINGER_COLL, FINGER_COLL, FINGER_COLL,
    FINGER_COLL, FINGER_COLL, FINGER_COLL, FINGER_COLL, FINGER_COLL,
    0x05,0x0D, 0x55,0x0C, 0x66,0x01,0x10, 0x47,0xFF,0xFF,0x00,0x00, 0x27,0xFF,0xFF,0x00,0x00,
    0x75,0x10, 0x95,0x01, 0x09,0x56, 0x81,0x02,                     /* scan time (100 us) */
    0x55,0x00, 0x66,0x00,0x00, 0x45,0x00,
    0x09,0x54, 0x15,0x00, 0x25,0x7F, 0x75,0x08, 0x95,0x01, 0x81,0x02, /* contact count */
    0x85,RID_MAXCOUNT, 0x09,0x55, 0x25,MAX_CONTACTS, 0x75,0x08, 0x95,0x01, 0xB1,0x02, /* contact count max */
    0xC0,
    /* TLC 2: Generic Desktop -> System Control (System Wake Up for DT2W) */
    0x05,0x01, 0x09,0x80, 0xA1,0x01,
      0x85,RID_SYSWAKE,
      0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x01,
      0x09,0x83, 0x81,0x02,                                          /* System Wake Up */
      0x75,0x07, 0x95,0x01, 0x81,0x03,                               /* padding */
    0xC0
};
static const HID_DESCRIPTOR g_HidDesc = {
    sizeof(HID_DESCRIPTOR), 0x21, 0x0100, 0x00, 0x01, { 0x22, sizeof(g_ReportDesc) }
};

static NTSTATUS CopyOut(_In_ WDFREQUEST r, _In_reads_bytes_(len) const VOID *src, _In_ size_t len)
{
    WDFMEMORY m; size_t cap; NTSTATUS st = WdfRequestRetrieveOutputMemory(r, &m);
    if (!NT_SUCCESS(st)) return st;
    WdfMemoryGetBuffer(m, &cap);
    if (cap < len) return STATUS_INVALID_BUFFER_SIZE;
    st = WdfMemoryCopyFromBuffer(m, 0, (PVOID)src, len);
    if (NT_SUCCESS(st)) WdfRequestSetInformation(r, len);
    return st;
}

_Use_decl_annotations_
VOID NtIoctl(WDFQUEUE q, WDFREQUEST r, size_t outLen, size_t inLen, ULONG code)
{
    PDEV_CTX c = GetCtx(WdfIoQueueGetDevice(q)); NTSTATUS st = STATUS_NOT_SUPPORTED;
    UNREFERENCED_PARAMETER(outLen); UNREFERENCED_PARAMETER(inLen);
    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR: st = CopyOut(r, &g_HidDesc, sizeof(g_HidDesc)); break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR: st = CopyOut(r, g_ReportDesc, sizeof(g_ReportDesc)); break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES: {
        HID_DEVICE_ATTRIBUTES a = { sizeof(a), 0x0603 /* Novatek */, 0x6532, 0x0001 };
        st = CopyOut(r, &a, sizeof(a)); break; }
    case IOCTL_HID_READ_REPORT:
        st = WdfRequestForwardToIoQueue(r, c->readQ);
        if (NT_SUCCESS(st)) return;
        break;
    case IOCTL_HID_GET_FEATURE: {
        /* via mshidkmdf this arrives METHOD_OUT_DIRECT with no input buffer: the caller puts the
         * report ID in byte 0 of the output buffer (HidD_GetFeature convention). */
        WDFMEMORY om; UCHAR *ob; size_t ol;
        st = WdfRequestRetrieveOutputMemory(r, &om);
        if (NT_SUCCESS(st)) {
            ob = (UCHAR *)WdfMemoryGetBuffer(om, &ol);
            if (ol >= 2 && ob[0] == RID_MAXCOUNT) { ob[1] = MAX_CONTACTS; WdfRequestSetInformation(r, 2); st = STATUS_SUCCESS; }
            else st = STATUS_INVALID_PARAMETER;
        }
        break; }
    case IOCTL_HID_GET_STRING: {
        static const WCHAR name[] = L"pipa Touch Screen (NT36532)";
        st = CopyOut(r, name, sizeof(name));
        break; }
    case IOCTL_HID_SET_FEATURE:
    case IOCTL_HID_ACTIVATE_DEVICE:
    case IOCTL_HID_DEACTIVATE_DEVICE:
        st = STATUS_SUCCESS; break;
    case IOCTL_HID_SEND_IDLE_NOTIFICATION_REQUEST:
        /* no selective suspend: completing this immediately lets hidclass drop us to Dx,
         * which stopped polling. The controller has no wake source wired up yet. */
        st = STATUS_NOT_SUPPORTED; break;
    default:
        st = STATUS_NOT_SUPPORTED; break;
    }
    WdfRequestComplete(r, st);
}

static VOID SendRawReport(_Inout_ PDEV_CTX c, _In_reads_bytes_(len) const VOID *buf, _In_ size_t len)
{
    WDFREQUEST r;
    NTSTATUS st;

    if (!c->readQ) return;
    if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(c->readQ, &r))) { c->hbDropped++; return; }   /* nobody reading: drop */
    c->hbReports++;
    st = CopyOut(r, buf, len);
    if (!NT_SUCCESS(st)) LOG("report delivery failed %08X", st);
    WdfRequestComplete(r, st);
}

static VOID SendReport(_Inout_ PDEV_CTX c, _In_ const TOUCH_REPORT *rep)
{
    SendRawReport(c, rep, sizeof(*rep));
}

static VOID SendSysWakePulse(_Inout_ PDEV_CTX c)
{
    SYSWAKE_REPORT wr;

    wr.rid = RID_SYSWAKE;
    wr.wake = 1u;
    SendRawReport(c, &wr, sizeof(wr));
    wr.wake = 0u;
    SendRawReport(c, &wr, sizeof(wr));
}

/* Caller holds c->ioLock at PASSIVE_LEVEL. */
static USHORT NtAdvanceScanTimeLocked(_Inout_ PDEV_CTX c)
{
    ULONGLONG now = KeQueryInterruptTime();
    ULONGLONG delta;

    if (c->lastScanTime == 0ULL || now <= c->lastScanTime) {
        delta = 200ULL;
    } else {
        /* KeQueryInterruptTime ticks are 100 ns; HID scan time unit is 100 us (= 1000 ticks). */
        delta = (now - c->lastScanTime) / 1000ULL;
        if (delta < 10ULL) {
            delta = 10ULL;
        } else if (delta > 65535ULL) {
            delta = 65535ULL;
        }
    }
    c->lastScanTime = now;
    c->scan = (USHORT)(c->scan + (USHORT)delta);
    return c->scan;
}

/* Caller holds c->ioLock at PASSIVE_LEVEL. Emits a tip=0 lift report for any contacts still down. */
static VOID NtEmitLiftReportLocked(_Inout_ PDEV_CTX c)
{
    TOUCH_REPORT rep;
    ULONG k;
    ULONG m = 0;

    RtlZeroMemory(&rep, sizeof(rep));
    rep.rid = RID_TOUCH;
    for (k = 0; k < MAX_CONTACTS && m < MAX_CONTACTS; k++) {
        if (c->down[k]) {
            rep.c[m].tip = 0;
            rep.c[m].cid = (UCHAR)k;
            rep.c[m].x = c->lx[k];
            rep.c[m].y = c->ly[k];
            m++;
            c->down[k] = 0;
            c->hbLift++;
        }
    }
    if (m != 0u) {
        rep.count = (UCHAR)m;
        rep.scan = NtAdvanceScanTimeLocked(c);
        SendReport(c, &rep);
    }
    c->lastFingers = 0;
}

/* Caller holds c->ioLock at PASSIVE_LEVEL. */
static BOOLEAN NtCheckFwAliveLocked(_Inout_ PDEV_CTX c)
{
    UCHAR ev[8];
    UCHAR fw[4];
    ULONG k;
    ULONG e77 = 1u;
    NTSTATUS st;

    if (!c->fwOk || !c->inited || !c->se) {
        return FALSE;
    }
    if (((rd(c, GENI_FW_REVISION_RO) >> 8) & 0xFFu) != 1u ||
        (rd(c, GENI_SER_M_CLK_CFG) & 1u) == 0u) {
        return FALSE;
    }

    RtlZeroMemory(ev, sizeof(ev));
    st = NvtRead(c, EVENT_BUF_ADDR, ev, sizeof(ev));
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }
    for (k = 0u; k < sizeof(ev); k++) {
        if (ev[k] != 0x77u) {
            e77 = 0u;
            break;
        }
    }
    if (e77 != 0u) {
        return FALSE;
    }

    RtlZeroMemory(fw, sizeof(fw));
    st = NvtRead(c, EVENT_BUF_ADDR | EV_FWINFO, fw, sizeof(fw));
    if (!NT_SUCCESS(st)) {
        return FALSE;
    }
    /* Novatek firmware populates ver at fw[0] and ~ver at fw[1]. */
    if (fw[0] == 0x00u || fw[0] == 0x77u || fw[0] == 0xFFu ||
        (UCHAR)(fw[0] + fw[1]) != 0xFFu) {
        return FALSE;
    }
    return TRUE;
}

/* Caller holds c->ioLock at PASSIVE_LEVEL. */
static VOID NtServiceTouchLocked(_Inout_ PDEV_CTX c, _Out_ ULONG *fingersOut, _In_ BOOLEAN fromIrq)
{
    UCHAR d[POINT_DATA_LEN + PEN_DATA_LEN + 1] = { 0 };
    TOUCH_REPORT rep;
    ULONG i, n = 0;
    NTSTATUS rs;

    *fingersOut = 0;
    if (!fromIrq) {
        c->hbPolls++;
    }
    rs = NvtRead(c, EVENT_BUF_ADDR, d, POINT_DATA_LEN + PEN_DATA_LEN);
    if (!NT_SUCCESS(rs)) {
        c->hbFail++;
        if (++c->rdFailLogCount <= 5u) {
            LOG("%s: read failed %08X", fromIrq ? "irq" : "poll", rs);
        }
        return;
    }
    c->hbReads++;

    {   /* Drop-out recovery: the NT36532 is flash-less. If it resets (ESD, rail glitch) it loses its firmware and
           the event buffer reads the 0x77 ESD/reset pattern. After ~1-2 s of that, re-download the
           firmware (at most once every 10 s). */
        ULONG k, e77 = 1; LARGE_INTEGER now;   /* all-0xFF is NOT a failure: it is the normal idle
                                                  buffer once a finger has been seen (touches keep coming) */
        ULONG deadThresh = (c->irqConnected && c->irqActiveSeen && !c->forcePollOnly) ? 2u : 50u;
        for (k = 0; k < 8; k++) { if (d[k] != 0x77) e77 = 0; }
        if (e77) c->deadPolls++; else c->deadPolls = 0;
        KeQuerySystemTimePrecise(&now);
        if (c->deadPolls >= deadThresh && now.QuadPart - c->lastRecover > 100000000LL) {
            c->lastRecover = now.QuadPart; c->recoveries++;
            LOG("recover #%lu: controller not answering (0x77 for %lu checks) - re-downloading firmware",
                c->recoveries, c->deadPolls);
            (VOID)InterlockedExchange(&c->irqEnabled, 0);
            NtEmitLiftReportLocked(c);
            BringUp(c);
            c->irqActiveSeen = FALSE;
            if (c->fwOk && !c->displayOff && c->started && c->irqConnected && !c->forcePollOnly) {
                (VOID)InterlockedExchange(&c->irqEnabled, 1);
            }
            LOG("recover #%lu: %s", c->recoveries, c->fwOk ? "firmware reloaded, touch resumes" : "FAILED (will retry)");
            c->deadPolls = 0;
            return;
        }
    }

    {   /* heartbeat every ~10 s: shows whether polling/IRQ, the SPI reads, the controller and the HID reader are alive */
        LARGE_INTEGER now; KeQuerySystemTimePrecise(&now);
        if (now.QuadPart - c->lastHbTime.QuadPart > 100000000LL) {
            ULONG k, same77 = 1, sameFF = 1, zero = 1;
            ULONG irqCnt = (ULONG)InterlockedExchange(&c->hbIrq, 0);
            const char *modeStr = (c->irqConnected && !c->forcePollOnly)
                ? (c->irqActiveSeen ? "IRQ" : "IRQ-WAIT")
                : "POLL";
            for (k = 1; k < 8; k++) { if (d[k] != 0x77) same77 = 0; if (d[k] != 0xFF) sameFF = 0; if (d[k]) zero = 0; }
            LOG("hb[%s]: polls=%lu reads=%lu fail=%lu irqs=%lu touches=%lu reports=%lu lifts=%lu palms=%lu dt2w=%lu dropped(no HID read)=%lu raw=%02X %02X %02X %02X %02X %02X %02X %02X%s%s%s",
                modeStr, c->hbPolls, c->hbReads, c->hbFail, irqCnt, c->hbTouch, c->hbReports, c->hbLift, c->hbPalm, c->hbDt2w, c->hbDropped,
                d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7],
                same77 ? " [ESD/reset pattern 0x77]" : "", sameFF ? " [all FF: idle]" : "", zero ? " [zeros]" : "");
            c->lastHbTime = now;
            c->hbPolls = c->hbReads = c->hbFail = c->hbTouch = c->hbReports = c->hbDropped = c->hbLift = c->hbPalm = c->hbDt2w = 0;
        }
    }

    RtlZeroMemory(&rep, sizeof(rep));
    rep.rid = RID_TOUCH;
    {   /* 2026-11-28 touch drop-out fix: previously a contact that disappeared while another finger stayed down
           (or was dropped as junk) never got a tip=0 report, so Windows kept it "down" forever. Once enough
           ghost contacts piled up, Windows stopped taking touch input until reboot. Now: dedupe IDs, reject
           oversized palm contacts (d[p+5] >= palmAreaThreshold), and every contact that was down last time
           and is gone/rejected now is reported once with tip=0 at its last position. */
        UCHAR cur[10] = { 0 }; ULONG k;
        for (i = 0; i < 10; i++) {
            ULONG p = 6 * i, id = d[p] >> 3, stt = d[p] & 7, cid;
            if (id == 0 || id > 10) continue;
            cid = id - 1;
            if ((stt == 1 || stt == 2) && !cur[cid] && n < MAX_CONTACTS) {
                ULONG x = (d[p + 1] << 8) | d[p + 2], y = (d[p + 3] << 8) | d[p + 4];
                ULONG area = d[p + 5];
                if (x > LX + 200 || y > LY + 200) continue;   /* junk (a down contact then gets lifted below) */
                if (c->palmAreaThreshold != 0u && area >= c->palmAreaThreshold) {
                    c->hbPalm++;
                    continue;   /* palm rejected; any previously down cid gets lifted below */
                }
                if (x > LX) x = LX;                            /* edge contacts can read 18000/28800: clamp */
                if (y > LY) y = LY;
                rep.c[n].tip = 1; rep.c[n].cid = (UCHAR)cid; rep.c[n].x = (USHORT)x; rep.c[n].y = (USHORT)y;
                cur[cid] = 1; c->lx[cid] = (USHORT)x; c->ly[cid] = (USHORT)y;
                n++;
            }
        }
        k = n;
        for (i = 0; i < 10 && k < MAX_CONTACTS; i++) {
            if (c->down[i] && !cur[i]) {
                rep.c[k].tip = 0; rep.c[k].cid = (UCHAR)i; rep.c[k].x = c->lx[i]; rep.c[k].y = c->ly[i];
                k++; c->hbLift++;
            }
        }
        for (i = 0; i < 10; i++) c->down[i] = cur[i];
        if (k) {
            rep.scan = NtAdvanceScanTimeLocked(c);
            rep.count = (UCHAR)k;
            SendReport(c, &rep);
        }
    }
    if (n) c->hbTouch++;
    for (i = 0; i < n; i++) c->lastCid[i] = rep.c[i].cid;
    c->lastFingers = n;
    *fingersOut = n;
}

/* Caller holds c->ioLock at PASSIVE_LEVEL. Sends NT36532 wakeup gesture command 0x13. */
static BOOLEAN NtEnterDt2wLocked(_Inout_ PDEV_CTX c)
{
    UCHAR scratch[4];
    UCHAR cmd = NVT_HOST_CMD_DT2W;
    NTSTATUS st;

    if (!c->enableDt2w || !c->started || !c->fwOk || c->se == NULL) {
        return FALSE;
    }
    if (((rd(c, GENI_FW_REVISION_RO) >> 8) & 0xFFu) != 1u ||
        (rd(c, GENI_SER_M_CLK_CFG) & 1u) == 0u) {
        return FALSE;
    }

    st = NvtSetPage(c, EVENT_BUF_ADDR);
    if (NT_SUCCESS(st)) {
        st = NvtWriteRaw(c, EV_HOST_CMD, &cmd, 1u, scratch);
    }
    if (!NT_SUCCESS(st)) {
        LOG("dt2w: enter gesture mode (0x13) failed st=0x%08X; falling back to normal suspend", st);
        return FALSE;
    }

    c->dt2wArmed = TRUE;
    c->needBringUpAfterDt2w = TRUE;
    LOG("dt2w: armed low-power wakeup gesture mode (irq=%lu)",
        (ULONG)(c->irqConnected && !c->forcePollOnly));
    return TRUE;
}

/* Caller holds c->ioLock at PASSIVE_LEVEL while c->displayOff && c->dt2wArmed. */
static VOID NtServiceDt2wLocked(_Inout_ PDEV_CTX c)
{
    UCHAR d[8] = { 0 };
    ULONG k;
    ULONG e77 = 1u;
    UCHAR gestId;
    NTSTATUS rs;

    if (!c->started || !c->displayOff || !c->dt2wArmed || !c->fwOk || c->se == NULL) {
        return;
    }
    if (((rd(c, GENI_FW_REVISION_RO) >> 8) & 0xFFu) != 1u ||
        (rd(c, GENI_SER_M_CLK_CFG) & 1u) == 0u) {
        LOG("dt2w: SE4 clock/power lost during display off - disarming DT2W");
        c->dt2wArmed = FALSE;
        (VOID)InterlockedExchange(&c->irqEnabled, 0);
        return;
    }

    rs = NvtRead(c, EVENT_BUF_ADDR, d, sizeof(d));
    if (!NT_SUCCESS(rs)) {
        LOG("dt2w: read failed st=0x%08X - disarming DT2W", rs);
        c->dt2wArmed = FALSE;
        (VOID)InterlockedExchange(&c->irqEnabled, 0);
        return;
    }

    for (k = 0u; k < sizeof(d); k++) {
        if (d[k] != 0x77u) {
            e77 = 0u;
            break;
        }
    }
    if (e77 != 0u) {
        /* Panel rail was cut and flash-less NT36532 reset; fall back cleanly to normal suspend. */
        LOG("dt2w: controller reset (0x77) during display off - disarming DT2W");
        c->dt2wArmed = FALSE;
        (VOID)InterlockedExchange(&c->irqEnabled, 0);
        return;
    }

    if (d[0] == 0x00u || d[0] == 0xFFu) {
        return;
    }

    gestId = (UCHAR)(d[0] >> 3);
    if (gestId == NVT_GESTURE_DT2W_ID || d[0] == NVT_GESTURE_DT2W_ID) {
        LARGE_INTEGER now;
        KeQuerySystemTimePrecise(&now);
        if (now.QuadPart - c->lastDt2wWake > 10000000LL) {
            c->lastDt2wWake = now.QuadPart;
            c->hbDt2w++;
            LOG("dt2w: double-tap detected (raw=%02X %02X, gestId=0x%02X) - sending HID System Wake",
                d[0], d[1], gestId);
            SendSysWakePulse(c);
        }
    }
}

_Use_decl_annotations_
VOID NtPoll(WDFTIMER t)
{
    PDEV_CTX c = GetCtx(WdfTimerGetParentObject(t));
    ULONG n = 0;
    BOOLEAN rearm = FALSE;
    BOOLEAN irqMode = FALSE;
    BOOLEAN irqConfirmed = FALSE;
    BOOLEAN fwReady = FALSE;
    BOOLEAN dt2wPoll = FALSE;
    ULONGLONG nowInt;

    WdfWaitLockAcquire(c->ioLock, NULL);
    if (c->started && c->displayOff && c->dt2wArmed && c->se != NULL) {
        NtServiceDt2wLocked(c);
        if (c->started && c->displayOff && c->dt2wArmed && c->se != NULL &&
            (!c->irqConnected || c->forcePollOnly)) {
            rearm = TRUE;
            dt2wPoll = TRUE;
        }
    } else if (c->started && !c->displayOff && c->polling && c->se != NULL) {
        irqMode = (c->irqConnected && !c->forcePollOnly) ? TRUE : FALSE;
        irqConfirmed = (irqMode && c->irqActiveSeen) ? TRUE : FALSE;

        if (!c->fwOk) {
            LARGE_INTEGER nowSys;
            KeQuerySystemTimePrecise(&nowSys);
            if (nowSys.QuadPart - c->lastRecover > 100000000LL) {
                c->lastRecover = nowSys.QuadPart;
                c->recoveries++;
                LOG("recover retry #%lu: re-downloading firmware", c->recoveries);
                BringUp(c);
                c->irqActiveSeen = FALSE;
                if (c->fwOk && irqMode) {
                    (VOID)InterlockedExchange(&c->irqEnabled, 1);
                }
            }
        } else if (irqConfirmed) {
            /* True IRQ-driven mode: only poll SPI as a 1 Hz idle ESD/heartbeat watchdog, or
             * as a 50 ms lift safety net when contacts are down and no IRQ arrived for >40 ms. */
            nowInt = KeQueryInterruptTime();
            if (c->lastFingers == 0u || nowInt <= c->lastIrqTime || (nowInt - c->lastIrqTime) > 400000ULL) {
                NtServiceTouchLocked(c, &n, FALSE);
            } else {
                n = c->lastFingers;
            }
        } else {
            NtServiceTouchLocked(c, &n, FALSE);
        }

        if (c->started && c->polling && !c->displayOff && c->se != NULL) {
            rearm = TRUE;
            fwReady = c->fwOk;
            irqMode = (c->irqConnected && !c->forcePollOnly) ? TRUE : FALSE;
            irqConfirmed = (irqMode && c->irqActiveSeen) ? TRUE : FALSE;
        }
    }
    WdfWaitLockRelease(c->ioLock);

    if (rearm) {
        ULONG delayMs;
        if (dt2wPoll) {
            delayMs = 100u;
        } else if (!fwReady) {
            delayMs = 1000u;
        } else if (irqConfirmed) {
            delayMs = (n != 0u) ? 50u : 1000u;
        } else if (irqMode) {
            /* GpioInt connected, awaiting first hardware IRQ: gentle fallback until IRQ fires. */
            delayMs = (n != 0u) ? 15u : 100u;
        } else {
            delayMs = (n != 0u) ? 10u : 20u;
        }
        WdfTimerStart(t, WDF_REL_TIMEOUT_IN_MS(delayMs));
    } else {
        LOG("poll: stopped (started=%lu polling=%lu displayOff=%lu dt2w=%lu fwOk=%lu se=%p)",
            (ULONG)c->started, (ULONG)c->polling, (ULONG)c->displayOff, (ULONG)c->dt2wArmed, (ULONG)c->fwOk, c->se);
    }
}

_Use_decl_annotations_
VOID NtBringUpWorkItem(WDFWORKITEM workItem)
{
    WDFDEVICE dev = (WDFDEVICE)WdfWorkItemGetParentObject(workItem);
    PDEV_CTX c = GetCtx(dev);

    WdfWaitLockAcquire(c->ioLock, NULL);
    if (!c->displayOff && c->started && c->se != NULL) {
        BOOLEAN forceBringUp = c->needBringUpAfterDt2w;
        c->dt2wArmed = FALSE;
        c->needBringUpAfterDt2w = FALSE;
        if (forceBringUp || !NtCheckFwAliveLocked(c)) {
            LOG("display wake: %s - running BringUp",
                forceBringUp ? "exiting DT2W gesture mode" : "FW check failed or 0x77 reset detected");
            (VOID)InterlockedExchange(&c->irqEnabled, 0);
            NtEmitLiftReportLocked(c);
            BringUp(c);
            c->irqActiveSeen = FALSE;
        }
        if (!c->displayOff && c->started && c->fwOk && c->se != NULL) {
            if (c->irqConnected && !c->forcePollOnly) {
                (VOID)InterlockedExchange(&c->irqEnabled, 1);
            }
            if (!c->polling) {
                c->polling = TRUE;
                c->lastScanTime = KeQueryInterruptTime();
                if (c->poll != NULL) {
                    WdfTimerStart(c->poll, WDF_REL_TIMEOUT_IN_MS(20));
                }
                LOG("display wake: touch resumed (irq=%lu)",
                    (ULONG)(c->irqConnected && !c->forcePollOnly));
            }
        }
    }
    WdfWaitLockRelease(c->ioLock);
}

/* Keep ISR DIRQL-safe: if PassiveHandling falls back to FALSE, this runs at DIRQL. */
_Use_decl_annotations_
BOOLEAN NtIrqIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEV_CTX c = GetCtx(WdfInterruptGetDevice(Interrupt));

    UNREFERENCED_PARAMETER(MessageID);

    if (InterlockedCompareExchange(&c->irqEnabled, 0, 0) == 0) {
        return FALSE;
    }

    (VOID)InterlockedIncrement(&c->hbIrq);
    (VOID)WdfInterruptQueueWorkItemForIsr(Interrupt);
    return TRUE;
}

_Use_decl_annotations_
VOID NtIrqWorkItem(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    PDEV_CTX c = GetCtx(WdfInterruptGetDevice(Interrupt));
    ULONG n = 0;

    UNREFERENCED_PARAMETER(AssociatedObject);

    WdfWaitLockAcquire(c->ioLock, NULL);
    if (c->started && c->fwOk && c->se != NULL &&
        InterlockedCompareExchange(&c->irqEnabled, 0, 0) != 0) {
        if (c->displayOff) {
            if (c->dt2wArmed) {
                NtServiceDt2wLocked(c);
            }
        } else {
            c->lastIrqTime = KeQueryInterruptTime();
            if (!c->irqActiveSeen) {
                c->irqActiveSeen = TRUE;
                LOG("touch GPIO IRQ active - switching to interrupt-driven mode (1 Hz watchdog)");
            }
            NtServiceTouchLocked(c, &n, TRUE);
        }
    }
    WdfWaitLockRelease(c->ioLock);
}

_Use_decl_annotations_
NTSTATUS NtPowerSettingCallback(
    LPCGUID SettingGuid,
    PVOID Value,
    ULONG ValueLength,
    PVOID Context
)
{
    WDFDEVICE dev = (WDFDEVICE)Context;
    PDEV_CTX c;
    ULONG newState;

    if (!dev || !SettingGuid || !Value || ValueLength < sizeof(ULONG)) {
        return STATUS_INVALID_PARAMETER;
    }

    if (RtlCompareMemory(SettingGuid, &NT_GUID_CONSOLE_DISPLAY_STATE, sizeof(GUID)) != sizeof(GUID)) {
        return STATUS_SUCCESS;
    }

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    c = GetCtx(dev);
    newState = *(const ULONG *)Value;

    if (newState == (ULONG)PowerMonitorOff) {
        BOOLEAN armedDt2w = FALSE;
        BOOLEAN dt2wNeedsPoll = FALSE;

        (VOID)InterlockedExchange(&c->irqEnabled, 0);

        WdfWaitLockAcquire(c->ioLock, NULL);
        c->displayOff = TRUE;
        c->polling = FALSE;
        NtEmitLiftReportLocked(c);
        armedDt2w = NtEnterDt2wLocked(c);
        if (armedDt2w) {
            if (c->irqConnected && !c->forcePollOnly) {
                (VOID)InterlockedExchange(&c->irqEnabled, 1);
            } else {
                dt2wNeedsPoll = TRUE;
            }
        }
        WdfWaitLockRelease(c->ioLock);

        /* Stop active poll timer & flush wake workitem outside ioLock so neither deadlocks. */
        if (c->poll != NULL) {
            WdfTimerStop(c->poll, TRUE);
        }
        if (c->bringUpWork != NULL) {
            WdfWorkItemFlush(c->bringUpWork);
        }
        if (dt2wNeedsPoll && c->poll != NULL) {
            WdfWaitLockAcquire(c->ioLock, NULL);
            if (c->started && c->displayOff && c->dt2wArmed) {
                WdfTimerStart(c->poll, WDF_REL_TIMEOUT_IN_MS(100));
            }
            WdfWaitLockRelease(c->ioLock);
        }
        LOG("display off: %s", armedDt2w ? "DT2W armed" : "touch quiesced");
    } else if (newState == (ULONG)PowerMonitorOn || newState == (ULONG)PowerMonitorDim) {
        BOOLEAN needWork = FALSE;

        WdfWaitLockAcquire(c->ioLock, NULL);
        c->displayOff = FALSE;
        c->dt2wArmed = FALSE;
        if (c->started && c->se != NULL && !c->polling) {
            needWork = TRUE;
        }
        WdfWaitLockRelease(c->ioLock);

        if (needWork && c->bringUpWork != NULL) {
            WdfWorkItemEnqueue(c->bringUpWork);
        }
        LOG("display state -> %lu (wakeWork=%lu)", newState, (ULONG)needWork);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg, NtDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS NtDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp; WDF_OBJECT_ATTRIBUTES a; WDFDEVICE dev; NTSTATUS st;
    WDF_TIMER_CONFIG tc; WDF_OBJECT_ATTRIBUTES ta;
    WDF_WORKITEM_CONFIG wc; WDF_OBJECT_ATTRIBUTES wa;
    PDEV_CTX c;
    UNREFERENCED_PARAMETER(drv);
    WdfFdoInitSetFilter(init);         /* lower filter below mshidkmdf */
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = NtPrepare;
    pnp.EvtDeviceReleaseHardware = NtRelease;
    pnp.EvtDeviceD0Entry = NtD0Entry;
    pnp.EvtDeviceD0Exit = NtD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&a, DEV_CTX);
    a.EvtCleanupCallback = NtDeviceCleanup;
    st = WdfDeviceCreate(&init, &a, &dev);
    if (!NT_SUCCESS(st)) return st;
    c = GetCtx(dev);

    WDF_OBJECT_ATTRIBUTES_INIT(&a);
    a.ParentObject = dev;
    st = WdfWaitLockCreate(&a, &c->ioLock);
    if (!NT_SUCCESS(st)) { LOG("ioLock create failed %08X", st); return st; }

    WDF_WORKITEM_CONFIG_INIT(&wc, NtBringUpWorkItem);
    wc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&wa);
    wa.ParentObject = dev;
    st = WdfWorkItemCreate(&wc, &wa, &c->bringUpWork);
    if (!NT_SUCCESS(st)) { LOG("bringUpWork create failed %08X", st); return st; }

    WDF_TIMER_CONFIG_INIT(&tc, NtPoll);   /* passive timers cannot be periodic: one-shot, re-armed in NtPoll */
    tc.AutomaticSerialization = FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&ta);
    ta.ParentObject = dev;
    ta.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfTimerCreate(&tc, &ta, &c->poll);
    if (!NT_SUCCESS(st)) LOG("poll timer create failed %08X", st);

    {
        WDF_INTERRUPT_CONFIG ic;
        WDF_INTERRUPT_CONFIG_INIT(&ic, NtIrqIsr, NULL);
        ic.AutomaticSerialization = FALSE;
        ic.PassiveHandling = TRUE;
        ic.EvtInterruptWorkItem = NtIrqWorkItem;
        st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->irq);
        if (!NT_SUCCESS(st)) {
            ic.PassiveHandling = FALSE;
            st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->irq);
        }
        if (!NT_SUCCESS(st)) {
            LOG("NtDeviceAdd WdfInterruptCreate failed %08X; timer polling fallback", st);
        }
    }
    {
        WDF_IO_QUEUE_CONFIG qc; WDFQUEUE q;
        WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchParallel);
        qc.EvtIoInternalDeviceControl = NtIoctl;
        st = WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, &q);
        if (!NT_SUCCESS(st)) { LOG("default queue st=%08X", st); return st; }
        WDF_IO_QUEUE_CONFIG_INIT(&qc, WdfIoQueueDispatchManual);
        qc.PowerManaged = WdfFalse;
        st = WdfIoQueueCreate(dev, &qc, WDF_NO_OBJECT_ATTRIBUTES, &c->readQ);
        if (!NT_SUCCESS(st)) { LOG("read queue st=%08X", st); return st; }
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
VOID NtDeviceCleanup(WDFOBJECT obj)
{
    WDFDEVICE dev = (WDFDEVICE)obj;
    PDEV_CTX c = GetCtx(dev);
    PVOID cbHandle;

    cbHandle = InterlockedExchangePointer(&c->powerCbHandle, NULL);
    if (cbHandle != NULL && KeGetCurrentIrql() == PASSIVE_LEVEL) {
        PoUnregisterPowerSettingCallback(cbHandle);
    }
}

_Use_decl_annotations_
NTSTATUS NtPrepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    ULONG i;
    ULONG count;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqRaw = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqXl = NULL;
    BOOLEAN firstIrqSkipped = FALSE;
    NTSTATUS st;
    PVOID cbHandle = NULL;

    count = WdfCmResourceListGetCount(xl);
    for (i = 0; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xl, i);
        if (r->Type == CmResourceTypeMemory && !c->se) {
            if (r->u.Memory.Start.QuadPart != 0x990000) {   /* only pipa's SE4 - never a Kona MTP DSDT SPI4 */
                LOG("SE mem %I64X is not pipa SE4 (0x990000) - not touching it (old/unpatched DSDT?)", r->u.Memory.Start.QuadPart);
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            }
            c->seLen = r->u.Memory.Length;
            c->se = (PUCHAR)MmMapIoSpaceEx(r->u.Memory.Start, c->seLen, PAGE_READWRITE | PAGE_NOCACHE);
            LOG("SE mem %I64X len %lX mapped=%p", r->u.Memory.Start.QuadPart, c->seLen, c->se);
        } else if (r->Type == CmResourceTypeInterrupt && irqXl == NULL) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR rRaw = WdfCmResourceListGetDescriptor(raw, i);
            /* QUP0 SE4 controller GSIV 0x27D is SPI4's GENI SPI IRQ in DSDT, not NT36532 GPIO39.
             * Polled GeniXfer raises SE4 IRQ bits; only bind a touch/GPIO interrupt resource. */
            if (rRaw != NULL && rRaw->u.Interrupt.Vector == QUP_SE4_GSIV &&
                (r->Flags & CM_RESOURCE_INTERRUPT_LATCHED) == 0) {
                firstIrqSkipped = TRUE;
                LOG("skipping GENI SE4 IRQ raw=0x%lX xl=0x%lX; polled SPI mode stays active",
                    rRaw->u.Interrupt.Vector, r->u.Interrupt.Vector);
            } else {
                irqXl = r;
                irqRaw = rRaw;
            }
        }
    }

    if (c->se == NULL) {
        LOG("missing or unmapped 0x990000 MMIO resource; failing NtPrepare");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Optional registry overrides under Services\nt36532spi\Parameters:
     *   PollFallbackOnly  (DWORD, default 0): 1 forces timer polling even if GPIO39 GpioInt is present
     *   EnableDt2w        (DWORD, default 0): 1 arms NT36532 wakeup gesture (0x13) on PowerMonitorOff
     *   PalmAreaThreshold (DWORD, default 80): reject contacts with d[p+5] >= threshold (0 = disabled) */
    c->forcePollOnly = FALSE;
    c->enableDt2w = FALSE;
    c->palmAreaThreshold = DEFAULT_PALM_THRESH;
    {
        WDFKEY paramsKey = NULL;
        NTSTATUS regSt = WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(dev), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &paramsKey);
        if (NT_SUCCESS(regSt)) {
            ULONG val = 0;
            {
                DECLARE_CONST_UNICODE_STRING(valName, L"PollFallbackOnly");
                if (NT_SUCCESS(WdfRegistryQueryULong(paramsKey, &valName, &val)) && val != 0u) {
                    c->forcePollOnly = TRUE;
                    LOG("PollFallbackOnly=1 in registry; forcing timer polling mode");
                }
            }
            {
                DECLARE_CONST_UNICODE_STRING(valName, L"EnableDt2w");
                if (NT_SUCCESS(WdfRegistryQueryULong(paramsKey, &valName, &val))) {
                    c->enableDt2w = (val != 0u) ? TRUE : FALSE;
                }
            }
            {
                DECLARE_CONST_UNICODE_STRING(valName, L"PalmAreaThreshold");
                if (NT_SUCCESS(WdfRegistryQueryULong(paramsKey, &valName, &val))) {
                    c->palmAreaThreshold = (val > 255u) ? 255u : val;
                }
            }
            WdfRegistryClose(paramsKey);
        }
        LOG("config: pollOnly=%lu enableDt2w=%lu palmAreaThreshold=%lu",
            (ULONG)c->forcePollOnly, (ULONG)c->enableDt2w, c->palmAreaThreshold);
    }

    if (irqXl != NULL && irqRaw != NULL && !c->forcePollOnly) {
        if (firstIrqSkipped && c->irq != NULL) {
            /* Legacy DSDT placed SE4 GSIV 0x27D before GPIO 39; rebind explicitly to GPIO 39 */
            WdfObjectDelete(c->irq);
            c->irq = NULL;
        }
        if (c->irq == NULL) {
            WDF_INTERRUPT_CONFIG ic;
            WDF_INTERRUPT_CONFIG_INIT(&ic, NtIrqIsr, NULL);
            ic.InterruptRaw = irqRaw;
            ic.InterruptTranslated = irqXl;
            ic.AutomaticSerialization = FALSE;
            ic.PassiveHandling = TRUE;
            ic.EvtInterruptWorkItem = NtIrqWorkItem;
            st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->irq);
            if (!NT_SUCCESS(st)) {
                ic.PassiveHandling = FALSE;
                st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->irq);
            }
            if (NT_SUCCESS(st)) {
                c->irqConnected = TRUE;
                LOG("connected touch IRQ vec=0x%lX flags=0x%X",
                    irqXl->u.Interrupt.Vector, (ULONG)irqXl->Flags);
            } else {
                LOG("WdfInterruptCreate failed st=0x%08X; using timer polling", st);
            }
        } else {
            c->irqConnected = TRUE;
            LOG("bound DeviceAdd touch IRQ vec=0x%lX flags=0x%X",
                irqXl->u.Interrupt.Vector, (ULONG)irqXl->Flags);
        }
    } else {
        if (c->irq != NULL) {
            WdfObjectDelete(c->irq);
            c->irq = NULL;
        }
        c->irqConnected = FALSE;
        if (irqXl == NULL) {
            LOG("no GPIO39 GpioInt in _CRS; using timer polling fallback");
        }
    }

    if (c->powerCbHandle == NULL) {
        st = PoRegisterPowerSettingCallback(
            WdfDeviceWdmGetDeviceObject(dev),
            &NT_GUID_CONSOLE_DISPLAY_STATE,
            NtPowerSettingCallback,
            dev,
            &cbHandle);
        if (NT_SUCCESS(st)) {
            PVOID prev = InterlockedCompareExchangePointer(&c->powerCbHandle, cbHandle, NULL);
            if (prev != NULL && cbHandle != NULL) {
                PoUnregisterPowerSettingCallback(cbHandle);
            }
        } else {
            LOG("PoRegisterPowerSettingCallback failed st=0x%08X", st);
        }
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS NtRelease(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    PVOID cbHandle;
    PUCHAR se;

    UNREFERENCED_PARAMETER(xl);

    cbHandle = InterlockedExchangePointer(&c->powerCbHandle, NULL);
    if (cbHandle != NULL) {
        PoUnregisterPowerSettingCallback(cbHandle);
    }

    (VOID)InterlockedExchange(&c->irqEnabled, 0);
    c->polling = FALSE;
    if (c->poll != NULL) {
        WdfTimerStop(c->poll, TRUE);
    }
    if (c->bringUpWork != NULL) {
        WdfWorkItemFlush(c->bringUpWork);
    }

    WdfWaitLockAcquire(c->ioLock, NULL);
    c->started = FALSE;
    c->fwOk = FALSE;
    c->irqConnected = FALSE;
    c->irqActiveSeen = FALSE;
    c->dt2wArmed = FALSE;
    c->needBringUpAfterDt2w = FALSE;
    se = c->se;
    c->se = NULL;
    WdfWaitLockRelease(c->ioLock);

    if (se != NULL) {
        MmUnmapIoSpace(se, c->seLen);
    }
    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS NtD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    PDEV_CTX c = GetCtx(dev);

    LOG("D0 exit -> D%d (quiescing IRQ & timer)", (int)target - 1);

    (VOID)InterlockedExchange(&c->irqEnabled, 0);

    WdfWaitLockAcquire(c->ioLock, NULL);
    c->started = FALSE;
    c->polling = FALSE;
    c->irqActiveSeen = FALSE;
    c->dt2wArmed = FALSE;
    c->needBringUpAfterDt2w = FALSE;
    NtEmitLiftReportLocked(c);
    WdfWaitLockRelease(c->ioLock);

    if (c->poll != NULL) {
        WdfTimerStop(c->poll, TRUE);
    }
    if (c->bringUpWork != NULL) {
        WdfWorkItemFlush(c->bringUpWork);
    }
    return STATUS_SUCCESS;
}

/* Full controller bring-up: GENI init, chip id, firmware download, reset state, FW info.
   Caller holds c->ioLock at PASSIVE_LEVEL. Returns with c->fwOk set on success. */
static VOID BringUp(_Inout_ PDEV_CTX c)
{
    static const PCWSTR files[] = { L"\\SystemRoot\\System32\\drivers\\nt36532_csot.bin", L"\\SystemRoot\\System32\\drivers\\nt36532_tianma.bin" };
    UCHAR b[40]; ULONG i; NTSTATUS st;
    c->fwOk = FALSE;
    if (!NT_SUCCESS(GeniInit(c))) return;
    c->inited = TRUE;
    RtlZeroMemory(b, sizeof(b));
    st = NvtRead(c, 0x1FB104, b, 7);
    LOG("chip id @1FB104 st=%08X: %02X %02X %02X %02X %02X %02X %02X", st, b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
    if (b[3] != 0x32 || b[4] != 0x65 || b[5] != 0x03) { LOG("not an NT36532 - stop"); return; }

    for (i = 0; i < RTL_NUMBER_OF(files) && !c->fwOk; i++) {
        UCHAR *fw = NULL; ULONG len = 0;
        st = LoadFile(files[i], &fw, &len);
        LOG("firmware %ws st=%08X len=%lu", files[i], st, len);
        if (!NT_SUCCESS(st)) continue;
        st = Download(c, fw, len);
        ExFreePool(fw);
        LOG("download %ws -> %08X", files[i], st);
        if (NT_SUCCESS(st)) c->fwOk = TRUE;
    }
    if (!c->fwOk) return;

    (VOID)CheckResetState(c, RESET_STATE_REK, 50);
    RtlZeroMemory(b, sizeof(b));
    (VOID)NvtRead(c, EVENT_BUF_ADDR | EV_FWINFO, b, 38);
    c->absX = (USHORT)((b[4] << 8) | b[5]); c->absY = (USHORT)((b[6] << 8) | b[7]);
    LOG("fw info: ver=%02X ~ver=%02X x_num=%u y_num=%u abs_x=%u abs_y=%u buttons=%u cascade=%u",
        b[0], b[1], b[2], b[3], c->absX, c->absY, b[10], b[33] & 1);
    c->lastFingers = 0; c->logBudget = 0; c->deadPolls = 0;
    c->lastScanTime = KeQueryInterruptTime();
    RtlZeroMemory(c->down, sizeof(c->down));
}

_Use_decl_annotations_
NTSTATUS NtD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PDEV_CTX c = GetCtx(dev);
    BOOLEAN startedTouch = FALSE;
    BOOLEAN useIrq = FALSE;

    LOG("D0 entry (from D%d)", (int)prev - 1);
    if (!c->se) return STATUS_SUCCESS;

    WdfWaitLockAcquire(c->ioLock, NULL);
    c->started = TRUE;
    c->irqActiveSeen = FALSE;
    (VOID)InterlockedExchange(&c->irqEnabled, 0);
    BringUp(c);                        /* never fail start during bring-up */
    if (c->fwOk && !c->displayOff) {
        useIrq = (c->irqConnected && !c->forcePollOnly) ? TRUE : FALSE;
        if (useIrq) {
            (VOID)InterlockedExchange(&c->irqEnabled, 1);
        }
        c->polling = TRUE;
        c->lastScanTime = KeQueryInterruptTime();
        if (c->poll) WdfTimerStart(c->poll, WDF_REL_TIMEOUT_IN_MS(200));
        startedTouch = TRUE;
    }
    WdfWaitLockRelease(c->ioLock);

    if (startedTouch) {
        LOG("touch started (%s mode) - touch the screen",
            useIrq ? "GPIO39 IRQ + watchdog" : "timer polling");
    }
    return STATUS_SUCCESS;
}
