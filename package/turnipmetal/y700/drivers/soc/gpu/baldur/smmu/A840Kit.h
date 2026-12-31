/* SPDX-License-Identifier: MIT */
#ifndef A840_KIT_H
#define A840_KIT_H
#include "ArmSmmu4KProgram.h"
#ifdef __cplusplus
extern "C" {
#endif

/* The part of ArmSmmu4K (../../Sm8750Gpu/kits/ArmSmmu4K, its LICENSE) that this board alone uses: the GMU's sealed table, the
 * programming, observation and disabling of an owned context bank, and its streams. Moved here from that kit as of upstream v0.14.1:
 * v0.15.0 dropped it, for erhai's SMMU has a programmer of its own. What the kit kept (statuses, the context encoder, the register I/O)
 * is used from there. Dropped on the way: the TTBR1 regions, and the configuration that each call encoded anew. A caller encodes the
 * image once, for the SMMU's own ID registers, and each call checks that these are still the same. The registers written, their order and
 * what is read back are the kit's.
 * Nothing here allocates, powers, maps or locks. All objects of a call are disjoint, immutable for its duration and exclusively owned. */

/* ---- tables */

typedef struct {
    uint64_t iova, physical, bytes;
    unsigned permissions;          /* ArmSmmu4KRead required; optional Write/Execute/Privileged. */
    unsigned writeback;            /* 0=normal NC, 1=normal WB/WA. */
    unsigned shareability;         /* 2=outer, 3=inner; explicit, no default. */
} A840KitRange;

/* Build inactive ARM LPAE stage-1 tables with ONLY 4K level-3 leaves.
 * Sorted disjoint low IOVA ranges; no sign extension or input conversion.
 * No resource may map the table pool. Conflicting cache/shareability/privilege
 * aliases refuse. Default 1/3 retains unprivileged PXN/UXN behavior. Execute
 * and Privileged explicitly describe DEVICE-stage1 accesses (e.g. firmware),
 * never CPU permissions or authorization to execute unauthenticated images.
 * All validation/capacity checks precede table writes. Failure zeros result
 * and leaves tables untouched. Success writes only result.table_pages pages.
 * NO MMIO, allocation, barriers, TLB operations or activation. */
ArmSmmu4KStatus A840KitBuild(const ArmSmmu4KConfig *config,
    const A840KitRange *ranges, size_t range_count, uint64_t *tables,
    size_t table_capacity_pages, ArmSmmu4KResult *result);

/* The CPU's view of one physically contiguous owned table pool. */
typedef struct {
    const volatile uint64_t *mapping;
    uint64_t physical;
    size_t pages;
} A840KitTableMemory;
typedef struct {
    const A840KitRange *ranges;
    size_t range_count,capacity_pages,read_budget;
    /* Scratch: one byte per pool page, reset by each audit. */
    unsigned char *visited;
    size_t visited_bytes;
} A840KitAuditRegion;
typedef struct {
    size_t descriptor_reads,table_pages,leaf_pages;
    uint64_t descriptor_physical,descriptor,iova,expected_descriptor;
    unsigned level,complete;
} A840KitTableAuditResult;
/* Walk the physical graph through the pool's mapping, including every unused slot, with a strict read
 * budget and bounded depth (four levels). Reject blocks, cycles, aliases of
 * table pages, extra/missing mappings, permissions/attributes differing from
 * declared resources, foreign PAs and nonzero reserved descriptor bits.
 * Each expected resource must appear exactly once, in ascending IOVA order. */
ArmSmmu4KStatus A840KitAuditTables(const A840KitTableMemory *,
    const ArmSmmu4KConfig *,const ArmSmmu4KResult *,const A840KitAuditRegion *,
    uint64_t root_physical,A840KitTableAuditResult *);

/* ---- a context bank */

/* What an owned bank holds: the encoded image (ArmSmmu4KEncodeContext, and A840KitGuardUpper) and the ID registers it is for. */
typedef struct {
    ArmSmmu4KContextImage image;
    uint32_t id0,id2;
    unsigned asid;
} A840KitContext;
typedef struct {
    uint64_t context_offset;
    uint32_t id0,id1,id2,phase,writes,poll_reads,fault_status;
    uint32_t readback_valid,enabled,disabled_verified,tlb_synchronized,must_retain_tables;
    ArmSmmu4KContextImage readback;
} A840KitProgramResult;

/* TTBR1 of a lower-region image: the physical address of one zeroed, published 4 KiB table page, below 2^output_bits (ASID<<48 | guard),
 * with T1SZ/IRGN1/ORGN1/SH1 as the lower walk and EPD1 kept set, so that the guard is walked only once a CP cleared EPD1 (the Adreno CB0
 * of NativeAdrenoSmmuContext::setUpperGuard). */
ArmSmmu4KStatus A840KitGuardUpper(ArmSmmu4KContextImage *,uint64_t guard,unsigned output_bits);

/* REAL register programming primitive, not a device-discovery/ownership layer.
 * Caller MUST hold an exclusive bank/ASID/stream lease, keep the device powered
 * and clocked, quiesce/fault its streams, install its fault interrupt handler,
 * establish platform ACTLR/security requirements, and clean/publish real owned
 * native4K tables before calling.
 * Refuses enabled banks before any write. Enables SCTLR only after register
 * readback and bounded ASID invalidation/synchronization. No global reset,
 * stream reassignment or other bank is touched. On failure attempts disable
 * and sync; must_retain_tables stays set unless both are confirmed. Success
 * also retains table ownership while the installed context is active. */
ArmSmmu4KStatus A840KitProgramDisabledContext(const ArmSmmu4KIo *,unsigned bank,
    const A840KitContext *,unsigned poll_budget,A840KitProgramResult *);
/* Read-only observation of actual IDs and all owned context registers. Requires
 * the exact enabled image and no pending context fault. This one and the next
 * take a TCR.EPD1 the CP cleared under a guarded TTBR1 for the image's. */
ArmSmmu4KStatus A840KitObserveOwnedContext(const ArmSmmu4KIo *,unsigned bank,
    const A840KitContext *,A840KitProgramResult *);
/* Disable only if the bank still holds the image. Retain bank, mappings and tables on any uncertainty.
 * Does not release the caller's lease or power/stream/interrupt resources. */
ArmSmmu4KStatus A840KitDisableOwnedContext(const ArmSmmu4KIo *,unsigned bank,
    const A840KitContext *,unsigned poll_budget,A840KitProgramResult *);

typedef struct {
    A840KitTableAuditResult lower;
    A840KitProgramResult before,after;
    unsigned phase,complete;
} A840KitAuditResult;
/* The bank observed before AND after a walk of its tables from its observed TTBR0. No writes. */
ArmSmmu4KStatus A840KitObserveAuditedContext(const ArmSmmu4KIo *,unsigned bank,const A840KitContext *,
    const A840KitTableMemory *,const ArmSmmu4KConfig *,const ArmSmmu4KResult *,const A840KitAuditRegion *,A840KitAuditResult *);

/* ---- its streams */

typedef struct {
    unsigned attempted,attached,poisoned,count,bank;
    uint32_t id0,scr0;
    ArmSmmu4KStream streams[8];
} A840KitStreamState;
typedef struct {
    unsigned phase,reads,writes,streams_verified,streams_faulted,must_retain_resources;
    uint32_t id0,scr0,global_fault;
    A840KitProgramResult context;
} A840KitStreamResult;
/* Read-only preflight of global fault policy, target faulting slots and all
 * conflicting live routes, including unrelated SIDs using the selected bank.
 * Intended before programming a disabled context under the same global lease. */
ArmSmmu4KStatus A840KitCheckFaultedStreams(const ArmSmmu4KIo *,const ArmSmmu4KStream *,
    unsigned count,unsigned bank,A840KitStreamResult *);
/* Native SMMUv2 exact stream matching (SMS), both legacy and EXIDS layouts.
 * All client masters MUST remain quiesced until successful attachment.
 * Requires global fault-on-unmatched (no bypass). All target S2CRs must already
 * fault; valid target SMRs must be exact matches.
 * Every other active SMR is checked for overlapping requested SIDs.
 * State is zero-initialized and remains exclusively owned.
 * Writes S2CR before publishing SMR; EXIDS keeps EXIDVALID clear until the
 * exact SMR has been read back. Success rereads actual context/stream state.
 * Any failure after a mutation attempt faults only the leased touched slots,
 * poisons state and forbids replay. Resources are retained on EVERY outcome. */
ArmSmmu4KStatus A840KitAttachStreams(const ArmSmmu4KIo *,A840KitStreamState *,
    const ArmSmmu4KStream *,unsigned count,unsigned bank,const A840KitContext *,A840KitStreamResult *);
/* Read-only, checks all routes/conflicts/global fault policy and the complete
 * enabled context image. No fault clear or recovery is synthesized. */
ArmSmmu4KStatus A840KitObserveStreams(const ArmSmmu4KIo *,const A840KitStreamState *,
    const A840KitContext *,A840KitStreamResult *);
/* Require exact owned active routes before changing them to FAULT. SMRs stay
 * valid, so those SIDs remain blocked. Does not drain transactions/TLBs, stop
 * devices, disable context, release ownership or authorize freeing tables.
 * Failure poisons state; external real reset/recovery is required. */
ArmSmmu4KStatus A840KitFaultStreams(const ArmSmmu4KIo *,A840KitStreamState *,A840KitStreamResult *);

/* ---- the registers */

typedef struct {volatile unsigned char *mapping;size_t bytes;} A840KitMmio;
/* AArch64 little-endian direct volatile MMIO adapter, with dsb sy barriers.
 * Caller supplies an owned live Device mapping. */
ArmSmmu4KStatus A840KitBindMmio(A840KitMmio *,ArmSmmu4KIo *);
#ifdef __cplusplus
}
#endif
#endif
