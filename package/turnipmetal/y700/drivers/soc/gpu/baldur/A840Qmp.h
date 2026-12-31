// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "../Sm8750Gpu/adreno830/platform/sm8750/Sm8750AossQmp.h"

// First A840 ACD enable, y38 a6xx_gmu.c:2069-2138. Single owner of the
// injected model until completion. No mapped addresses. All offsets are
// bytes relative to QMP RAM (read/write) or IPCC (kick). Every callback
// returns success, with completed stores in program order. delay takes us.
// The baldur DT's IPCC pair <0 0> uses the same SEND_ID as the shared code
// (qcom-ipcc.c:68-72,148-156). The two SoCs' IPCC base addresses differ.
class A840Qmp {
public:
    // Only transport acknowledgement: AOP consumed this request. It does
    // not verify ACD rail margins or the subsequent GMU HFI feature ACK.
    bool acknowledged() const { return ack_; }

    template<class Io>
    bool enable(Io &io, uint32_t msgramBytes, uint32_t ipccBytes, uint32_t enableByLevel) {
        if (attempted_) return false;
        attempted_ = true;
        // Level zero is the off entry. ACD-disabled policies are out of scope.
        if (!enableByLevel || (enableByLevel & 1) || ipccBytes < Sm8750AossQmpIpccSendId + 4)
            return false;

        // The shared C transport assumes infallible callbacks. Latch the first
        // fault and stop forwarding IO. An unsuccessful read must not look
        // like either STATE_UP or the zero length used to signal consumption.
        Sm8750AossQmp q{};
        struct Bridge {
            Io &io;
            Sm8750AossQmp &q;
            bool ok = true, posted = false, confirmed = false, notified = false;

            static uint32_t read(void *ctx, uint32_t off) {
                auto &b = *static_cast<Bridge *>(ctx);
                uint32_t value = 0;
                b.ok = b.ok && b.io.read(off, value);
                if (b.ok && off == b.q.mbox_offset && b.posted && !b.notified) {
                    // qcom_aoss.c:251-261 reads the length before kicking.
                    // Require evidence of publication even for a silent drop.
                    b.confirmed = value == Sm8750AossQmpMessageBytes;
                    b.ok = b.confirmed;
                }
                return b.ok ? value : UINT32_MAX;
            }
            static void write(void *ctx, uint32_t off, uint32_t value) {
                auto &b = *static_cast<Bridge *>(ctx);
                b.ok = b.ok && b.io.write(off, value);
                if (b.ok && off == b.q.mbox_offset && value == Sm8750AossQmpMessageBytes)
                    b.posted = true;
            }
            static void kick(void *ctx, uint32_t off, uint32_t value) {
                auto &b = *static_cast<Bridge *>(ctx);
                b.ok = b.ok && (!b.posted || b.confirmed) && b.io.kick(off, value);
                if (b.ok && b.posted) b.notified = true;
            }
            static void delay(void *ctx, unsigned us) {
                auto &b = *static_cast<Bridge *>(ctx);
                b.ok = b.ok && b.io.delay(us);
            }
        } bridge{io, q};
        const Sm8750AossQmpIo ram{&bridge, Bridge::read, Bridge::write, Bridge::delay};
        const Sm8750AossQmpIo ipcc{&bridge, nullptr, Bridge::kick, nullptr};
        Sm8750AossQmpInit(&q, &ram, msgramBytes, &ipcc);
        if (Sm8750AossQmpOpen(&q) || !bridge.ok || q.reused) return false;
        // The C transport waits for length == 0 *after* the kick and returns
        // Timeout before clearing its own length. A final zero alone is ambiguous.
        const int result = Sm8750AossQmpSendAcdState(&q, 1);
        ack_ = result == Sm8750AossQmpOk && bridge.ok && bridge.notified && q.messages == 1;
        return ack_;
    }

private:
    bool attempted_ = false, ack_ = false;
};
