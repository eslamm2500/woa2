/*
 * pipaamp.c - KMDF SPB client for the quad Awinic AW88261 smart speaker amplifiers
 *             on Xiaomi Pad 6 (pipa).
 *
 * ACPI Contract (ACPI\PIPA8826, _UID 0..3):
 * - UID 0 (AMP0): channel 0, rx_slot 1, reset GPIO 144 (active-high), INT GPIO 129, i2c1 @ 0x36
 * - UID 1 (AMP1): channel 1, rx_slot 1, reset GPIO  62 (active-high), (no INT),    i2c1 @ 0x37
 * - UID 2 (AMP2): channel 2, rx_slot 0, reset GPIO   6 (active-high), INT GPIO   7, i2c3 @ 0x34
 * - UID 3 (AMP3): channel 3, rx_slot 0, reset GPIO  78 (active-high), INT GPIO  92, i2c3 @ 0x35
 *
 * Architecture & Safety:
 * - Resolves _UID and optional _DSD properties (channel, rx_slot, reset-gpio, i2c-addr)
 *   via IOCTL_ACPI_EVAL_METHOD with safe fallback to the UID->instance contract table.
 * - Resets AW88261 via GpioIo if present in _CRS, falling back to SM8250 multi-tile TLMM
 *   MMIO active-high pulse (LOW -> 2 ms -> HIGH -> 3 ms).
 * - Uses 16-bit big-endian I2C register transactions (8-bit reg + MSB + LSB) over ResHub SPB
 *   at PASSIVE_LEVEL, serialized by WDFWAITLOCK.
 * - Loads and validates \SystemRoot\System32\drivers\aw882xx_acf.bin (magic, DDE bounds,
 *   CRC-8 poly 0x8C, chunk byte-sum) for matching dev_index and music profile (0); falls back
 *   to a safe Linux aw88261.c TERTIARY_TDM_RX_0 register sequence if ACF is absent or invalid.
 * - Applies a safe initial volume attenuation cap (-12 dB default) and honors EnableSpeakerAmp
 *   (default 1) and runtime mute/reinit/reg-read IOCTLs via \\.\PipaAmp0..3.
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#include <acpiioct.h>
#include <spb.h>
#define RESHUB_USE_HELPER_ROUTINES
#include <reshub.h>
#include "pipaamp_ioctl.h"

#define LOG(fmt, ...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "pipaamp: " fmt "\n", __VA_ARGS__)

#define PIPAAMP_POOL_TAG            'pmPA'
#define PIPAAMP_SPB_TIMEOUT_MS      500u
#define PIPAAMP_MAX_ACF_BYTES       (1024u * 1024u)
#define PIPAAMP_MAX_REG_ADDR        0x7Fu

/* Fallback IOCTL_GPIO_WRITE_PINS definition (matches WDK <gpio.h>) */
#ifndef FILE_DEVICE_GPIO
#define FILE_DEVICE_GPIO            0x00000039u
#endif
#ifndef IOCTL_GPIO_WRITE_PINS
#define IOCTL_GPIO_WRITE_PINS       CTL_CODE(FILE_DEVICE_GPIO, 0x1, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif

/* SM8250 TLMM tile map (WEST 0x0F100000, SOUTH 0x0F500000, NORTH 0x0F900000) */
#define PIPA_TLMM_WEST_PA           0x0F100000ull
#define PIPA_TLMM_SOUTH_PA          0x0F500000ull
#define PIPA_TLMM_NORTH_PA          0x0F900000ull
#define PIPA_TLMM_PIN_STRIDE        0x1000ull
#define PIPA_TLMM_PIN_CNT           180u
#define PIPA_TLMM_CFG_OE_BIT        (1u << 9)
#define PIPA_TLMM_IO_OUT_HIGH       2u

static const CHAR g_TlmmTileMap[PIPA_TLMM_PIN_CNT + 1] =
    "SSSSNNNNNNNNNNNNNNNNNNNNSSSSNNNNSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSNNNSSSSSSSS"
    "NNNNNNNNSSSSSSSNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNSSSSSSSSWWWWWWWWWWWWWWWWWWWWW"
    "WWWWWWWWWWWWWWWWWWWWWWWWWW";

/* AW88261 Register Map & Bitfields */
#define AW_REG_ID                   0x00u
#define AW_REG_SYSST                0x01u
#define AW_REG_SYSINT               0x02u
#define AW_REG_SYSINTM              0x03u
#define AW_REG_SYSCTRL              0x04u
#define AW_REG_SYSCTRL2             0x05u
#define AW_REG_I2SCTRL1             0x06u
#define AW_REG_I2SCTRL2             0x07u
#define AW_REG_I2SCTRL3             0x08u

#define AW_CHIP_ID_2013             0x2013u
#define AW_CHIP_ID_2113             0x2113u
#define AW_SOFT_RESET_VALUE         0x55AAu

#define AW_SYSCTRL_PWDN             0x0001u
#define AW_SYSCTRL_AMPPD            0x0002u
#define AW_SYSCTRL_I2SEN            0x0040u
#define AW_SYSCTRL_HMUTE            0x0080u
#define AW_SYSCTRL_DEFAULT_ACTIVE   0x3240u

#define AW_SYSCTRL2_VOL_MASK        PIPAAMP_VOL_MAX_ATTEN
#define AW_SAFE_INIT_VOL_ATTEN      PIPAAMP_VOL_DEFAULT_MIN_ATTEN /* 96 * 0.125 dB = -12.0 dB safe floor */

/* AW88261 SYSST (0x01) status and fault bits */
#define AW_SYSST_PLLS               0x0001u /* Bit 0: PLL locked */
#define AW_SYSST_OTHS               0x0002u /* Bit 1: Over-temperature high status */
#define AW_SYSST_OCDS               0x0008u /* Bit 3: Output over-current status */
#define AW_SYSST_CLKS               0x0010u /* Bit 4: I2S/TDM clock stable */
#define AW_SYSST_NOCLKS             0x0020u /* Bit 5: Missing reference/TDM clock */
#define AW_SYSST_SWS                0x0100u /* Bit 8: Switching stage active */
#define AW_SYSST_BSTS               0x0200u /* Bit 9: Boost startup finished */
#define AW_SYSST_OVPS               0x0400u /* Bit 10: Boost OVP status */
#define AW_SYSST_BSTOCS             0x0800u /* Bit 11: Boost over-current status */
#define AW_SYSST_UVLS               0x4000u /* Bit 14: VDD under-voltage lockout */
#define AW_SYSST_OVP2S              0x8000u /* Bit 15: Boost OVP2 status */

/* AW88261 SYSINT (0x02) read-clear interrupt fault bits */
#define AW_SYSINT_OTHI              0x0006u /* Bits 1..2: Over-temperature / thermal warning */
#define AW_SYSINT_OCDI              0x0008u /* Bit 3: Over-current interrupt */
#define AW_SYSINT_NOCLKI            0x0060u /* Bits 5..6: Missing clock interrupt */
#define AW_SYSINT_OVPI              0x0400u /* Bit 10: Boost OVP interrupt */
#define AW_SYSINT_BSTOCI            0x0800u /* Bit 11: Boost over-current interrupt */
#define AW_SYSINT_UVLI              0x4000u /* Bit 14: UVLO / POR interrupt */
#define AW_SYSINT_OVP2I             0x8000u /* Bit 15: Boost OVP2 interrupt */

/* Decoded diagnostic fault flags logged by PipaAmpEvtInterruptWorkItem */
#define PIPAAMP_FAULT_OVP           0x0001u
#define PIPAAMP_FAULT_UVLO          0x0002u
#define PIPAAMP_FAULT_OTW           0x0004u
#define PIPAAMP_FAULT_OCD           0x0008u
#define PIPAAMP_FAULT_BOOST         0x0010u
#define PIPAAMP_FAULT_NOCLK         0x0020u
#define PIPAAMP_FAULT_LATCHED_OFF   0x0040u

#define AW_FAULT_RECOVERY_INTERVAL_100NS 50000000ULL /* 5 seconds in 100ns ticks */

/* Awinic ACF v1.0.0 binary structures */
#define AW_ACF_MAGIC_ID             0x0A15F908u
#define AW_ACF_DATA_TYPE_REG        4u
#define AW_ACF_PROFILE_MUSIC        0u
#define AW_ACF_MAX_DDE_NUM          256u
#define AW_ACF_MAX_REGS             128u
#define AW_ACF_FILE_PATH            L"\\SystemRoot\\System32\\drivers\\aw882xx_acf.bin"

#pragma pack(push, 1)
typedef struct _AW_ACF_HDR {
    ULONG MagicId;
    CHAR  Project[24];
    CHAR  Customer[16];
    UCHAR Version[4];
    ULONG AuthorId;
    ULONG DdtSize;
    ULONG DdeNum;
    ULONG HdrSize;
    ULONG HdrVersion;
    ULONG Reserved[3];
} AW_ACF_HDR;

typedef struct _AW_ACF_DDE {
    ULONG  Type;
    CHAR   DevName[16];
    USHORT DevIndex;
    USHORT DevBus;
    USHORT DevAddr;
    USHORT Profile;
    ULONG  DataType;
    ULONG  DataSize;
    ULONG  DataOffset;
    ULONG  DataCrc;
    UCHAR  Reserved[20];
} AW_ACF_DDE;

typedef struct _AW_BIN_HDR {
    ULONG CheckSum;
    ULONG HeaderVer;
    ULONG BinDataType;
    ULONG BinDataVer;
    ULONG BinDataLen;
    ULONG UiVer;
    CHAR  ChipType[8];
    ULONG RegByteLen;
    ULONG DataByteLen;
    UCHAR Reserved[20];
    ULONG RegNum;
} AW_BIN_HDR;

typedef struct _AW_ACF_REG_ENTRY {
    USHORT Reg;
    USHORT Value;
} AW_ACF_REG_ENTRY;
#pragma pack(pop)

C_ASSERT(sizeof(AW_ACF_HDR) == 80u);
C_ASSERT(sizeof(AW_ACF_DDE) == 64u);
C_ASSERT(sizeof(AW_BIN_HDR) == 64u);
C_ASSERT(sizeof(AW_ACF_REG_ENTRY) == 4u);
C_ASSERT(FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Type) == 0u);
C_ASSERT(FIELD_OFFSET(ACPI_METHOD_ARGUMENT, DataLength) == 2u);
C_ASSERT(FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data) == 4u);

typedef struct _AMP_INSTANCE_DEFAULTS {
    ULONG Uid;
    ULONG Channel;
    ULONG RxSlot;
    ULONG ResetGpio;
    ULONG IntGpio;
    ULONG I2cAddr;
} AMP_INSTANCE_DEFAULTS;

static const AMP_INSTANCE_DEFAULTS g_AmpDefaults[PIPAAMP_MAX_INSTANCES] = {
    { 0u, 0u, 1u, 144u, 129u, 0x36u }, /* AMP0 on i2c1 */
    { 1u, 1u, 1u,  62u,   0u, 0x37u }, /* AMP1 on i2c1 */
    { 2u, 2u, 0u,   6u,   7u, 0x34u }, /* AMP2 on i2c3 */
    { 3u, 3u, 0u,  78u,  92u, 0x35u }  /* AMP3 on i2c3 */
};

/* Standard ACPI _DSD Device Properties UUID: {daffd814-6eba-4d8c-8a91-bc9bbf4aa301} */
static const UCHAR g_AcpiDsdPropsUuid[16] = {
    0x14u, 0xD8u, 0xFFu, 0xDAu, 0xBAu, 0x6Eu, 0x8Cu, 0x4Du,
    0x8Au, 0x91u, 0xBCu, 0x9Bu, 0xBFu, 0x4Au, 0xA3u, 0x01u
};

static const GUID PIPAAMP_GUID_DEVINTERFACE = GUID_DEVINTERFACE_PIPA_AMP_INIT;

typedef struct _SPB_SEQ2 {
    SPB_TRANSFER_LIST list;
    SPB_TRANSFER_LIST_ENTRY second;
} SPB_SEQ2;

