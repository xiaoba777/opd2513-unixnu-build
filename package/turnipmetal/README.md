# TurnipMetal C2 port (OPD2513)

## Route change: Y700 Gen5 A840 hardware base (current)

On 2026-12-31 the user chose to move the A840 kernel hardware layer from the
hand-written C2 units to the current Y700 Gen5 (SM8850/A840) TurnipMetal
stack. The imported vendor tree is under `y700/`; see its `README.md`,
`UPSTREAM` and `SOURCES`. This branch is `c2-turnipmetal-y700`. The existing
`c2-turnipmetal` branch and the verified 16 KiB NativeMetal image stay as the
fallback. The C2 slices below are the previous hand-written hardware layer and
remain for reference; they are no longer the active KMD base.

The import is a logic/porting base only. No Y700 generated board or profile
header is accepted as OPD2513 truth: `BaldurGpuBoard.h` and `Profile.h` are
deliberately not imported, and the Y700-specific ICC/TCS/bandwidth assumptions
in the source must be checked against OPD's live.dts and the hardware
baseline before they are built into an image. The OPD firmware lengths and
hashes are in `opd/y700/baldur/StockFirmware.h`; no firmware bytes are in Git.
The first 4K Y700 link is static; Y700's native-kext vtable/accelerator and
display units stay out of it, while OPD's runtime accelerator and display
provider remain. See `y700/PORTING.md`.

The user also chose the full Y700 GPU platform (including A840Platform's GPU
power/clock/ICC/DRV-2), so the required Y700 XNU support listed in
`y700/XNU_DEPS.md` is part of the port. OPD's GPU/GMU OPP table has been
generated from the OPD live.dts into `opd/y700/A840ProfileOpd.h`, and the OPD
board windows/IRQs/streams into `opd/y700/BaldurGpuBoard.h`. The OPD
`Profile.h` wrapper and runtime AOP-DB usage are in source.
`opd/y700/gen_clx.py` now generates the real A840 CLX header from a local A6XX
catalog (values kept outside Git). The Y700 archive builder has a bootable
mode (`--bootable --clx-header`) and the link gate has `--require-bootable`.
A bootable 46-object / 3,916,176 B archive and 66-object link passed the R39
host gates. The R39 final 4K Y700 kernel was then linked and prelinked
(145,883,136 B, SHA-256
`3ebf16d5c6fa6afd5053c352fa03f8d1d1c26f7aaf32afcef37d8a238ac6305c`;
`mapping_complete=true`, 10/10 IOSurface redirects to
`com.apple.iokit.IOSurface`). R41 then built the first complete host boot
payload and boot images using the R40 kernel and a 66-entry TurnipMetal-only
addon (zero NativeMetal entries, with audio and GPU firmware); the images are
host-only and no successful device validation has run. R42 rebuilt the 4K kernel with the
live GPU TSENS telemetry bridge and regenerated the host images, runtime addon,
trust cache and firmware; those images are also host-only. R43 added the
committed full-image wrapper `scripts/build-iceland-y700-full-image.py`; R44 ran
it end to end and built the current host images, with the same kernel, addon
and trust as R42 and a regenerated UEFI firmware. R44 was later RAM-booted once
(R47) with explicit approval; the attempt failed at the initial launchd
MAC/AMFI policy and returned to Android. See
[profiles/y700-4k/DEVICE_VALIDATION.md](../../profiles/y700-4k/DEVICE_VALIDATION.md).
The reproducible opt-in overlays
are tracked in `profiles/y700-4k/` and materialized by
`scripts/build-iceland-y700-kernel.py`; the root board/defconfig remain the
default 16 KiB NativeMetal route. The static Y700 A840 source set has also
passed a 4K XNU compile-only gate: 46 source objects (37 C++, 9 C),
3,916,176 B archive, no compiler warnings. That gate applies the shared C-ABI
ptrauth annotations, keeps XNU's `-mkernel` for C objects, verifies every file
in `y700/UPSTREAM` against its SHA-256, and validates the first GPU
boot-argument profile. It is:

```sh
python3 package/build-iceland-y700-a840.py \
  --tree "$TREE" --device "$DEVICE" --compile-only
```

The bootable variant is
`python3 package/build-iceland-y700-a840.py --bootable --clx-header FILE`;
see `y700/PORTING.md` for the generated-header and private-catalog rules.

