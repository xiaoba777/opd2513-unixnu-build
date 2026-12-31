// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "A840Mappings.h"

// The board-specific inputs are generated locally at kext build time.
// Only a matching, immutable copy of the live AOP data may prepare the GMU.
// Keep this object on the heap together with the cold session.
class A840Catalog final {
public:
    enum Result { NotRequested, Managed, Unavailable, Unreadable, Corrupt, Changed, Mismatch, Ready };
    A840Catalog() = default;
    A840Catalog(const A840Catalog &) = delete;
    A840Catalog &operator=(const A840Catalog &) = delete;
    static bool requested();
    Result load();
    bool ready() const { return state_ == Ready; }
    const Sm8750CmdDb *snapshot() const { return ready() ? &db_ : nullptr; }
    static const A840Profile &profile();
    static const A840ClxInput &clx();
private:
    Sm8750CmdDb db_{};
    Result state_ = NotRequested;
};
