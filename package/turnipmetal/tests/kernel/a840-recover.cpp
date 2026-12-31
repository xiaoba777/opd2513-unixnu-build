/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2: A840 recovery sequence host model (ported from Y700's BaldurGpuRecover test). */
#include "A840GpuRecover.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

// Every call in order, and one of them failing.
struct Peer {
    std::string order;
    std::string fail;
    std::string breaks;
    bool given = false, armed = false, open_ = true, lineOpen = true;
    uint32_t done = 7;
    bool call(const char *name)
    {
        order += name;
        order += ' ';
        if (breaks == name) given = true;
        return fail != name;
    }
    const char *refuses() { return call("refuses") ? nullptr : "a reason"; }
    bool ahead() { return armed = call("ahead"); }
    bool back() { assert(armed && open_); return !(armed = !call("back")); }
    bool close() { assert(armed); open_ = false; return call("close"); }
    bool pause() { assert(!open_ && lineOpen); lineOpen = false; return call("pause"); }
    bool broken() { return given; }
    bool halt() { assert(!lineOpen && armed); return call("halt"); }
    bool charged = false, moving = false, cycling = false;
    bool plan(bool charge, uint32_t &n)
    {
        assert(!cycling && !open_);
        charged = charge;
        n = 2;
        if (moving) ++done;
        return call("plan");
    }
    uint32_t completed() { return done; }
    bool cycle()
    {
        cycling = true;
        const bool ok = call("cycle");
        cycling = false;
        return ok;
    }
    bool start() { assert(!lineOpen); return call("start"); }
    bool resume() { lineOpen = true; return call("resume"); }
    bool whole() { return call("whole"); }
    void open(bool ok) { open_ = ok; if (!ok) given = true; call(ok ? "open" : "lost"); }
    void retell() { assert(!armed); call("retell"); }
};

int main()
{
    const std::string all = "refuses ahead close pause halt plan cycle start resume whole open back retell ";
    {
        Peer p;
        const auto o = A840GpuRecover::run(p, p.done);
        assert(p.charged && p.order == all && o.ok && o.begun && !o.step && o.replayed == 2);
        assert(!p.armed && p.open_ && !p.given);
    }
    // The fence moved during the halt: the job that was looked at is done, and nobody is charged with the next one.
    {
        Peer p;
        const auto o = A840GpuRecover::run(p, p.done - 1);
        assert(!p.charged && o.ok && p.order == all);
    }
    // The fence still moves after the halt: the GPU was not stopped, and the line may hold what it is running.
    {
        Peer p;
        p.moving = true;
        const auto o = A840GpuRecover::run(p, p.done);
        assert(!o.ok && p.armed && p.given && !std::strcmp(o.step, "plan"));
        assert(p.order == "refuses ahead close pause halt plan lost ");
    }
    // It does not begin: nothing was touched, and it is for the caller to give the device up.
    for (const char *no : {"refuses", "ahead"}) {
        Peer p;
        p.fail = no;
        const auto o = A840GpuRecover::run(p, p.done);
        assert(!o.ok && !o.begun && o.step && p.open_ && p.lineOpen && !p.given && !p.armed);
        assert(p.order == (std::string(no) == "refuses" ? "refuses " : "refuses ahead "));
    }
    // A step that fails is the last: the device is lost, the restart stands, nothing after it ran.
    for (const char *no : {"close", "pause", "halt", "plan", "cycle", "start", "resume", "whole"}) {
        Peer p;
        p.fail = no;
        const auto o = A840GpuRecover::run(p, p.done);
        assert(!o.ok && o.begun && o.step && p.armed && p.given && !p.open_);
        assert(p.order == all.substr(0, all.find(no)) + no + " lost ");
    }
    // The same when the device is given up by somebody else during one, up to the opening itself.
    for (const char *at : {"pause", "halt", "plan", "cycle", "resume", "open"}) {
        Peer p;
        p.breaks = at;
        const auto o = A840GpuRecover::run(p, p.done);
        assert(!o.ok && p.armed && p.given && p.order.find("back") == std::string::npos);
    }
    // The restart has begun already: too late, whatever runs.
    Peer late;
    late.fail = "back";
    const auto o = A840GpuRecover::run(late, late.done);
    assert(!o.ok && !std::strcmp(o.step, "too late") && late.order.find("retell") == std::string::npos);
    std::puts("a840 recover: ok");
    return 0;
}
