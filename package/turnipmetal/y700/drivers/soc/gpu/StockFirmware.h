// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

#ifndef SM8750_GPU_STOCK_FIRMWARE
#define SM8750_GPU_STOCK_FIRMWARE "../../board/erhai/gpu/StockFirmware.h"
#endif
#include SM8750_GPU_STOCK_FIRMWARE

static_assert(kFirmwareGpuModel == 830 || kFirmwareGpuModel == 840, "unknown firmware receiver");
static constexpr const char *kFirmwareService = kFirmwareGpuModel == 840 ? "BaldurGpu" : "Sm8750Gpu";
