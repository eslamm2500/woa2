#include "perf_target.h"

/* SM8250 / SM8250-AC (pipa): CPU DVFS uses EPSS (0x18591000..0x18593000), NOT SCMI/CPUCP
 * and NOT OSM (0x1832xxxx, which bus-hangs on retail pipa firmware). */
static const perf_target_t target = {EPSS_DOMAIN0_BASE, EPSS_DOMAIN_SIZE, EPSS_DOMAIN0_BASE,
                                     EPSS_DOMAIN_SIZE, 0u};

static const uint64_t epss_bases[PERF_TARGET_DOMAINS] = {EPSS_DOMAIN0_BASE, EPSS_DOMAIN1_BASE,
                                                         EPSS_DOMAIN2_BASE};

const perf_target_t* perf_target(void)
{
    return &target;
}

uint64_t perf_target_epss_base(uint32_t domain)
{
    return domain < PERF_TARGET_DOMAINS ? epss_bases[domain] : 0u;
}

uint32_t perf_target_epss_size(uint32_t domain)
{
    return domain < PERF_TARGET_DOMAINS ? EPSS_DOMAIN_SIZE : 0u;
}

uint32_t perf_target_capacity(uint32_t domain)
{
    /* Capacity DMIPS/MHz from sm8250.dtsi: Silver=448, Gold=1024, Prime=1024. */
    static const uint32_t capacity[PERF_TARGET_DOMAINS] = {448u, 1024u, 1024u};
    return domain < PERF_TARGET_DOMAINS ? capacity[domain] : 0u;
}

uint32_t perf_target_minimum_hz(uint32_t domain)
{
    /* Allow all valid EPSS OPP rows at or above 300 MHz (GPLL0 alternate clock floor). */
    static const uint32_t minimum_hz[PERF_TARGET_DOMAINS] = {300000000u, 300000000u, 300000000u};
    return domain < PERF_TARGET_DOMAINS ? minimum_hz[domain] : 0u;
}

uint32_t perf_target_profile_ceiling_hz(uint32_t domain, uint32_t profile)
{
    /* SM8250-AC frequency ceilings per domain (Silver / Gold / Prime):
     *   0 = Eco      (1.42 / 1.80 / 2.04 GHz)
     *   1 = Balanced (1.80 / 2.42 / 2.84 GHz)
     *   2 = Turbo    (1.80 / 2.42 / 3.19 GHz full SM8250-AC peak) */
    static const uint32_t ceilings[3][PERF_TARGET_DOMAINS] = {
        {1420800000u, 1804800000u, 2035200000u},
        {1804800000u, 2419200000u, 2841600000u},
        {1804800000u, 2419200000u, EPSS_MAX_VALID_HZ},
    };
    if (domain >= PERF_TARGET_DOMAINS)
        return 0u;
    if (profile > EPSS_PROFILE_TURBO)
        profile = EPSS_PROFILE_BALANCED;
    return ceilings[profile][domain];
}

int perf_target_core(uint64_t mpidr, uint32_t* domain, uint32_t* core)
{
    /* SM8250 DynamIQ single-cluster MPIDR layout (sm8250.dtsi):
     * Aff2=0, Aff0=0, Aff1=0..7:
     *   0..3 -> Domain 0 (Silver, core 0..3)
     *   4..6 -> Domain 1 (Gold,   core 0..2)
     *   7    -> Domain 2 (Prime,  core 0) */
    uint64_t affinity = mpidr & UINT64_C(0xff00ffffff);
    uint32_t cluster = (uint32_t)(affinity >> 16);
    uint32_t number = (uint32_t)((affinity >> 8) & 0xffu);
    if (!domain || !core || (affinity & 0xffu) || cluster != 0u || number >= PERF_TARGET_CPUS)
        return 0;
    if (number < 4u) {
        *domain = 0u;
        *core = number;
    } else if (number < 7u) {
        *domain = 1u;
        *core = number - 4u;
    } else {
        *domain = 2u;
        *core = 0u;
    }
    return 1;
}

int perf_target_channel(uint64_t address, uint32_t bytes, int write)
{
    uint32_t i;
    (void)write;
    if (!bytes || address > UINT64_MAX - bytes)
        return 0;
    /* Strictly allow only the three SM8250 EPSS domain windows; OSM (0x1832xxxx) and LMh
     * (0x1835xxxx) are never permitted because they bus-hang on retail pipa firmware. */
    for (i = 0u; i < PERF_TARGET_DOMAINS; ++i)
        if (address >= epss_bases[i] && address + bytes <= epss_bases[i] + EPSS_DOMAIN_SIZE)
            return 1;
    return 0;
}
