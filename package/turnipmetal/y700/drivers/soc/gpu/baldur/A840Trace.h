// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Compact pstore diagnostics. The caller serializes whole records and
// supplies a session id and unique index. Sink consumes one line inline.
// See tools/baldur-gpu-trace.py for the wire format and integrity checks.
namespace A840Trace {
template<class Sink>
inline void emit(uint32_t session, uint32_t index, const uint32_t (&words)[4], Sink sink)
{
    // v1, session, index, four words, IEEE CRC32. All integers little endian.
    uint8_t bytes[29] = {1};
    for (unsigned i = 0; i < 6; ++i) {
        const uint32_t v = i == 0 ? session : i == 1 ? index : words[i - 2];
        for (unsigned j = 0; j < 4; ++j) bytes[1 + i*4 + j] = uint8_t(v >> (8*j));
    }
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < 25; ++i) {
        crc ^= bytes[i];
        for (unsigned j = 0; j < 8; ++j)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
    }
    for (unsigned j = 0; j < 4; ++j) bytes[25 + j] = uint8_t(~crc >> (8*j));

    // The seven distinct eight-character tags differ in 28 bits. Each
    // payload character carries two bits with weight four and distance four.
    // Vary the encoding between copies to spread repeated bit losses.
    char line[14 + 4*sizeof(bytes) + 2] = "Y7TRC:";
    for (unsigned slot = 0; slot < 7; ++slot) {
        for (unsigned i = 0; i < 8; ++i) {
            const unsigned v = i & (slot + 1);
            line[6+i] = "U*"[(v ^ (v >> 1) ^ (v >> 2)) & 1];
        }
        for (unsigned i = 0; i < 4*sizeof(bytes); ++i) {
            const unsigned pair = bytes[i/4] >> (2*(i%4));
            line[14+i] = "xUNc"[(pair ^ (slot + i)) & 3];
        }
        line[sizeof(line)-2] = '\n';
        sink(line);
    }
}
}
