// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <IOKit/IOTypes.h>

static uint32_t seen_intid;
static bool seen_masked;
static IOReturn reply;

extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked)
{
    seen_intid = intid;
    seen_masked = masked;
    return reply;
}

#include "../package/turnipmetal/opd/ArmCpuBridge.cpp"

int main()
{
    assert(armcpu_spi_set_enabled(337, false) == 0);
    assert(seen_intid == 337 && seen_masked);
    assert(armcpu_spi_set_enabled(336, true) == 0);
    assert(seen_intid == 336 && !seen_masked);
    reply = -5;
    assert(armcpu_spi_set_enabled(337, false) == -5);
    std::puts("ArmCpu SPI enabled/masked bridge polarity check passed");
    return 0;
}
