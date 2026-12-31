// SPDX-License-Identifier: BSD-2-Clause-Patent
// The lock word Sm8750Dwc3 shares with the other native kexts, for a board whose collection has no Sm8750Gpu, its owner
// everywhere else (Sm8750GpuPower.c: sm8750_gcc_vote_owner, the GCC vote words' lock). tools/build-support/drivers.py usb_driver
// compiles this file into that board's own Sm8750Dwc3 only, so a collection links exactly one definition of it. The words of the
// other two locks this driver takes are elsewhere on every board: sm8750_apps_smmu_owner is ARMPlatformStandIn's
// (drivers/common/smmu/Sm8750SmmuLock.cpp), sm8750_spmi_words, of Sm8750Spmi.h, the kernel's.
// Two more words that are Sm8750Gpu's elsewhere and not this driver's to use: the WCN7860 PMU's shared rails
// (drivers/common/include/Sm8750WcnRails.h: the owners and the "rails are up" bit, and the PMU lock), which such a board's
// own Sm8750Bluetooth and Sm8750Wifi both take. They are here because this kext links before both radios and is in every
// collection that has either (boards/baldur/modules.toml).
// And the secure-call lock word of Sm8750ScmLock.h (board/Sm8750Gpu.cpp's elsewhere), for the same reason: on such a board
// the DSP's owner takes it around its PAS calls and the board's own GPU driver makes secure calls too, so both must find the
// one word, in a kext that links before either and is in every collection.
// And the multimedia votes of Sm8750MmVotes.h (its lock and its 32 words): on the Legion Y700 Gen 5 Sm8750Dpu, Sm8750Video and
// BaldurCamera share them, and the first of those links before the other two.
#include <stdint.h>

extern "C" {
volatile uint32_t sm8750_gcc_vote_owner = 0;
volatile uint32_t sm8750_wcn_rails_state = 0;
volatile uint32_t sm8750_wcn_pmu_owner = 0;
volatile uint32_t sm8750_scm_owner = 0;
volatile uint32_t sm8750_mm_votes_owner = 0;
volatile uint32_t sm8750_mm_votes[32] = {};
}