It excludes the Y700 native-kext accelerator/display/glue units, includes the
firmware/platform service (`BaldurGpu.cpp`) and does not compile the
TurnipMetal core. The combined core + Y700 relocatable link
gate now combines the intended first-link objects with `ld -r` (validation only;
final XNU link is separate):
20 selected core objects (the five retired C2 objects, including the old
A840GpuHangMonitor, are filtered out; the OPD ArmCpu, CPU-idle, IOSurface
binding and RPMh/QMP bridge objects are among the selected objects) + 46 Y700
objects = 66 objects, no linker warnings, 464 undefined symbols, 464 resolved
by the current 4K XNU baseline, and 0 allowlisted dependencies (0 unexpected).
The final XNU link does not use this `ld -r` combined object; it force-loads the
filtered core and Y700 archives directly and adds `libY700A840Compat.a`, because
the combined object corrupted the 10 IOSurface adapter branch stubs in R39. The
separate compat archive supplies IrisMmu's upstream ArmSmmu4K Live/Program API
and the 17 retired C2/NativeMetal hooks. Sixteen remain inactive;
`iceland_gpu_telemetry` now maps live.dts `tsens5@0x0c22e000` and reports the
live GPU temperature while feeding the Y700 idle top's heat input. OPD thermal
leveling and the battery probe now receive the GPU temperature; `baldur-gpu-top`
remains off.

The link gate now also fails on a stale allowlist entry and enforces that only
`A840TurnipAccelerator.o` references `GpuStart`, and that the Y700 archive
defines the `baldur_gpu_probe` boot entry. The allowlist has dropped from 24
to 0 over these steps: `A830Votes.cpp`,
`NativeAdrenoGmuMemory.cpp`, `Sm8750SocInfo.c` and
`drivers/soc/usb/Sm8750Dwc3/SharedWords.cpp` are now imported into the static
Y700 stack, and the Y700 platform's native `NativeAdrenoGpuPublished` service
and `GpuStart` call were replaced by the OPD runtime accelerator, removing the
three `AppleARMIODevice` dependencies. `opd/ArmCpuBridge.cpp` now supplies the
Y700 `armcpu_spi_set_enabled` name by mapping it to OPD ArmCpu's
`armcpu_spi_mask`; the host test checks the enabled/masked polarity. The
`opd/CpuIdleBridge.cpp` supplies the Y700 cpuidle latency hold/release names
through OPD's `armcpu_psci_idle_hold(2u, ...)`, keeping OPD's USB hold bit
(1u) separate; it implements Y700's eight-slot handle API and is covered by
`tests/CpuIdleBridgeTest.cpp`. The idle entry honors the hold mask only after
`patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch` is built into the
4K XNU; the base OPD PSCI patch stored the mask but did not check it. The new
patch is in the device series, and the R39 final kernel was built with it; the
compiled `iceland_cpuidle.c` contains the hold-mask check. The 10 IOSurface
names are supplied by OPD fixed-address N_ABS adapter stubs generated from
`opd/iosurface-bindings-26C5035r.json`. The final 4K `kernel.macho` is a
prelinked MH_FILESET that retains Apple's `com.apple.iokit.IOSurface` kext;
XnuPrelink retargets the adapters to it, as it already does for the display's
IOMobileFramebufferLegacy adapters. The binding table pins the 26C5035r
kernelcache and collection slide, and the 10 targets were checked against the
original kernelcache and final fileset. The R39 final prelink validated all 10
redirects to `com.apple.iokit.IOSurface` and reported `mapping_complete=true`
with 817 native original branches. The host test
`tests/IOSurfaceBindingsTest.py` checks the pin. The
`opd/RpmhQmpBridge.cpp` defines the two Y700 QMP/DRV-2 owner words and the
active-only `sm8750_rpmh_write_batch` adapter over OPD's `qcom_rpmh_*`
generator (TCS 2). OPD's QMP lock uses the same QMP owner word with its own
tag, and the OPD WCN/ADSP RPMh paths use the shared DRV-2 owner word and
clear CMD_WAIT_FOR_CMPL after each active transaction so A840Rsc's idle check
holds. The host test `tests/QcomOwnerLockTest.cpp` checks the tags; the link
gate now has no unresolved symbols. The allowlist file
`y700/LINK_UNRESOLVED.txt` is empty; see
`y700/XNU_DEPS.md` for owners and candidate patches. The link gate command is:

