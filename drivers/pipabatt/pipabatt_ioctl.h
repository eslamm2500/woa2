/*
 * pipabatt_ioctl.h - Public device interface and buffered IOCTL contract for pipabatt.sys
 * (Xiaomi Pad 6 / pipa TI BQ25970 / Southchip SC8551 2:1 fast-charge pump & telemetry driver).
 *
 * Usable from both kernel-mode drivers (<ntddk.h>/<wdf.h>) and user-mode tools
 * (<windows.h> + <winioctl.h>).
 */
#ifndef PIPABATT_IOCTL_H
#define PIPABATT_IOCTL_H

#define PIPABATT_NT_DEVICE_SYMLINK      L"\\DosDevices\\PipaBatt"
#define PIPABATT_WIN32_DEVICE_PATH      L"\\\\.\\PipaBatt"

/* {B4772597-7069-4B74-9111-259750495041} */
#define GUID_DEVINTERFACE_PIPA_BATT_INIT \
    { 0xB4772597u, 0x7069u, 0x4B74u, { 0x91u, 0x11u, 0x25u, 0x97u, 0x50u, 0x49u, 0x50u, 0x41u } }

#ifdef DEFINE_GUID
DEFINE_GUID(GUID_DEVINTERFACE_PIPA_BATT,
    0xB4772597u, 0x7069u, 0x4B74u, 0x91u, 0x11u, 0x25u, 0x97u, 0x50u, 0x49u, 0x50u, 0x41u);
#endif

/* Default safety thresholds matching sm8250-xiaomi-pipa DTS (bq2597x-standalone@66) */
#define PIPABATT_DEFAULT_BAT_OVP_MV         4550u
#define PIPABATT_DEFAULT_BAT_OVP_ALARM_MV   4525u
#define PIPABATT_DEFAULT_BUS_OVP_MV         12000u
#define PIPABATT_DEFAULT_BUS_OVP_ALARM_MV   11000u
#define PIPABATT_DEFAULT_BUS_OCP_MA         3800u
#define PIPABATT_DEFAULT_BUS_OCP_ALARM_MA   3500u
#define PIPABATT_DEFAULT_DIE_THERM_C        145u
#define PIPABATT_DEFAULT_AC_OVP_V           14u
#define PIPABATT_DEFAULT_POLL_MS            2000u

/*
 * IOCTL_PIPABATT_GET_TELEMETRY
 *   Output: PIPABATT_TELEMETRY snapshot (live ADC, chip ID, faults/alerts, IRQ count, limits).
 */
#define IOCTL_PIPABATT_GET_TELEMETRY \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * IOCTL_PIPABATT_READ_REG
 *   Input:  PIPABATT_REG_ACCESS (or ULONG/UCHAR register address 0x00..0x3F).
 *   Output: PIPABATT_REG_ACCESS receiving Reg and Value (or single ULONG/UCHAR byte).
 */
#define IOCTL_PIPABATT_READ_REG \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)

/*
 * IOCTL_PIPABATT_SET_PUMP
 *   Input:  ULONG (0 = disable CHG_EN switching, non-zero = enable CHG_EN switching).
 *   Note:   Safe-by-default; runtime enable does not overwrite boot-time EnableFastChargePump=0.
 */
#define IOCTL_PIPABATT_SET_PUMP \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_PIPABATT_SET_LIMITS
 *   Input:  PIPABATT_LIMITS (mV / mA / degC / V OVP & OCP safety thresholds).
 *   Output: Optional PIPABATT_LIMITS receiving quantized hardware limits actually programmed.
 */
#define IOCTL_PIPABATT_SET_LIMITS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_PIPABATT_SET_CHARGE_LIMIT
 *   Input:  PIPABATT_CHARGE_LIMIT_REQ (or single ULONG LimitPct: 0=disabled, 50..100=limit%).
 *   Output: Optional PIPABATT_CHARGE_STATUS receiving active policy state.
 */
#define IOCTL_PIPABATT_SET_CHARGE_LIMIT \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/*
 * IOCTL_PIPABATT_GET_STATUS
 *   Output: PIPABATT_CHARGE_STATUS (active charge limit, policy state, SoC, temp, taper OCP).
 */
#define IOCTL_PIPABATT_GET_STATUS \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

#define PIPABATT_CHARGE_LIMIT_DISABLED      0u
#define PIPABATT_CHARGE_LIMIT_MIN_PCT       50u
#define PIPABATT_CHARGE_LIMIT_MAX_PCT       100u
#define PIPABATT_CHARGE_LIMIT_HYST_PCT      3u

/* Charging policy state values (PIPABATT_CHARGE_STATUS.PolicyState) */
#define PIPABATT_POLICY_NORMAL              0u
#define PIPABATT_POLICY_TAPER_SOC           1u  /* SoC >= 80% gentle taper */
#define PIPABATT_POLICY_TAPER_TEMP          2u  /* Batt >= 42 C or Die >= 65 C thermal taper */
#define PIPABATT_POLICY_LIMIT_HOLD          3u  /* Held/paused at ChargeLimitPct */
#define PIPABATT_POLICY_SAFETY_CUTBACK      4u  /* Safety cutback (hot/OVP/fault) */

