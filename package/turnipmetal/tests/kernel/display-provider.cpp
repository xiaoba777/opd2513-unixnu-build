/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* OPD C2: the KMD display provider over the real core and the fake GPU. */
#include "GpuRig.h"
#include "GpuUserClient.h"
#include "TurnipMetalDisplay.h"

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

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    withoutDevice();
    snapshotsAndPolls();
    lostDevice();
    HostShutdown();
    if (!failures) std::puts("display provider: ok");
    return failures != 0;
}