```sh
python3 package/link-iceland-y700-a840.py \
  --tree "$TREE" --device "$DEVICE" --link-only
```

The final gate run adds `--require-bootable` to reject an archive built from
the CLX protocol fixture.

The first static GPU boot-argument profile is in `opd/y700/BOOT_ARGS.md`; it
includes `gpu-metal=2` for the OPD TurnipMetal display provider, keeps
`gpu-addon=1 gpu-bundle-system=1` for the GPU addon and refuses the old C2
display hand-off `fb-gpu=1`. The Turnip/metal2vulkan/Metal plugin bundle is not
vendored in this repository, but `scripts/build-opd2513-runtime.py` can stage
an external prebuilt A840 bundle from `OPD_TURNIPMETAL_BUNDLE` into the runtime
GPU addon and owner trust cache: it validates the metadata, signatures and
CDHashes, removes the NativeMetal GPU entries, installs
`GPUBundles/TurnipMetal.bundle` and writes `opd2513-turnipmetal.json`. The
runtime can also build/sign the OPD-adapted Y700 `adreno-firmware` helper and
stage it with the four verified gen80200 images when `OPD_GPU_FIRMWARE_DIR` is
set, adding the helper CDHash to the owner trust cache. The R42 4K XNU
kernel link/prelink and the R44 full host boot payload/GPU addon are complete;
device validation of the firmware service and TurnipMetal plugin/compiler
through the addon is still pending; R47 stopped at launchd before this stage. The device series now includes
`patches/xnu-12377/iceland-turnipmetal-gpu-addon-probe.patch`, which makes the
macOS addon-ready probe accept `TurnipMetal.bundle/Contents/Info.plist` as well
as NativeMetal's; it is built into the R39 final kernel, whose compiled
`kern_exec.c` accepts the TurnipMetal probe. It also includes
`patches/xnu-12377/iceland-cpuidle-honor-hold-mask.patch` for the CPU-idle
bridge described above; both patches are built into the R39 final kernel. See
`y700/PORTING.md` and
`opd/y700/BOOT_ARGS.md`.

This directory is the C2 port of TurnipMetal's kernel side to OPD2513. The
existing 16 KiB NativeMetal image remains the fallback until TurnipMetal is
validated on the tablet. The experimental path is a separate 4 KiB XNU image
with TurnipMetal only; the old Adreno740 KMD is not linked with this core
(both define `AGXDeviceUserClient` and other symbols).

## Slice 1: host-only compile gate

`kernel/`, `gpu_abi.h` and `tests/kernel/` are vendored from TurnipMetal. See
`UPSTREAM` for the commit, the Y700 A840 patch, the test-only scheduler fix
and per-file SHA-256 values, and `LICENSE` for the licences.

Linux host tests (also run by the `turnipmetal-kernel-host` CI job):

```sh
bash package/turnipmetal/tests/run-kernel-host.sh
```

Compile the core with an OPD XNU 4 KiB compile record:

```sh
python3 package/build-iceland-turnipmetal.py \
  --tree "$TREE" --device "$DEVICE" --compile-only
```

The script copies the core under `$TREE/build/turnipmetal/src`, annotates the
staged ArmSmmu4K C headers for C/C++ ptrauth callbacks, and writes
`$TREE/build/turnipmetal/libTurnipMetal.a` plus `build-report.json`. It rejects
a compile record containing `ICELAND_VM16K`. It never links the archive into
XNU, never creates an image and never touches the tablet. The checked-in
`configs/iceland_macos_defconfig` stays the daily 16 KiB definition; the 4 KiB
variant is built by temporarily removing its `-DICELAND_VM16K=1` flag.

## Slice 2: display surface-fence provider

`TurnipMetalDisplay.h` is the C ABI shared by the display and the KMD display
provider in `opd/`. A frame snapshots its surfaces once into opaque tokens; later
polls check only those captured writes and never sleep or re-snapshot. The core
adds the non-blocking `GpuSurfaceWait` API in `kernel/GpuDevice.h`,
`GpuResidency.cpp` and `GpuPlatform.h`, covered by
`tests/kernel/surface-snapshot.cpp`.

