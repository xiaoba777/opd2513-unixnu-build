/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoGpuContext.h"
#include "A830Regs.h"
#include <IOKit/IOLib.h>

/* ARCHITECTURE 4.6.2/4.6.3: the microcode is read and executed by the CP and readable without privilege (adreno_fw_create_bo maps
 * it MSM_BO_GPU_READONLY without NOEXEC; PTE 0x...EC3); the rings and what the CP only reads for a switch are privileged read-only
 * (0x0060...E83); the rest is privileged read/write (0x0060...E03): CP fetches of the ring, the RPTR shadow and in-ring packets run with APRIV,
 * user IBs without it, so a user IB can reach neither. */
static constexpr unsigned Code=ArmSmmu4KRead|ArmSmmu4KExecute,ReadOnly=ArmSmmu4KRead|ArmSmmu4KPrivileged,ReadWrite=ReadOnly|ArmSmmu4KWrite;
static_assert(A830_PREEMPT_RECORD_BYTES<=GpuRecordStride && GpuRecordIova+uint64_t(GpuRings::Count)*GpuRecordStride<=GpuGmemIova,"the records end before the GMEM");

bool NativeAdrenoGpuContext::hasBuffer(unsigned buffer) const
{
    if(buffer==GpuBufferSmmuInfo || buffer==GpuBufferPostamble)return ring_count_>1;
    if(buffer<GpuBufferRing)return true;
    if(buffer>=GpuBufferRecord && (!record_bytes_ || ring_count_<=1))return false;
    const unsigned ring=(buffer-GpuBufferRing)%GpuRings::Count;
    return ring<ring_count_;
}
IOReturn NativeAdrenoGpuContext::layoutOf(unsigned buffer,uint64_t *iova,size_t *bytes,unsigned *permissions) const
{
    if(buffer<GpuBufferRing) {
        const uint64_t iovas[GpuBufferRing]={GpuSqeIova,GpuAqeIova,GpuPwrupIova,GpuScratchIova,GpuSmmuInfoIova,GpuPostambleIova};
        const size_t sizes[GpuBufferRing]={sqe_bytes_,GpuAqeBytes,GpuPageSize,GpuPageSize,GpuPageSize,GpuPageSize};
        const unsigned perms[GpuBufferRing]={Code,Code,ReadWrite,ReadWrite,ReadOnly,ReadOnly};
        *iova=iovas[buffer];*bytes=sizes[buffer];*permissions=perms[buffer];
        return kIOReturnSuccess;
    }
    const uint64_t ring=(buffer-GpuBufferRing)%GpuRings::Count;
    if(buffer<GpuBufferMemptrs) {*iova=GpuRingIova+ring*GpuRingBytes;*bytes=GpuRingBytes;*permissions=ReadOnly;return kIOReturnSuccess;}
    if(buffer<GpuBufferRecord) {*iova=GpuMemptrsIova+ring*GpuPageSize;*bytes=GpuPageSize;*permissions=ReadWrite;return kIOReturnSuccess;}
    *iova=ring==0?GpuRecordIova:ring_count_==2?low_record_iova_:GpuRecordIova+ring*GpuRecordStride;
    *bytes=record_bytes_;*permissions=ReadWrite;
    return kIOReturnSuccess;
}
/* The input size a stage-1 context can take, from IDR2.UBS (bits 11:8, {32,36,40,42,44,48}): the bound the kit's encoder checks the
 * context's input bits against (ArmSmmu4KEncodeContext). IDR2.IAS (bits 3:0) is the stage-2 input size and bounds nothing here. 0 for
 * an encoding the kit cannot use. SM8750 reports UBS 48 bits, IAS 36 (A830_SMMU_IDR2_SM8750 0x5511). */
static unsigned smmuInputBits(uint32_t idr2)
{
    static const uint8_t bits[6]={32,36,40,42,44,48};
    const unsigned code=(idr2>>8)&15;
    return code>5?0u:bits[code];
}

