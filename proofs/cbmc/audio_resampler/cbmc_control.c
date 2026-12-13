/* CBMC harnesses for rs_control.h. Each proves, for EVERY state that satisfies the invariants and every degree
 * 1 <= n <= RS_NMAX: the extents a stage touches lie inside its FIFOs, only valid samples are read, the invariants
 * hold afterwards, and no arithmetic overflows. Run: see prove.sh. */
#include "../../../src/audio/resampler_control.h"
#include <assert.h>
int32_t nondet_i32(void); uint64_t nondet_u64(void);
static rs_fifo any_fifo(void) { rs_fifo f; f.hist = nondet_i32(); f.cap = nondet_i32(); f.len = nondet_i32(); __CPROVER_assume(rs_fifo_ok(&f)); return f; }
/* an access at offset i from the read pointer is inside the storage, and inside the valid samples */
#define IN_STORAGE_R(f, i) assert((i) >= -(f).hist && (i) < (f).cap)
#define VALID_R(f, i)      assert((i) >= -(f).hist && (i) < (f).len)
/* a store at offset i from the write pointer (read pointer + len) is inside the free part of the storage */
#define FREE_W(f, i)       assert((i) >= 0 && (f).len + (i) < (f).cap)

void prove_up(void) {
    int32_t n = nondet_i32(); __CPROVER_assume(n >= 1 && n <= RS_NMAX);
    rs_fifo in = any_fifo(), out = any_fifo(); __CPROVER_assume(in.hist >= rs_hist_up(n));
    const int32_t k = rs_up_count(&in, &out);
    assert(k >= 0 && (k & 3) == 0);
    if (k > 0) { VALID_R(in, rs_up_read_lo(n)); VALID_R(in, rs_up_read_hi(k)); FREE_W(out, 0); FREE_W(out, rs_up_write_hi(k)); }
    assert(k <= in.len); rs_consume(&in, k); rs_produce(&out, 2 * k);
    assert(rs_fifo_ok(&in) && rs_fifo_ok(&out));
}
void prove_dec(void) {
    int32_t n = nondet_i32(); __CPROVER_assume(n >= 1 && n <= RS_NMAX);
    rs_fifo in = any_fifo(), out = any_fifo(); __CPROVER_assume(in.hist >= rs_hist_dec(n));
    const int32_t k = rs_dec_count(&in, &out);
    assert(k >= 0 && (k & 3) == 0);
    if (k > 0) { VALID_R(in, rs_dec_read_lo(n)); VALID_R(in, rs_dec_read_hi(k)); FREE_W(out, 0); FREE_W(out, rs_dec_write_hi(k)); }
    assert(2 * k <= in.len); rs_consume(&in, 2 * k); rs_produce(&out, k);
    assert(rs_fifo_ok(&in) && rs_fifo_ok(&out));
}
void prove_read(void) {                       /* one group of the read loop, then the drop, from any reachable state */
    rs_fifo u = any_fifo(), v = any_fifo(); __CPROVER_assume(u.hist >= RS_HIST_READ);
    rs_reader r; r.cell = nondet_i32(); r.step_i = nondet_i32(); r.frac = nondet_u64(); r.step_f = nondet_u64(); __CPROVER_assume(rs_reader_ok(&r));
    int32_t ci[4]; uint64_t fr[4];
    if (rs_read_plan(&r, &u, &v, ci, fr)) {
        assert(ci[0] <= ci[1] && ci[1] <= ci[2] && ci[2] <= ci[3]);
        VALID_R(u, ci[0] - 2); VALID_R(u, ci[3] + 3);        /* every one of the 4 x 6 loads lies between these */
        FREE_W(v, 0); FREE_W(v, 3);
        rs_read_advance(&r, ci, fr); rs_produce(&v, 4);
        assert(rs_reader_ok(&r) && rs_fifo_ok(&v));
    }
    const int32_t d = rs_read_drop(&r, &u);
    assert(d >= 0 && d <= u.len); rs_consume(&u, d); r.cell -= d;
    assert(rs_reader_ok(&r) && rs_fifo_ok(&u));
}
void prove_io(void) {                         /* appending caller input, and draining to the caller */
    rs_fifo q = any_fifo(); uint64_t frames_left = nondet_u64(), room = nondet_u64();
    const int32_t n = rs_take(frames_left, rs_free(&q));
    assert(n >= 0 && (uint64_t)n <= frames_left); if (n > 0) { FREE_W(q, 0); FREE_W(q, n - 1); } rs_produce(&q, n); assert(rs_fifo_ok(&q));
    const int32_t m = rs_take(room, q.len);
    assert(m >= 0 && (uint64_t)m <= room); if (m > 0) { VALID_R(q, 0); VALID_R(q, m - 1); } rs_consume(&q, m); assert(rs_fifo_ok(&q));
}
void prove_move(void) {                       /* the slide after consuming c: memmove(storage, storage + c, hist + len_after) */
    rs_fifo f = any_fifo(); int32_t c = nondet_i32(); __CPROVER_assume(c >= 0 && c <= f.len);
    const int32_t before = f.len; rs_consume(&f, c);
    assert(f.hist + f.len >= 0);                                   /* a non-negative count */
    assert(c + f.hist + f.len <= f.hist + f.cap);                  /* the source range ends inside the storage */
    assert(c + f.hist + f.len == f.hist + before);                 /* and is exactly the kept history plus the unconsumed samples */
}
