/* Copyright (c) 2026 Nika Okromtchedlishvili */
#pragma once
#include <ntddk.h>
#include <wdf.h>
#include <stdint.h>

NTSTATUS qmp_win_init(WDFDEVICE dev);
NTSTATUS qmp_win_prepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST translated);
void qmp_win_start(WDFDEVICE dev);
void qmp_win_stop(WDFDEVICE dev);
void qmp_win_release(WDFDEVICE dev);
void qmp_win_cleanup(WDFDEVICE dev);

BOOLEAN qmp_win_is_ready(WDFDEVICE dev);
NTSTATUS qmp_win_send(WDFDEVICE dev, const char* message, uint32_t length);
NTSTATUS qmp_win_send_load_state(WDFDEVICE dev, const char* subsystem, BOOLEAN on);
NTSTATUS qmp_win_send_standby_hint(WDFDEVICE dev, BOOLEAN entering_standby);
