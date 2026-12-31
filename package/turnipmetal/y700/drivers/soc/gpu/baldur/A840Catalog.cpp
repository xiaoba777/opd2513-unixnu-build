// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "A840Catalog.h"
#include "Profile.h"
#ifndef ADRENO830_HOST_TEST
#include <pexpert/pexpert.h>
#endif

// Local XNU k27 osfmk/arm/pmap/pmap.c:7970-7986 (inclusive 4K page
// numbers), arm64/machine_routines.c:3633-3669 (one load at a kernel VA).
extern "C" int pmap_has_managed_page(uint32_t, uint32_t);
extern "C" bool ml_memory_probe(uintptr_t);

namespace {
using namespace BaldurGpuBoard;
using Area = A840Mappings::Area;
static_assert(cmdDbBytes == Sm8750CmdDbBytes && !(cmdDbBase & 4095));
constexpr unsigned first = cmdDbBase >> 12, last = first + cmdDbBytes / 4096 - 1;

bool matches(const A840CommandDb &records) {
    const auto &r = records.inputs;
    const A840Rail *actual[] = {&r.gfx, &r.gmxc, &r.cx, &r.mx};
    const A840Rail *expected[] = {&kPower.gfx, &kPower.gmxc, &kPower.cx, &kPower.mx};
    for (unsigned i = 0; i < 4; ++i) {
        if (records.arcAddress[i] != kArcAddress[i] || actual[i]->count != expected[i]->count) return false;
        for (unsigned j = 0; j < expected[i]->count; ++j)
            if (actual[i]->vlvl[j] != expected[i]->vlvl[j]) return false;
    }
    auto bcm = [](const Sm8750RpmhBcm &a, const Sm8750RpmhBcm &b) {
        return a.addr == b.addr && a.unit == b.unit && a.width == b.width &&
               a.vcd == b.vcd && a.present == b.present && a.aux_len == b.aux_len;
    };
    return bcm(r.sh0, kPower.sh0) && bcm(r.mc0, kPower.mc0) && bcm(r.acv, kPower.acv) &&
           bcm(r.cn0, kPower.cn0) && bcm(records.sh1, kSh1);
}

A840Catalog::Result copy(const A840Controller::Mapping &view, Sm8750CmdDb &db) {
    using R = A840Catalog;
    if (view.physical != cmdDbBase || view.bytes != cmdDbBytes || !view.data) return R::Unavailable;
    struct Reader { const volatile uint32_t *words; } reader{view.data};
    for (size_t offset = 0; offset < view.bytes; offset += 4096)
        if (!ml_memory_probe(reinterpret_cast<uintptr_t>(reader.words) + offset)) return R::Unreadable;
    Sm8750RpmhIo io{&reader, [](void *c, uint32_t offset) -> uint32_t {
        return static_cast<Reader *>(c)->words[offset / 4];
    }, nullptr, nullptr};
    if (Sm8750CmdDbCopy(&io, &db)) return R::Corrupt;
    // AOP command DB is immutable. Check the entire copy again, including
    // padding and slave directory, before publishing a single resource.
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < cmdDbBytes; i += 4) {
        const uint8_t *p = db.snapshot + i;
        const uint32_t v = p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
        if (reader.words[i / 4] != v) return R::Changed;
    }
    A840CommandDb records{};
    if (!a840CommandDb(db, records)) return R::Corrupt;
    return matches(records) ? R::Ready : R::Mismatch;
}
} // namespace

bool A840Catalog::requested() {
    int enabled = 0;
    return PE_parse_boot_argn("baldur-gpu-db", &enabled, sizeof enabled) && enabled == 1;
}

const A840Profile &A840Catalog::profile() { return kProfile; }
const A840ClxInput &A840Catalog::clx() { return kClx; }

A840Catalog::Result A840Catalog::load() {
    if (state_ != NotRequested || !requested()) return state_;
    if (!GpuCpuPagesFit()) return state_ = Unavailable;
    if (pmap_has_managed_page(first, last)) return state_ = Managed;
    // The boot selection grants only this board's reserved AOP data window.
    // There is no GPU, AOSS mailbox, interrupt or RPMh write access here.
    A840Mappings maps;
    const A840Mappings::Lease lease{this, [](void *p, Area area) {
        return area == Area::Database && static_cast<A840Catalog *>(p)->state_ == NotRequested;
    }};
    if (maps.acquire(Area::Database, lease)) return state_ = Unavailable;
    const auto *view = maps.database();
    const auto result = view ? copy(*view, db_) : Unavailable;
    maps.release(Area::Database);
    if (result != Ready) db_.bytes = 0;
    return state_ = result;
}