typedef struct _DEV_CTX {
    WDFDEVICE device;
    LARGE_INTEGER i2cConn;
    BOOLEAN haveI2cConn;
    WDFIOTARGET spb;
    LARGE_INTEGER gpioConn;
    BOOLEAN haveGpioConn;
    WDFIOTARGET gpioTarget;
    WDFWAITLOCK lock;
    WDFINTERRUPT interrupt;
    BOOLEAN irqConnected;
    volatile LONG irqCount;
    BOOLEAN symLinkCreated;
    BOOLEAN uidResolved;
    BOOLEAN hwReady;
    BOOLEAN userMuted;
    BOOLEAN hasRuntimeMute;
    BOOLEAN runtimeMuted;
    BOOLEAN hasRuntimeVol;
    ULONG runtimeVolAtten;
    BOOLEAN hasFaultRecoveryTime;
    ULONGLONG lastFaultRecovery100ns;
    ULONG initVolAtten;
    ULONG minVolAtten;
    USHORT activeSysCtrl;
    BOOLEAN hasRuntimeProfile;
    ULONG activeProfile;
    ULONG profileCount;
    ULONG profileIds[PIPAAMP_MAX_PROFILES];
    PIPAAMP_STATUS status;
} DEV_CTX, *PDEV_CTX;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEV_CTX, GetCtx)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD PipaAmpDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE PipaAmpPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE PipaAmpReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY PipaAmpD0Entry;
EVT_WDF_DEVICE_D0_EXIT PipaAmpD0Exit;
EVT_WDF_INTERRUPT_ISR PipaAmpEvtInterruptIsr;
EVT_WDF_INTERRUPT_WORKITEM PipaAmpEvtInterruptWorkItem;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL PipaAmpEvtIoDeviceControl;

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpSleepMs(_In_ ULONG ms)
{
    LARGE_INTEGER delay;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    delay.QuadPart = -10000LL * (LONGLONG)ms;
    (VOID)KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

static BOOLEAN PipaAmpAsciiEquals(
    _In_reads_bytes_(bufLen) const CHAR *buf,
    _In_ ULONG bufLen,
    _In_ PCSTR target
)
{
    ULONG i = 0u;

    if (buf == NULL || target == NULL) {
        return FALSE;
    }

    while (target[i] != '\0') {
        if (i >= bufLen || buf[i] != target[i]) {
            return FALSE;
        }
        i++;
    }

    if (i == bufLen) {
        return TRUE;
    }
    return (buf[i] == '\0') ? TRUE : FALSE;
}

static BOOLEAN PipaAmpAsciiStartsWith(
    _In_reads_bytes_(bufLen) const CHAR *buf,
    _In_ ULONG bufLen,
    _In_ PCSTR prefix
)
{
    ULONG i = 0u;

    if (buf == NULL || prefix == NULL) {
        return FALSE;
    }

    while (prefix[i] != '\0') {
        if (i >= bufLen || buf[i] != prefix[i]) {
            return FALSE;
        }
        i++;
    }
    return TRUE;
}

static VOID PipaAmpReadAcpiArgHdr(
    _In_reads_bytes_(4) const UCHAR *argPtr,
    _Out_ USHORT *typeOut,
    _Out_ USHORT *dataLenOut
)
{
    *typeOut = (USHORT)((USHORT)argPtr[0] | ((USHORT)argPtr[1] << 8));
    *dataLenOut = (USHORT)((USHORT)argPtr[2] | ((USHORT)argPtr[3] << 8));
}

static BOOLEAN PipaAmpAcpiArgValid(
    _In_opt_ const UCHAR *argPtr,
    _In_ const UCHAR *end,
    _Out_ USHORT *typeOut,
    _Out_ USHORT *dataLenOut
)
{
    ULONG avail;
    USHORT argType;
    USHORT dataLen;

    *typeOut = 0u;
    *dataLenOut = 0u;

    if (argPtr == NULL || end <= argPtr) {
        return FALSE;
    }
    avail = (ULONG)(end - argPtr);
    if (avail < (ULONG)FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data)) {
        return FALSE;
    }
    PipaAmpReadAcpiArgHdr(argPtr, &argType, &dataLen);
    if ((ULONG)dataLen > avail - (ULONG)FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data)) {
        return FALSE;
    }
    *typeOut = argType;
    *dataLenOut = dataLen;
    return TRUE;
}

static const UCHAR *PipaAmpNextAcpiArg(
    _In_opt_ const UCHAR *argPtr,
    _In_ const UCHAR *end
)
{
    USHORT argType = 0u;
    USHORT dataLen = 0u;
    ULONG avail;
    ULONG step;

    if (!PipaAmpAcpiArgValid(argPtr, end, &argType, &dataLen)) {
        return NULL;
    }
    avail = (ULONG)(end - argPtr);
    step = (ULONG)FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data) +
           ((dataLen > (USHORT)sizeof(ULONG)) ? (ULONG)dataLen : (ULONG)sizeof(ULONG));
    if (step > avail) {
        return NULL;
    }
    return argPtr + step;
}

static BOOLEAN PipaAmpExtractAcpiUlong(
    _In_opt_ const UCHAR *argPtr,
    _In_ const UCHAR *end,
    _Out_ ULONG *valOut
)
{
    USHORT argType = 0u;
    USHORT dataLen = 0u;
    const UCHAR *dataPtr;

    *valOut = 0u;
    if (!PipaAmpAcpiArgValid(argPtr, end, &argType, &dataLen)) {
        return FALSE;
    }
    dataPtr = argPtr + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);

    if (argType == ACPI_METHOD_ARGUMENT_INTEGER && dataLen >= (USHORT)sizeof(ULONG)) {
        ULONG val = 0u;
        RtlCopyMemory(&val, dataPtr, sizeof(val));
        *valOut = val;
        return TRUE;
    }
    if (argType == ACPI_METHOD_ARGUMENT_STRING && dataLen > 0u) {
        CHAR tmp[16];
        ULONG copyLen = (dataLen < (USHORT)(sizeof(tmp) - 1u))
            ? (ULONG)dataLen
            : (ULONG)(sizeof(tmp) - 1u);
        ULONG parsed = 0u;
        ULONG i;

        RtlZeroMemory(tmp, sizeof(tmp));
        RtlCopyMemory(tmp, dataPtr, copyLen);
        for (i = 0u; i < copyLen; i++) {
            if (tmp[i] >= '0' && tmp[i] <= '9') {
                if (NT_SUCCESS(RtlCharToInteger(&tmp[i], 0u, &parsed))) {
                    *valOut = parsed;
                    return TRUE;
                }
                break;
            }
        }
    }
    return FALSE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpEvalAcpiMethod(
    _In_ WDFDEVICE dev,
    _In_reads_bytes_(4) const CHAR *methodName,
    _Out_writes_bytes_(outBufLen) PVOID outBuf,
    _In_ ULONG outBufLen
)
{
    ACPI_EVAL_INPUT_BUFFER inb;
    WDFIOTARGET target;
    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_MEMORY_DESCRIPTOR outDesc;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR bytesRet = 0;
    NTSTATUS st;
    PACPI_EVAL_OUTPUT_BUFFER out;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (outBufLen < sizeof(ACPI_EVAL_OUTPUT_BUFFER)) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    target = WdfDeviceGetIoTarget(dev);
    if (target == NULL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    RtlZeroMemory(&inb, sizeof(inb));
    inb.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE;
    RtlCopyMemory(inb.MethodName, methodName, 4u);
    RtlZeroMemory(outBuf, outBufLen);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &inb, sizeof(inb));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&outDesc, outBuf, outBufLen);
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(1000u);

    st = WdfIoTargetSendIoctlSynchronously(
        target, NULL, IOCTL_ACPI_EVAL_METHOD, &inDesc, &outDesc, &opts, &bytesRet);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    out = (PACPI_EVAL_OUTPUT_BUFFER)outBuf;
    if (out->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE ||
        out->Length < (ULONG)FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument) ||
        out->Length > outBufLen ||
        out->Count == 0u) {
        return STATUS_ACPI_INVALID_DATA;
    }
    return STATUS_SUCCESS;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN PipaAmpQueryAcpiUid(_In_ WDFDEVICE dev, _Out_ ULONG *uidOut)
{
    UCHAR buf[256];
    PACPI_EVAL_OUTPUT_BUFFER out;
    const UCHAR *end;
    const UCHAR *a0;
    ULONG val = 0u;
    ULONG retLen = 0u;
    NTSTATUS st;

    *uidOut = 0u;
    st = PipaAmpEvalAcpiMethod(dev, "_UID", buf, (ULONG)sizeof(buf));
    if (NT_SUCCESS(st)) {
        out = (PACPI_EVAL_OUTPUT_BUFFER)buf;
        end = buf + out->Length;
        a0 = buf + FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
        if (PipaAmpExtractAcpiUlong(a0, end, &val)) {
            *uidOut = val;
            return TRUE;
        }
    }

    st = WdfDeviceQueryProperty(
        dev, DevicePropertyUINumber, (ULONG)sizeof(val), &val, &retLen);
    if (NT_SUCCESS(st) && retLen >= sizeof(ULONG)) {
        *uidOut = val;
        return TRUE;
    }

    return FALSE;
}

static VOID PipaAmpParseDsdPair(
    _In_ const UCHAR *pairPtr,
    _In_ const UCHAR *pairEnd,
    _Inout_ PDEV_CTX c
)
{
    USHORT pairType = 0u;
    USHORT pairLen = 0u;
    const UCHAR *innerEnd;
    const UCHAR *keyPtr;
    USHORT keyType = 0u;
    USHORT keyDataLen = 0u;
    const UCHAR *valPtr;
    USHORT valType = 0u;
    USHORT valDataLen = 0u;
    ULONG val = 0u;
    const CHAR *key;
    ULONG keyLen;

    if (!PipaAmpAcpiArgValid(pairPtr, pairEnd, &pairType, &pairLen) ||
        pairType != ACPI_METHOD_ARGUMENT_PACKAGE ||
        pairLen == 0u) {
        return;
    }

    keyPtr = pairPtr + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
    innerEnd = keyPtr + pairLen;
    if (!PipaAmpAcpiArgValid(keyPtr, innerEnd, &keyType, &keyDataLen) ||
        keyType != ACPI_METHOD_ARGUMENT_STRING) {
        return;
    }

    valPtr = PipaAmpNextAcpiArg(keyPtr, innerEnd);
    if (!PipaAmpAcpiArgValid(valPtr, innerEnd, &valType, &valDataLen)) {
        return;
    }

    if (!PipaAmpExtractAcpiUlong(valPtr, innerEnd, &val)) {
        if (valType == ACPI_METHOD_ARGUMENT_PACKAGE && valDataLen > 0u) {
            const UCHAR *nestedPtr = valPtr + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
            const UCHAR *nestedEnd = nestedPtr + valDataLen;
            if (!PipaAmpExtractAcpiUlong(nestedPtr, nestedEnd, &val)) {
                return;
            }
        } else {
            return;
        }
    }

    key = (const CHAR *)(keyPtr + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data));
    keyLen = (ULONG)keyDataLen;

    if (PipaAmpAsciiEquals(key, keyLen, "channel") && val < PIPAAMP_MAX_INSTANCES) {
        c->status.Channel = val;
    } else if (PipaAmpAsciiEquals(key, keyLen, "rx_slot") && val < 16u) {
        c->status.RxSlot = val;
    } else if (PipaAmpAsciiEquals(key, keyLen, "reset-gpio") && val < PIPA_TLMM_PIN_CNT) {
        c->status.ResetGpio = val;
    } else if (PipaAmpAsciiEquals(key, keyLen, "i2c-addr") && val >= 0x03u && val <= 0x77u) {
        c->status.I2cAddr = val;
    }
}