`NativeLegacyDisplay.cpp` selects this provider only with `gpu-metal=2` and
keeps the existing NativeMetal fence path for `gpu-metal=1` and the default.
With mode 2 it registers no old display wake or watch; a missing provider,
unknown surface, lost GPU or contended lock holds the previous frame and arms
the 200 us poll timer. The KMD-side `turnipmetal_display_provider()` now lives
in `opd/TurnipMetalDisplayProvider.cpp` (Slice 3) and is compiled into the
host-only archive; it is not linked into a bootable image yet, so mode 2 still
has no provider on existing images.

Host coverage for the frame ABI is `tests/TurnipMetalDisplayTest.cpp` (also
run by `scripts/test-gpu-policy.sh`); the display object and its vtable/PAC
checks compile with the existing display build recipe.

## Slice 3: KMD display provider (host-only)

The provider wraps `GpuStarted()` and the core snapshot API. Snapshot returns
Complete for a surface with no pending write; a pending surface stores its
retained `GpuSurfaceWait` in a fixed 16-slot lock-free token table and returns
Pending. Poll checks only that captured wait, and release frees the token.
Each slot keeps its generation, state and pin count in one 64-bit atomic word.
Validation and pinning are a single compare-and-swap; release marks the slot
pending and the last pin claims cleanup through that same word, so a delayed
poll or cleanup cannot match a later generation (token ABA). A full token
table or contended device lock returns Busy, an unregistered surface Unknown;
the display's latch policy holds the frame for any non-Busy failure until the
request changes or is cancelled.

Host tests: `tests/kernel/display-provider.cpp` drives the real provider over
the fake GPU, including concurrent poll/release recycling that must never
report Complete for the still-pending write;
`package/turnipmetal/tests/run-kernel-host.sh` builds and runs it.
The compile-only archive includes the provider, but no bootable image links it
yet.

## Slice 3b: A840 adapter skeleton (host-only)

`A840GpuAdapter.h/.cpp` defines the A840 ring/walker/power wrappers.
`A840WalkerOps` (5 callbacks) and `A840PowerOps` (7) are forwarded; the chosen
first ring policy is one physical ring. `A840RingOps` carries only the hardware
`submit`/`completed`/`look` callbacks; `A840GpuRings` keeps a 64-entry
sequence-to-logical-lane queue, returns the physical head's lane from
`current()`, returns the shared physical completion number for every logical
lane, and manages `enter`/`used`/`stop`/`switches` locally. The board must call
`restart()` after a CP/ring reset. No register is touched and no OPD backend is
linked yet.

`A840GpuInfo.h` holds OPD2513's A840 values. The stock live.dts supplies the
base chip id (`0x44050a01`, `qcom,ubwc-mode=6`); OPD's slice popcount produces
the runtime chip id (`0x44050a31`), and its gDeviceInfo supplies GMEM, trap,
bank and UBWC fields. The RAM budget currently follows Y700's formula; cores,
the budget and the 1.5 GiB render reserve still need an OPD policy/fuse check.
The referenced `evidence/phase0/HARDWARE_BASELINE.md` was not present in this
checkout.

The host gates are `tests/kernel/a840-adapter.cpp` and
`tests/kernel/a840-scheduler.cpp` (run by `run-kernel-host.sh`). The scheduler
fixture covers shared sequence/completion, `current()` returning the head's
lane, `rewind()` blame and `restart()` replay.

`A840GpuHangcheck.h` is the Y700-style external hang state machine adapted from
`BaldurGpuWatch`: an error interrupt without completion/read-pointer progress
for 2 s or silence for 10 s is a hang (the step counts at most 250 ms), and
there are at most three recovery attempts in ten minutes. Its host test is
`tests/kernel/a840-hangcheck.cpp`. Wiring it to OPD's timer/IRQ and to the
recovery sequence (`halt`/`rewind`/restart) is still to be built.

`A840GpuRecover.h` is the Y700-style recovery sequence host model. It drives a
board peer through `refuses`/`ahead`/`close`/`pause`/`halt`/`plan`/`cycle`/
`start`/`resume`/`whole`/`open`/`back`/`retell`, stops at the first failure,
and its restart safety is peer-controlled. Its host test is
`tests/kernel/a840-recover.cpp`. The peer that binds this to OPD's IRQ, platform
recovery and `GpuDevice::halt`/`rewind` is still to be built, and no automatic
tablet reboot is enabled.

