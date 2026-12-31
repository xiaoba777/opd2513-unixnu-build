/* SPDX-License-Identifier: MIT */
#include "A840Kit.h"

#define TCR_EPD1 UINT32_C(0x800000)
/* Whether a bank's registers are the image's. used: as a CP may have left them that ran on it. */
static ArmSmmu4KStatus matches(const ArmSmmu4KContextImage *expected,const ArmSmmu4KContextImage *observed,int used)
{
    /* TCR2.TBI0/TBI1 (bits 5/6, top-byte ignore) are written 0 but may read 1: the sheng Adreno MMU-500 reads
     * 0x38071 for 0x38011 (int-008). Linux neither sets nor reads them back. With a 48-bit upstream bus the top
     * byte of a device address is zero, so ignoring it changes no translation. Only 0 -> 1 is accepted here. */
    const uint32_t tbi_set=observed->tcr2&~expected->tcr2&UINT32_C(0x60);
    /* SCTLR.ASIDPNE (bit 12) is written 1 but may read 0: the same SMMU reads 0x167 for 0x1167 (int-009). Linux
     * writes it and never reads it back. A shared ASID namespace is safe because every bank's ASID is the
     * caller's exclusive lease. Only 1 -> 0 is accepted. */
    const uint32_t asidpne_clear=expected->sctlr&~observed->sctlr&UINT32_C(0x1000);
    /* The Adreno CP writes TTBR0 itself, for CP_SMMU_TABLE_UPDATE and in every switch between two rings: it sets TCR.EPD0 and EPD1 before
     * and clears both after (gen80200_sqe.fw from its word 0x1008 on, gen80000_sqe.fw from 0xf48). Our EPD0 is clear and our EPD1 set. Only
     * EPD1's 1 -> 0 is accepted, and only with a guard table in TTBR1 for the walks it lets through (A840KitGuardUpper). */
    const uint32_t epd1_clear=used && (expected->ttbr1&((UINT64_C(1)<<48)-1))?expected->tcr&~observed->tcr&TCR_EPD1:0;
    if(expected->cbar!=observed->cbar || expected->cba2r!=observed->cba2r ||
        ((expected->tcr^observed->tcr)&~epd1_clear) || ((expected->tcr2^observed->tcr2)&~tbi_set) ||
        expected->mair0!=observed->mair0 || expected->mair1!=observed->mair1 ||
        ((expected->sctlr^observed->sctlr)&~asidpne_clear) || observed->reserved_zero || expected->ttbr0!=observed->ttbr0 ||
        expected->ttbr1!=observed->ttbr1)return ArmSmmu4KStateMismatch;
    return ArmSmmu4KSuccess;
}
/* T0SZ, IRGN0, ORGN0 and SH0 are TCR's bits 5..0 and 13..8, TTBR1's are the same 16 bits up. An image with no lower region (EPD0) or with
 * an upper one (EPD1 clear) is refused. */
ArmSmmu4KStatus A840KitGuardUpper(ArmSmmu4KContextImage *image,uint64_t guard,unsigned output_bits)
{
    if(!image || !guard || (guard&4095) || output_bits<32 || output_bits>48 || guard>=UINT64_C(1)<<output_bits ||
        (image->tcr&0xc0c0u) || (image->tcr&0x3fff0000u)!=1u<<23 || (image->ttbr1&((UINT64_C(1)<<48)-1)))return ArmSmmu4KArgument;
    image->tcr|=(image->tcr&0x3f3fu)<<16; /* EPD1 stays set */
    image->ttbr1|=guard;
    return ArmSmmu4KSuccess;
}

