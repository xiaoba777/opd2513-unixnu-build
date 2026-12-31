// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD's drivers/ArmCpu exports armcpu_spi_mask (masked=true disables the SPI).
// The imported Y700 GPU stack calls the platform-12377 name
// armcpu_spi_set_enabled. Its IRQ paths attach through armcpu_spi_attach before
// masking, so enabled maps to !masked on the same distributor operation.
#include <IOKit/IOTypes.h>

extern "C" IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
extern "C" IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);

extern "C" IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled)
{
    return armcpu_spi_mask(intid, !enabled);
}
