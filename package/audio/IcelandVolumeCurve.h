// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace iceland_audio {

// Target perceptually linear 16-bar dB curve over macOS scalar s = i/16,
// compensating for ShengAudio.driver's halDb(s) = -36 * (1 - s)^2.
// Each entry is round(16384 * 10^((targetDb[i] - halDb(i/16)) / 20)) in Q14.
//   bar  0: mute (0)
//   bar  1: -46.0 dB (fine quiet floor)   bar  8: -17.5 dB (50%)
//   bar  4: -30.0 dB (25%)                bar 12:  -8.0 dB (75%)
//   bar 16:   0.0 dB (100%, unity)
constexpr uint16_t kVolCorrQ14[17] = {
        0u,  3137u,  4145u,  4761u,  5332u,  5498u,  5722u,  5942u,
     6158u,  6516u,  6959u,  7589u,  8451u,  9610u, 11286u, 13380u,
    16384u,
};

constexpr uint32_t volumeCorrQ14(uint32_t volMilli) {
    if (volMilli == 0u) return 0u;
    if (volMilli >= 1000u) return 16384u;
    const uint32_t pos = volMilli * 16u;
    const uint32_t idx = pos / 1000u;
    const uint32_t frac = pos % 1000u;
    const uint32_t lo = kVolCorrQ14[idx];
    const uint32_t hi = kVolCorrQ14[idx + 1u];
    return lo + ((hi - lo) * frac + 500u) / 1000u;
}

}  // namespace iceland_audio
