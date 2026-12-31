/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The AOSS QMP mailbox's lock, for the native kexts that send through it: one sender at a time, as the kernel's own
 * sender takes it (osfmk/arm64/sm8750_qmp.h sm8750_qmp_lock, kernel patch arm64-sm8750_qmp_owner-one-sender-at-a-time-
 * on-the-AOSS-QMP-). Include it as <Sm8750QmpLock.h>.
 *
 * Why: the mailbox is one message long, and its senders each checked that it was empty before writing: a board's GPU
 * driver (which also opens and closes the channel), its DSP's owner, the kernel's sm8850-ddr-sync. Two of them past
 * that check at once write one message over the other, and one's withdrawal after a timeout clears the other's.
 *
 * The word: sm8750_qmp_owner, the kernel's (sm8750_pm.c), 0 free, else its holder's tag. It is not Sm8750Gpu's own
 * sm8750_aoss_qmp_owner of erhai's collection.
 *
 * The protocol, the same for every sender:
 *   1. take the word first (compare-exchange 0 -> tag); until then neither the channel's state nor the mailbox is read;
 *   2. then: is the channel open (its owner: the handshake that opens it), is the mailbox's length word 0, the text,
 *      the length word, the doorbell;
 *   3. hold it until the AOP has taken the message (the length word back at 0) or the sender has withdrawn it (written
 *      the length word back to 0);
 *   4. give back only one's own (compare-exchange tag -> 0): never a plain 0, never another holder's taken over;
 *   5. a taker tries once a millisecond for Sm8750QmpLockWaitMs; without it, it writes nothing and its caller is told
 *      busy, which the caller has to be able to live with (try later, or fail cleanly);
 *   6. that bound is the taker's, not the holder's: a channel's owner whose every handshake step times out holds for
 *      about 5 s;
 *   7. thread context throughout. */
#ifndef SM8750_QMP_LOCK_H
#define SM8750_QMP_LOCK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    Sm8750QmpTagKernel = 0x4b514d50u,   /* "KQMP": the kernel's sm8850-ddr-sync */
    Sm8750QmpTagA840 = 0x41383430u,     /* "A840": BaldurGpu */
    Sm8750QmpTagPower = 0x504f5752u,    /* "POWR": the DSP's owner */
    Sm8750QmpLockWaitMs = 1500,
};

#ifdef KERNEL
extern volatile uint32_t sm8750_qmp_owner;
#endif

/* 0: the word is the caller's. Otherwise the tag that kept it for the whole wait (0xffffffff: tag 0 is not one), and
 * nothing may be read or written. A caller that holds the word already is told its own tag: the lock does not nest.
 * sleep_ms blocks for about that long. */
static inline uint32_t sm8750_qmp_lock_take(volatile uint32_t *word, uint32_t tag, void (*sleep_ms)(void *context, uint32_t ms),
                                            void *context)
{
    if (!tag) return 0xffffffffu;
    for (uint32_t waited = 0;; ++waited) {
        uint32_t holder = 0;
        if (__atomic_compare_exchange_n(word, &holder, tag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
        if (waited >= (uint32_t)Sm8750QmpLockWaitMs) return holder;
        sleep_ms(context, 1);
    }
}

/* Gives the caller's hold back: 1. 0 when the word did not hold the caller's tag; it is left as it is. */
static inline int sm8750_qmp_lock_give(volatile uint32_t *word, uint32_t tag)
{
    uint32_t holder = tag;
    return tag && __atomic_compare_exchange_n(word, &holder, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

#ifdef __cplusplus
}
#endif
#endif
