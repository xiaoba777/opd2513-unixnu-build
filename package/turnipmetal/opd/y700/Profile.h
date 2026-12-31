// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPD's A840 profile wrapper for the imported Y700 GPU stack.
//
// kProfile comes from the OPD live.dts OPP generator. The Y700 catalog's
// kPower/kArcAddress/kSh1 tables are intentionally absent: OPD reads its own
// AOP command DB at runtime. kClx is the one remaining catalog input.
#pragma once
#include "A840Power.h"
#include "A840Clx.h"
#include "A840ProfileOpd.h"

static constexpr A840Profile kProfile = kOpdGpuProfile;

#ifdef A840_OPD_COMPILE_ONLY
// Host/compile-only builds have no local A6XX catalog. This protocol fixture
// keeps the code paths compilable but must not be used for a bootable image.
#include "A840ClxPlaceholder.h"
static constexpr A840ClxInput kClx = kA840ClxProtocolFixture;
#else
// A bootable OPD build must generate this header from a local A6XX catalog,
// for example with the Y700 baldur_clx.py extractor. The generated values are
// not committed (the Linux a6xx_catalog.c source is GPL-2.0-only).
#include "A840ClxOpd.h"
static constexpr A840ClxInput kClx = kA840ClxOpd;
#endif