/* Secondary charge-pump detection bitmask (i2c15 optional devices) */
#define PIPABATT_SECPUMP_SMB1390_10         0x01u
#define PIPABATT_SECPUMP_SMB1390_18         0x02u
#define PIPABATT_SECPUMP_HL6111R_25         0x04u

typedef struct _PIPABATT_CHARGE_LIMIT_REQ {
    ULONG LimitPct;         /* 0 = disabled (100%), or 50..100 (e.g. 80) */
    ULONG BypassMode;       /* 1 = hold/pause charging at limit, 0 = taper-only */
} PIPABATT_CHARGE_LIMIT_REQ, *PPIPABATT_CHARGE_LIMIT_REQ;

typedef struct _PIPABATT_CHARGE_STATUS {
    ULONG StructSize;          /* sizeof(PIPABATT_CHARGE_STATUS) */
    ULONG ChargeLimitPct;      /* 0 = disabled, or 50..100 */
    ULONG BypassMode;          /* 1 = hold/pause at limit */
    ULONG LimitActive;         /* 1 if currently holding/pausing due to ChargeLimitPct */
    ULONG PolicyState;         /* PIPABATT_POLICY_* */
    ULONG SocPct;              /* Live battery SoC (0..100, 0xFFFFFFFF if unknown) */
    LONG  BattTempCx10;        /* Live battery temp (tenths of degC) */
    ULONG PumpEnabled;         /* 1 if 2:1 charge pump CHG_EN is active */
    ULONG SecondaryPumpMask;   /* PIPABATT_SECPUMP_* bitmask */
    ULONG EffectiveBusOcpMa;   /* Active (possibly tapered) BUS OCP limit in mA */
} PIPABATT_CHARGE_STATUS, *PPIPABATT_CHARGE_STATUS;

typedef struct _PIPABATT_LIMITS {
    ULONG BatOvpMv;         /* 3500..5075 mV, 25 mV step (default 4550) */
    ULONG BatOvpAlarmMv;    /* 3500..5075 mV, 25 mV step (default 4525) */
    ULONG BusOvpMv;         /* 6000..12350 mV, 50 mV step (default 12000) */
    ULONG BusOvpAlarmMv;    /* 6000..12350 mV, 50 mV step (default 11000) */
    ULONG BusOcpMa;         /* 1000..4750 mA, 250 mA step (default 3800 -> 3750 actual) */
    ULONG BusOcpAlarmMa;    /* 0..6350 mA, 50 mA step (default 3500) */
    ULONG DieThermC;        /* 25..150 degC, 0.5 degC step (default 145) */
    ULONG AcOvpV;           /* 6/7 (6.5V) or 11..17 V, 1 V step (default 14) */
} PIPABATT_LIMITS, *PPIPABATT_LIMITS;

typedef struct _PIPABATT_TELEMETRY {
    ULONG StructSize;       /* sizeof(PIPABATT_TELEMETRY) */
    ULONG PartId;           /* Raw reg 0x13 (low nibble: 0x08=BQ25970, 0x01/0x02=SC8551) */
    ULONG IsSc8551;         /* 1 if Southchip SC8551/SC8551A detected, 0 otherwise */
    ULONG PumpEnabled;      /* 1 if CHG_EN (reg 0x0C bit 7) is enabled, 0 otherwise */
    ULONG VbusMv;           /* VBUS ADC (mV) */
    LONG  IbusMa;           /* IBUS ADC (signed mA) */
    ULONG VbatMv;           /* VBAT ADC (mV) */
    LONG  IbatMa;           /* IBAT ADC (signed mA) */
    ULONG VoutMv;           /* VOUT ADC (mV) */
    ULONG VacMv;            /* VAC ADC (mV) */
    LONG  DieTempCx10;      /* TDIE ADC in tenths of degC (e.g. 285 = 28.5 C) */
    ULONG TsBusRaw;         /* Raw 16-bit TSBUS ADC code */
    ULONG TsBatRaw;         /* Raw 16-bit TSBAT ADC code */
    ULONG FaultFlags;       /* [7:0]=FLT_STAT (0x10), [15:8]=FLT_FLAG (0x11), [23:16]=CONV_STATE (0x0A) */
    ULONG AlertFlags;       /* [7:0]=INT_STAT (0x0D), [15:8]=INT_FLAG (0x0E), [23:16]=AC_OVP (0x05) */
    ULONG IrqCount;         /* Hardware GpioInt / interrupt work-item triggers observed */
    ULONG PollCount;        /* Completed telemetry reads */
    ULONG LastI2cStatus;    /* Last NTSTATUS from I2C hardware transaction */
    PIPABATT_LIMITS Limits; /* Active hardware OVP/OCP/thermal thresholds */
} PIPABATT_TELEMETRY, *PPIPABATT_TELEMETRY;

typedef struct _PIPABATT_REG_ACCESS {
    ULONG Reg;              /* Register address 0x00..0x3F */
    ULONG Value;            /* Register byte value 0x00..0xFF */
} PIPABATT_REG_ACCESS, *PPIPABATT_REG_ACCESS;

#endif /* PIPABATT_IOCTL_H */
