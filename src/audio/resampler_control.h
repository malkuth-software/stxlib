/* The resampler's control arithmetic: every count, extent and position it computes (src/audio/resampler.cpp).
 * Plain C that is also C++, with no memory access. The resampler computes its counts with these functions and
 * nothing else. CBMC proves this file for every state that satisfies the invariants and every filter degree up to
 * RS_NMAX (proofs/cbmc/audio_resampler/: prove.sh, and mutate.sh, which shows the proofs fail on eight wrong edits).
 *
 * Provenance: the accepted resampler's rs_control.h (research fork, 2026-12-06; first party, MIT), with pointer
 * member access spelled (*p).m (house style, section 11), the four-entry array parameters spelled as the pointers
 * they are, every local initialised, and the CBMC pragma kept out of compiler builds. The arithmetic is unchanged,
 * so the proof of the original covers this file; prove.sh runs on this file. */
#ifndef STXLIB_AUDIO_RESAMPLER_CONTROL_H
#define STXLIB_AUDIO_RESAMPLER_CONTROL_H
#include <stdint.h>

/* The limits are typed constants, not macros: static const is a constant expression in C++ (as constexpr would be)
 * and a read-only object in C, which is all CBMC and the proofs need; no #if reads them. */
static const int32_t RS_NMAX = 4096;      /* largest filter degree creation accepts */
static const int32_t RS_CAPMAX = 1 << 20; /* largest FIFO capacity */
static const int32_t RS_STEPMAX = 40;     /* largest whole part of the read step */

/* A FIFO of floats. Storage is hist + cap floats. From its read pointer (storage + hist) the valid samples are
 * [-hist, len): `hist` already-consumed samples a filter still reaches back to, then `len` unconsumed ones.
 * Invariant: hist >= 0, 0 <= len <= cap <= RS_CAPMAX. */
typedef struct {
    int32_t hist, cap, len;
} rs_fifo;

static inline int32_t rs_min(int32_t a, int32_t b) { return a < b ? a : b; }
static inline int32_t rs_free(const rs_fifo* f) { return (*f).cap - (*f).len; }
static inline int rs_fifo_ok(const rs_fifo* f) {
    return (*f).hist >= 0 && (*f).hist <= 4 * RS_NMAX + 4 && (*f).cap >= 0 && (*f).cap <= RS_CAPMAX && (*f).len >= 0 &&
           (*f).len <= (*f).cap;
}

/* History the consumer of a FIFO needs, by the consumer's kind and degree n (1 <= n <= RS_NMAX). */
static inline int32_t rs_hist_up(int32_t n) { return (2 * n + 1 + 3) & ~3; } /* >= 2n + 1 */
static inline int32_t rs_hist_dec(int32_t n) { return 4 * n + 4; }           /* >= 4n + 2 */
static const int32_t RS_HIST_READ = 4;                                      /* >= 2 */

/* x2 interpolating stage of degree n. Processes k input samples (a multiple of 4):
 *   reads  in[-(2n+1) .. k-1]   writes out[0 .. 2k-1]   then consumes k, produces 2k. */
static inline int32_t rs_up_count(const rs_fifo* in, const rs_fifo* out) {
    return rs_min((*in).len, rs_free(out) / 2) & ~3;
}
static inline int32_t rs_up_read_lo(int32_t n) { return -(2 * n + 1); }
static inline int32_t rs_up_read_hi(int32_t k) { return k - 1; }
static inline int32_t rs_up_write_hi(int32_t k) { return 2 * k - 1; }

/* /2 decimating stage of degree n. Produces k output samples (a multiple of 4):
 *   reads  in[-(4n+2) .. 2k-1]  writes out[0 .. k-1]    then consumes 2k, produces k. */
static inline int32_t rs_dec_count(const rs_fifo* in, const rs_fifo* out) {
    return rs_min((*in).len / 2, rs_free(out)) & ~3;
}
static inline int32_t rs_dec_read_lo(int32_t n) { return -(4 * n + 2); }
static inline int32_t rs_dec_read_hi(int32_t k) { return 2 * k - 1; }
static inline int32_t rs_dec_write_hi(int32_t k) { return k - 1; }

static inline void rs_consume(rs_fifo* f, int32_t k) { (*f).len -= k; }
static inline void rs_produce(rs_fifo* f, int32_t k) { (*f).len += k; }

/* Whole frames that may be appended, or taken, without leaving the FIFO or the caller's buffer. */
static inline int32_t rs_take(uint64_t want, int32_t room) { return want < (uint64_t)room ? (int32_t)want : room; }

/* The read position: cell + frac / 2^64, in samples from the x16 FIFO's read pointer. One read at cell c touches
 * u[c-2 .. c+3]. Invariant: 0 <= cell <= RS_CAPMAX + 64, 0 <= step_i <= RS_STEPMAX. */
typedef struct {
    int32_t cell, step_i;
    uint64_t frac, step_f;
} rs_reader;
/* a + b modulo 2^64 and its carry. The wrap is the point (it is the carry into the cell), so this one addition
 * is exempt from the unsigned-overflow check; every other unsigned operation in this file is checked. */
static inline uint64_t rs_add_carry(uint64_t a, uint64_t b, int32_t* carry) {
#if defined(__clang__) && !defined(__CPROVER) && !defined(__CPROVER__)
    uint64_t sum = 0;
    *carry = __builtin_add_overflow(a, b, &sum) ? 1 : 0;
    return sum;
#else
#if defined(__CPROVER) || defined(__CPROVER__)
#pragma CPROVER check push
#pragma CPROVER check disable "unsigned-overflow"
#endif
    const uint64_t s = a + b;
#if defined(__CPROVER) || defined(__CPROVER__)
#pragma CPROVER check pop
#endif
    *carry = s < a ? 1 : 0;
    return s;
#endif
}
static inline int rs_reader_ok(const rs_reader* r) {
    return (*r).cell >= 0 && (*r).cell <= RS_CAPMAX + 64 && (*r).step_i >= 0 && (*r).step_i <= RS_STEPMAX;
}

/* Plans one group of four reads. Returns 1 when all four lie inside the valid samples of u and v has room for
 * four outputs; then the group reads u[ci[0]-2 .. ci[3]+3] and writes v[0 .. 3]. ci and fr hold four entries. */
static inline int rs_read_plan(const rs_reader* r, const rs_fifo* u, const rs_fifo* v, int32_t* ci, uint64_t* fr) {
    int l = 1;
    ci[0] = (*r).cell;
    fr[0] = (*r).frac;
    for (l = 1; l < 4; ++l) {
        int32_t carry = 0;
        fr[l] = rs_add_carry(fr[l - 1], (*r).step_f, &carry);
        ci[l] = ci[l - 1] + (*r).step_i + carry;
    }
    return ci[3] + 4 <= (*u).len && rs_free(v) >= 4;
}
static inline void rs_read_advance(rs_reader* r, const int32_t* ci, const uint64_t* fr) {
    int32_t carry = 0;
    const uint64_t f4 = rs_add_carry(fr[3], (*r).step_f, &carry);
    (*r).cell = ci[3] + (*r).step_i + carry;
    (*r).frac = f4;
}
/* After the groups: samples before the next cell are finished (the FIFO keeps RS_HIST_READ of them). */
static inline int32_t rs_read_drop(const rs_reader* r, const rs_fifo* u) { return rs_min((*r).cell, (*u).len); }

#endif
