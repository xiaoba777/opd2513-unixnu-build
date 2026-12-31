// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The ACTIVE command sets (TCS) of the apps RSC's DRV-2, which this board's driver reads at the hand-over and sends its host votes
// through itself (A840Rsc.h). y38 drivers/soc/qcom/rpmh-rsc.c and include/soc/qcom/tcs.h; the device tree's qcom,tcs-config gives
// ACTIVE the first three.
namespace A840Tcs {
constexpr uint32_t slots = 3, stride = 0x2a0;
constexpr uint32_t amcEnable = 1u << 16, amcTrigger = 1u << 24;   // CONTROL
constexpr uint32_t msgWrite = 0x10108;                            // MSGID: a write of four bytes that wants a response
constexpr unsigned readbackTries = 100;                           // 1 us apart
}