#define FSR_FAULT UINT32_C(0xc00001fe)
static int read_image(const ArmSmmu4KIo *io,size_t gr1,size_t cb,unsigned bank,
    ArmSmmu4KContextImage *v)
{
    v->reserved_zero=0;
    return io->read32(io->cookie,gr1+bank*4,&v->cbar) ||
        io->read32(io->cookie,gr1+0x800+bank*4,&v->cba2r) ||
        io->read32(io->cookie,cb+0x30,&v->tcr) ||
        io->read32(io->cookie,cb+0x10,&v->tcr2) ||
        io->read64(io->cookie,cb+0x20,&v->ttbr0) ||
        io->read64(io->cookie,cb+0x28,&v->ttbr1) ||
        io->read32(io->cookie,cb+0x38,&v->mair0) ||
        io->read32(io->cookie,cb+0x3c,&v->mair1) ||
        io->read32(io->cookie,cb,&v->sctlr);
}
static int write32(const ArmSmmu4KIo *io,size_t at,uint32_t value,A840KitProgramResult *r)
{
    ++r->writes;return io->write32(io->cookie,at,value);
}
static int write64(const ArmSmmu4KIo *io,size_t at,uint64_t value,A840KitProgramResult *r)
{
    ++r->writes;return io->write64(io->cookie,at,value);
}
/* TLBIASID (+0x610, value = ASID), then TLBSYNC/TLBSTATUS. */
static ArmSmmu4KStatus sync_asid(const ArmSmmu4KIo *io,size_t cb,unsigned asid,
    unsigned budget,A840KitProgramResult *r)
{
    r->tlb_synchronized=0;
    if(io->barrier(io->cookie) || write32(io,cb+0x610,asid,r) ||
        write32(io,cb+0x7f0,UINT32_MAX,r) || io->barrier(io->cookie))return ArmSmmu4KIoError;
    for(unsigned i=0;i<budget;++i) {
        uint32_t status;++r->poll_reads;
        if(io->read32(io->cookie,cb+0x7f4,&status))return ArmSmmu4KIoError;
        if(!(status&1)) {
            /* Order the completed device observation before callers recycle
             * normal-memory tables or publish subsequent context work. */
            if(io->barrier(io->cookie))return ArmSmmu4KIoError;
            r->tlb_synchronized=1;return ArmSmmu4KSuccess;
        }
    }
    return ArmSmmu4KTimeout;
}
static ArmSmmu4KStatus disable_sync(const ArmSmmu4KIo *io,size_t cb,unsigned asid,
    unsigned budget,A840KitProgramResult *r)
{
    r->must_retain_tables=1;r->disabled_verified=0;
    uint32_t value;
    if(write32(io,cb,0,r) || io->barrier(io->cookie) || io->read32(io->cookie,cb,&value))return ArmSmmu4KIoError;
    if(value)return ArmSmmu4KStateMismatch;
    r->disabled_verified=1;r->enabled=0;
    ArmSmmu4KStatus status=sync_asid(io,cb,asid,budget,r);
    if(status==ArmSmmu4KSuccess)r->must_retain_tables=0;
    return status;
}
static ArmSmmu4KStatus prepare(const ArmSmmu4KIo *io,unsigned bank,
    const A840KitContext *config,unsigned budget,A840KitProgramResult *r,size_t *gr1)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(A840KitProgramResult){0};
    r->must_retain_tables=1;
    if(!io || !config || !io->read32 || !io->read64 || !io->write32 || !io->write64 ||
        !io->barrier || io->register_bytes<0x2c || !budget || budget>1048576 || bank>255)return ArmSmmu4KArgument;
    r->phase=1;
    if(io->read32(io->cookie,0x20,&r->id0) || io->read32(io->cookie,0x24,&r->id1) ||
        io->read32(io->cookie,0x28,&r->id2))return ArmSmmu4KIoError;
    unsigned shift=(r->id1>>31)?16:12;
    size_t pages=(size_t)1<<(((r->id1>>28)&7)+1);
    size_t stride=(size_t)1<<shift;
    unsigned banks=r->id1&255,s2=(r->id1>>16)&255;
    if(!banks || banks>pages || s2>banks || bank<s2 || bank>=banks ||
        io->register_bytes<2*pages*stride)return ArmSmmu4KUnsupported;
    *gr1=stride;r->context_offset=(pages+bank)*stride;
    if(r->context_offset>io->register_bytes || io->register_bytes-r->context_offset<0x7f8 ||
        *gr1+0x804+bank*4>io->register_bytes)return ArmSmmu4KBadRange;
    return r->id0==config->id0 && r->id2==config->id2?ArmSmmu4KSuccess:ArmSmmu4KStateMismatch;
}
ArmSmmu4KStatus A840KitProgramDisabledContext(const ArmSmmu4KIo *io,unsigned bank,
    const A840KitContext *config,unsigned budget,A840KitProgramResult *r)
{
    size_t gr1;
    ArmSmmu4KStatus status=prepare(io,bank,config,budget,r,&gr1);
    if(status!=ArmSmmu4KSuccess)return status;
    size_t cb=(size_t)r->context_offset;uint32_t sctlr;
    if(io->read32(io->cookie,cb,&sctlr))return ArmSmmu4KIoError;
    if(sctlr&1){r->enabled=1;return ArmSmmu4KBusy;}
    r->must_retain_tables=1;r->phase=2;
    /* A disabled owned bank only. TCR2/TCR precede all TTBR accesses. */
    if(write32(io,cb,0,r) || io->barrier(io->cookie) ||
        write32(io,gr1+0x800+bank*4,config->image.cba2r,r) || write32(io,gr1+bank*4,config->image.cbar,r) ||
        write32(io,cb+0x10,config->image.tcr2,r) || write32(io,cb+0x30,config->image.tcr,r) ||
        write64(io,cb+0x20,config->image.ttbr0,r) || write64(io,cb+0x28,config->image.ttbr1,r) ||
        write32(io,cb+0x38,config->image.mair0,r) || write32(io,cb+0x3c,config->image.mair1,r) ||
        write32(io,cb+0x58,UINT32_MAX,r)) {status=ArmSmmu4KIoError;goto failed;}
    status=sync_asid(io,cb,config->asid,budget,r);if(status!=ArmSmmu4KSuccess)goto failed;
    r->phase=3;
    if(read_image(io,gr1,cb,bank,&r->readback)) {status=ArmSmmu4KIoError;goto failed;}
    r->readback_valid=1;
    /* Verify configuration while M is still zero; never enable a bad granule. */
    sctlr=r->readback.sctlr;r->readback.sctlr=config->image.sctlr;
    status=matches(&config->image,&r->readback,0);r->readback.sctlr=sctlr;
    if(status!=ArmSmmu4KSuccess || sctlr) {status=ArmSmmu4KStateMismatch;goto failed;}
    r->readback_valid=0;
    if(io->barrier(io->cookie) || write32(io,cb,config->image.sctlr,r) || io->barrier(io->cookie)) {status=ArmSmmu4KIoError;goto failed;}
    r->phase=4;
    if(read_image(io,gr1,cb,bank,&r->readback)) {status=ArmSmmu4KIoError;goto failed;}
    r->readback_valid=1;r->enabled=r->readback.sctlr&1;
    if(io->read32(io->cookie,cb+0x58,&r->fault_status)) {status=ArmSmmu4KIoError;goto failed;}
    status=matches(&config->image,&r->readback,0);if(status!=ArmSmmu4KSuccess)goto failed;
    if(r->fault_status&FSR_FAULT) {status=ArmSmmu4KFault;goto failed;}
    r->phase=5;r->enabled=1;return ArmSmmu4KSuccess;
failed:
    /* Even a reported failed write may have reached hardware. On uncertainty
     * retain all tables/leases; never claim safe recycling after timeout. */
    r->readback_valid=0;(void)disable_sync(io,cb,config->asid,budget,r);
    r->phase=6;return status;
}
ArmSmmu4KStatus A840KitDisableOwnedContext(const ArmSmmu4KIo *io,unsigned bank,
    const A840KitContext *config,unsigned budget,A840KitProgramResult *r)
{
    size_t gr1;
    ArmSmmu4KStatus status=prepare(io,bank,config,budget,r,&gr1);
    if(status!=ArmSmmu4KSuccess)return status;
    size_t cb=(size_t)r->context_offset;r->must_retain_tables=1;
    if(read_image(io,gr1,cb,bank,&r->readback))return ArmSmmu4KIoError;
    r->readback_valid=1;uint32_t sctlr=r->readback.sctlr;
    /* An enabled bank must match the owned image (matches(), with its documented read-only bits); a
     * disabled one is compared with SCTLR substituted. */
    if(sctlr)status=matches(&config->image,&r->readback,1);
    else {r->readback.sctlr=config->image.sctlr;status=matches(&config->image,&r->readback,1);r->readback.sctlr=sctlr;}
    if(status!=ArmSmmu4KSuccess)return status; /* Another context: do not touch. */
    r->readback_valid=0;status=disable_sync(io,cb,config->asid,budget,r);r->phase=status==ArmSmmu4KSuccess?7:6;
    return status;
}

