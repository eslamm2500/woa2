#ifndef SCMI_PERF_TARGET_H
#define SCMI_PERF_TARGET_H

#include <stdint.h>

/* SM8250 / SM8250-AC (pipa): 3 CPU frequency domains via EPSS (0x18591000..0x18593000)
 * Domain 0: Silver (cpu0-3), Domain 1: Gold (cpu4-6), Domain 2: Prime (cpu7). */
#define PERF_TARGET_DOMAINS 3u
#define PERF_TARGET_CPUS 8u

#define EPSS_DOMAIN0_BASE UINT64_C(0x18591000)
#define EPSS_DOMAIN1_BASE UINT64_C(0x18592000)
#define EPSS_DOMAIN2_BASE UINT64_C(0x18593000)
#define EPSS_DOMAIN_SIZE 0x1000u

#define EPSS_REG_ENABLE 0x000u
#define EPSS_REG_DOMAIN_STATE 0x020u
#define EPSS_REG_FREQ_LUT 0x100u
#define EPSS_REG_PERF_STATE 0x320u

#define EPSS_LUT_ROW_SIZE 0x04u
#define EPSS_LUT_MAX_ENTRIES 40u
#define EPSS_XO_RATE_HZ 19200000u
#define EPSS_ALT_RATE_HZ 300000000u
#define EPSS_MAX_VALID_HZ 3500000000u

#define EPSS_PROFILE_ECO 0u
#define EPSS_PROFILE_BALANCED 1u
#define EPSS_PROFILE_TURBO 2u

typedef struct perf_target {
    uint64_t mailbox;
    uint32_t mailbox_bytes;
    uint64_t control;
    uint32_t control_bytes;
    uint32_t send_offset;
} perf_target_t;

const perf_target_t* perf_target(void);
uint64_t perf_target_epss_base(uint32_t domain);
uint32_t perf_target_epss_size(uint32_t domain);
uint32_t perf_target_capacity(uint32_t domain);
uint32_t perf_target_minimum_hz(uint32_t domain);
uint32_t perf_target_profile_ceiling_hz(uint32_t domain, uint32_t profile);
int perf_target_core(uint64_t mpidr, uint32_t* domain, uint32_t* core);
int perf_target_channel(uint64_t address, uint32_t bytes, int write);

#endif
