// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/turnipmetal/TurnipMetalDisplay.h"
#include <cassert>
#include <cstdio>

namespace {

struct Fake {
    unsigned snapshotCalls = 0;
    unsigned pollCalls = 0;
    unsigned releaseCalls = 0;

    const void *snapshotSurfaces[4] = {};
    uint32_t snapshotStatus[4] = {};
    uint64_t snapshotTokens[4] = {};

    uint64_t pollTokens[4] = {};
    uint32_t pollStatus[4] = {};
    uint64_t pollDone[4] = {};

    uint64_t releaseTokens[8] = {};
    uint64_t expectedNow = 0;
    bool wrong = false;
};

uint32_t snapshot(void *context, const void *surface, uint64_t now, uint64_t *token)
{
    Fake &fake = *static_cast<Fake *>(context);
    if (now != fake.expectedNow || fake.snapshotCalls >= 4) {
        fake.wrong = true;
        return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    }
    const unsigned at = fake.snapshotCalls++;
    if (fake.snapshotSurfaces[at] != surface) fake.wrong = true;
    const uint32_t status = fake.snapshotStatus[at];
    if (status == static_cast<uint32_t>(TurnipMetalFramePending))
        *token = fake.snapshotTokens[at];
    else
        *token = 0;
    return status;
}

uint32_t poll(void *context, uint64_t token, uint64_t now, uint64_t *done)
{
    Fake &fake = *static_cast<Fake *>(context);
    if (now != fake.expectedNow) {
        fake.wrong = true;
        return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    }
    ++fake.pollCalls;
    unsigned at = 0;
    while (at < 4 && fake.pollTokens[at] != token) ++at;
    if (at == 4) {
        fake.wrong = true;
        return static_cast<uint32_t>(TurnipMetalFrameInvalid);
    }
    *done = fake.pollDone[at];
    return fake.pollStatus[at];
}

void release(void *context, uint64_t token)
{
    Fake &fake = *static_cast<Fake *>(context);
    if (fake.releaseCalls >= 8 || fake.releaseTokens[fake.releaseCalls] != token) fake.wrong = true;
    ++fake.releaseCalls;
}

TurnipMetalDisplayProvider providerFor(Fake &fake)
{
    TurnipMetalDisplayProvider provider{};
    provider.context = &fake;
    provider.snapshot = snapshot;
    provider.poll = poll;
    provider.release = release;
    return provider;
}

}

