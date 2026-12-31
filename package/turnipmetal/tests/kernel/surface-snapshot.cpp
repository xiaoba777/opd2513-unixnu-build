/* SPDX-License-Identifier: MIT */
/* OPD C2: the display provider's non-blocking surface snapshots on the fake GPU. */
#include "GpuRig.h"

static void unknownAndEmpty()
{
    Rig rig;
    Client app(rig);
    Rig::surface(1,Page,{&app.task});
    const GpuBoCreated imported=app.import(1);
    CHECK(imported.handle);
    int not_a_surface=0;
    GpuSurfaceWait wait{};
    CHECK(rig.device.snapshotSurface(&not_a_surface,&wait)==kIOReturnNotFound);
    CHECK(rig.device.snapshotSurface(nullptr,&wait)==kIOReturnNotFound);
    CHECK(rig.device.snapshotSurface(Rig::surfaces()[1].get(),nullptr)==kIOReturnBadArgument);
    CHECK(rig.device.snapshotSurface(Rig::surfaces()[1].get(),&wait)==kIOReturnSuccess);
    CHECK(!wait.moment.timeline);
    CHECK(rig.device.surfaceWaitDone(wait));
    GpuDevice::releaseSurfaceWait(wait);
    CHECK(!wait.moment.timeline);
    GpuDevice::releaseSurfaceWait(wait);
}

static void snapshotFreezes()
{
    Rig rig;
    Client app(rig);
    Rig::surface(1,Page,{&app.task});
    const GpuBoCreated imported=app.import(1);
    const auto queue=app.queue();
    const std::vector<GpuSurfaceUse> writes={{imported.handle,GpuSurfaceWrite,0}};

    app.submit(queue.handle,{{app.ib(1)},writes});
    rig.settle();
    GpuSurfaceWait first{};
    CHECK(rig.device.snapshotSurface(Rig::surfaces()[1].get(),&first)==kIOReturnSuccess);
    CHECK(first.moment.timeline && !rig.device.surfaceWaitDone(first));

    /* A later submission changes the surface's newest write but not the first snapshot. */
    app.submit(queue.handle,{{app.ib(2)},writes});
    rig.settle();
    GpuSurfaceWait second{};
    CHECK(rig.device.snapshotSurface(Rig::surfaces()[1].get(),&second)==kIOReturnSuccess);
    CHECK(second.moment.timeline && !rig.device.surfaceWaitDone(second));

    CHECK(rig.step());
    rig.interrupt();
    CHECK(rig.device.surfaceWaitDone(first));
    CHECK(!rig.device.surfaceWaitDone(second));
    rig.run();
    CHECK(rig.device.surfaceWaitDone(second));

    GpuDevice::releaseSurfaceWait(first);
    GpuDevice::releaseSurfaceWait(second);
}

static void lostDevice()
{
    Rig rig;
    Client app(rig);
    Rig::surface(1,Page,{&app.task});
    const GpuBoCreated imported=app.import(1);
    CHECK(imported.handle);
    rig.device.lose();
    GpuSurfaceWait wait{};
    CHECK(rig.device.snapshotSurface(Rig::surfaces()[1].get(),&wait)==kIOReturnNotResponding);
    GpuDevice::releaseSurfaceWait(wait);
}

int main()
{
    std::setvbuf(stdout,nullptr,_IONBF,0);
    unknownAndEmpty();
    snapshotFreezes();
    lostDevice();
    HostShutdown();
    if(!failures)std::puts("surface snapshot: ok");
    return failures!=0;
}
