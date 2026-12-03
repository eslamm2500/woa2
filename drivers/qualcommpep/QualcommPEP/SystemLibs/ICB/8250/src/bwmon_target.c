#include "bwmon.h"

/* SM8250 (pipa) platform data from ref_linux/sm8250.dtsi:
 *   cpu-bwmon  @ 0x090B6400 (GIC_SPI 581 -> INTID 613): CPU -> LLCC
 *   llcc-bwmon @ 0x09091000 (GIC_SPI  81 -> INTID 113): LLCC -> EBI1 (DDR) */
#define BUS_BYTES_SEC(khz, width) ((uint64_t)(khz) * (width) * 1000u)

static const bwmon_rate_t llcc_ddr_rates[] = {
    {BUS_BYTES_SEC(200000u, 4u), BUS_BYTES_SEC(200000u, 4u)},
    {BUS_BYTES_SEC(300000u, 4u), BUS_BYTES_SEC(300000u, 4u)},
    {BUS_BYTES_SEC(451000u, 4u), BUS_BYTES_SEC(451000u, 4u)},
    {BUS_BYTES_SEC(547000u, 4u), BUS_BYTES_SEC(547000u, 4u)},
    {BUS_BYTES_SEC(681000u, 4u), BUS_BYTES_SEC(681000u, 4u)},
    {BUS_BYTES_SEC(768000u, 4u), BUS_BYTES_SEC(768000u, 4u)},
    {BUS_BYTES_SEC(1017000u, 4u), BUS_BYTES_SEC(1017000u, 4u)},
    {BUS_BYTES_SEC(1353000u, 4u), BUS_BYTES_SEC(1353000u, 4u)},
    {BUS_BYTES_SEC(1555000u, 4u), BUS_BYTES_SEC(1555000u, 4u)},
    {BUS_BYTES_SEC(1804000u, 4u), BUS_BYTES_SEC(1804000u, 4u)},
    {BUS_BYTES_SEC(2092000u, 4u), BUS_BYTES_SEC(2092000u, 4u)},
};

static const bwmon_link_t llcc_ddr = {"ICBID_MASTER_LLCC", "ICBID_SLAVE_EBI1", llcc_ddr_rates,
                                      sizeof(llcc_ddr_rates) / sizeof(llcc_ddr_rates[0])};

const bwmon_target_t bwmon_targets[BWMON_COUNT] = {
    {"cpu-llcc", "\\_SB.PEP0#BWM0", "ICBID_MASTER_APPSS_PROC", "ICBID_SLAVE_LLCC",
     UINT64_C(0x090b6400), 0u, UINT64_C(800000000), UINT64_C(16500000000), 613u, 19200000u, 65536u,
     4u, 0xffu, 4u, 0u, &llcc_ddr},
    {"llcc-ddr", "\\_SB.PEP0#BWM1", "ICBID_MASTER_LLCC", "ICBID_SLAVE_EBI1",
     UINT64_C(0x09091000), 0u, UINT64_C(800000000), UINT64_C(19120000000), 113u, 19200000u, 65536u,
     4u, 0xffu, 4u, 0u, NULL},
};

/* SM8250 has no SM8845 LAGG block. */
const uint64_t lagg_base = 0u;
const uint8_t lagg_cpu_indices[LAGG_CPUS] = {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u};
