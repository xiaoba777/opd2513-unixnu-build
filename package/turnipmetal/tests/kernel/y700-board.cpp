// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD-generated board, RSCC window and profile/CLX compile-only checks for
// the imported Y700 A840 stack. The CLX fixture is protocol-only.
#define A840_OPD_COMPILE_ONLY
#include "BaldurGpuBoard.h"
#include "A840Windows.h"
#include "A840CxProbe.h"
#include "A840GmuProbe.h"
#include "Profile.h"
#include <cstdio>

constexpr bool opdRsccWindow()
{
    A840Windows::Address a{};
    return A840Windows::rscc(A8XX_RSCC_RSC_STATUS0_DRV0, a) && a.kind == A840Windows::Rscc &&
           a.physical == 0x03d50010ull &&
           A840Windows::rscc(A8XX_RSCC_SEQ_BUSY_DRV0, a) && a.physical == 0x03d50404ull &&
           A840Windows::rscc(A8XX_RSCC_TCS_DRV0_STATUS(A8XX_RSCC_TCS_COUNT - 1), a) &&
           a.physical == 0x03d524c8ull;
}

static_assert(opdRsccWindow(), "OPD RSCC window must cover the full RSC/TCS range");
static_assert(BaldurGpuBoard::gpuBase == 0x03d00000u && BaldurGpuBoard::gmuBase == 0x03d37000u, "GPU/GMU bases");
static_assert(BaldurGpuBoard::rsccBase == 0x03d50000u && BaldurGpuBoard::rsccBytes == 0x00010000u, "RSCC base");
static_assert(BaldurGpuBoard::gpuIrq == 332 && BaldurGpuBoard::hfiIrq == 336 && BaldurGpuBoard::gmuIrq == 337, "GPU/GMU IRQs");
static_assert(BaldurGpuBoard::smmuGlobal == 706, "SMMU global IRQ");
static_assert(sizeof(BaldurGpuBoard::smmuContexts) / sizeof(BaldurGpuBoard::smmuContexts[0]) == 25, "SMMU context IRQs");
static_assert(BaldurGpuBoard::streamGroups == 24 && BaldurGpuBoard::contextBanks == 21 &&
              BaldurGpuBoard::vaBits == 48 && BaldurGpuBoard::ipaBits == 36, "SMMU geometry");
static_assert(BaldurGpuBoard::gpuSlices == 3 && BaldurGpuBoard::gmemBytes == (18u << 20) &&
              BaldurGpuBoard::gpuChipId == 0x44050a31u, "A840 GPU geometry");
static_assert(BaldurGpuBoard::zapBase == 0x9959a000u && BaldurGpuBoard::zapBytes == 0x2000u, "ZAP region");
static_assert(kProfile.gpuCount == 18 && kProfile.gmuCount == 4 && kProfile.bootKhz == 826000u, "OPD OPP table");
static_assert(kProfile.gpu[0].khz == 160000u && kProfile.gpu[17].khz == 1200000u, "OPD OPP range");

int main()
{
    A840Clx encoded{};
    if (!a840Clx(kClx, encoded)) return 1;
    if (sizeof(A840Clx) != 59 * sizeof(uint32_t)) return 2;
    std::puts("y700 board/profile: ok");
    return 0;
}
