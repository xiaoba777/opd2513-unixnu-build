// SPDX-License-Identifier: BSD-2-Clause-Patent
// Protocol-only CLX fixture for compile/host checks. It is copied from the
// Y700 public test fixture in drivers/soc/gpu/baldur/tests/startup.cpp and is
// NOT the A840 hardware CLX operating-limit table. Never enable a bootable
// image with this table.
#pragma once
#include "A840Clx.h"

static constexpr A840ClxInput kA840ClxProtocolFixture{
    {{1, 2, 0, 0, 1, 2, 1, 0, 3}, {3, 2, 0, 4, 4, 5, 0, 1, 6}},
    {{0, 0, 0, 1, 0, 1, 0, 7, 8, 9}, {0, 1, 0, 1, 1, 0, 1, 10, 11, 12},
     {1, 0, 0, 0, 1, 1, 2, 13, 14, 15}, {1, 1, 0, 1, 0, 0, 3, 16, 17, 18}}
};