ArmSmmu4KStatus A840KitObserveOwnedContext(const ArmSmmu4KIo *io,unsigned bank,
    const A840KitContext *config,A840KitProgramResult *r)
{
    size_t gr1;
    ArmSmmu4KStatus status=prepare(io,bank,config,1,r,&gr1);
    if(status!=ArmSmmu4KSuccess)return status;
    if(read_image(io,gr1,(size_t)r->context_offset,bank,&r->readback))return ArmSmmu4KIoError;
    r->readback_valid=1;r->enabled=r->readback.sctlr&1;
    status=matches(&config->image,&r->readback,1);
    if(status!=ArmSmmu4KSuccess)return status;
    if(io->read32(io->cookie,(size_t)r->context_offset+0x58,&r->fault_status) || io->barrier(io->cookie))return ArmSmmu4KIoError;
    if(r->fault_status&FSR_FAULT)return ArmSmmu4KFault;
    r->phase=8;return ArmSmmu4KSuccess;
}

ArmSmmu4KStatus A840KitObserveAuditedContext(const ArmSmmu4KIo *io,unsigned bank,const A840KitContext *context,
    const A840KitTableMemory *memory,const ArmSmmu4KConfig *c,const ArmSmmu4KResult *b,const A840KitAuditRegion *a,A840KitAuditResult *r)
{
    if(!r)return ArmSmmu4KArgument;
    *r=(A840KitAuditResult){0};
    r->phase=1;ArmSmmu4KStatus status=A840KitObserveOwnedContext(io,bank,context,&r->before);if(status)return status;
    r->phase=2;status=A840KitAuditTables(memory,c,b,a,r->before.readback.ttbr0&UINT64_C(0x0000fffffffff000),&r->lower);if(status)return status;
    r->phase=5;status=A840KitObserveOwnedContext(io,bank,context,&r->after);if(status)return status;
    if(r->before.id1!=r->after.id1)return ArmSmmu4KStateMismatch;
    r->phase=6;r->complete=1;return ArmSmmu4KSuccess;
}