static VOID PipaAmpParseDsdPackageList(
    _In_ const UCHAR *firstArg,
    _In_ ULONG argCount,
    _In_ const UCHAR *end,
    _Inout_ PDEV_CTX c
)
{
    const UCHAR *cur = firstArg;
    ULONG idx = 0u;

    while (cur != NULL && idx + 1u < argCount) {
        USHORT curType = 0u;
        USHORT curLen = 0u;
        const UCHAR *propPtr;
        USHORT propType = 0u;
        USHORT propLen = 0u;

        if (!PipaAmpAcpiArgValid(cur, end, &curType, &curLen)) {
            break;
        }
        propPtr = PipaAmpNextAcpiArg(cur, end);
        if (!PipaAmpAcpiArgValid(propPtr, end, &propType, &propLen)) {
            break;
        }

        if (curType == ACPI_METHOD_ARGUMENT_BUFFER &&
            curLen == sizeof(g_AcpiDsdPropsUuid) &&
            RtlCompareMemory(
                cur + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data),
                g_AcpiDsdPropsUuid,
                sizeof(g_AcpiDsdPropsUuid)) == sizeof(g_AcpiDsdPropsUuid) &&
            propType == ACPI_METHOD_ARGUMENT_PACKAGE) {
            const UCHAR *entry = propPtr + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
            const UCHAR *pkgEnd = entry + propLen;

            while (entry != NULL && entry < pkgEnd) {
                USHORT entryType = 0u;
                USHORT entryLen = 0u;
                if (!PipaAmpAcpiArgValid(entry, pkgEnd, &entryType, &entryLen)) {
                    break;
                }
                if (entryType == ACPI_METHOD_ARGUMENT_PACKAGE && entryLen > 0u) {
                    PipaAmpParseDsdPair(entry, pkgEnd, c);
                }
                entry = PipaAmpNextAcpiArg(entry, pkgEnd);
            }
        }

        cur = PipaAmpNextAcpiArg(propPtr, end);
        idx += 2u;
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpQueryAcpiDsd(_In_ WDFDEVICE dev, _Inout_ PDEV_CTX c)
{
    UCHAR *buf;
    PACPI_EVAL_OUTPUT_BUFFER out;
    const UCHAR *end;
    const UCHAR *firstArg;
    USHORT firstType = 0u;
    USHORT firstLen = 0u;
    NTSTATUS st;
    const ULONG bufLen = 4096u;

    buf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, bufLen, PIPAAMP_POOL_TAG);
    if (buf == NULL) {
        return;
    }

    st = PipaAmpEvalAcpiMethod(dev, "_DSD", buf, bufLen);
    if (NT_SUCCESS(st)) {
        out = (PACPI_EVAL_OUTPUT_BUFFER)buf;
        end = buf + out->Length;
        firstArg = buf + FIELD_OFFSET(ACPI_EVAL_OUTPUT_BUFFER, Argument);
        if (out->Count == 1u &&
            PipaAmpAcpiArgValid(firstArg, end, &firstType, &firstLen) &&
            firstType == ACPI_METHOD_ARGUMENT_PACKAGE) {
            const UCHAR *inner = firstArg + FIELD_OFFSET(ACPI_METHOD_ARGUMENT, Data);
            const UCHAR *outerEnd = inner + firstLen;
            PipaAmpParseDsdPackageList(inner, 64u, outerEnd, c);
        } else {
            PipaAmpParseDsdPackageList(firstArg, out->Count, end, c);
        }
    }

    ExFreePoolWithTag(buf, PIPAAMP_POOL_TAG);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpApplyUidAndDefaults(_In_ WDFDEVICE dev, _Inout_ PDEV_CTX c, _In_ BOOLEAN queryDsd)
{
    ULONG uid = 0u;
    BOOLEAN gotUid = PipaAmpQueryAcpiUid(dev, &uid);
    const AMP_INSTANCE_DEFAULTS *def;

    if (gotUid) {
        c->uidResolved = TRUE;
    } else if (!c->uidResolved) {
        uid = 0u;
    } else {
        uid = c->status.Uid;
    }

    if (uid >= PIPAAMP_MAX_INSTANCES) {
        LOG("unexpected _UID %lu; clamping to 0", uid);
        uid = 0u;
    }

    def = &g_AmpDefaults[uid];
    c->status.Uid = def->Uid;
    c->status.Channel = def->Channel;
    c->status.RxSlot = def->RxSlot;
    c->status.ResetGpio = def->ResetGpio;
    c->status.I2cAddr = def->I2cAddr;

    if (queryDsd) {
        PipaAmpQueryAcpiDsd(dev, c);
        if (!c->uidResolved && c->status.Channel < PIPAAMP_MAX_INSTANCES) {
            c->status.Uid = c->status.Channel;
            c->uidResolved = TRUE;
        }
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpEnsureSymLink(_In_ WDFDEVICE dev, _Inout_ PDEV_CTX c)
{
    NTSTATUS st;
    UNICODE_STRING symLink;
    DECLARE_UNICODE_STRING_SIZE(symBuf, 64);

    if (c->symLinkCreated || !c->uidResolved || c->status.Uid >= PIPAAMP_MAX_INSTANCES) {
        return;
    }

    st = RtlUnicodeStringPrintf(&symBuf, PIPAAMP_NT_SYMLINK_FMT, c->status.Uid);
    if (!NT_SUCCESS(st)) {
        return;
    }

    symLink = symBuf;
    st = WdfDeviceCreateSymbolicLink(dev, &symLink);
    if (NT_SUCCESS(st)) {
        c->symLinkCreated = TRUE;
        LOG("created symlink %wZ", &symLink);
    } else {
        LOG("WdfDeviceCreateSymbolicLink(%wZ) failed st=0x%08lX", &symLink, (ULONG)st);
    }
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static ULONG PipaAmpQueryRegDwordWithFallback(
    _In_ WDFDEVICE dev,
    _In_ PCWSTR name,
    _In_ ULONG defaultVal
)
{
    WDFKEY k;
    UNICODE_STRING u;
    ULONG val = defaultVal;
    BOOLEAN found = FALSE;

    RtlInitUnicodeString(&u, name);

    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(
            dev, PLUGPLAY_REGKEY_DEVICE, KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &u, &val))) {
            found = TRUE;
        }
        WdfRegistryClose(k);
    }

    if (!found &&
        NT_SUCCESS(WdfDriverOpenParametersRegistryKey(
            WdfDeviceGetDriver(dev), KEY_READ, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        if (NT_SUCCESS(WdfRegistryQueryULong(k, &u, &val))) {
            found = TRUE;
        }
        WdfRegistryClose(k);
    }

    return found ? val : defaultVal;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpAssignDword(_In_ WDFKEY key, _In_ PCWSTR name, _In_ ULONG val)
{
    UNICODE_STRING u;

    RtlInitUnicodeString(&u, name);
    (VOID)WdfRegistryAssignULong(key, &u, val);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpSaveTelemetryRegistry(_In_ WDFDEVICE dev, _In_ const PIPAAMP_STATUS *s)
{
    WDFKEY k;
    UNICODE_STRING u;
    PCWSTR chipName;
    size_t cbName = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }
    if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(
            dev, PLUGPLAY_REGKEY_DEVICE, KEY_WRITE, WDF_NO_OBJECT_ATTRIBUTES, &k))) {
        return;
    }

    if (s->ChipId == AW_CHIP_ID_2013 || s->ChipId == AW_CHIP_ID_2113) {
        chipName = L"AW88261";
    } else if (s->ChipId == 0u || s->ChipId == 0xFFFFu) {
        chipName = L"UNREACHABLE";
    } else {
        chipName = L"AW882XX";
    }

    if (NT_SUCCESS(RtlStringCbLengthW(chipName, 32u, &cbName))) {
        RtlInitUnicodeString(&u, L"AmpChipName");
        (VOID)WdfRegistryAssignValue(k, &u, REG_SZ, (ULONG)(cbName + sizeof(WCHAR)), (PVOID)chipName);
    }

    PipaAmpAssignDword(k, L"Uid",              s->Uid);
    PipaAmpAssignDword(k, L"ChipId",           s->ChipId);
    PipaAmpAssignDword(k, L"I2cAddr",          s->I2cAddr);
    PipaAmpAssignDword(k, L"Channel",          s->Channel);
    PipaAmpAssignDword(k, L"RxSlot",           s->RxSlot);
    PipaAmpAssignDword(k, L"ResetGpio",        s->ResetGpio);
    PipaAmpAssignDword(k, L"AcfLoaded",        s->AcfLoaded);
    PipaAmpAssignDword(k, L"AcfRegCount",      s->AcfRegCount);
    PipaAmpAssignDword(k, L"AmpState",         s->AmpState);
    PipaAmpAssignDword(k, L"Muted",            s->Muted);
    PipaAmpAssignDword(k, L"EnableSpeakerAmp", s->EnableSpeakerAmp);
    PipaAmpAssignDword(k, L"SysSt",            s->SysSt);
    PipaAmpAssignDword(k, L"IntStatus",        s->IntStatus);
    PipaAmpAssignDword(k, L"SysCtrl",          s->SysCtrl);
    PipaAmpAssignDword(k, L"SysCtrl2",         s->SysCtrl2);
    PipaAmpAssignDword(k, L"I2sCtrl1",         s->I2sCtrl1);
    PipaAmpAssignDword(k, L"I2sCtrl2",         s->I2sCtrl2);
    PipaAmpAssignDword(k, L"IrqCount",         s->IrqCount);
    PipaAmpAssignDword(k, L"LastI2cStatus",    s->LastI2cStatus);
    PipaAmpAssignDword(k, L"CurrentVolAtten",  s->CurrentVolAtten);
    PipaAmpAssignDword(k, L"MinVolAtten",      s->MinVolAtten);
    PipaAmpAssignDword(k, L"FaultRecoveries",  s->FaultRecoveries);

    WdfRegistryClose(k);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpSaveServiceStatusRegistry(_In_ ULONG uid, _In_ ULONG activeProfile, _In_ ULONG profileCount)
{
    WCHAR keyBuf[128];
    UNICODE_STRING keyPath;
    UNICODE_STRING valName;
    OBJECT_ATTRIBUTES oa;
    HANDLE hKey = NULL;
    ULONG disp = 0u;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    if (!NT_SUCCESS(RtlStringCchPrintfW(
            keyBuf,
            ARRAYSIZE(keyBuf),
            L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\pipaamp\\Status\\UID%lu",
            uid))) {
        return;
    }
    RtlInitUnicodeString(&keyPath, keyBuf);
    InitializeObjectAttributes(&oa, &keyPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    st = ZwCreateKey(&hKey, KEY_WRITE, &oa, 0u, NULL, REG_OPTION_NON_VOLATILE, &disp);
    if (!NT_SUCCESS(st) || hKey == NULL) {
        return;
    }

    RtlInitUnicodeString(&valName, L"ActiveProfile");
    (VOID)ZwSetValueKey(hKey, &valName, 0u, REG_DWORD, &activeProfile, (ULONG)sizeof(activeProfile));

    RtlInitUnicodeString(&valName, L"ProfileCount");
    (VOID)ZwSetValueKey(hKey, &valName, 0u, REG_DWORD, &profileCount, (ULONG)sizeof(profileCount));

    ZwClose(hKey);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpGpioTargetWrite(_In_ WDFIOTARGET gpioTarget, _In_ UCHAR value)
{
    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR bytesRet = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (gpioTarget == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &value, sizeof(value));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(PIPAAMP_SPB_TIMEOUT_MS);
    return WdfIoTargetSendIoctlSynchronously(
        gpioTarget, NULL, IOCTL_GPIO_WRITE_PINS, &inDesc, NULL, &opts, &bytesRet);
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN PipaAmpTlmmResetPulse(_In_ ULONG pin)
{
    CHAR tile;
    ULONGLONG tileBase;
    PHYSICAL_ADDRESS phys;
    PUCHAR base;
    ULONG ctl;
    ULONG io;

    if (pin >= PIPA_TLMM_PIN_CNT) {
        LOG("invalid reset GPIO %lu", pin);
        return FALSE;
    }

    tile = g_TlmmTileMap[pin];
    if (tile == 'W') {
        tileBase = PIPA_TLMM_WEST_PA;
    } else if (tile == 'S') {
        tileBase = PIPA_TLMM_SOUTH_PA;
    } else {
        tileBase = PIPA_TLMM_NORTH_PA;
    }

    phys.QuadPart = (LONGLONG)(tileBase + PIPA_TLMM_PIN_STRIDE * (ULONGLONG)pin);
    base = (PUCHAR)MmMapIoSpaceEx(phys, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (base == NULL) {
        LOG("MmMapIoSpaceEx failed for GPIO %lu (pa=0x%I64X)", pin, (ULONGLONG)phys.QuadPart);
        return FALSE;
    }

    ctl = READ_REGISTER_ULONG((volatile ULONG *)base);
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + 4u), 0u);
    WRITE_REGISTER_ULONG((volatile ULONG *)base, (ctl & ~0x3FFu) | PIPA_TLMM_CFG_OE_BIT);
    PipaAmpSleepMs(2u);
    WRITE_REGISTER_ULONG((volatile ULONG *)(base + 4u), PIPA_TLMM_IO_OUT_HIGH);
    PipaAmpSleepMs(3u);

    ctl = READ_REGISTER_ULONG((volatile ULONG *)base);
    io = READ_REGISTER_ULONG((volatile ULONG *)(base + 4u));
    MmUnmapIoSpace(base, 0x1000u);

    LOG("TLMM active-high reset GPIO %lu (%c pa=0x%I64X) ctl=0x%08lX io=0x%08lX",
        pin, tile, (ULONGLONG)phys.QuadPart, ctl, io);
    return TRUE;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static VOID PipaAmpPulseReset(_In_ PDEV_CTX c, _In_ BOOLEAN forceTlmm)
{
    if (!forceTlmm && c->gpioTarget != NULL) {
        NTSTATUS stLow = PipaAmpGpioTargetWrite(c->gpioTarget, 0u);
        PipaAmpSleepMs(2u);
        if (NT_SUCCESS(stLow)) {
            NTSTATUS stHigh = PipaAmpGpioTargetWrite(c->gpioTarget, 1u);
            PipaAmpSleepMs(3u);
            if (NT_SUCCESS(stHigh)) {
                LOG("GpioIo reset pulse ok on UID=%lu (pin %lu)", c->status.Uid, c->status.ResetGpio);
                return;
            }
            LOG("GpioIo HIGH failed st=0x%08lX; falling back to TLMM", (ULONG)stHigh);
        } else {
            LOG("GpioIo LOW failed st=0x%08lX; falling back to TLMM", (ULONG)stLow);
        }
    }

    (VOID)PipaAmpTlmmResetPulse(c->status.ResetGpio);
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpReadReg16(_In_ PDEV_CTX c, _In_ UCHAR reg, _Out_ USHORT *val)
{
    SPB_SEQ2 seq;
    WDF_MEMORY_DESCRIPTOR inDesc;
    WDF_REQUEST_SEND_OPTIONS opts;
    UCHAR rx[2] = { 0u, 0u };
    ULONG_PTR got = 0;
    NTSTATUS st;

    *val = 0u;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!c->hwReady || c->spb == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    RtlZeroMemory(&seq, sizeof(seq));
    SPB_TRANSFER_LIST_INIT(&seq.list, 2u);
    seq.list.Transfers[0] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionToDevice, 0u, &reg, sizeof(reg));
    seq.list.Transfers[1] = SPB_TRANSFER_LIST_ENTRY_INIT_SIMPLE(
        SpbTransferDirectionFromDevice, 0u, rx, sizeof(rx));

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&inDesc, &seq, sizeof(seq));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(PIPAAMP_SPB_TIMEOUT_MS);

    st = WdfIoTargetSendIoctlSynchronously(
        c->spb, NULL, IOCTL_SPB_EXECUTE_SEQUENCE, &inDesc, NULL, &opts, &got);
    c->status.LastI2cStatus = (ULONG)st;
    if (NT_SUCCESS(st)) {
        *val = (USHORT)(((USHORT)rx[0] << 8) | (USHORT)rx[1]);
    }
    return st;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpWriteReg16(_In_ PDEV_CTX c, _In_ UCHAR reg, _In_ USHORT val)
{
    UCHAR tx[3];
    WDF_MEMORY_DESCRIPTOR memDesc;
    WDF_REQUEST_SEND_OPTIONS opts;
    ULONG_PTR written = 0;
    NTSTATUS st;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!c->hwReady || c->spb == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    tx[0] = reg;
    tx[1] = (UCHAR)((val >> 8) & 0xFFu);
    tx[2] = (UCHAR)(val & 0xFFu);

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&memDesc, tx, sizeof(tx));
    WDF_REQUEST_SEND_OPTIONS_INIT(&opts, WDF_REQUEST_SEND_OPTION_TIMEOUT);
    opts.Timeout = WDF_REL_TIMEOUT_IN_MS(PIPAAMP_SPB_TIMEOUT_MS);

    st = WdfIoTargetSendWriteSynchronously(c->spb, NULL, &memDesc, NULL, &opts, &written);
    c->status.LastI2cStatus = (ULONG)st;
    return st;
}

static UCHAR PipaAmpCrc8Awinic(_In_reads_bytes_(len) const UCHAR *data, _In_ ULONG len)
{
    UCHAR crc = 0u;
    ULONG i;
    ULONG bit;

    for (i = 0u; i < len; i++) {
        crc = (UCHAR)(crc ^ data[i]);
        for (bit = 0u; bit < 8u; bit++) {
            if ((crc & 1u) != 0u) {
                crc = (UCHAR)((crc >> 1) ^ 0x8Cu);
            } else {
                crc = (UCHAR)(crc >> 1);
            }
        }
    }
    return crc;
}

static ULONG PipaAmpByteSum32(_In_reads_bytes_(len) const UCHAR *data, _In_ ULONG len)
{
    ULONG sum = 0u;
    ULONG i;

    for (i = 0u; i < len; i++) {
        sum += (ULONG)data[i];
    }
    return sum;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpReadFileAll(
    _In_ PCWSTR path,
    _Outptr_result_bytebuffer_(*lenOut) UCHAR **bufOut,
    _Out_ ULONG *lenOut
)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION fsi;
    HANDLE h = NULL;
    NTSTATUS st;
    UCHAR *buf = NULL;
    ULONG len = 0u;

    *bufOut = NULL;
    *lenOut = 0u;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    RtlInitUnicodeString(&us, path);
    InitializeObjectAttributes(&oa, &us, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    st = ZwCreateFile(
        &h,
        GENERIC_READ | SYNCHRONIZE,
        &oa,
        &iosb,
        NULL,
        FILE_ATTRIBUTE_NORMAL,
        FILE_SHARE_READ,
        FILE_OPEN,
        FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
        NULL,
        0u);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    RtlZeroMemory(&fsi, sizeof(fsi));
    st = ZwQueryInformationFile(h, &iosb, &fsi, sizeof(fsi), FileStandardInformation);
    if (NT_SUCCESS(st)) {
        if (fsi.EndOfFile.QuadPart <= 0 || fsi.EndOfFile.QuadPart > (LONGLONG)PIPAAMP_MAX_ACF_BYTES) {
            st = STATUS_INVALID_IMAGE_FORMAT;
        } else {
            len = fsi.EndOfFile.LowPart;
            buf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, len, PIPAAMP_POOL_TAG);
            if (buf == NULL) {
                st = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, len, NULL, NULL);
                if (NT_SUCCESS(st) && iosb.Information < len) {
                    st = STATUS_END_OF_FILE;
                }
                if (!NT_SUCCESS(st)) {
                    ExFreePoolWithTag(buf, PIPAAMP_POOL_TAG);
                    buf = NULL;
                }
            }
        }
    }

    ZwClose(h);

    if (NT_SUCCESS(st)) {
        *bufOut = buf;
        *lenOut = len;
    }
    return st;
}

static VOID PipaAmpProfileNameForAcfId(
    _In_ ULONG acfProfileId,
    _In_ BOOLEAN acfLoaded,
    _Out_writes_bytes_(nameCap) CHAR *nameOut,
    _In_ ULONG nameCap
)
{
    PCSTR label = NULL;

    if (nameCap == 0u) {
        return;
    }
    RtlZeroMemory(nameOut, nameCap);

    if (!acfLoaded) {
        label = "Fallback";
    } else {
        switch (acfProfileId) {
        case 0u:  label = "Music";      break;
        case 1u:  label = "Voice";      break;
        case 2u:  label = "VoIP";       break;
        case 3u:  label = "Ringtone";   break;
        case 4u:  label = "Headset";    break;
        case 5u:  label = "LowPower";   break;
        case 6u:  label = "Bypass";     break;
        case 7u:  label = "MMI / Flat"; break;
        case 8u:  label = "FM";         break;
        case 9u:  label = "Notify";     break;
        case 10u: label = "Voice / Rx"; break;
        default:  label = NULL;         break;
        }
    }

    if (label != NULL) {
        (VOID)RtlStringCbCopyA(nameOut, nameCap, label);
    } else {
        (VOID)RtlStringCbPrintfA(nameOut, nameCap, "Profile %lu", acfProfileId);
    }
}

/* Caller holds c->lock. */
static VOID PipaAmpFillProfileStateLocked(
    _In_ const DEV_CTX *c,
    _Out_ PPIPAAMP_PROFILE_STATE outState
)
{
    ULONG i;
    ULONG cnt = c->profileCount;
    BOOLEAN acfLoaded = (c->status.AcfLoaded != 0u) ? TRUE : FALSE;

    RtlZeroMemory(outState, sizeof(*outState));
    outState->StructSize = (ULONG)sizeof(PIPAAMP_PROFILE_STATE);

    if (cnt == 0u || cnt > PIPAAMP_MAX_PROFILES) {
        cnt = 1u;
    }
    outState->ProfileCount = cnt;
    outState->ActiveProfile = (c->activeProfile < cnt) ? c->activeProfile : 0u;
    outState->ActiveAcfProfileId = c->profileIds[outState->ActiveProfile];

    for (i = 0u; i < cnt; i++) {
        outState->ProfileIds[i] = c->profileIds[i];
        PipaAmpProfileNameForAcfId(
            c->profileIds[i],
            acfLoaded,
            outState->ProfileNames[i],
            PIPAAMP_PROFILE_NAME_LEN);
    }
}

static VOID PipaAmpDiscoverAcfProfiles(
    _In_reads_(ddeNum) const AW_ACF_DDE *ddes,
    _In_ ULONG ddeNum,
    _In_ ULONG channel,
    _In_ ULONG i2cAddr,
    _Out_writes_(PIPAAMP_MAX_PROFILES) ULONG *profileIdsOut,
    _Out_ ULONG *profileCountOut
)
{
    ULONG i;
    ULONG j;
    ULONG cnt = 0u;
    BOOLEAN hasSpecific = FALSE;

    RtlZeroMemory(profileIdsOut, sizeof(ULONG) * PIPAAMP_MAX_PROFILES);
    *profileCountOut = 0u;

    for (i = 0u; i < ddeNum; i++) {
        const AW_ACF_DDE *dde = &ddes[i];
        if (dde->DataType != AW_ACF_DATA_TYPE_REG) {
            continue;
        }
        if ((dde->DevAddr != 0xFFFFu && (ULONG)dde->DevAddr == i2cAddr) ||
            (ULONG)dde->DevIndex == channel) {
            hasSpecific = TRUE;
            break;
        }
    }

    for (i = 0u; i < ddeNum && cnt < PIPAAMP_MAX_PROFILES; i++) {
        const AW_ACF_DDE *dde = &ddes[i];
        ULONG prof;
        BOOLEAN dup = FALSE;
        BOOLEAN match;

        if (dde->DataType != AW_ACF_DATA_TYPE_REG) {
            continue;
        }
        if (hasSpecific) {
            match = ((dde->DevAddr != 0xFFFFu && (ULONG)dde->DevAddr == i2cAddr) ||
                     (ULONG)dde->DevIndex == channel) ? TRUE : FALSE;
        } else {
            match = (dde->DevIndex == 0u) ? TRUE : FALSE;
        }
        if (!match) {
            continue;
        }

        prof = (ULONG)dde->Profile;
        for (j = 0u; j < cnt; j++) {
            if (profileIdsOut[j] == prof) {
                dup = TRUE;
                break;
            }
        }
        if (!dup) {
            profileIdsOut[cnt++] = prof;
        }
    }

    /* Sort ascending (keeping AW_ACF_PROFILE_MUSIC = 0 at index 0 if present). */
    for (i = 0u; i < cnt; i++) {
        for (j = i + 1u; j < cnt; j++) {
            if (profileIdsOut[j] < profileIdsOut[i]) {
                ULONG tmp = profileIdsOut[i];
                profileIdsOut[i] = profileIdsOut[j];
                profileIdsOut[j] = tmp;
            }
        }
    }

    *profileCountOut = cnt;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static BOOLEAN PipaAmpLoadAcfRegsForProfile(
    _In_ ULONG channel,
    _In_ ULONG i2cAddr,
    _In_ USHORT targetProfileId,
    _Out_writes_(AW_ACF_MAX_REGS) AW_ACF_REG_ENTRY *regsOut,
    _Out_ ULONG *regCountOut,
    _Out_writes_opt_(PIPAAMP_MAX_PROFILES) ULONG *profileIdsOut,
    _Out_opt_ ULONG *profileCountOut
)
{
    UCHAR *raw = NULL;
    ULONG rawLen = 0u;
    NTSTATUS st;
    const AW_ACF_HDR *hdr;
    const AW_ACF_DDE *ddes;
    const AW_ACF_DDE *chosen = NULL;
    const AW_ACF_DDE *fallbackZero = NULL;
    ULONG ddeTableBytes;
    ULONG i;
    const UCHAR *chunk;
    const AW_BIN_HDR *binHdr;
    UCHAR calcCrc8;
    ULONG calcSum;
    ULONG regBytes;
    const AW_ACF_REG_ENTRY *srcRegs;

    *regCountOut = 0u;
    if (profileIdsOut != NULL) {
        RtlZeroMemory(profileIdsOut, sizeof(ULONG) * PIPAAMP_MAX_PROFILES);
    }
    if (profileCountOut != NULL) {
        *profileCountOut = 0u;
    }

    st = PipaAmpReadFileAll(AW_ACF_FILE_PATH, &raw, &rawLen);
    if (!NT_SUCCESS(st) || raw == NULL) {
        LOG("ACF load %ws skipped st=0x%08lX (using fallback init)", AW_ACF_FILE_PATH, (ULONG)st);
        return FALSE;
    }

    if (rawLen < sizeof(AW_ACF_HDR)) {
        LOG("ACF too small (%lu bytes)", rawLen);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    hdr = (const AW_ACF_HDR *)raw;
    if (hdr->MagicId != AW_ACF_MAGIC_ID ||
        hdr->HdrSize < sizeof(AW_ACF_HDR) ||
        hdr->HdrSize >= rawLen ||
        hdr->DdeNum == 0u ||
        hdr->DdeNum > AW_ACF_MAX_DDE_NUM) {
        LOG("ACF bad header magic=0x%08lX hdrSize=%lu ddeNum=%lu",
            hdr->MagicId, hdr->HdrSize, hdr->DdeNum);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    ddeTableBytes = hdr->DdeNum * (ULONG)sizeof(AW_ACF_DDE);
    if (ddeTableBytes > rawLen - hdr->HdrSize) {
        LOG("ACF DDE table overflows file");
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    ddes = (const AW_ACF_DDE *)(raw + hdr->HdrSize);
    if (profileIdsOut != NULL && profileCountOut != NULL) {
        PipaAmpDiscoverAcfProfiles(ddes, hdr->DdeNum, channel, i2cAddr, profileIdsOut, profileCountOut);
    }

    for (i = 0u; i < hdr->DdeNum; i++) {
        const AW_ACF_DDE *dde = &ddes[i];
        if (dde->DataType != AW_ACF_DATA_TYPE_REG || dde->Profile != targetProfileId) {
            continue;
        }
        if (dde->DevAddr != 0xFFFFu && (ULONG)dde->DevAddr == i2cAddr) {
            chosen = dde;
            break;
        }
        if ((ULONG)dde->DevIndex == channel) {
            chosen = dde;
            break;
        }
        if (dde->DevIndex == 0u && fallbackZero == NULL) {
            fallbackZero = dde;
        }
    }

    if (chosen == NULL) {
        chosen = fallbackZero;
    }
    if (chosen == NULL) {
        LOG("ACF has no matching REG DDE for ch=%lu prof=%lu", channel, (ULONG)targetProfileId);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    if (chosen->DataOffset >= rawLen ||
        chosen->DataSize < sizeof(AW_BIN_HDR) ||
        chosen->DataSize > rawLen - chosen->DataOffset) {
        LOG("ACF DDE bounds invalid (off=0x%lX size=%lu len=%lu)",
            chosen->DataOffset, chosen->DataSize, rawLen);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    chunk = raw + chosen->DataOffset;
    calcCrc8 = PipaAmpCrc8Awinic(chunk, chosen->DataSize);
    if (calcCrc8 != (UCHAR)(chosen->DataCrc & 0xFFu)) {
        LOG("ACF chunk CRC-8 mismatch calc=0x%02lX expect=0x%02lX",
            (ULONG)calcCrc8, chosen->DataCrc & 0xFFu);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    binHdr = (const AW_BIN_HDR *)chunk;
    calcSum = PipaAmpByteSum32(chunk + sizeof(ULONG), chosen->DataSize - (ULONG)sizeof(ULONG));
    if (calcSum != binHdr->CheckSum) {
        LOG("ACF chunk sum mismatch calc=0x%08lX expect=0x%08lX", calcSum, binHdr->CheckSum);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    if (!PipaAmpAsciiStartsWith(binHdr->ChipType, (ULONG)sizeof(binHdr->ChipType), "AW882") ||
        binHdr->RegByteLen != 2u ||
        binHdr->DataByteLen != 2u ||
        binHdr->RegNum == 0u ||
        binHdr->RegNum > AW_ACF_MAX_REGS) {
        LOG("ACF chunk metadata unsupported (regNum=%lu rlen=%lu dlen=%lu)",
            binHdr->RegNum, binHdr->RegByteLen, binHdr->DataByteLen);
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    regBytes = binHdr->RegNum * (ULONG)sizeof(AW_ACF_REG_ENTRY);
    if (regBytes > chosen->DataSize - (ULONG)sizeof(AW_BIN_HDR)) {
        LOG("ACF reg table exceeds chunk bounds");
        ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
        return FALSE;
    }

    srcRegs = (const AW_ACF_REG_ENTRY *)(chunk + sizeof(AW_BIN_HDR));
    RtlCopyMemory(regsOut, srcRegs, regBytes);
    *regCountOut = binHdr->RegNum;

    ExFreePoolWithTag(raw, PIPAAMP_POOL_TAG);
    LOG("ACF validated ch=%lu devIdx=%lu prof=%lu regs=%lu",
        channel, (ULONG)chosen->DevIndex, (ULONG)chosen->Profile, *regCountOut);
    return TRUE;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpRefreshRegsLocked(_In_ PDEV_CTX c)
{
    NTSTATUS st;
    USHORT sysSt = 0u;
    USHORT intSt = 0u;
    USHORT sysCtrl = 0u;
    USHORT sysCtrl2 = 0u;
    USHORT i2s1 = 0u;
    USHORT i2s2 = 0u;

    st = PipaAmpReadReg16(c, AW_REG_SYSST, &sysSt);
    if (!NT_SUCCESS(st)) {
        return st;
    }
    (VOID)PipaAmpReadReg16(c, AW_REG_SYSINT, &intSt);
    (VOID)PipaAmpReadReg16(c, AW_REG_SYSCTRL, &sysCtrl);
    (VOID)PipaAmpReadReg16(c, AW_REG_SYSCTRL2, &sysCtrl2);
    (VOID)PipaAmpReadReg16(c, AW_REG_I2SCTRL1, &i2s1);
    (VOID)PipaAmpReadReg16(c, AW_REG_I2SCTRL2, &i2s2);

    c->status.SysSt = (ULONG)sysSt;
    c->status.IntStatus = (ULONG)intSt;
    c->status.SysCtrl = (ULONG)sysCtrl;
    c->status.SysCtrl2 = (ULONG)sysCtrl2;
    c->status.I2sCtrl1 = (ULONG)i2s1;
    c->status.I2sCtrl2 = (ULONG)i2s2;
    c->status.CurrentVolAtten = (ULONG)(sysCtrl2 & AW_SYSCTRL2_VOL_MASK);
    c->status.IrqCount = (ULONG)InterlockedCompareExchange(&c->irqCount, 0, 0);

    if (c->status.AmpState != (ULONG)PIPAAMP_STATE_PROBE_FAILED &&
        c->status.AmpState != (ULONG)PIPAAMP_STATE_UNINITIALIZED) {
        BOOLEAN muted = ((sysCtrl & (AW_SYSCTRL_HMUTE | AW_SYSCTRL_AMPPD | AW_SYSCTRL_PWDN)) != 0u)
            ? TRUE : FALSE;
        c->status.Muted = muted ? 1u : 0u;
        c->status.AmpState = (ULONG)(muted ? PIPAAMP_STATE_MUTED : PIPAAMP_STATE_ACTIVE);
    }

    return STATUS_SUCCESS;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpSetMuteLocked(
    _In_ PDEV_CTX c,
    _In_ BOOLEAN mute,
    _In_ BOOLEAN updateRuntime
)
{
    NTSTATUS st;
    USHORT baseCtrl = c->activeSysCtrl;
    USHORT targetCtrl;
    const USHORT clearMask = (USHORT)(0xFFFFu & ~(AW_SYSCTRL_PWDN | AW_SYSCTRL_AMPPD | AW_SYSCTRL_HMUTE));

    if (baseCtrl == 0u) {
        baseCtrl = AW_SYSCTRL_DEFAULT_ACTIVE;
    }

    if (mute) {
        targetCtrl = (USHORT)(baseCtrl | AW_SYSCTRL_HMUTE | AW_SYSCTRL_AMPPD);
    } else {
        targetCtrl = (USHORT)((baseCtrl & clearMask) | AW_SYSCTRL_I2SEN);
    }

    st = PipaAmpWriteReg16(c, AW_REG_SYSCTRL, targetCtrl);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    if (updateRuntime) {
        c->userMuted = mute;
        c->hasRuntimeMute = TRUE;
        c->runtimeMuted = mute;
    }
    c->status.Muted = mute ? 1u : 0u;
    c->status.AmpState = (ULONG)(mute ? PIPAAMP_STATE_MUTED : PIPAAMP_STATE_ACTIVE);
    (VOID)PipaAmpRefreshRegsLocked(c);
    return STATUS_SUCCESS;
}

static USHORT PipaAmpApplySafeVolCap(_In_ USHORT reg05Val, _In_ ULONG minAtten)
{
    ULONG atten = (ULONG)(reg05Val & AW_SYSCTRL2_VOL_MASK);
    const USHORT keepMask = (USHORT)(0xFFFFu & ~AW_SYSCTRL2_VOL_MASK);

    if (minAtten > AW_SYSCTRL2_VOL_MASK) {
        minAtten = AW_SYSCTRL2_VOL_MASK;
    }
    if (atten < minAtten) {
        return (USHORT)((reg05Val & keepMask) | (USHORT)minAtten);
    }
    return reg05Val;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpSetVolumeLocked(_In_ PDEV_CTX c, _In_ ULONG volAtten)
{
    NTSTATUS st;
    USHORT curCtrl2 = 0u;
    USHORT newCtrl2;
    const USHORT keepMask = (USHORT)(0xFFFFu & ~AW_SYSCTRL2_VOL_MASK);

    if (volAtten < c->minVolAtten) {
        volAtten = c->minVolAtten;
    }
    if (volAtten > AW_SYSCTRL2_VOL_MASK) {
        volAtten = AW_SYSCTRL2_VOL_MASK;
    }

    st = PipaAmpReadReg16(c, AW_REG_SYSCTRL2, &curCtrl2);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    newCtrl2 = (USHORT)((curCtrl2 & keepMask) | (USHORT)volAtten);
    st = PipaAmpWriteReg16(c, AW_REG_SYSCTRL2, newCtrl2);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    c->hasRuntimeVol = TRUE;
    c->runtimeVolAtten = volAtten;
    c->status.SysCtrl2 = (ULONG)newCtrl2;
    c->status.CurrentVolAtten = volAtten;
    (VOID)PipaAmpRefreshRegsLocked(c);
    return STATUS_SUCCESS;
}

/* Decode AW88261 SYSST (0x01) and SYSINT (0x02) protection and clock fault flags. */
static ULONG PipaAmpDecodeFaults(
    _In_ USHORT sysSt,
    _In_ USHORT sysInt,
    _In_ USHORT sysCtrl,
    _In_ BOOLEAN shouldBeActive
)
{
    ULONG faults = 0u;

    if (((sysSt & (AW_SYSST_OVPS | AW_SYSST_OVP2S)) != 0u) ||
        ((sysInt & (AW_SYSINT_OVPI | AW_SYSINT_OVP2I)) != 0u)) {
        faults |= PIPAAMP_FAULT_OVP;
    }
    if (((sysSt & AW_SYSST_UVLS) != 0u) ||
        ((sysInt & AW_SYSINT_UVLI) != 0u)) {
        faults |= PIPAAMP_FAULT_UVLO;
    }
    if (((sysSt & AW_SYSST_OTHS) != 0u) ||
        ((sysInt & AW_SYSINT_OTHI) != 0u)) {
        faults |= PIPAAMP_FAULT_OTW;
    }
    if (((sysSt & AW_SYSST_OCDS) != 0u) ||
        ((sysInt & AW_SYSINT_OCDI) != 0u)) {
        faults |= PIPAAMP_FAULT_OCD;
    }
    if (((sysSt & AW_SYSST_BSTOCS) != 0u) ||
        ((sysInt & AW_SYSINT_BSTOCI) != 0u) ||
        (shouldBeActive && ((sysSt & AW_SYSST_CLKS) != 0u) &&
         ((sysSt & (AW_SYSST_BSTS | AW_SYSST_SWS)) != (AW_SYSST_BSTS | AW_SYSST_SWS)))) {
        faults |= PIPAAMP_FAULT_BOOST;
    }
    if (((sysSt & AW_SYSST_NOCLKS) != 0u) ||
        (((sysInt & AW_SYSINT_NOCLKI) != 0u) && ((sysSt & AW_SYSST_CLKS) == 0u))) {
        faults |= PIPAAMP_FAULT_NOCLK;
    }
    if (shouldBeActive &&
        ((sysCtrl & (AW_SYSCTRL_HMUTE | AW_SYSCTRL_AMPPD | AW_SYSCTRL_PWDN)) != 0u)) {
        faults |= PIPAAMP_FAULT_LATCHED_OFF;
    }

    return faults;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpApplyFallbackSequenceLocked(
    _In_ PDEV_CTX c,
    _In_ BOOLEAN shouldEnable,
    _Out_ ULONG *writesOut
)
{
    ULONG rxSlot = c->status.RxSlot & 0xFu;
    ULONG ch = c->status.Channel;
    USHORT i2sCtrl1 = (rxSlot == 0u) ? 0x34E8u : 0x38E8u;
    USHORT i2sCtrl2 = (USHORT)(0x3000u | (rxSlot << 8) | (rxSlot << 4) | rxSlot);
    USHORT i2sCtrl3 = ((ch & 1u) != 0u) ? 0x00F7u : 0x00F6u;
    USHORT sysCtrl2 = PipaAmpApplySafeVolCap(0x0011u, c->initVolAtten);
    static const AW_ACF_REG_ENTRY fallbackTable[] = {
        { AW_REG_SYSINTM,  0xFFFFu },
        { AW_REG_SYSCTRL2, 0x0011u },
        { AW_REG_I2SCTRL1, 0x34E8u },
        { AW_REG_I2SCTRL2, 0x3000u },
        { AW_REG_I2SCTRL3, 0x00F6u },
        { 0x09u,           0x626Du },
        { 0x0Au,           0x0964u },
        { 0x0Bu,           0x2590u },
        { 0x0Cu,           0x1C64u },
        { 0x10u,           0x5008u },
        { 0x11u,           0x1F20u },
        { 0x13u,           0x2102u },
        { 0x14u,           0xC003u },
        { 0x60u,           0x0FCDu },
        { 0x61u,           0x596Cu },
        { 0x62u,           0x4A40u }
    };
    ULONG i;
    ULONG count = 0u;
    NTSTATUS st;

    for (i = 0u; i < (ULONG)RTL_NUMBER_OF(fallbackTable); i++) {
        UCHAR reg = (UCHAR)(fallbackTable[i].Reg & 0xFFu);
        USHORT val = fallbackTable[i].Value;

        if (reg == AW_REG_SYSCTRL2) {
            val = sysCtrl2;
        } else if (reg == AW_REG_I2SCTRL1) {
            val = i2sCtrl1;
        } else if (reg == AW_REG_I2SCTRL2) {
            val = i2sCtrl2;
        } else if (reg == AW_REG_I2SCTRL3) {
            val = i2sCtrl3;
        }

        st = PipaAmpWriteReg16(c, reg, val);
        if (!NT_SUCCESS(st)) {
            *writesOut = count;
            return st;
        }
        count++;
    }

    c->activeSysCtrl = AW_SYSCTRL_DEFAULT_ACTIVE;
    st = PipaAmpSetMuteLocked(c, !shouldEnable, FALSE);
    if (NT_SUCCESS(st)) {
        count++;
    }
    *writesOut = count;
    return st;
}

/* Caller holds c->lock at PASSIVE_LEVEL. */
_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpApplyAcfRegsLocked(
    _In_ PDEV_CTX c,
    _In_reads_(acfCount) const AW_ACF_REG_ENTRY *acfRegs,
    _In_ ULONG acfCount,
    _In_ ULONG overrideRxSlot,
    _Out_ USHORT *acfSysCtrlOut,
    _Out_ ULONG *writesOut
)
{
    ULONG idx;
    ULONG writesDone = 0u;
    USHORT acfSysCtrl = AW_SYSCTRL_DEFAULT_ACTIVE;
    NTSTATUS st = STATUS_SUCCESS;

    for (idx = 0u; idx < acfCount; idx++) {
        USHORT rAddr = acfRegs[idx].Reg;
        USHORT rVal = acfRegs[idx].Value;

        if (rAddr > PIPAAMP_MAX_REG_ADDR) {
            continue;
        }
        if (rAddr == AW_REG_ID || rAddr == AW_REG_SYSST || rAddr == AW_REG_SYSINT) {
            continue;
        }
        if (rAddr == AW_REG_SYSCTRL) {
            acfSysCtrl = rVal;
            continue;
        }
        if (rAddr == AW_REG_SYSCTRL2) {
            rVal = PipaAmpApplySafeVolCap(rVal, c->initVolAtten);
        } else if (overrideRxSlot != 0u) {
            ULONG rxSlot = c->status.RxSlot & 0xFu;
            if (rAddr == AW_REG_I2SCTRL1) {
                rVal = (rxSlot == 0u) ? 0x34E8u : 0x38E8u;
            } else if (rAddr == AW_REG_I2SCTRL2) {
                rVal = (USHORT)(0x3000u | (rxSlot << 8) | (rxSlot << 4) | rxSlot);
            }
        }

        st = PipaAmpWriteReg16(c, (UCHAR)rAddr, rVal);
        if (!NT_SUCCESS(st)) {
            break;
        }
        writesDone++;
    }

    *acfSysCtrlOut = acfSysCtrl;
    *writesOut = writesDone;
    return st;
}

_IRQL_requires_max_(PASSIVE_LEVEL)
static NTSTATUS PipaAmpInitializeHardware(_In_ PDEV_CTX c)
{
    AW_ACF_REG_ENTRY *acfRegs;
    ULONG acfCount = 0u;
    BOOLEAN acfOk = FALSE;
    USHORT chipId = 0u;
    NTSTATUS st;
    ULONG enableAmp;
    ULONG initAtten;
    ULONG minAtten;
    ULONG overrideRxSlot;
    BOOLEAN shouldEnable;
    ULONG writesDone = 0u;
    USHORT acfSysCtrl = AW_SYSCTRL_DEFAULT_ACTIVE;
    ULONG discProfiles[PIPAAMP_MAX_PROFILES];
    ULONG discCount = 0u;
    ULONG targetProfIdx = 0u;
    USHORT targetAcfProfId = AW_ACF_PROFILE_MUSIC;
    ULONG savedActiveProfile = 0u;
    ULONG savedProfileCount = 1u;
    PIPAAMP_STATUS snap;

    RtlZeroMemory(discProfiles, sizeof(discProfiles));
    enableAmp = PipaAmpQueryRegDwordWithFallback(c->device, L"EnableSpeakerAmp", 1u);
    minAtten = PipaAmpQueryRegDwordWithFallback(c->device, L"MinVolAtten", AW_SAFE_INIT_VOL_ATTEN);
    if (minAtten > AW_SYSCTRL2_VOL_MASK) {
        minAtten = AW_SYSCTRL2_VOL_MASK;
    }
    initAtten = PipaAmpQueryRegDwordWithFallback(c->device, L"InitialVolAtten", minAtten);
    if (initAtten < minAtten) {
        initAtten = minAtten;
    }
    if (initAtten > AW_SYSCTRL2_VOL_MASK) {
        initAtten = AW_SYSCTRL2_VOL_MASK;
    }
    overrideRxSlot = PipaAmpQueryRegDwordWithFallback(c->device, L"OverrideRxSlotFromAcpi", 0u);

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->hasRuntimeProfile && c->activeProfile < c->profileCount && c->profileCount <= PIPAAMP_MAX_PROFILES) {
        targetProfIdx = c->activeProfile;
        targetAcfProfId = (USHORT)c->profileIds[targetProfIdx];
    }
    WdfWaitLockRelease(c->lock);

    /* Load and verify ACF file outside WDFWAITLOCK at PASSIVE_LEVEL */
    acfRegs = (AW_ACF_REG_ENTRY *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED,
        AW_ACF_MAX_REGS * sizeof(AW_ACF_REG_ENTRY),
        PIPAAMP_POOL_TAG);
    if (acfRegs != NULL) {
        acfOk = PipaAmpLoadAcfRegsForProfile(
            c->status.Channel,
            c->status.I2cAddr,
            targetAcfProfId,
            acfRegs,
            &acfCount,
            discProfiles,
            &discCount);
        if (!acfOk && targetAcfProfId != AW_ACF_PROFILE_MUSIC) {
            targetProfIdx = 0u;
            targetAcfProfId = AW_ACF_PROFILE_MUSIC;
            acfOk = PipaAmpLoadAcfRegsForProfile(
                c->status.Channel,
                c->status.I2cAddr,
                AW_ACF_PROFILE_MUSIC,
                acfRegs,
                &acfCount,
                discProfiles,
                &discCount);
        }
    }

    /* Pulse active-high hardware reset pin (LOW -> 2 ms -> HIGH -> 3 ms) */
    PipaAmpPulseReset(c, FALSE);

    WdfWaitLockAcquire(c->lock, NULL);

    if (!c->hwReady || c->spb == NULL) {
        WdfWaitLockRelease(c->lock);
        if (acfRegs != NULL) {
            ExFreePoolWithTag(acfRegs, PIPAAMP_POOL_TAG);
        }
        return STATUS_DEVICE_NOT_READY;
    }

    c->status.EnableSpeakerAmp = (enableAmp != 0u) ? 1u : 0u;
    c->minVolAtten = minAtten;
    c->status.MinVolAtten = minAtten;
    c->initVolAtten = initAtten;
    if (c->status.EnableSpeakerAmp == 0u) {
        c->userMuted = TRUE;
    } else if (c->hasRuntimeMute) {
        c->userMuted = c->runtimeMuted;
    } else {
        c->userMuted = FALSE;
    }
    shouldEnable = !c->userMuted;

    st = PipaAmpReadReg16(c, AW_REG_ID, &chipId);
    if ((!NT_SUCCESS(st) || chipId == 0u || chipId == 0xFFFFu) && c->gpioTarget != NULL) {
        /* Retry with direct SM8250 TLMM reset pulse if GpioIo left pin unconfigured */
        WdfWaitLockRelease(c->lock);
        PipaAmpPulseReset(c, TRUE);
        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || c->spb == NULL) {
            WdfWaitLockRelease(c->lock);
            if (acfRegs != NULL) {
                ExFreePoolWithTag(acfRegs, PIPAAMP_POOL_TAG);
            }
            return STATUS_DEVICE_NOT_READY;
        }
        st = PipaAmpReadReg16(c, AW_REG_ID, &chipId);
    }

    if (!NT_SUCCESS(st) || chipId == 0u || chipId == 0xFFFFu) {
        c->status.ChipId = (ULONG)chipId;
        c->status.AcfLoaded = 0u;
        c->status.AcfRegCount = 0u;
        c->status.AmpState = (ULONG)PIPAAMP_STATE_PROBE_FAILED;
        c->status.Muted = 1u;
        snap = c->status;
        WdfWaitLockRelease(c->lock);

        if (acfRegs != NULL) {
            ExFreePoolWithTag(acfRegs, PIPAAMP_POOL_TAG);
        }
        PipaAmpSaveTelemetryRegistry(c->device, &snap);
        LOG("UID=%lu probe ID failed addr=0x%02lX id=0x%04lX st=0x%08lX",
            snap.Uid, snap.I2cAddr, snap.ChipId, (ULONG)st);
        return NT_SUCCESS(st) ? STATUS_DEVICE_NOT_CONNECTED : st;
    }

    c->status.ChipId = (ULONG)chipId;
    if (chipId != AW_CHIP_ID_2013 && chipId != AW_CHIP_ID_2113) {
        LOG("UID=%lu unexpected chip ID 0x%04lX (continuing)", c->status.Uid, (ULONG)chipId);
    }

    /* Software reset before programming register bank */
    (VOID)PipaAmpWriteReg16(c, AW_REG_ID, AW_SOFT_RESET_VALUE);
    PipaAmpSleepMs(2u);

    if (acfOk && acfCount > 0u && acfRegs != NULL) {
        st = PipaAmpApplyAcfRegsLocked(c, acfRegs, acfCount, overrideRxSlot, &acfSysCtrl, &writesDone);
        if (NT_SUCCESS(st)) {
            c->activeSysCtrl = acfSysCtrl;
            st = PipaAmpSetMuteLocked(c, !shouldEnable, FALSE);
            if (NT_SUCCESS(st)) {
                writesDone++;
            }
            c->status.AcfLoaded = NT_SUCCESS(st) ? 1u : 0u;
        } else {
            c->status.AcfLoaded = 0u;
        }
    } else {
        c->status.AcfLoaded = 0u;
        st = PipaAmpApplyFallbackSequenceLocked(c, shouldEnable, &writesDone);
    }

    if (c->status.AcfLoaded != 0u && discCount > 0u) {
        ULONG pIdx;
        if (discCount > PIPAAMP_MAX_PROFILES) {
            discCount = PIPAAMP_MAX_PROFILES;
        }
        c->profileCount = discCount;
        RtlCopyMemory(c->profileIds, discProfiles, discCount * sizeof(ULONG));
        c->activeProfile = 0u;
        for (pIdx = 0u; pIdx < discCount; pIdx++) {
            if (c->profileIds[pIdx] == (ULONG)targetAcfProfId) {
                c->activeProfile = pIdx;
                break;
            }
        }
    } else {
        c->profileCount = 1u;
        RtlZeroMemory(c->profileIds, sizeof(c->profileIds));
        c->profileIds[0] = AW_ACF_PROFILE_MUSIC;
        c->activeProfile = 0u;
    }

    c->status.AcfRegCount = writesDone;
    if (NT_SUCCESS(st)) {
        if (c->hasRuntimeVol) {
            (VOID)PipaAmpSetVolumeLocked(c, c->runtimeVolAtten);
        }
        PipaAmpSleepMs(2u);
        (VOID)PipaAmpRefreshRegsLocked(c);
    } else {
        c->status.AmpState = (ULONG)PIPAAMP_STATE_PROBE_FAILED;
        c->status.Muted = 1u;
    }

    savedActiveProfile = c->activeProfile;
    savedProfileCount = c->profileCount;
    snap = c->status;
    WdfWaitLockRelease(c->lock);

    if (acfRegs != NULL) {
        ExFreePoolWithTag(acfRegs, PIPAAMP_POOL_TAG);
    }

    PipaAmpSaveTelemetryRegistry(c->device, &snap);
    PipaAmpSaveServiceStatusRegistry(c->status.Uid, savedActiveProfile, savedProfileCount);
    LOG("init UID=%lu ch=%lu slot=%lu gpio=%lu addr=0x%02lX id=0x%04lX acf=%lu prof=%lu/%lu writes=%lu state=%lu vol=0x%03lX rec=%lu sysst=0x%04lX sysint=0x%04lX st=0x%08lX",
        snap.Uid, snap.Channel, snap.RxSlot, snap.ResetGpio, snap.I2cAddr,
        snap.ChipId, snap.AcfLoaded, savedActiveProfile, savedProfileCount, snap.AcfRegCount, snap.AmpState,
        snap.CurrentVolAtten, snap.FaultRecoveries,
        snap.SysSt, snap.IntStatus, (ULONG)st);

    return st;
}

_Use_decl_annotations_
NTSTATUS DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;

    WDF_DRIVER_CONFIG_INIT(&cfg, PipaAmpDeviceAdd);
    return WdfDriverCreate(drv, path, WDF_NO_OBJECT_ATTRIBUTES, &cfg, WDF_NO_HANDLE);
}

_Use_decl_annotations_
NTSTATUS PipaAmpDeviceAdd(WDFDRIVER drv, PWDFDEVICE_INIT init)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES devAttrs;
    WDF_OBJECT_ATTRIBUTES objAttrs;
    WDF_IO_QUEUE_CONFIG qc;
    WDFDEVICE dev;
    PDEV_CTX c;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(drv);

    WdfDeviceInitSetDeviceType(init, FILE_DEVICE_PIPAAMP);
    WdfDeviceInitSetIoType(init, WdfDeviceIoBuffered);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PipaAmpPrepareHardware;
    pnp.EvtDeviceReleaseHardware = PipaAmpReleaseHardware;
    pnp.EvtDeviceD0Entry = PipaAmpD0Entry;
    pnp.EvtDeviceD0Exit = PipaAmpD0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&devAttrs, DEV_CTX);
    devAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfDeviceCreate(&init, &devAttrs, &dev);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    c = GetCtx(dev);
    c->device = dev;
    c->initVolAtten = AW_SAFE_INIT_VOL_ATTEN;
    c->minVolAtten = AW_SAFE_INIT_VOL_ATTEN;
    c->activeSysCtrl = AW_SYSCTRL_DEFAULT_ACTIVE;
    c->activeProfile = 0u;
    c->profileCount = 1u;
    c->profileIds[0] = AW_ACF_PROFILE_MUSIC;
    c->status.StructSize = (ULONG)sizeof(PIPAAMP_STATUS);
    c->status.EnableSpeakerAmp = 1u;
    c->status.AmpState = (ULONG)PIPAAMP_STATE_UNINITIALIZED;
    c->status.Muted = 1u;
    c->status.MinVolAtten = AW_SAFE_INIT_VOL_ATTEN;

    WDF_OBJECT_ATTRIBUTES_INIT(&objAttrs);
    objAttrs.ParentObject = dev;
    st = WdfWaitLockCreate(&objAttrs, &c->lock);
    if (!NT_SUCCESS(st)) {
        LOG("WdfWaitLockCreate failed st=0x%08lX", (ULONG)st);
        return st;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qc, WdfIoQueueDispatchSequential);
    qc.EvtIoDeviceControl = PipaAmpEvtIoDeviceControl;
    WDF_OBJECT_ATTRIBUTES_INIT(&objAttrs);
    objAttrs.ExecutionLevel = WdfExecutionLevelPassive;
    st = WdfIoQueueCreate(dev, &qc, &objAttrs, WDF_NO_HANDLE);
    if (!NT_SUCCESS(st)) {
        LOG("WdfIoQueueCreate failed st=0x%08lX", (ULONG)st);
        return st;
    }

    PipaAmpApplyUidAndDefaults(dev, c, FALSE);
    PipaAmpEnsureSymLink(dev, c);

    st = WdfDeviceCreateDeviceInterface(dev, &PIPAAMP_GUID_DEVINTERFACE, NULL);
    if (!NT_SUCCESS(st)) {
        LOG("WdfDeviceCreateDeviceInterface failed st=0x%08lX", (ULONG)st);
    }

    {
        /* WdfInterruptCreate is deferred to PipaAmpPrepareHardware (explicit raw/translated, opt-in via EnableGpioIrq):
         * a DeviceAdd-time create auto-binds the qcgpio GpioInt and fails power-up with 0xC000009E. */
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaAmpPrepareHardware(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    ULONG i;
    ULONG count;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqRaw = NULL;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR irqXl = NULL;
    NTSTATUS st;
    WDF_OBJECT_ATTRIBUTES oa;
    WDF_IO_TARGET_OPEN_PARAMS op;
    UNICODE_STRING path;
    DECLARE_UNICODE_STRING_SIZE(i2cPathBuf, RESOURCE_HUB_PATH_SIZE);
    DECLARE_UNICODE_STRING_SIZE(gpioPathBuf, RESOURCE_HUB_PATH_SIZE);

    c->haveI2cConn = FALSE;
    c->haveGpioConn = FALSE;
    c->irqConnected = FALSE;

    count = WdfCmResourceListGetCount(xl);
    for (i = 0u; i < count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(xl, i);
        if (r->Type == CmResourceTypeConnection &&
            r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_SERIAL &&
            r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_SERIAL_I2C &&
            !c->haveI2cConn) {
            c->i2cConn.LowPart = r->u.Connection.IdLowPart;
            c->i2cConn.HighPart = r->u.Connection.IdHighPart;
            c->haveI2cConn = TRUE;
        } else if (r->Type == CmResourceTypeConnection &&
                   r->u.Connection.Class == CM_RESOURCE_CONNECTION_CLASS_GPIO &&
                   r->u.Connection.Type == CM_RESOURCE_CONNECTION_TYPE_GPIO_IO &&
                   !c->haveGpioConn) {
            c->gpioConn.LowPart = r->u.Connection.IdLowPart;
            c->gpioConn.HighPart = r->u.Connection.IdHighPart;
            c->haveGpioConn = TRUE;
        } else if (r->Type == CmResourceTypeInterrupt && irqXl == NULL) {
            irqXl = r;
            irqRaw = WdfCmResourceListGetDescriptor(raw, i);
        }
    }

    if (!c->haveI2cConn) {
        LOG("no I2C SPB connection resource");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    PipaAmpApplyUidAndDefaults(dev, c, TRUE);
    PipaAmpEnsureSymLink(dev, c);

    st = RESOURCE_HUB_CREATE_PATH_FROM_ID(&i2cPathBuf, c->i2cConn.LowPart, c->i2cConn.HighPart);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    path = i2cPathBuf;
    WDF_OBJECT_ATTRIBUTES_INIT(&oa);
    oa.ParentObject = dev;
    st = WdfIoTargetCreate(dev, &oa, &c->spb);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&op, &path, GENERIC_READ | GENERIC_WRITE);
    st = WdfIoTargetOpen(c->spb, &op);
    LOG("UID=%lu open SPB target st=0x%08lX", c->status.Uid, (ULONG)st);
    if (!NT_SUCCESS(st)) {
        WdfObjectDelete(c->spb);
        c->spb = NULL;
        return st;
    }

    if (c->haveGpioConn) {
        st = RESOURCE_HUB_CREATE_PATH_FROM_ID(&gpioPathBuf, c->gpioConn.LowPart, c->gpioConn.HighPart);
        if (NT_SUCCESS(st)) {
            UNICODE_STRING gpioPath;

            gpioPath = gpioPathBuf;
            WDF_OBJECT_ATTRIBUTES_INIT(&oa);
            oa.ParentObject = dev;
            st = WdfIoTargetCreate(dev, &oa, &c->gpioTarget);
            if (NT_SUCCESS(st)) {
                WDF_IO_TARGET_OPEN_PARAMS_INIT_OPEN_BY_NAME(&op, &gpioPath, GENERIC_READ | GENERIC_WRITE);
                st = WdfIoTargetOpen(c->gpioTarget, &op);
                if (!NT_SUCCESS(st)) {
                    LOG("open GpioIo failed st=0x%08lX; using TLMM direct reset", (ULONG)st);
                    WdfObjectDelete(c->gpioTarget);
                    c->gpioTarget = NULL;
                }
            }
        }
    }

    if (irqXl != NULL && irqRaw != NULL) {
        ULONG enableGpioIrq = PipaAmpQueryRegDwordWithFallback(dev, L"EnableGpioIrq", 0u);
        if (enableGpioIrq == 0u) {
            LOG("UID=%lu GpioInt skipped by default (EnableGpioIrq=0); irqConnected=FALSE", c->status.Uid);
        } else if (c->interrupt != NULL) {
            c->irqConnected = TRUE;
            LOG("UID=%lu bound IRQ vec=0x%lX", c->status.Uid, irqXl->u.Interrupt.Vector);
        } else {
            WDF_INTERRUPT_CONFIG ic;
            WDF_INTERRUPT_CONFIG_INIT(&ic, PipaAmpEvtInterruptIsr, NULL);
            ic.InterruptRaw = irqRaw;
            ic.InterruptTranslated = irqXl;
            ic.AutomaticSerialization = FALSE;
            ic.PassiveHandling = TRUE;
            ic.EvtInterruptWorkItem = PipaAmpEvtInterruptWorkItem;
            st = WdfInterruptCreate(dev, &ic, WDF_NO_OBJECT_ATTRIBUTES, &c->interrupt);
            if (NT_SUCCESS(st)) {
                c->irqConnected = TRUE;
                LOG("UID=%lu connected IRQ vec=0x%lX", c->status.Uid, irqXl->u.Interrupt.Vector);
            } else {
                c->interrupt = NULL;
                LOG("UID=%lu WdfInterruptCreate failed st=0x%08lX", c->status.Uid, (ULONG)st);
            }
        }
    } else {
        c->irqConnected = FALSE;
    }

    WdfWaitLockAcquire(c->lock, NULL);
    c->hwReady = TRUE;
    WdfWaitLockRelease(c->lock);

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaAmpReleaseHardware(WDFDEVICE dev, WDFCMRESLIST xl)
{
    PDEV_CTX c = GetCtx(dev);
    WDFIOTARGET spb;
    WDFIOTARGET gpio;

    UNREFERENCED_PARAMETER(xl);

    WdfWaitLockAcquire(c->lock, NULL);
    c->hwReady = FALSE;
    spb = c->spb;
    c->spb = NULL;
    gpio = c->gpioTarget;
    c->gpioTarget = NULL;
    WdfWaitLockRelease(c->lock);

    if (spb != NULL) {
        WdfIoTargetClose(spb);
        WdfObjectDelete(spb);
    }
    if (gpio != NULL) {
        WdfIoTargetClose(gpio);
        WdfObjectDelete(gpio);
    }

    return STATUS_SUCCESS;
}

_Use_decl_annotations_
NTSTATUS PipaAmpD0Entry(WDFDEVICE dev, WDF_POWER_DEVICE_STATE prev)
{
    PDEV_CTX c = GetCtx(dev);

    UNREFERENCED_PARAMETER(prev);

    (VOID)PipaAmpInitializeHardware(c);
    return STATUS_SUCCESS; /* never fail D0 entry on I2C NACK so diagnostics stay readable */
}

_Use_decl_annotations_
NTSTATUS PipaAmpD0Exit(WDFDEVICE dev, WDF_POWER_DEVICE_STATE targetState)
{
    PDEV_CTX c = GetCtx(dev);

    UNREFERENCED_PARAMETER(targetState);

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->hwReady && c->spb != NULL && c->status.AmpState == (ULONG)PIPAAMP_STATE_ACTIVE) {
        (VOID)PipaAmpSetMuteLocked(c, TRUE, FALSE);
    }
    WdfWaitLockRelease(c->lock);

    return STATUS_SUCCESS;
}

/* Never perform SPB I2C here: may run at DIRQL when PassiveHandling fallback is active. */
_Use_decl_annotations_
BOOLEAN PipaAmpEvtInterruptIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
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
VOID PipaAmpEvtInterruptWorkItem(WDFINTERRUPT Interrupt, WDFOBJECT AssociatedObject)
{
    WDFDEVICE dev = WdfInterruptGetDevice(Interrupt);
    PDEV_CTX c = GetCtx(dev);
    PIPAAMP_STATUS snap;
    NTSTATUS st = STATUS_DEVICE_NOT_READY;
    NTSTATUS recSt = STATUS_SUCCESS;
    ULONG faults = 0u;
    BOOLEAN shouldBeActive = FALSE;
    BOOLEAN ampOff = FALSE;
    BOOLEAN elecFault = FALSE;
    BOOLEAN clockLatchedFault = FALSE;
    BOOLEAN needRecovery = FALSE;
    BOOLEAN doRecovery = FALSE;
    BOOLEAN rateLimited = FALSE;
    ULONGLONG now100ns = 0ULL;

    UNREFERENCED_PARAMETER(AssociatedObject);

    WdfWaitLockAcquire(c->lock, NULL);
    if (c->hwReady && c->spb != NULL) {
        st = PipaAmpRefreshRegsLocked(c);
        if (NT_SUCCESS(st)) {
            USHORT sysSt = (USHORT)(c->status.SysSt & 0xFFFFu);
            USHORT sysInt = (USHORT)(c->status.IntStatus & 0xFFFFu);
            USHORT sysCtrl = (USHORT)(c->status.SysCtrl & 0xFFFFu);

            shouldBeActive = (c->status.EnableSpeakerAmp != 0u && !c->userMuted) ? TRUE : FALSE;
            faults = PipaAmpDecodeFaults(sysSt, sysInt, sysCtrl, shouldBeActive);
            ampOff = ((sysCtrl & (AW_SYSCTRL_HMUTE | AW_SYSCTRL_AMPPD | AW_SYSCTRL_PWDN)) != 0u ||
                      ((sysSt & AW_SYSST_SWS) == 0u)) ? TRUE : FALSE;
            elecFault = ((faults & (PIPAAMP_FAULT_OVP | PIPAAMP_FAULT_UVLO | PIPAAMP_FAULT_OTW |
                                    PIPAAMP_FAULT_OCD | PIPAAMP_FAULT_BOOST)) != 0u) ? TRUE : FALSE;
            clockLatchedFault = ((faults & PIPAAMP_FAULT_NOCLK) != 0u &&
                                 ((sysCtrl & (AW_SYSCTRL_HMUTE | AW_SYSCTRL_AMPPD | AW_SYSCTRL_PWDN)) != 0u ||
                                  (sysInt & AW_SYSINT_NOCLKI) != 0u)) ? TRUE : FALSE;
            needRecovery = (shouldBeActive && ampOff &&
                            (elecFault || clockLatchedFault ||
                             ((faults & PIPAAMP_FAULT_LATCHED_OFF) != 0u && sysInt != 0u)))
                ? TRUE : FALSE;

            if (needRecovery) {
                now100ns = KeQueryInterruptTime();
                if (!c->hasFaultRecoveryTime ||
                    (now100ns - c->lastFaultRecovery100ns) >= AW_FAULT_RECOVERY_INTERVAL_100NS) {
                    c->hasFaultRecoveryTime = TRUE;
                    c->lastFaultRecovery100ns = now100ns;
                    c->status.FaultRecoveries++;
                    doRecovery = TRUE;
                } else {
                    rateLimited = TRUE;
                }
            }
        }
    }
    snap = c->status;
    WdfWaitLockRelease(c->lock);

    if (NT_SUCCESS(st)) {
        PipaAmpSaveTelemetryRegistry(dev, &snap);
        LOG("UID=%lu IRQ #%lu sysst=0x%04lX sysint=0x%04lX faults=0x%02lX [ovp=%lu uvlo=%lu otw=%lu ocd=%lu bst=%lu noclk=%lu latch=%lu] rec=%lu",
            snap.Uid,
            snap.IrqCount,
            snap.SysSt,
            snap.IntStatus,
            faults,
            (ULONG)((faults & PIPAAMP_FAULT_OVP) ? 1u : 0u),
            (ULONG)((faults & PIPAAMP_FAULT_UVLO) ? 1u : 0u),
            (ULONG)((faults & PIPAAMP_FAULT_OTW) ? 1u : 0u),
            (ULONG)((faults & PIPAAMP_FAULT_OCD) ? 1u : 0u),
            (ULONG)((faults & PIPAAMP_FAULT_BOOST) ? 1u : 0u),
            (ULONG)((faults & PIPAAMP_FAULT_NOCLK) ? 1u : 0u),
            (ULONG)((faults & PIPAAMP_FAULT_LATCHED_OFF) ? 1u : 0u),
            snap.FaultRecoveries);

        if (rateLimited) {
            LOG("UID=%lu fault auto-recovery skipped (5s rate limit active)", snap.Uid);
        } else if (doRecovery && c->hwReady) {
            recSt = PipaAmpInitializeHardware(c);
            LOG("UID=%lu fault auto-recovery #%lu completed st=0x%08lX",
                snap.Uid, snap.FaultRecoveries, (ULONG)recSt);
        }
    }
}

_Use_decl_annotations_
VOID PipaAmpEvtIoDeviceControl(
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
    case IOCTL_PIPAAMP_GET_STATUS: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPAAMP_STATUS snap;

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_STATUS), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPAAMP_STATUS)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (c->hwReady && c->spb != NULL && c->status.ChipId != 0u && c->status.ChipId != 0xFFFFu) {
            (VOID)PipaAmpRefreshRegsLocked(c);
        }
        snap = c->status;
        WdfWaitLockRelease(c->lock);

        PipaAmpSaveTelemetryRegistry(dev, &snap);
        RtlCopyMemory(outBuf, &snap, sizeof(snap));
        info = sizeof(snap);
        st = STATUS_SUCCESS;
        break;
    }

    case IOCTL_PIPAAMP_SET_MUTE: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        BOOLEAN mute;
        PIPAAMP_STATUS snap;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        mute = (*(const ULONG *)inBuf != 0u) ? TRUE : FALSE;

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || c->spb == NULL) {
            st = STATUS_DEVICE_NOT_READY;
        } else if (c->status.ChipId == 0u || c->status.ChipId == 0xFFFFu) {
            st = STATUS_DEVICE_NOT_CONNECTED;
        } else if (!mute && c->status.EnableSpeakerAmp == 0u) {
            st = STATUS_ACCESS_DENIED;
        } else {
            st = PipaAmpSetMuteLocked(c, mute, TRUE);
        }
        snap = c->status;
        WdfWaitLockRelease(c->lock);

        PipaAmpSaveTelemetryRegistry(dev, &snap);
        if (NT_SUCCESS(st) && outputBufferLength >= sizeof(PIPAAMP_STATUS)) {
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_STATUS), &outBuf, &outLen)) &&
                outLen >= sizeof(PIPAAMP_STATUS)) {
                RtlCopyMemory(outBuf, &snap, sizeof(snap));
                info = sizeof(snap);
            }
        }
        LOG("IOCTL UID=%lu mute=%lu st=0x%08lX", snap.Uid, (ULONG)mute, (ULONG)st);
        break;
    }

    case IOCTL_PIPAAMP_REINIT: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPAAMP_STATUS snap;

        WdfWaitLockAcquire(c->lock, NULL);
        c->hasRuntimeVol = FALSE;
        c->hasRuntimeMute = FALSE;
        c->runtimeMuted = FALSE;
        c->hasRuntimeProfile = FALSE;
        WdfWaitLockRelease(c->lock);

        st = PipaAmpInitializeHardware(c);
        WdfWaitLockAcquire(c->lock, NULL);
        snap = c->status;
        WdfWaitLockRelease(c->lock);

        if (outputBufferLength >= sizeof(PIPAAMP_STATUS)) {
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_STATUS), &outBuf, &outLen)) &&
                outLen >= sizeof(PIPAAMP_STATUS)) {
                RtlCopyMemory(outBuf, &snap, sizeof(snap));
                info = sizeof(snap);
            }
        }
        break;
    }

    case IOCTL_PIPAAMP_SET_VOLUME: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        ULONG reqVol = 0u;
        ULONG clampedVol = 0u;
        PIPAAMP_STATUS snap;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        reqVol = *(const ULONG *)inBuf;

        WdfWaitLockAcquire(c->lock, NULL);
        clampedVol = reqVol;
        if (clampedVol < c->minVolAtten) {
            clampedVol = c->minVolAtten;
        }
        if (clampedVol > AW_SYSCTRL2_VOL_MASK) {
            clampedVol = AW_SYSCTRL2_VOL_MASK;
        }
        if (!c->hwReady || c->spb == NULL) {
            st = STATUS_DEVICE_NOT_READY;
        } else if (c->status.ChipId == 0u || c->status.ChipId == 0xFFFFu) {
            st = STATUS_DEVICE_NOT_CONNECTED;
        } else {
            st = PipaAmpSetVolumeLocked(c, clampedVol);
        }
        snap = c->status;
        WdfWaitLockRelease(c->lock);

        PipaAmpSaveTelemetryRegistry(dev, &snap);
        if (NT_SUCCESS(st) && outputBufferLength >= sizeof(PIPAAMP_STATUS)) {
            if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_STATUS), &outBuf, &outLen)) &&
                outLen >= sizeof(PIPAAMP_STATUS)) {
                RtlCopyMemory(outBuf, &snap, sizeof(snap));
                info = sizeof(snap);
            }
        }
        LOG("IOCTL UID=%lu set_vol req=0x%04lX min=0x%04lX clamped=0x%04lX cur=0x%04lX st=0x%08lX",
            snap.Uid, reqVol, snap.MinVolAtten, clampedVol, snap.CurrentVolAtten, (ULONG)st);
        break;
    }

    case IOCTL_PIPAAMP_GET_VOLUME: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPAAMP_VOLUME_STATE volState;

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_VOLUME_STATE), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPAAMP_VOLUME_STATE)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        RtlZeroMemory(&volState, sizeof(volState));
        volState.StructSize = (ULONG)sizeof(PIPAAMP_VOLUME_STATE);
        volState.MaxVolAtten = PIPAAMP_VOL_MAX_ATTEN;

        WdfWaitLockAcquire(c->lock, NULL);
        if (c->hwReady && c->spb != NULL && c->status.ChipId != 0u && c->status.ChipId != 0xFFFFu) {
            (VOID)PipaAmpRefreshRegsLocked(c);
        }
        volState.CurrentVolAtten = c->status.CurrentVolAtten;
        volState.MinVolAtten = c->minVolAtten;
        volState.Muted = c->status.Muted;
        volState.EnableSpeakerAmp = c->status.EnableSpeakerAmp;
        WdfWaitLockRelease(c->lock);

        RtlCopyMemory(outBuf, &volState, sizeof(volState));
        info = sizeof(volState);
        st = STATUS_SUCCESS;
        break;
    }

    case IOCTL_PIPAAMP_GET_PROFILE: {
        PVOID outBuf = NULL;
        size_t outLen = 0;
        PIPAAMP_PROFILE_STATE profState;

        st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_PROFILE_STATE), &outBuf, &outLen);
        if (!NT_SUCCESS(st) || outLen < sizeof(PIPAAMP_PROFILE_STATE)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        WdfWaitLockAcquire(c->lock, NULL);
        PipaAmpFillProfileStateLocked(c, &profState);
        WdfWaitLockRelease(c->lock);

        RtlCopyMemory(outBuf, &profState, sizeof(profState));
        info = sizeof(profState);
        st = STATUS_SUCCESS;
        break;
    }

    case IOCTL_PIPAAMP_SET_PROFILE: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        ULONG reqProf = 0u;
        USHORT targetAcfProfId = AW_ACF_PROFILE_MUSIC;
        ULONG channel = 0u;
        ULONG i2cAddr = 0u;
        BOOLEAN acfLoaded = FALSE;
        AW_ACF_REG_ENTRY *acfRegs = NULL;
        ULONG acfCount = 0u;
        ULONG overrideRxSlot;
        ULONG writesDone = 0u;
        USHORT acfSysCtrl = AW_SYSCTRL_DEFAULT_ACTIVE;
        BOOLEAN shouldEnable = FALSE;
        PIPAAMP_STATUS snap;
        PIPAAMP_PROFILE_STATE profState;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(ULONG), &inBuf, &inLen);
        if (!NT_SUCCESS(st) || inLen < sizeof(ULONG)) {
            if (NT_SUCCESS(st)) {
                st = STATUS_BUFFER_TOO_SMALL;
            }
            break;
        }

        reqProf = *(const ULONG *)inBuf;

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || c->spb == NULL) {
            st = STATUS_DEVICE_NOT_READY;
        } else if (c->status.ChipId == 0u || c->status.ChipId == 0xFFFFu) {
            st = STATUS_DEVICE_NOT_CONNECTED;
        } else if (c->profileCount == 0u || reqProf >= c->profileCount || reqProf >= PIPAAMP_MAX_PROFILES) {
            st = STATUS_INVALID_PARAMETER;
        } else {
            targetAcfProfId = (USHORT)c->profileIds[reqProf];
            channel = c->status.Channel;
            i2cAddr = c->status.I2cAddr;
            acfLoaded = (c->status.AcfLoaded != 0u) ? TRUE : FALSE;
            st = STATUS_SUCCESS;
        }
        WdfWaitLockRelease(c->lock);

        if (!NT_SUCCESS(st)) {
            break;
        }

        overrideRxSlot = PipaAmpQueryRegDwordWithFallback(dev, L"OverrideRxSlotFromAcpi", 0u);

        if (acfLoaded) {
            acfRegs = (AW_ACF_REG_ENTRY *)ExAllocatePool2(
                POOL_FLAG_NON_PAGED,
                AW_ACF_MAX_REGS * sizeof(AW_ACF_REG_ENTRY),
                PIPAAMP_POOL_TAG);
            if (acfRegs == NULL) {
                st = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
            if (!PipaAmpLoadAcfRegsForProfile(
                    channel, i2cAddr, targetAcfProfId, acfRegs, &acfCount, NULL, NULL) ||
                acfCount == 0u) {
                ExFreePoolWithTag(acfRegs, PIPAAMP_POOL_TAG);
                st = STATUS_DATA_ERROR;
                break;
            }
        }

        WdfWaitLockAcquire(c->lock, NULL);
        if (!c->hwReady || c->spb == NULL) {
            st = STATUS_DEVICE_NOT_READY;
        } else {
            shouldEnable = (c->status.EnableSpeakerAmp != 0u && !c->userMuted) ? TRUE : FALSE;

            /* Cleanly mute amp before reprogramming EQ/profile registers */
            (VOID)PipaAmpSetMuteLocked(c, TRUE, FALSE);

            if (acfLoaded && acfRegs != NULL && acfCount > 0u) {
                st = PipaAmpApplyAcfRegsLocked(
                    c, acfRegs, acfCount, overrideRxSlot, &acfSysCtrl, &writesDone);
                if (NT_SUCCESS(st)) {
                    c->activeSysCtrl = acfSysCtrl;
                }
            } else {
                st = PipaAmpApplyFallbackSequenceLocked(c, FALSE, &writesDone);
            }

            if (NT_SUCCESS(st)) {
                c->activeProfile = reqProf;
                c->hasRuntimeProfile = TRUE;
                c->status.AcfRegCount = writesDone;

                /* Restore safe volume attenuation (respecting MinVolAtten) before unmuting */
                if (c->hasRuntimeVol) {
                    (VOID)PipaAmpSetVolumeLocked(c, c->runtimeVolAtten);
                }

                /* Restore active/muted state respecting EnableSpeakerAmp and userMuted */
                st = PipaAmpSetMuteLocked(c, !shouldEnable, FALSE);
                if (NT_SUCCESS(st)) {
                    writesDone++;
                    c->status.AcfRegCount = writesDone;
                }
                PipaAmpSleepMs(2u);
                (VOID)PipaAmpRefreshRegsLocked(c);
            }
        }
        snap = c->status;
        PipaAmpFillProfileStateLocked(c, &profState);
        WdfWaitLockRelease(c->lock);

        if (acfRegs != NULL) {
            ExFreePoolWithTag(acfRegs, PIPAAMP_POOL_TAG);
        }

        if (NT_SUCCESS(st)) {
            PipaAmpSaveTelemetryRegistry(dev, &snap);
            PipaAmpSaveServiceStatusRegistry(c->status.Uid, profState.ActiveProfile, profState.ProfileCount);
            if (outputBufferLength >= sizeof(PIPAAMP_PROFILE_STATE)) {
                if (NT_SUCCESS(WdfRequestRetrieveOutputBuffer(
                        request, sizeof(PIPAAMP_PROFILE_STATE), &outBuf, &outLen)) &&
                    outLen >= sizeof(PIPAAMP_PROFILE_STATE)) {
                    RtlCopyMemory(outBuf, &profState, sizeof(profState));
                    info = sizeof(profState);
                }
            }
        }
        LOG("IOCTL UID=%lu set_profile idx=%lu/%lu acfId=%lu vol=0x%03lX muted=%lu st=0x%08lX",
            snap.Uid, profState.ActiveProfile, profState.ProfileCount, profState.ActiveAcfProfileId,
            snap.CurrentVolAtten, snap.Muted, (ULONG)st);
        break;
    }

    case IOCTL_PIPAAMP_READ_REG: {
        PVOID inBuf = NULL;
        PVOID outBuf = NULL;
        size_t inLen = 0;
        size_t outLen = 0;
        ULONG reg = 0u;
        USHORT val = 0u;
        BOOLEAN wantStructOut = (outputBufferLength >= sizeof(PIPAAMP_REG_IO)) ? TRUE : FALSE;

        st = WdfRequestRetrieveInputBuffer(request, sizeof(UCHAR), &inBuf, &inLen);
        if (!NT_SUCCESS(st)) {
            break;
        }
        if (inLen >= sizeof(ULONG)) {
            reg = *(const ULONG *)inBuf;
        } else {
            reg = (ULONG)(*(const UCHAR *)inBuf);
        }
        if (reg > PIPAAMP_MAX_REG_ADDR) {
            st = STATUS_INVALID_PARAMETER;
            break;
        }

        if (wantStructOut) {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(PIPAAMP_REG_IO), &outBuf, &outLen);
            if (!NT_SUCCESS(st) || outLen < sizeof(PIPAAMP_REG_IO)) {
                if (NT_SUCCESS(st)) {
                    st = STATUS_BUFFER_TOO_SMALL;
                }
                break;
            }
        } else {
            st = WdfRequestRetrieveOutputBuffer(request, sizeof(ULONG), &outBuf, &outLen);
            if (!NT_SUCCESS(st) || outLen < sizeof(ULONG)) {
                if (NT_SUCCESS(st)) {
                    st = STATUS_BUFFER_TOO_SMALL;
                }
                break;
            }
        }

        WdfWaitLockAcquire(c->lock, NULL);
        st = PipaAmpReadReg16(c, (UCHAR)reg, &val);
        WdfWaitLockRelease(c->lock);
        if (!NT_SUCCESS(st)) {
            break;
        }

        if (wantStructOut) {
            PPIPAAMP_REG_IO rsp = (PPIPAAMP_REG_IO)outBuf;
            rsp->Reg = reg;
            rsp->Value = (ULONG)val;
            info = sizeof(PIPAAMP_REG_IO);
        } else {
            *(ULONG *)outBuf = (ULONG)val;
            info = sizeof(ULONG);
        }
        break;
    }

    default:
        st = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    WdfRequestCompleteWithInformation(request, st, info);
}