## Slice 3e: 39-bit GpuSpace and device configuration (host-only)

`A840GpuInfo.h` fixes the C2 software address space: a 39-bit input aperture of
512 GiB (`kInputBits`, `kApertureBytes`), with the client pool at
`[0x20000000, 512 GiB)` and 36 output bits. `A840GpuAdapter::spaceConfig()`
returns that `GpuSpaceConfig`; `attachSpace()` binds the adapter's walker;
`deviceConfig()` fills TurnipMetal's `GpuDeviceConfig` with the adapter's rings,
the supplied space and services, the GPU info, 36 output bits and the 1.5 GiB
render reserve.

The host gate `tests/kernel/a840-space.cpp` prepares a real `GpuSpace`, checks
its root page, the pool start, refusal at the space limit, rejection of a walker
with a different root, its walker attachment and the device configuration. It
does not start `GpuDevice`, touch hardware or create an image. The OPD backend
and the 4K XNU link are still to be built.

## Slice 3e-2: GpuIb ring words and NativeAdrenoRing bridge (host-only)

`A840GpuRing.h/.cpp` encodes each `GpuIb` as a `CP_INDIRECT_BUFFER` packet, or an
empty `CP_NOP` for a no-IB probe (the same header as OPD's old recovery path). The PM4 type-7 headers include the two parity
bits the AdrenoPM4 kit requires, and the host assertions pin its known test
vectors. Zero-length, over-size, unknown-flag and unaligned IBs are rejected as
`GpuDevice` rejects them. With one physical ring and no CP preemption, separate
command buffers need no inter-IB BR/BV barrier; `GpuIbBegins` is only validated.

`A840GpuRingSubmit` is the bridge from those words to `A840RingDeviceOps`, the
word-level view of OPD's `NativeAdrenoRing` (`useContext`, `submitFramed`,
`fenceValue`, `requestContextReset`, `kick`). The constructor requests one
context reset because `attach` and CP init do not set `reset_pending_`; it then
calls `useContext` for non-empty IB lists, maps
`kIOReturnNoResources` to `kIOReturnBusy`, reads the completion fence without
blocking and keeps the newest value. `look()` is a no-op because
`GpuScheduler::complete()` can run from the fence interrupt; `kick()` is the
explicit write-pointer retry for a thread-context stall path only.
`reset(completed)` drops the cached completion after a ring restart. The board
still has to bind the callbacks to `gRing`, keep this object
off the kernel stack (its command buffer is 4 KiB), and call `reset` together
with `A840GpuRings::restart()` after a CP/ring reset.

The host gate `tests/kernel/a840-ring.cpp` drives the encoder, the bridge over
a fake NativeAdrenoRing and the real `A840GpuRings` adapter. No OPD ring is
instantiated yet, and no XNU link, image or device is involved.

## Slice 3e-3: whole-board fixture under the real GpuDevice (host-only)

