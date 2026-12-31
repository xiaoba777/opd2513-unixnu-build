// SPDX-License-Identifier: BSD-2-Clause-Patent
// What upstream's GPU core and its ring expect of the board they are linked with (Sm8750Gpu.cpp for erhai): the ring of the frame
// trace, off until machdep.erhai_trace_gpu_on=1.
#include <stdint.h>
#include "FrameTrace.h"

extern "C" ErhaiTraceRing erhai_trace_gpu;
ErhaiTraceRing erhai_trace_gpu = {0, 32768, 0, nullptr};

// The GPU half of the frame timeline (FrameTrace.h), as Sm8750Gpu registers it. Of its events baldur has what the core writes: the
// submissions, with the process they come from and its context, and the completions. The display's holds and the clocks are of parts it
// does not run. Both count in the ring's own numbers. A display of before GpuFrame.h names its frames by the numbers of the old
// programs' queue (GpuLegacy::fences), which are others: until it asks by GpuFrame, whose fence is the ring's, what erhai-bench
// says of a frame's GPU time is of some other job.
void baldurGpuTraceStart() {
    static struct sysctl_oid oids[2];
    if (oids[0].oid_handler) return;
    erhaiTraceRegister(oids, "erhai_trace_gpu_on", "erhai_trace_gpu",
        [](struct sysctl_oid *oid, void *, int, struct sysctl_req *req) { return erhaiTraceControl(&erhai_trace_gpu, oid, req); },
        [](struct sysctl_oid *, void *, int, struct sysctl_req *req) { return erhaiTraceRead(&erhai_trace_gpu, req); });
}