IOReturn NativeAdrenoGpuContext::allocateBuffers()
{
    /* A zeroed table page translates nothing: zero descriptors are invalid at every level. */
    IOReturn status=zeros_.allocate(GpuPageSize,output_bits_,true);
    for(unsigned i=0;!status && i<GpuBufferCount;++i) {
        if(!hasBuffer(i))continue;
        uint64_t iova=0;size_t bytes=0;unsigned perms=0;
        layoutOf(i,&iova,&bytes,&perms);
        status=buffers_[i].allocate(bytes,output_bits_,i<GpuBufferRecord);
        if(!status)status=buffers_[i].makeWriteCombined();
    }
    return status;
}
IOReturn NativeAdrenoGpuContext::mapBuffers()
{
    IOReturn status=space_.reserveAt(&null_,0,GpuNullBytes);
    if(!status)status=space_.fill(&null_,zeros_,{ArmSmmu4KRead,false});
    if(!status)status=space_.reserveAt(&gmem_,GpuGmemIova,GpuGmemBytes);
    for(unsigned i=0;!status && i<GpuBufferCount;++i) {
        if(!hasBuffer(i))continue;
        uint64_t iova=0;size_t bytes=0;unsigned perms=0;
        layoutOf(i,&iova,&bytes,&perms);
        status=space_.reserveAt(&ranges_[i],iova,bytes);
        if(!status)status=space_.map(&ranges_[i],buffers_[i],{perms,false});
    }
    return status;
}
IOReturn NativeAdrenoGpuContext::bringUp(const NativeAdrenoGpuContextConfig &config,NativeAdrenoGmuContextReport *report)
{
    *report={};
    if(used_)return kIOReturnBusy;
    const NativeAdrenoSmmuProgrammer *programmer=config.programmer;
    if(!programmer || config.slot>127 || config.lpac_slot>127 || config.slot==config.lpac_slot || config.sid==config.lpac_sid ||
        config.sid>0x7fff || config.lpac_sid>0x7fff)return kIOReturnBadArgument;
    if(!config.sqe_bytes || config.sqe_bytes%GpuPageSize || GpuSqeIova+config.sqe_bytes>GpuAqeIova)return kIOReturnBadArgument;
    if(config.pool_start<GpuGmemIova || config.pool_start%GpuPageSize || config.pool_start>=GpuApertureBytes)return kIOReturnBadArgument;
    const bool two_rings=config.record_bytes && (config.record_bytes>GpuRecordStride || config.low_record_iova!=GpuRecordIova+GpuRecordStride);
    if(config.record_bytes) {
        if(config.record_bytes%GpuPageSize)return kIOReturnBadArgument;
        if(two_rings) {
            if(config.low_record_iova%GpuPageSize || GpuRecordIova+config.record_bytes>config.low_record_iova ||
                config.low_record_iova+config.record_bytes>GpuGmemIova)return kIOReturnBadArgument;
        } else if(config.record_bytes>GpuRecordStride || GpuRecordIova+uint64_t(GpuRings::Count)*GpuRecordStride>GpuGmemIova) {
            return kIOReturnBadArgument;
        }
    }
    used_=true;
    sqe_bytes_=config.sqe_bytes;
    record_bytes_=config.record_bytes;
    low_record_iova_=config.low_record_iova;
    ring_count_=!config.record_bytes?1u:two_rings?2u:GpuRings::Count;
    output_bits_=report->output_bits=NativeAdrenoSmmuOutputBits(programmer->id2);
    if(!output_bits_ || smmuInputBits(programmer->id2)<GpuInputBits)return report->status=kIOReturnUnsupported;
    uint64_t root=0;
    IOReturn status=kIOReturnSuccess;
    const auto run=[&](Step step,auto action) {if(!status) {report->step=step;status=action();}};
    run(Allocate,[&] {return allocateBuffers();});
    run(Prepare,[&] {
        IOReturn prepared=space_.prepare({GpuInputBits,output_bits_,GpuApertureBytes,config.pool_start,GpuApertureBytes},&root);
        if(!prepared)prepared=smmu_.prepare(root,config.bank,config.asid,output_bits_,GpuInputBits);
        return prepared?prepared:smmu_.setUpperGuard(zeros_.spans()[0].physical);
    });
    run(Program,[&] {
        const ArmSmmu4KStream route{config.slot,config.sid};
        const IOReturn programmed=smmu_.program(programmer,&route,1);
        report->program=*smmu_.programReport();
        return programmed;
    });
    run(Attach,[&] {return smmu_.attach();});
    /* ARCHITECTURE 4.5.5: SID1 -> slot 3 -> CB0 once CB0 is enabled and before the SQE starts; without it BR/BV stop at THREAD_SYNC
     * (PC 0xE3/0x4A) and the RPTR never moves. */
    run(Lpac,[&] {return smmu_.addStream({config.lpac_slot,config.lpac_sid});});
    report->streams=uint32_t(smmu_.streamCount());
    run(VmAttach,[&] {return smmu_.walk(space_);});
    run(Map,[&] {return mapBuffers();});
    if(!status)report->step=Ready;
    return report->status=status;
}
IOReturn NativeAdrenoGpuContext::buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const
{
    for(unsigned i=0;i<GpuBufferCount;++i) {
        if(!hasBuffer(i)) {out[i]={};continue;}
        const GpuMemory &m=buffers_[i];
        if(!ranges_[i].mapped)return kIOReturnNotReady;
        uint64_t iova=0;size_t bytes=0;unsigned perms=0;
        layoutOf(i,&iova,&bytes,&perms);
        out[i]={m.spans()[0].physical,m.bytes(),iova,m.mapping()};
    }
    return kIOReturnSuccess;
}