int main()
{
    static int surfaces[5] = {};

    // Empty frames need no snapshot.
    {
        Fake fake;
        TurnipMetalDisplayProvider provider = providerFor(fake);
        fake.expectedNow = 1;
        TurnipMetalDisplayFrame frame{};
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, nullptr, 0, 1) ==
               static_cast<uint32_t>(TurnipMetalFrameComplete));
        assert(fake.snapshotCalls == 0 && fake.pollCalls == 0 && fake.releaseCalls == 0);
        assert(frame.count == 0);
    }

    // Null surfaces are skipped; an all-complete snapshot returns Complete without tokens.
    {
        Fake fake;
        TurnipMetalDisplayProvider provider = providerFor(fake);
        fake.expectedNow = 2;
        fake.snapshotSurfaces[0] = &surfaces[0];
        fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFrameComplete);
        fake.snapshotSurfaces[1] = &surfaces[2];
        fake.snapshotStatus[1] = static_cast<uint32_t>(TurnipMetalFrameComplete);
        const void *list[4] = {&surfaces[0], nullptr, &surfaces[2], nullptr};
        TurnipMetalDisplayFrame frame{};
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, list, 4, 2) ==
               static_cast<uint32_t>(TurnipMetalFrameComplete));
        assert(fake.snapshotCalls == 2 && fake.pollCalls == 0 && fake.releaseCalls == 0 && !fake.wrong);
        assert(frame.count == 0 && frame.done == 0);
    }

    // A pending snapshot keeps its tokens; polls only those tokens, and merge completion timestamps.
    {
        Fake fake;
        TurnipMetalDisplayProvider provider = providerFor(fake);
        fake.expectedNow = 3;
        fake.snapshotSurfaces[0] = &surfaces[0];
        fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFramePending);
        fake.snapshotTokens[0] = 10;
        fake.snapshotSurfaces[1] = &surfaces[1];
        fake.snapshotStatus[1] = static_cast<uint32_t>(TurnipMetalFrameComplete);
        fake.snapshotSurfaces[2] = &surfaces[2];
        fake.snapshotStatus[2] = static_cast<uint32_t>(TurnipMetalFramePending);
        fake.snapshotTokens[2] = 30;
        fake.pollTokens[0] = 10;
        fake.pollStatus[0] = static_cast<uint32_t>(TurnipMetalFrameComplete);
        fake.pollDone[0] = 100;
        fake.pollTokens[1] = 30;
        fake.pollStatus[1] = static_cast<uint32_t>(TurnipMetalFramePending);
        const void *list[3] = {&surfaces[0], &surfaces[1], &surfaces[2]};
        TurnipMetalDisplayFrame frame{};
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, list, 3, 3) ==
               static_cast<uint32_t>(TurnipMetalFramePending));
        assert(frame.count == 2 && frame.token[0] == 10 && frame.token[1] == 30);
        assert(fake.snapshotCalls == 3 && fake.pollCalls == 0);

        assert(TurnipMetalDisplayFramePoll(&provider, &frame, 3) ==
               static_cast<uint32_t>(TurnipMetalFramePending));
        assert(frame.done == 100 && fake.snapshotCalls == 3 && fake.pollCalls == 2);

        fake.pollStatus[1] = static_cast<uint32_t>(TurnipMetalFrameComplete);
        fake.pollDone[1] = 200;
        assert(TurnipMetalDisplayFramePoll(&provider, &frame, 3) ==
               static_cast<uint32_t>(TurnipMetalFrameComplete));
        assert(frame.done == 200 && fake.snapshotCalls == 3 && fake.pollCalls == 4 && !fake.wrong);

        fake.releaseTokens[0] = 10;
        fake.releaseTokens[1] = 30;
        TurnipMetalDisplayFrameRelease(&provider, &frame);
        assert(fake.releaseCalls == 2 && frame.count == 0 && frame.done == 0);
        assert(frame.token[0] == 0 && frame.token[1] == 0);
        TurnipMetalDisplayFrameRelease(&provider, &frame);
        assert(fake.releaseCalls == 2);
    }

    // A snapshot failure releases the tokens already taken and returns the failing status.
    {
        const uint32_t failures[] = {
            static_cast<uint32_t>(TurnipMetalFrameLost),
            static_cast<uint32_t>(TurnipMetalFrameUnknown),
            static_cast<uint32_t>(TurnipMetalFrameBusy),
            static_cast<uint32_t>(TurnipMetalFrameInvalid),
        };
        for (uint32_t failure : failures) {
            Fake fake;
            TurnipMetalDisplayProvider provider = providerFor(fake);
            fake.expectedNow = 4;
            fake.snapshotSurfaces[0] = &surfaces[0];
            fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFramePending);
            fake.snapshotTokens[0] = 77;
            fake.snapshotSurfaces[1] = &surfaces[1];
            fake.snapshotStatus[1] = failure;
            fake.releaseTokens[0] = 77;
            const void *list[2] = {&surfaces[0], &surfaces[1]};
            TurnipMetalDisplayFrame frame{};
            assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, list, 2, 4) == failure);
            assert(fake.snapshotCalls == 2 && fake.releaseCalls == 1 && !fake.wrong);
            assert(frame.count == 0 && frame.done == 0 && frame.token[0] == 0);
        }
    }

    // A poll failure leaves the tokens for the caller to release, and keeps completion timestamps already seen.
    {
        Fake fake;
        TurnipMetalDisplayProvider provider = providerFor(fake);
        fake.expectedNow = 5;
        fake.snapshotSurfaces[0] = &surfaces[0];
        fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFramePending);
        fake.snapshotTokens[0] = 5;
        fake.snapshotSurfaces[1] = &surfaces[1];
        fake.snapshotStatus[1] = static_cast<uint32_t>(TurnipMetalFramePending);
        fake.snapshotTokens[1] = 6;
        fake.pollTokens[0] = 5;
        fake.pollStatus[0] = static_cast<uint32_t>(TurnipMetalFrameComplete);
        fake.pollDone[0] = 42;
        fake.pollTokens[1] = 6;
        fake.pollStatus[1] = static_cast<uint32_t>(TurnipMetalFrameLost);
        fake.releaseTokens[0] = 5;
        fake.releaseTokens[1] = 6;
        const void *list[2] = {&surfaces[0], &surfaces[1]};
        TurnipMetalDisplayFrame frame{};
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, list, 2, 5) ==
               static_cast<uint32_t>(TurnipMetalFramePending));
        assert(TurnipMetalDisplayFramePoll(&provider, &frame, 5) ==
               static_cast<uint32_t>(TurnipMetalFrameLost));
        assert(frame.count == 2 && frame.done == 42 && frame.token[0] == 5 && frame.token[1] == 6);
        TurnipMetalDisplayFrameRelease(&provider, &frame);
        assert(fake.releaseCalls == 2 && !fake.wrong);
    }

    // Provider and argument validation.
    {
        Fake fake;
        TurnipMetalDisplayProvider provider = providerFor(fake);
        TurnipMetalDisplayFrame frame{};
        fake.expectedNow = 6;
        assert(TurnipMetalDisplayFrameSnapshot(nullptr, &frame, nullptr, 0, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(TurnipMetalDisplayFrameSnapshot(&provider, nullptr, nullptr, 0, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(TurnipMetalDisplayFramePoll(nullptr, &frame, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(TurnipMetalDisplayFramePoll(&provider, nullptr, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        const void *tooMany[5] = {&surfaces[0], &surfaces[1], &surfaces[2], &surfaces[3], &surfaces[4]};
        const void *one[1] = {&surfaces[4]};
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, tooMany, 5, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, nullptr, 1, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        frame.count = 1;
        assert(TurnipMetalDisplayFrameSnapshot(&provider, &frame, one, 1, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(fake.snapshotCalls == 0 && fake.pollCalls == 0);

        TurnipMetalDisplayProvider absent = provider;
        absent.snapshot = nullptr;
        frame.count = 0;
        assert(TurnipMetalDisplayFrameSnapshot(&absent, &frame, nullptr, 0, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        TurnipMetalDisplayProvider noRelease = provider;
        noRelease.release = nullptr;
        assert(TurnipMetalDisplayFrameSnapshot(&noRelease, &frame, nullptr, 0, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        TurnipMetalDisplayProvider noPoll = provider;
        noPoll.poll = nullptr;
        assert(TurnipMetalDisplayFramePoll(&noPoll, &frame, 6) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        TurnipMetalDisplayFrameRelease(nullptr, nullptr);
    }

    // Surface lists include the request's surfaces alongside the primary and overlay slots, dedupe, and refuse overflow.
    {
        static int a, b, c, d, e;
        const void *request[4] = {&a, &b, nullptr, &d};
        const void *extra[1] = {&b};
        const void *out[4] = {};
        unsigned count = 99;
        assert(TurnipMetalDisplayCollectSurfaces(request, 4, nullptr, extra, 1, out, &count) ==
               static_cast<uint32_t>(TurnipMetalFrameComplete));
        assert(count == 3 && out[0] == &a && out[1] == &b && out[2] == &d);
        count = 99;
        assert(TurnipMetalDisplayCollectSurfaces(request, 4, &c, extra, 1, out, &count) ==
               static_cast<uint32_t>(TurnipMetalFrameComplete));
        assert(count == 4 && out[0] == &a && out[1] == &b && out[2] == &d && out[3] == &c);

        const void *overflowRequest[4] = {&a, &b, &c, &d};
        const void *overflowExtra[1] = {&e};
        assert(TurnipMetalDisplayCollectSurfaces(overflowRequest, 4, &c, overflowExtra, 1, out, &count) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(count == 0);
        assert(TurnipMetalDisplayCollectSurfaces(nullptr, 1, nullptr, nullptr, 0, out, &count) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(TurnipMetalDisplayCollectSurfaces(nullptr, 0, nullptr, nullptr, 0, nullptr, &count) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
        assert(TurnipMetalDisplayCollectSurfaces(nullptr, 0, nullptr, nullptr, 0, out, nullptr) ==
               static_cast<uint32_t>(TurnipMetalFrameInvalid));
    }

    // Wrapper mapping Unknown (CPU-rendered / non-TurnipMetal surfaces) to Complete.
    {
        auto wrapAllowCpu = [](const TurnipMetalDisplayProvider *base) {
            TurnipMetalDisplayProvider w{};
            w.context = const_cast<TurnipMetalDisplayProvider *>(base);
            w.snapshot = [](void *ctx, const void *surface, uint64_t now, uint64_t *token) -> uint32_t {
                const auto *p = static_cast<const TurnipMetalDisplayProvider *>(ctx);
                const uint32_t st = p->snapshot(p->context, surface, now, token);
                return st == static_cast<uint32_t>(TurnipMetalFrameUnknown)
                    ? static_cast<uint32_t>(TurnipMetalFrameComplete) : st;
            };
            w.poll = [](void *ctx, uint64_t token, uint64_t now, uint64_t *done) -> uint32_t {
                const auto *p = static_cast<const TurnipMetalDisplayProvider *>(ctx);
                return p->poll(p->context, token, now, done);
            };
            w.release = [](void *ctx, uint64_t token) {
                const auto *p = static_cast<const TurnipMetalDisplayProvider *>(ctx);
                p->release(p->context, token);
            };
            return w;
        };

        // Mixed [Pending(88), Unknown] waits for 88 then completes and releases 88.
        {
            Fake fake;
            TurnipMetalDisplayProvider base = providerFor(fake);
            TurnipMetalDisplayProvider wrapped = wrapAllowCpu(&base);
            fake.expectedNow = 7;
            fake.snapshotSurfaces[0] = &surfaces[0];
            fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFramePending);
            fake.snapshotTokens[0] = 88;
            fake.snapshotSurfaces[1] = &surfaces[1];
            fake.snapshotStatus[1] = static_cast<uint32_t>(TurnipMetalFrameUnknown);
            fake.pollTokens[0] = 88;
            fake.pollStatus[0] = static_cast<uint32_t>(TurnipMetalFrameComplete);
            fake.pollDone[0] = 300;
            fake.releaseTokens[0] = 88;
            const void *list[2] = {&surfaces[0], &surfaces[1]};
            TurnipMetalDisplayFrame frame{};
            assert(TurnipMetalDisplayFrameSnapshot(&wrapped, &frame, list, 2, 7) ==
                   static_cast<uint32_t>(TurnipMetalFramePending));
            assert(frame.count == 1 && frame.token[0] == 88);
            assert(TurnipMetalDisplayFramePoll(&base, &frame, 7) ==
                   static_cast<uint32_t>(TurnipMetalFrameComplete));
            assert(frame.done == 300);
            TurnipMetalDisplayFrameRelease(&base, &frame);
            assert(fake.releaseCalls == 1 && frame.count == 0 && !fake.wrong);
        }

        // All-Unknown returns Complete immediately with no held tokens.
        {
            Fake fake;
            TurnipMetalDisplayProvider base = providerFor(fake);
            TurnipMetalDisplayProvider wrapped = wrapAllowCpu(&base);
            fake.expectedNow = 8;
            fake.snapshotSurfaces[0] = &surfaces[0];
            fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFrameUnknown);
            fake.snapshotSurfaces[1] = &surfaces[1];
            fake.snapshotStatus[1] = static_cast<uint32_t>(TurnipMetalFrameUnknown);
            const void *list[2] = {&surfaces[0], &surfaces[1]};
            TurnipMetalDisplayFrame frame{};
            assert(TurnipMetalDisplayFrameSnapshot(&wrapped, &frame, list, 2, 8) ==
                   static_cast<uint32_t>(TurnipMetalFrameComplete));
            assert(frame.count == 0 && fake.releaseCalls == 0 && !fake.wrong);
        }

        // Mixed [Pending(99), Lost] still fails closed with Lost and releases 99.
        {
            Fake fake;
            TurnipMetalDisplayProvider base = providerFor(fake);
            TurnipMetalDisplayProvider wrapped = wrapAllowCpu(&base);
            fake.expectedNow = 9;
            fake.snapshotSurfaces[0] = &surfaces[0];
            fake.snapshotStatus[0] = static_cast<uint32_t>(TurnipMetalFramePending);
            fake.snapshotTokens[0] = 99;
            fake.snapshotSurfaces[1] = &surfaces[1];
            fake.snapshotStatus[1] = static_cast<uint32_t>(TurnipMetalFrameLost);
            fake.releaseTokens[0] = 99;
            const void *list[2] = {&surfaces[0], &surfaces[1]};
            TurnipMetalDisplayFrame frame{};
            assert(TurnipMetalDisplayFrameSnapshot(&wrapped, &frame, list, 2, 9) ==
                   static_cast<uint32_t>(TurnipMetalFrameLost));
            assert(frame.count == 0 && fake.releaseCalls == 1 && !fake.wrong);
        }
    }

    std::puts("TurnipMetal display fence tests passed");
    return 0;
}
