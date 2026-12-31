// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/adreno840/IcelandCmdDb.h"
#include "../package/adreno840/IcelandHfi.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static void put16(uint8_t *p, uint16_t v) {
    p[0] = uint8_t(v & 0xffu);
    p[1] = uint8_t((v >> 8) & 0xffu);
}

static void put32(uint8_t *p, uint32_t v) {
    put16(p, uint16_t(v & 0xffffu));
    put16(p + 2, uint16_t((v >> 16) & 0xffffu));
}

struct CmdDbEntry {
    char name[8];
    uint32_t addr;
    std::vector<uint8_t> aux;
};

static std::vector<uint8_t> buildCmdDb(const std::vector<uint16_t> &gfx,
                                       const std::vector<uint16_t> &cx,
                                       const std::vector<uint16_t> &mx) {
    auto packRail = [](const std::vector<uint16_t> &lv) {
        std::vector<uint8_t> out(lv.size() * 2);
        for (size_t i = 0; i < lv.size(); ++i) put16(&out[i * 2], lv[i]);
        return out;
    };
    auto packBcm = [](uint32_t unit, uint16_t width, uint8_t vcd) {
        std::vector<uint8_t> out(8, 0);
        put32(&out[0], unit);
        put16(&out[4], width);
        out[6] = vcd;
        return out;
    };
    const std::vector<CmdDbEntry> arc = {
        {{'g','f','x','.','l','v','l',0}, 0x00030000u, packRail(gfx)},
        {{'m','x','.','l','v','l',0,0},   0x00030100u, packRail(mx)},
        {{'c','x','.','l','v','l',0,0},   0x00030200u, packRail(cx)},
        {{'g','m','x','c','.','l','v','l'}, 0x00030300u, packRail(mx)},
    };
    const std::vector<CmdDbEntry> bcm = {
        {{'S','H','0',0,0,0,0,0}, 0x00050000u, packBcm(5000000u, 64u, 1u)},
        {{'M','C','0',0,0,0,0,0}, 0x00050100u, packBcm(5000000u, 16u, 0u)},
        {{'A','C','V',0,0,0,0,0}, 0x00050200u, packBcm(1u, 0u, 13u)},
        {{'C','N','0',0,0,0,0,0}, 0x00050300u, packBcm(140000u, 4u, 5u)},
    };

    std::vector<uint8_t> buf(4096, 0);
    put32(&buf[0], 1u);
    put32(&buf[4], 0x0c0330dbu);

    uint16_t curOff = 0;
    auto addSlave = [&](unsigned idx, uint16_t slaveId, const std::vector<CmdDbEntry> &items) {
        uint8_t *h = &buf[8 + idx * 16];
        const uint16_t entOff = curOff;
        curOff = uint16_t(curOff + items.size() * 24u);
        const uint16_t auxBase = curOff;
        uint16_t rel = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            uint8_t *e = &buf[144 + entOff + i * 24];
            std::memcpy(e, items[i].name, 8);
            put32(e + 16, items[i].addr);
            put16(e + 20, uint16_t(items[i].aux.size()));
            put16(e + 22, rel);
            std::memcpy(&buf[144 + auxBase + rel], items[i].aux.data(), items[i].aux.size());
            rel = uint16_t(rel + items[i].aux.size());
        }
        curOff = uint16_t(auxBase + rel);
        put16(h + 0, slaveId);
        put16(h + 2, entOff);
        put16(h + 4, auxBase);
        put16(h + 6, uint16_t(items.size()));
    };
    addSlave(0, 3u, arc);
    addSlave(1, 5u, bcm);
    return buf;
}

int main() {
    static_assert(IHF_GPU_LEVELS == 19, "19 GPU levels");
    static_assert(IHF_GMU_LEVELS == 5, "5 GMU levels");
    static_assert(IHF_PERF_WORDS == 73, "73 perf words");
    static_assert(IHF_ACD_WORDS == 36, "36 ACD words");

    for (unsigned i = 1; i < IHF_GPU_LEVELS; ++i)
        assert(ihf_gpu_levels[i].khz > ihf_gpu_levels[i - 1].khz);
    assert(ihf_gpu_levels[10].khz == 578000u);
    assert(ihf_gpu_levels[15].khz == 1000000u);
    assert(ihf_gpu_levels[16].khz == 1050000u);
    assert(ihf_gpu_levels[17].khz == 1100000u);
    assert(ihf_gpu_levels[18].khz == 1200000u);
    for (unsigned i = 1; i < IHF_GPU_LEVELS; ++i)
        assert(ihf_gpu_levels[i].khz != 539000u && ihf_gpu_levels[i].khz != 967000u);

    const std::vector<uint16_t> fullGfx = {
        0, 0x32, 0x33, 0x34, 0x36, 0x38, 0x3c, 0x40, 0x4c, 0x50,
        0x80, 0x90, 0xc0, 0xe0, 0x100, 0x180, 0x1a0, 0x1b0, 0x1c0
    };
    const std::vector<uint16_t> fullCx = {0, 0x38, 0x40, 0x80, 0x100};
    const std::vector<uint16_t> fullMx = {0, 0x38, 0x40, 0x80, 0xc0, 0x100, 0x180, 0x1c0};

    // Full 19-level GPU + 5-level GMU + 15-level ACD.
    {
        auto raw = buildCmdDb(fullGfx, fullCx, fullMx);
        icd_result db{};
        assert(icd_parse(raw.data(), raw.size(), &db) == 0);
        ihf_tables t{};
        assert(ihf_build(&db, &t) == IHF_OK);
        assert(t.gpu_levels == 19u && t.gmu_levels == 5u && t.perf_words == 73u);
        assert(t.perf_index == 18u && t.bw_index == 11u);
        assert(t.acd_count == 15u && t.acd_mask == 0x0007fff0u);
        assert(t.acd[0] == 1u && t.acd[1] == 0x0007fff0u && t.acd[2] == 1u && t.acd[3] == 15u);
        assert(t.acd[4] == 0xca2e5ffdu && t.acd[18] == 0xa02e5ffdu);
        for (unsigned i = 19; i < IHF_ACD_WORDS; ++i) assert(t.acd[i] == 0u);
    }

    // Rail fit-down: strip 0x1b0/0x1c0 from gfx and 0x100 from cx.
    {
        const std::vector<uint16_t> trimGfx = {
            0, 0x32, 0x33, 0x34, 0x36, 0x38, 0x3c, 0x40, 0x4c, 0x50,
            0x80, 0x90, 0xc0, 0xe0, 0x100, 0x180, 0x1a0
        };
        const std::vector<uint16_t> trimCx = {0, 0x38, 0x40, 0x80};
        auto raw = buildCmdDb(trimGfx, trimCx, fullMx);
        icd_result db{};
        assert(icd_parse(raw.data(), raw.size(), &db) == 0);
        ihf_tables t{};
        assert(ihf_build(&db, &t) == IHF_OK);
        assert(t.gpu_levels == 17u && t.gmu_levels == 4u && t.perf_words == 65u);
        assert(t.perf_index == 16u && t.acd_count == 13u);
        assert(t.acd_mask == 0x0001fff0u);
        assert(t.acd[0] == 1u && t.acd[1] == 0x0001fff0u && t.acd[2] == 1u && t.acd[3] == 13u);
        assert(t.acd[4] == 0xca2e5ffdu && t.acd[16] == 0x88295ffdu);
        for (unsigned i = 17; i < IHF_ACD_WORDS; ++i) assert(t.acd[i] == 0u);
    }

    std::puts("HFI OPP, GMU, ACD and rail fit-down checks passed");
    return 0;
}
