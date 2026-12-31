// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The order of a recovery from a hang (baldur-gpu-recover=1), without the parts it moves: BaldurGpuPeers.h gives them.
// The ring starts again empty, and the jobs that were on it go back to the front of the core's line
// (GpuDevice::rewind), as Linux msm_gpu.c recover_worker replays them. Only the job after the completion observed by the hang
// detector is charged, with what else its program had waiting. If it finished while stopping, nobody is, and every remaining job
// runs again. That can repeat a partially executed command.
//
// A restart of the machine is armed before the first thing that cannot be undone and taken back after the last: a step that
// fails, and one that never returns, end in it. Nothing is tried twice, and after a failure nothing is started again.
namespace BaldurGpuRecover {

struct Outcome {
    bool ok = false;
    const char *step = nullptr;   // the one that failed, or why it did not begin
    bool begun = false;           // the restart was armed for it
    uint32_t replayed = 0;
};

// Peer:
//   const char *refuses()          why it cannot begin, null if it can; nothing changed
//   bool ahead(), back()           arm the restart, take it back
//   bool close()                   no submission from here on, and nobody at the ring any more
//   bool pause(), resume()         the completion interrupt, its handler and its work drained; open again
//   bool broken()                  the ring or the device was given up meanwhile
//   bool halt(), cycle()           the GPU stopped with GX off; CX off and on, the GMU started
//   uint32_t completed()           the CP's last completed fence, stable once halted
//   bool plan(bool charge, uint32_t &replayed)   the jobs back in the line, without the suspected one if it is charged. Takes the
//                                  device's lock: never inside cycle(), which holds the SMMU's (BaldurGpuCore.h BaldurGpuBanks)
//   bool start()                   the CP on its empty ring
//   bool whole()                   everything as after a start
//   void open(bool ok)             submissions again and the line on the ring, or the device lost
//   void retell()                  a fault while the restart was armed found it armed: say it again
template <class Peer> Outcome run(Peer &peer, uint32_t observed) {
    Outcome o;
    if ((o.step = peer.refuses())) return o;
    if (!peer.ahead()) {
        o.step = "no restart stands behind it";
        return o;
    }
    o.begun = true;
    const auto steps = [&] {
        o.step = "submissions under way";
        if (!peer.close()) return false;
        o.step = "drain";
        if (!peer.pause() || peer.broken()) return false;
        o.step = "halt";
        if (!peer.halt()) return false;
        o.step = "plan";
        // The last CP write can land during the drain. The job following that write was never observed hung.
        const uint32_t done = peer.completed();
        const bool charge = done == observed;
        if (!peer.plan(charge, o.replayed) || peer.broken() || peer.completed() != done) return false;
        o.step = "power cycle";
        if (!peer.cycle() || peer.broken()) return false;
        o.step = "CP start";
        if (!peer.start()) return false;
        o.step = "interrupt";
        return peer.resume() && !peer.broken() && peer.whole();
    };
    o.ok = steps();
    peer.open(o.ok);
    if (o.ok && peer.broken()) {
        o.ok = false;
        o.step = "opening";
    }
    if (o.ok && !peer.back()) {
        o.ok = false;
        o.step = "too late";
    }
    if (o.ok) {
        o.step = nullptr;
        peer.retell();
    }
    return o;
}

} // namespace BaldurGpuRecover
