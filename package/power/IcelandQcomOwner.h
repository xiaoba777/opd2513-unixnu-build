/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared AOSS QMP and APPS RSC DRV-2 owner words.
 *
 * Y700's GPU stack uses the same two words: sm8750_qmp_owner (0 free, else
 * the holder's tag) and sm8750_rpmh_drv2_owner.  Their known tags are
 * 0x41383430 ("A840"), 0x4b514d50 ("KQMP"), 0x504f5752 ("POWR") and
 * 0x584e5532 ("XNU2"); the OPD tags below are distinct.
 */
#ifndef ICELAND_QCOM_OWNER_H
#define ICELAND_QCOM_OWNER_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
extern volatile uint32_t sm8750_qmp_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
#ifdef __cplusplus
}
#endif

enum {
    IcelandQmpOwnerTag = 0x4f504431u,       /* "OPD1" */
    IcelandRpmhOwnerTagWcn = 0x57434e50u,   /* "WCNP" */
    IcelandRpmhOwnerTagAdsp = 0x41445350u,  /* "ADSP" */
    IcelandRpmhOwnerTagBridge = 0x52504d48u,/* "RPMH" */
};

/* Takes a free owner word with tag.  Returns nonzero when acquired. */
static inline int iceland_owner_try(volatile uint32_t *owner, uint32_t tag)
{
    uint32_t expected = 0u;
    return __atomic_compare_exchange_n(owner, &expected, tag, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

/* Releases only the caller's tag; never clears a holder that took it over. */
static inline int iceland_owner_give(volatile uint32_t *owner, uint32_t tag)
{
    uint32_t expected = tag;
    return __atomic_compare_exchange_n(owner, &expected, 0u, 0,
                                       __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

#endif
