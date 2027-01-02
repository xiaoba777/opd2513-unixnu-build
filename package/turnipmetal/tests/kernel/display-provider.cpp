/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2: the KMD display provider over the real core and the fake GPU. */
#include "GpuRig.h"
#include "GpuUserClient.h"
#include "TurnipMetalDisplay.h"
#include <atomic>
#include <thread>
#include <vector>

static GpuDevice *gStarted = nullptr;
GpuDevice *GpuStarted() { return gStarted; }

static void withoutDevice()
{
    const TurnipMetalDisplayProvider *provider = turnipmetal_display_provider();
    CHECK(provider && provider->snapshot && provider->poll && provider->release);
    if (!provider) return;
    int surface = 0;
    uint64_t token = 42;
    CHECK(provider->snapshot(nullptr, &surface, 0, &token) == static_cast<uint32_t>(TurnipMetalFrameLost));
    CHECK(token == 0);
    CHECK(provider->poll(nullptr, 0, 0, nullptr) == static_cast<uint32_t>(TurnipMetalFrameInvalid));
}

static void snapshotsAndPolls()
{
    Rig rig;
    gStarted = &rig.device;
    const TurnipMetalDisplayProvider *provider = turnipmetal_display_provider();
    CHECK(provider != nullptr);
    if (!provider) return;
    Client app(rig);
    Rig::surface(1, Page, {&app.task});
    const GpuBoCreated imported = app.import(1);
    CHECK(imported.handle);
    int unknown = 0;
    uint64_t token = 1;
    CHECK(provider->snapshot(nullptr, &unknown, 0, &token) == static_cast<uint32_t>(TurnipMetalFrameUnknown));
    CHECK(token == 0);
    const void *surface = Rig::surfaces()[1].get();
    CHECK(provider->snapshot(nullptr, surface, 0, &token) == static_cast<uint32_t>(TurnipMetalFrameComplete));
    CHECK(token == 0);

    const auto queue = app.queue();
    const std::vector<GpuSurfaceUse> writes = {{imported.handle, GpuSurfaceWrite, 0}};
    app.submit(queue.handle, {{app.ib(1)}, writes});
    rig.settle();
    token = 0;
    CHECK(provider->snapshot(nullptr, surface, 0, &token) == static_cast<uint32_t>(TurnipMetalFramePending));
    CHECK(token != 0);
    uint64_t done = 9;
    CHECK(provider->poll(nullptr, token, 0, &done) == static_cast<uint32_t>(TurnipMetalFramePending));
    CHECK(done == 0);
    CHECK(rig.step());
    rig.interrupt();
    CHECK(provider->poll(nullptr, token, 0, &done) == static_cast<uint32_t>(TurnipMetalFrameComplete));
    provider->release(nullptr, token);
    CHECK(provider->poll(nullptr, token, 0, &done) == static_cast<uint32_t>(TurnipMetalFrameInvalid));
    CHECK(provider->snapshot(nullptr, surface, 0, &token) == static_cast<uint32_t>(TurnipMetalFrameComplete));
    gStarted = nullptr;
}

static void lostDevice()
{
    Rig rig;
    gStarted = &rig.device;
    const TurnipMetalDisplayProvider *provider = turnipmetal_display_provider();
    if (!provider) return;
    Client app(rig);
    Rig::surface(1, Page, {&app.task});
    const GpuBoCreated imported = app.import(1);
    CHECK(imported.handle);
    rig.device.lose();
    uint64_t token = 7;
    CHECK(provider->snapshot(nullptr, Rig::surfaces()[1].get(), 0, &token) ==
          static_cast<uint32_t>(TurnipMetalFrameLost));
    CHECK(token == 0);
    gStarted = nullptr;
}

/* Poll and release must not share a wait the release has already freed or a later
 * snapshot has reused. The fake write below never completes, so a poll of a
 * released token may be Invalid, or Pending if it took the token before release,
 * but it must never report Complete. */
static void concurrentPollAndRelease()
{
    Rig rig;
    gStarted = &rig.device;
    const TurnipMetalDisplayProvider *provider = turnipmetal_display_provider();
    CHECK(provider != nullptr);
    if (!provider) return;
    Client app(rig);
    Rig::surface(1, Page, {&app.task});
    const GpuBoCreated imported = app.import(1);
    CHECK(imported.handle);
    const auto queue = app.queue();
    const std::vector<GpuSurfaceUse> writes = {{imported.handle, GpuSurfaceWrite, 0}};
    app.submit(queue.handle, {{app.ib(1)}, writes});
    rig.settle();
    const void *surface = Rig::surfaces()[1].get();

    std::atomic<uint64_t> token{0};
    std::atomic<bool> running{true};
    std::atomic<unsigned> ready{0};
    std::atomic<unsigned> bad{0};
    constexpr unsigned pollers = 4;
    auto pollLoop = [&] {
        ready.fetch_add(1, std::memory_order_release);
        while (running.load(std::memory_order_acquire)) {
            const uint64_t current = token.load(std::memory_order_acquire);
            if (!current) {
                std::this_thread::yield();
                continue;
            }
            uint64_t done = 0;
            const uint32_t result = provider->poll(nullptr, current, 0, &done);
            if (result != static_cast<uint32_t>(TurnipMetalFramePending) &&
                result != static_cast<uint32_t>(TurnipMetalFrameInvalid)) {
                const unsigned seen = bad.fetch_add(1, std::memory_order_relaxed);
                if (!seen)
                    std::printf("unexpected poll result %u for token %#llx\n", result,
                                static_cast<unsigned long long>(current));
            }
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < pollers; ++i) threads.emplace_back(pollLoop);
    while (ready.load(std::memory_order_acquire) != pollers) std::this_thread::yield();
    unsigned pending = 0;
    for (unsigned i = 0; i < 20000; ++i) {
        uint64_t current = 0;
        const uint32_t result = provider->snapshot(nullptr, surface, 0, &current);
        if (result == static_cast<uint32_t>(TurnipMetalFrameBusy)) {
            CHECK(current == 0);
            std::this_thread::yield();
            continue;
        }
        CHECK(result == static_cast<uint32_t>(TurnipMetalFramePending));
        CHECK(current != 0);
        if (result != static_cast<uint32_t>(TurnipMetalFramePending) || !current) {
            bad.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        ++pending;
        token.store(current, std::memory_order_release);
        std::this_thread::yield();
        provider->release(nullptr, current);
        token.store(0, std::memory_order_release);
    }
    CHECK(pending > 1000);
    running.store(false, std::memory_order_release);
    for (auto &thread : threads) thread.join();
    CHECK(bad.load() == 0);
    gStarted = nullptr;
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    withoutDevice();
    snapshotsAndPolls();
    lostDevice();
    concurrentPollAndRelease();
    HostShutdown();
    if (!failures) std::puts("display provider: ok");
    return failures != 0;
}