`tests/kernel/a840-device.cpp` prepares the 39-bit `GpuSpace`, attaches the A840
walker and starts the real `GpuDevice` with the A840 adapter's rings, power and
device configuration. Through a host client it creates a queue and a `GpuBoNew`
buffer, submits a one-IB job and then a no-IB probe, and drives completion
through `GpuDevice::completed()`/`retired()`. It checks the encoded
`CP_INDIRECT_BUFFER` (the BO's IOVA and dword count), the no-IB `CP_NOP`, the
context callback, the queue value's publication in the client page and the
teardown of the connection. The SMMU, power and ring behind the adapter are
host fakes, except that the walker is the real A840 SMMU TLB layer over fake
page/all callbacks; freeing the IB buffer must issue a page invalidation for
its IOVA. No
OPD header, MMIO, XNU link or device is involved.

## Slice 3e-4: A840 SMMU TLB walker (host-only)

`A840GpuSmmu.h/.cpp` is the TLB layer of the hybrid A840 SMMU path. The final
KMD uses the new core's 39-bit paged `GpuSpace` tables with OPD/UniXNU's old
`ArmSmmu4K` programmer, streams and TLB; the new vendored kit's
`ArmSmmu4KProgram.o`/`ArmSmmu4KContext.o` are excluded from the final object
set. The board injects `A840GpuSmmuTlb::pages`/`all` callbacks bound to the old
kit's TLB maintenance, plus `begin`/`end`/`still` power hooks. `flush` uses
page-range TLBIVAL up to the 512-page limit and whole-ASID invalidation
otherwise. If `begin` says the registers are unavailable it returns
`kIOReturnNotReady`, so `GpuSpace` marks the address space stale and asks
`still`; a failed TLB callback after `begin` returns `kIOReturnIOError` and
fails the space closed. `settle` is a whole-ASID invalidation, `fault` only
marks the walker and `discard` is unsupported in this first version.

This is only TLB maintenance. The new GPU SMMU context/bank/stream setup, the
39-bit TTBR0/TCR bridge to the old programmer, the CP SQE/AQE/ring/memptrs
buffers and the new TurnipMetal IOAccelerator service are still to be built.
The host gate `tests/kernel/a840-smmu.cpp` drives the walker with fake page/all
callbacks: the 512-page threshold, sleep/NotReady, `still`, callback failure,
settle, fault, discard and the `A840WalkerOps` callbacks. No OPD SMMU is
instantiated.

## Slice 3f: external hang monitor (host-only)

`A840GpuHangMonitor.h/.cpp` is the sample-loop layer around
`A840GpuHangcheck`/`A840GpuHangAttempts` for the board's periodic worker.
Each sample carries the ring's outstanding state, completed fence, CP read
pointer, and the error interrupt since the previous look; the board must
snapshot and clear its error latch so `told` is true once per interrupt. The
monitor returns `ErrorPassed`, `Hung` or `Silent` and otherwise `None`. It
never resets, power-cycles or reboots anything: the board decides that. The
first C2 path leaves automatic recovery and device restart off; it can log,
mark the ring failed and optionally lose the device. `takeRecoveryAttempt()`
records a recovery only when a board explicitly starts one (at most three in
ten minutes) and is unused while recovery stays disabled.

The host gate `tests/kernel/a840-watch.cpp` covers the error timeout, `Passed`
when work completes, silent detection, `told` with no work, clock-progress
behaviour through the monitor and the recovery-attempt bound. No timer, IRQ or
OPD code is bound yet.

## Slice 3g: 39-bit GPU kernel context buffers (host-only)

`A840TurnipGpuContext.h/.cpp` owns the six single-ring kernel buffers at OPD's
old A840 addresses: SQE `0x100000` (`0x20000`), AQE `0x140000` (`0x8000`), ring
`0x200000` (`0x8000`), memptrs `0x300000`, pwrup `0x301000` and scratch
`0x302000` (4 KiB each). `prepare()` allocates contiguous zeroed `GpuMemory`,
copies the caller's SQE/AQE bytes, makes all six CPU write-combined, reserves
the fixed `GpuSpace` addresses under a kernel-only owner and maps SQE/AQE
read+execute and the other four read+write, all non-cacheable. The caller
strips firmware-file headers; the board still needs its write-order barrier
before the CP reads later CPU writes to ring/memptrs/pwrup/scratch. `release()`
is for an aborted start or a quiescent GPU only.

There is no preemption record, SMMU-info page or second ring. Connecting these
buffers to the SMMU bank/streams, `gRing.attach`, the CP register writes,
`NativeAdrenoCpInit`, ZAP/secure, IRQ/Timer and the new accelerator service is
still to be built. The host gate `tests/kernel/a840-context.cpp` uses a real
39-bit `GpuSpace` and checks the fixed IOVAs, kernel owner, firmware copy,
zeroed tails, client-pool start, duplicate preparation and rollback after a
fixed-address collision.

## Slice 3h: TurnipMetal IOAccelerator service (compile-only)

`A840TurnipAccelerator.h/.cpp` defines the new accelerator service. It looks up
(or loads once) IOGraphicsFamily's `IOAccelerator` metaclass, registers an
`AGXAccelerator` class at runtime, attaches an instance to the platform, and
sets `MetalPluginName=TurnipMetal`, `MetalPluginClassName=TurnipMetalDevice`,
the Qualcomm vendor id, the chip id and the usual
`NativeSandboxGrantProcess` list. It calls `GpuStart(device, this, config)`
before `registerService()`, and its `newUserClient` forwards to
`GpuNewUserClient`. The `AGXAccelerator` class name is kept from the native
path for Metal discovery and sandbox compatibility; this is a new class, not
the old `NativeAdrenoAccelerator.o`, which stays out of the image. A bounded
3.15 s wait loads IOGraphicsFamily once; an existing class with that name or an
unexpected base layout is refused. The sandbox client list can be overridden
with `turnipmetal-clients` (or the older `iceland-gpu-clients`).

The Y700 platform's level-12 publish now builds its rings/space/power/info
configuration in `BaldurGpuPlatform.cpp` and calls
`a840::A840TurnipAcceleratorPublish(&gDevice, config)`; it no longer creates
`NativeAdrenoGpuPublished` or calls `GpuStart`. The 4K compile-only gates
compile these objects, and the link gate requires `A840TurnipAccelerator.o` to
be the only selected object referencing `GpuStart`.

The Y700 firmware/platform service (`BaldurGpu.cpp`) is now part of the static
Y700 archive. It exports `baldur_gpu_probe()`, which registers a `BaldurGpu`
service when the `baldur-gpu-platform` boot argument is present; the OPD
`adreno-firmware` helper then delivers `AdrenoFirmware` through IOKit
`setProperties`, and the service builds the session, loads the AOP catalog and
calls `baldurGpuPlatform`. The service's display bridge is not compiled in this
route, so a weak `baldurGpuDisplayCall` fallback returns false. The current OPD
boot probe can now be selected for the Y700 route: the display gate's opt-in
`--y700-gpu` mode compiles `IcelandLegacyDisplayProbe.cpp` to call
`baldur_gpu_probe()`, checks that the object references `_baldur_gpu_probe` and
not `_iceland_adreno840_probe`, and writes its archive to
`build/native-legacy-display-y700/libNativeLegacyDisplay.late.a`. The default
display archive still calls the old C2 probe. The R39 final kernel uses the
Y700 display archive and links the Y700 A840 archive. The firmware
helper source and launchd plist are now in
`package/turnipmetal/opd/y700/firmware/`; the runtime wrapper builds, signs and
stages them with the four verified gen80200 images when
`OPD_GPU_FIRMWARE_DIR` is set. Host tests compile/sign the helper and verify
the firmware metadata, but no test or device boot exercises the IOKit
delivery. The device-side behavior (service registration, firmware delivery,
sandbox grants and timing against IOGraphicsFamily) still needs validation.

`GpuStart` now enforces that single-owner rule by returning `kIOReturnBusy` on
a repeated or concurrent start. In the static 4K route the OPD runtime
accelerator is the sole owner: the Y700 platform's native
`NativeAdrenoGpuPublished` publish/start path has been removed, and the link
gate now checks the caller statically. The boot bootstrap that supplies
firmware and invokes the Y700 platform preparation is now in the static
archive and the display gate has an opt-in Y700 probe mode. The R42 kernel and
R44 host images use the Y700 archive and display probe; the addon includes
firmware-helper staging through `OPD_GPU_FIRMWARE_DIR`. Device validation
remains.

## SMMU split in the R39 Y700 final link

The earlier C2 hybrid plan used OPD's old ArmSmmu4K programmer for the GPU
context bank and is superseded by the Y700 route. In the R39 final link the
Y700 GPU stack uses the new kit's `ArmSmmu4KPaged` tables and its
Program/Context API; the link gate selects `ArmSmmu4KContext.o`,
`ArmSmmu4KPaged.o` and `ArmSmmu4KProgram.o` from the core archive. OPD's
IrisMmu video driver still calls the upstream 4K kit's Live/Program API,
supplied by `build/y700-a840-compat/libY700A840Compat.a` with the three
colliding `ArmSmmu4KEncodeContext`/`ArmSmmu4KSyncContextTlb*` names renamed to
`ArmSmmu4KLegacy*`. New Program/Context objects are required, not excluded, in
this route. The old C2 GPU user path and `libAdreno740.a` stay out of the link.
The OPD runtime `A840TurnipAccelerator` is called by the Y700 platform publish;
device-side behavior and the shared SMMU/GPU start sequence still need
validation. The R39 final kernel is a host-only, non-device-tested candidate,
not a full boot image.
