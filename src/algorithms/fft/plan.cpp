// stx_fft's plans (include/stxlib/fft.hpp): validation, the tables of the
// three kernels, and the calls into the SIMD tier the plan was made for.
//
// Tables. BFFT computes its twiddles with libm (BODFT, DIT) or a
// half-angle sqrt recurrence (DIF). Here every one comes from STXlib's
// half-turn functions (stxlib/math.hpp: sincospi, cospi; owner,
// 2026-11-22), whose arguments are exact here: each angle is a rational
// multiple of pi with a power-of-two denominator, so the argument in
// half-turns is an exact double and the value is the half-turn function's
// (within 0.5002 ulp). float tables are the double values rounded to float,
// as BFFT rounds its own. The index tables (DIF's IDX, KINV, native order
// and op schedules, DIT's bit reversal, BODFT's digit reversal) are BFFT's constructions, copied.
//
// Engines. The plain mode has three kernels: the PSFT (walk.inc,
// walk_plan.cpp) and BFFT's DIF and DIT. A plan runs the ones engine_policy
// gives its size (PlanAccess can choose them for tests and the benchmark),
// and builds each kernel's tables only when it runs that kernel.
//
// Workspace. A plain plan's transforms run on a workspace of work_size
// reals: the caller's (the const calls, which any number of threads may make
// on one plan at once) or the plan's own (the others). It is
// [staging][pad][scratch]. The staging area, size + 2 reals when the plan
// runs DIF or DIT and empty otherwise, holds the flushed copy of an input
// that has a subnormal; the PSFT needs none, since it flushes its input as
// it loads it and its output as it stores it (walk_lanes.inc). The pad
// (under scratch_alignment bytes) puts the scratch on a cache line,
// wherever the caller's workspace starts, since
// the PSFT's gaps and stagger place its buffers from a line (and a vector
// that straddles two lines costs both); the scratch is the PSFT's
// work_count reals, or
// 3 size + 4 for DIF and DIT (their work, N; DIF's native spectrum, N + 2;
// the spectrum magnitude reads, N + 2), the larger of the plan's engines'.
//
// Tiers. A plan takes its kernels from simd::selected_level() when it is
// made and keeps the pointer, so no transform checks the CPU (simd.hpp:
// "a library resolves its kernel table from it once"). The plan's pointer is
// the plan's own field, not process-wide state.

#include "plan_state.hpp"

#include "algorithms/fft/plan32_ic_checks.hpp"
#include "algorithms/fft/plan64_ic_checks.hpp"

#include "core/subnormal.hpp"
#include "stxlib/error.hpp"
#include "stxlib/fft.hpp"
#include "stxlib/math.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/result.hpp"
#include "stxlib/simd.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <new>

namespace stxlib::fft::detail {

const Kernels& kernels_for(const simd::Level level) noexcept {
#if defined(STXLIB_FFT_TIER_AVX2)
    if (level == simd::Level::avx2_fma) return avx2_fma::kernels;
#endif
#if defined(STXLIB_FFT_TIER_V128)
    if (level == simd::Level::avx2_fma || level == simd::Level::vector128) return v128::kernels;
#endif
    (void)level;
    return scalar::kernels;
}

namespace {

// Blocks are aligned for the widest vector a tier loads (BFFT's heap_array
// aligns to 64 bytes; every kernel load is unaligned, so this is speed, not
// correctness).
constexpr usize block_alignment = 64;

enum class Precision : u8 {
    float64,
    float32,
};

[[nodiscard]] ErrorRecord exhausted() noexcept {
    const ErrorRecord record = ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.fft.make");
    return record;
}

} // namespace

namespace {

// The bytes of a block of count elements of `size` bytes, and what
// memory::allocate is asked for (with the checked-lane build's guard bytes,
// left unregistered after the block); false when the count is zero or a
// byte count is not representable. take_plan_block and tally_plan_block
// both size their blocks here.
[[nodiscard]] bool plan_block_extent(const usize count, const usize size, usize& bytes, usize& request) noexcept {
    if (count == 0 || count > usize_max / size) return false;
    const usize held = count * size;
    const usize guard = checked_lanes ? checked_guard_bytes : 0;
    if (held > usize_max - guard) return false;
    bytes = held;
    request = held + guard;
    return true;
}

} // namespace

// A zeroed block of count elements of `size` bytes, recorded in the state
// so destroy_state releases it; null when the allocator refuses or the
// byte count is not representable (the caller then fails with
// out_of_memory, and destroy_state releases what was taken).
void* take_plan_block(PlanState& state, const usize count, const usize size) noexcept {
    if (state.block_count == plan_block_capacity) return nullptr;
    usize bytes = 0;
    usize request = 0;
    if (!plan_block_extent(count, size, bytes, request)) return nullptr;
    void* const block = memory::allocate(request, block_alignment);
    if (block == nullptr) return nullptr;
    __builtin_memset(block, 0, request);
    state.blocks[state.block_count] = block;
#if STXLIB_FFT_CHECKED_LANES_ON
    state.block_bytes[state.block_count] = bytes;
#endif
    state.bytes = state.bytes + bytes;
    state.requested = state.requested + request;
    state.block_count = state.block_count + 1;
    return block;
}

void tally_plan_block(BlockTally& tally, const usize count, const usize size) noexcept {
    if (tally.refused) return;
    usize bytes = 0;
    usize request = 0;
    if (tally.blocks == plan_block_capacity || !plan_block_extent(count, size, bytes, request) ||
        request > usize_max - tally.bytes) {
        tally.refused = true;
        return;
    }
    tally.bytes = tally.bytes + request;
    tally.blocks = tally.blocks + 1;
}

namespace {

// The checked-lane build's extents for one transform (checked_lanes.hpp):
// input, output, the caller's workspace (null when the plan's own) and every
// block of the plan. Compiled out of the release build.
void register_transform(CheckedExtentScope& extents, const PlanState& plan, const void* const input,
                        const usize input_bytes, const void* const output, const usize output_bytes,
                        const void* const work, const usize work_bytes) noexcept {
    extents.add(input, input_bytes);
    extents.add(output, output_bytes);
    extents.add(work, work_bytes);
#if STXLIB_FFT_CHECKED_LANES_ON
    for (usize index = 0; index < plan.block_count; ++index) extents.add(plan.blocks[index], plan.block_bytes[index]);
#else
    static_cast<void>(plan);
#endif
}

[[nodiscard]] void* take_block(PlanState& state, const usize count, const usize size) noexcept {
    void* const block = take_plan_block(state, count, size);
    return block;
}

void destroy_state(PlanState* const state) noexcept {
    if (state == nullptr) return;
    PlanState& plan = *state;
    // Lets go of each block before releasing it (AGENTS.md, rule 1).
    for (usize index = 0; index < plan.block_count; ++index) {
        void* const block = plan.blocks[index];
        plan.blocks[index] = nullptr;
        if (block != nullptr) memory::release(block);
    }
    plan.block_count = 0;
    plan.~PlanState();
    memory::release(state);
}

// ---------------------------------------------------------------------------
// DIF tables (BFFT bruun_dif_kernel.hpp, init: IDX, C, KINV, TW, CF, TWF).
// ---------------------------------------------------------------------------

// BFFT's graydecode_int, bitrev_int and bruun_idx_int
// (bruun_simd_backend.hpp): leaf m of the Bruun tree holds bin IDX[m].
[[nodiscard]] i32 graydecode(i32 g) noexcept {
    for (i32 s = 1; s < 32; s <<= 1) g ^= g >> s;
    return g;
}

[[nodiscard]] i32 bitrev(i32 r, const i32 t) noexcept {
    i32 out = 0;
    for (i32 i = 0; i < t; ++i) {
        out = (out << 1) | (r & 1);
        r >>= 1;
    }
    return out;
}

[[nodiscard]] i32 bruun_idx(const i32 m, const i32 log2n) noexcept {
    const i32 t = 31 - std::countl_zero(static_cast<u32>(m));
    const i32 r = m ^ (1 << t);
    return (2 * graydecode(bitrev(r, t)) + 1) << ((log2n - 2) - t);
}

// The sine of leaf m's angle (BFFT's s_twiddle): its sibling's cosine for
// m > 1, and cos(pi/4) for m = 1.
[[nodiscard]] double dif_sine(const double* const c, const i32 m) noexcept {
    const i32 sibling = m > 1 ? (m ^ 1) : m;
    return c[sibling];
}

// BFFT's native (heap-optimised) order, init under
// BRUUN_HEAPOPT_SPECTRUM_ORDER: every Bruun factor node must keep a
// contiguous interval of final leaves, and inside each level the sibling
// orientations are chosen to reduce adjacent frequency travel. Level by
// level from bin M/2 (M = N/2), each even bin k of the level before gives
// the pair (k/2, M - k/2); a dynamic program over the pairs picks each
// pair's orientation, minimising first the largest and then the summed
// cyclic distance between neighbours, and the oriented pairs are the next
// level. outidx[m] is leaf m's position in that order (BFFT's NATIVE_POS
// and OUTIDX). BFFT's lambdas and growable arrays are functions and one
// scratch block here; the order is the same.
struct NativeScratch final {
    i32* order{nullptr};       // [M]: the bins in native order
    i32* first{nullptr};       // [M/2]: each pair, as BFFT's int_pair
    i32* second{nullptr};
    i32* max0{nullptr};        // [M/2]: the program's costs per orientation
    i32* max1{nullptr};
    i64* sum0{nullptr};
    i64* sum1{nullptr};
    u8* back0{nullptr};        // [M/2]: back pointers
    u8* back1{nullptr};
};

[[nodiscard]] i32 cyclic_distance(const i32 a, const i32 b, const i32 period) noexcept {
    const i32 d = a > b ? a - b : b - a;
    return d < period - d ? d : period - d;
}

// BFFT's better: lexicographic on (largest, sum).
[[nodiscard]] bool better(const i32 max_a, const i64 sum_a, const i32 max_b, const i64 sum_b) noexcept {
    return max_a < max_b || (max_a == max_b && sum_a < sum_b);
}

// Appends the level after order[begin, end) to order[end ...]; returns the
// new end (end itself when the level has no even bin).
[[nodiscard]] usize native_level(const NativeScratch& s, const usize begin, const usize end,
                                 const i32 period) noexcept {
    usize pairs = 0;
    for (usize index = begin; index < end; ++index) {
        const i32 k = s.order[index];
        if ((k & 1) != 0) continue;
        s.first[pairs] = k / 2;
        s.second[pairs] = period - k / 2;
        pairs = pairs + 1;
    }
    if (pairs == 0) return end;

    // Orientation 0 runs first -> second, orientation 1 second -> first.
    s.max0[0] = 0;
    s.max1[0] = 0;
    s.sum0[0] = 0;
    s.sum1[0] = 0;
    s.back0[0] = 0;
    s.back1[0] = 0;
    for (usize pi = 1; pi < pairs; ++pi) {
        for (i32 o = 0; o < 2; ++o) {
            const i32 start = o == 0 ? s.first[pi] : s.second[pi];
            const i32 j0 = cyclic_distance(s.second[pi - 1], start, period);  // previous ran orientation 0
            const i32 cand0_max = s.max0[pi - 1] > j0 ? s.max0[pi - 1] : j0;
            const i64 cand0_sum = s.sum0[pi - 1] + j0;
            const i32 j1 = cyclic_distance(s.first[pi - 1], start, period);   // previous ran orientation 1
            const i32 cand1_max = s.max1[pi - 1] > j1 ? s.max1[pi - 1] : j1;
            const i64 cand1_sum = s.sum1[pi - 1] + j1;
            const bool take0 = better(cand0_max, cand0_sum, cand1_max, cand1_sum);
            const i32 best_max = take0 ? cand0_max : cand1_max;
            const i64 best_sum = take0 ? cand0_sum : cand1_sum;
            const u8 back = take0 ? u8{0} : u8{1};
            if (o == 0) {
                s.max0[pi] = best_max;
                s.sum0[pi] = best_sum;
                s.back0[pi] = back;
            } else {
                s.max1[pi] = best_max;
                s.sum1[pi] = best_sum;
                s.back1[pi] = back;
            }
        }
    }

    // Walk the back pointers from the cheaper end; the chosen orientation
    // of pair pi is kept in back0[pi]'s place once it has been read (the
    // walk reads each pair's back pointers before overwriting them).
    u8 choose = better(s.max0[pairs - 1], s.sum0[pairs - 1], s.max1[pairs - 1], s.sum1[pairs - 1]) ? u8{0} : u8{1};
    for (usize rr = pairs; rr-- > 0;) {
        const u8 previous = choose == 0 ? s.back0[rr] : s.back1[rr];
        s.back0[rr] = choose;
        choose = previous;
    }
    usize next = end;
    for (usize pi = 0; pi < pairs; ++pi) {
        const bool forward = s.back0[pi] == 0;
        s.order[next] = forward ? s.first[pi] : s.second[pi];
        s.order[next + 1] = forward ? s.second[pi] : s.first[pi];
        next = next + 2;
    }
    return next;
}

// outidx[m] (leaf m's native slot) and standard_native[k] (bin k's native
// slot, BFFT's STANDARD_NATIVE_POS) for N >= 32; false when the scratch
// block is refused.
[[nodiscard]] bool build_native_order(const i32 n, const i32* const kinv, i32* const outidx,
                                      i32* const standard_native) noexcept {
    const usize period = static_cast<usize>(n) / 2;
    const usize pairs = period / 2;
    const usize bytes = period * sizeof(i32) + pairs * (4 * sizeof(i32) + 2 * sizeof(i64) + 2 * sizeof(u8));
    void* const block = memory::allocate(bytes, alignof(i64));
    if (block == nullptr) return false;
    // i64 first, then i32, then u8: each run stays aligned.
    i64* const wide = static_cast<i64*>(block);
    i32* const narrow = reinterpret_cast<i32*>(wide + 2 * pairs);
    u8* const bytes_run = reinterpret_cast<u8*>(narrow + period + 4 * pairs);
    const NativeScratch scratch{
        .order = narrow,
        .first = narrow + period,
        .second = narrow + period + pairs,
        .max0 = narrow + period + 2 * pairs,
        .max1 = narrow + period + 3 * pairs,
        .sum0 = wide,
        .sum1 = wide + pairs,
        .back0 = bytes_run,
        .back1 = bytes_run + pairs,
    };

    const i32 m_count = static_cast<i32>(period);
    scratch.order[0] = m_count / 2;
    usize begin = 0;
    usize end = 1;
    while (true) {
        const usize next = native_level(scratch, begin, end, m_count);
        if (next == end) break;
        begin = end;
        end = next;
    }

    for (i32 m = 0; m < m_count; ++m) outidx[m] = 0;
    i32 pos = 1;
    for (usize index = 0; index < end; ++index) {
        const i32 m = kinv[scratch.order[index]];
        if (m <= 0 || m >= m_count) continue;
        outidx[m] = pos;
        pos = pos + 1;
    }
    for (i32 m = 1; m < m_count; ++m) {
        if (outidx[m] != 0) continue;
        outidx[m] = pos;
        pos = pos + 1;
    }
    memory::release(block);

    standard_native[0] = 0;
    for (i32 k = 1; k < m_count; ++k) standard_native[k] = outidx[kinv[k]];
    return true;
}

// BFFT's append_segment_schedule, as a recursion in the order BFFT's stack
// pops (the node, then its children base, base + q, base + 2q, base + 3q):
// writes the ops of the segment (base, q, m) from ops[count] when ops is
// not null; returns the new count either way.
// recursion-bound: radix4_depth_limit; stack 64 bytes per level
[[nodiscard]] u32 append_segment(DifOp* const ops, u32 count, const u32 base, const i32 q, const i32 m) noexcept {
    const DifOpKind kind = q >= 16 ? DifOpKind::norm2 : (q == 8 ? DifOpKind::codelet_q8 : DifOpKind::codelet_d3);
    if (ops != nullptr) {
        ops[count] = DifOp{.base = base, .q = static_cast<u32>(q), .m = static_cast<u32>(m), .kind = kind};
    }
    count = count + 1;
    if (q < 16) return count;
    const i32 qq = q >> 2;
    for (i32 child = 0; child < 4; ++child) {
        count = append_segment(ops, count, base + static_cast<u32>(child * q), qq, 4 * m + child);
    }
    return count;
}

[[nodiscard]] u32 append_op(DifOp* const ops, const u32 count, const DifOpKind kind, const u32 base, const u32 q,
                            const u32 m) noexcept {
    if (ops != nullptr) ops[count] = DifOp{.base = base, .q = q, .m = m, .kind = kind};
    return count + 1;
}

// BFFT's build_forward_schedules for N >= 64: the fused-scatter ops
// (fused) or the residue ops; returns the count, writing when ops is not
// null.
[[nodiscard]] u32 forward_schedule(DifOp* const ops, const i32 n, const bool fused) noexcept {
    u32 count = 0;
    for (i32 h = n / 2; h >= 32; h >>= 1) {
        count = append_segment(ops, count, static_cast<u32>(h), h >> 2, 1);
        count = append_op(ops, count, DifOpKind::binomial, 0, static_cast<u32>(h >> 1), 0);
    }
    if (fused) {
        count = append_op(ops, count, DifOpKind::spine_d3, 16, 0, 1);
        count = append_op(ops, count, DifOpKind::binomial, 0, 8, 0);
        count = append_op(ops, count, DifOpKind::spine_d2, 8, 0, 1);
        count = append_op(ops, count, DifOpKind::binomial, 0, 4, 0);
        count = append_op(ops, count, DifOpKind::spine_d1, 4, 0, 1);
        count = append_op(ops, count, DifOpKind::binomial, 0, 2, 0);
        count = append_op(ops, count, DifOpKind::spine_leaf, 2, 0, 1);
        count = append_op(ops, count, DifOpKind::dc_nyquist, 0, 0, 0);
        return count;
    }
    count = append_op(ops, count, DifOpKind::spine_d3, 16, 0, 1);
    count = append_op(ops, count, DifOpKind::binomial, 0, 8, 0);
    count = append_op(ops, count, DifOpKind::spine_norm2, 8, 2, 1);
    count = append_op(ops, count, DifOpKind::binomial, 0, 4, 0);
    count = append_op(ops, count, DifOpKind::spine_d1, 4, 0, 1);
    count = append_op(ops, count, DifOpKind::binomial, 0, 2, 0);
    return count;
}

// The three schedules in one block (N >= 64): fused, residue, and the
// inverse (the residue ops reversed, then BINOMIAL N/2; BFFT's
// build_inverse_residue_schedule).
[[nodiscard]] bool build_schedules(PlanState& state, DifTables& tables, const i32 n) noexcept {
    const u32 fused_count = forward_schedule(nullptr, n, true);
    const u32 residue_count = forward_schedule(nullptr, n, false);
    const u32 inverse_count = residue_count + 1;
    const usize total = static_cast<usize>(fused_count) + residue_count + inverse_count;
    DifOp* const ops = static_cast<DifOp*>(take_block(state, total, sizeof(DifOp)));
    if (ops == nullptr) return false;
    DifOp* const fused = ops;
    DifOp* const residue = ops + fused_count;
    DifOp* const inverse = residue + residue_count;
    (void)forward_schedule(fused, n, true);
    (void)forward_schedule(residue, n, false);
    for (u32 index = 0; index < residue_count; ++index) inverse[index] = residue[residue_count - 1 - index];
    inverse[residue_count] = DifOp{.base = 0, .q = static_cast<u32>(n / 2), .m = 0, .kind = DifOpKind::binomial};
    tables.forward_ops = fused;
    tables.forward_op_count = fused_count;
    tables.residue_ops = residue;
    tables.residue_op_count = residue_count;
    tables.inverse_ops = inverse;
    tables.inverse_op_count = inverse_count;
    return true;
}

[[nodiscard]] bool build_dif(PlanState& state, const i32 n, const Precision precision) noexcept {
    DifTables& tables = state.dif;
    const i32 log2n = std::countr_zero(static_cast<u32>(n));
    const usize half = static_cast<usize>(n) / 2;
    tables.n = n;
    tables.log2n = log2n;

    i32* const idx = static_cast<i32*>(take_block(state, half, sizeof(i32)));
    i32* const kinv = static_cast<i32*>(take_block(state, half, sizeof(i32)));
    double* const c = static_cast<double*>(take_block(state, half, sizeof(double)));
    if (idx == nullptr || kinv == nullptr || c == nullptr) return false;

    // C[m] = cos(pi IDX[m] / N): IDX[m] / N is exact (N a power of two),
    // and BFFT's recurrence alpha(1) = pi/4, alpha(2m) = alpha(m)/2,
    // alpha(2m+1) = pi/2 - alpha(m)/2 names the same angles.
    idx[0] = 0;
    c[0] = 0.0;
    for (i32 m = 1; m < n / 2; ++m) {
        idx[m] = bruun_idx(m, log2n);
        c[m] = math::cospi(static_cast<double>(idx[m]) / static_cast<double>(n));
    }
    // KINV[k] = m such that IDX[m] = k (IDX is a bijection of [1, N/2)).
    kinv[0] = 0;
    for (i32 m = 1; m < n / 2; ++m) kinv[idx[m]] = m;
    tables.idx = idx;
    tables.kinv = kinv;
    tables.c = c;
    if (n >= 64 && !build_schedules(state, tables, n)) return false;

    const usize leaf_blocks = static_cast<usize>(n) / 16;
    if (precision == Precision::float64) {
        if (n >= 32) {
            i32* const outidx = static_cast<i32*>(take_block(state, half, sizeof(i32)));
            i32* const standard_native = static_cast<i32*>(take_block(state, half, sizeof(i32)));
            LeafTwiddles64* const tw =
                static_cast<LeafTwiddles64*>(take_block(state, leaf_blocks, sizeof(LeafTwiddles64)));
            if (outidx == nullptr || standard_native == nullptr || tw == nullptr) return false;
            if (!build_native_order(n, kinv, outidx, standard_native)) return false;
            for (i32 m = 1; m < n / 16; ++m) {
                LeafTwiddles64& e = tw[m];
                for (i32 g = 0; g < 4; ++g) e.c4[g] = c[4 * m + g];
                e.c2[0] = c[2 * m];
                e.c2[1] = c[2 * m + 1];
                e.c1 = c[m];
                e.s1 = dif_sine(c, m);
                for (i32 j = 0; j < 8; ++j) e.idx[j] = outidx[8 * m + j];
            }
            tables.outidx = outidx;
            tables.standard_native = standard_native;
            tables.tw = tw;
        }
        return true;
    }

    float* const cf = static_cast<float*>(take_block(state, half, sizeof(float)));
    if (cf == nullptr) return false;
    for (usize m = 0; m < half; ++m) cf[m] = static_cast<float>(c[m]);
    tables.cf = cf;
    if (n >= 32) {
        LeafTwiddles32* const twf = static_cast<LeafTwiddles32*>(take_block(state, leaf_blocks, sizeof(LeafTwiddles32)));
        if (twf == nullptr) return false;
        for (i32 m = 1; m < n / 16; ++m) {
            LeafTwiddles32& f = twf[m];
            for (i32 g = 0; g < 4; ++g) f.c4[g] = static_cast<float>(c[4 * m + g]);
            f.c2d[0] = static_cast<float>(c[2 * m]);
            f.c2d[1] = f.c2d[0];
            f.c2d[2] = static_cast<float>(c[2 * m + 1]);
            f.c2d[3] = f.c2d[2];
            f.c1 = static_cast<float>(c[m]);
            f.s1 = static_cast<float>(dif_sine(c, m));
        }
        tables.twf = twf;
    }
    return true;
}

// The blocks build_dif takes, in its order (Plan64::bytes). Keep in step
// with build_dif: tests/fft_tests.cpp compares the two for every size.
// build_native_order's scratch is released before make returns and is not
// a plan block.
void tally_dif(BlockTally& tally, const i32 n, const Precision precision) noexcept {
    const usize half = static_cast<usize>(n) / 2;
    tally_plan_block(tally, half, sizeof(i32));
    tally_plan_block(tally, half, sizeof(i32));
    tally_plan_block(tally, half, sizeof(double));
    if (n >= 64) {
        const u32 residue_count = forward_schedule(nullptr, n, false);
        const usize total = static_cast<usize>(forward_schedule(nullptr, n, true)) + residue_count + residue_count + 1;
        tally_plan_block(tally, total, sizeof(DifOp));
    }
    const usize leaf_blocks = static_cast<usize>(n) / 16;
    if (precision == Precision::float64) {
        if (n >= 32) {
            tally_plan_block(tally, half, sizeof(i32));
            tally_plan_block(tally, half, sizeof(i32));
            tally_plan_block(tally, leaf_blocks, sizeof(LeafTwiddles64));
        }
        return;
    }
    tally_plan_block(tally, half, sizeof(float));
    if (n >= 32) tally_plan_block(tally, leaf_blocks, sizeof(LeafTwiddles32));
}

// ---------------------------------------------------------------------------
// DIT tables (BFFT bruun_dit_kernel.hpp, reset), N >= 16.
// ---------------------------------------------------------------------------

// rev (bit reversal over log2 N - 1 bits), cos and sin of 2 pi k / N for
// k in [0, N/2], the per-stage (cos, sin) of 2 pi k / s for s = 4 .. N and
// k in [1, s/4), and the forward terminal's six-double records
// {cos 2i, sin 2i, cos i, cos (N/4 - i), sin i, sin (N/4 - i)} (in
// 2 pi / N) for i in [1, N/8). Each angle in half-turns is 2k / N or
// 2k / s, exact. BFFT's raw-basis twiddle table (2 cos) feeds only its
// scalar walk and is not built. The work buffer is DIF's (both kernels
// need N reals, and a plan runs one transform at a time).
[[nodiscard]] bool build_dit(PlanState& state, const i32 n, const Precision precision) noexcept {
    DitTables& tables = state.dit;
    const i32 half = n >> 1;
    const i32 logn = std::countr_zero(static_cast<u32>(n));
    tables.n = n;
    tables.half = half;
    tables.radix2_terminal = (logn & 1) != 0;

    i32 stages = 0;
    i32 twiddle_count = 0;
    for (i32 s = 4; s <= n; s <<= 1) {
        stages = stages + 1;
        const i32 q = s >> 2;
        if (q > 1) twiddle_count = twiddle_count + (q - 1);
    }
    tables.twiddle_stage_count = stages;
    const i32 alloc_count = twiddle_count == 0 ? 1 : twiddle_count;
    const i32 tm = n >> 3;
    const i32 q4 = n >> 2;
    const i32 fterm_count = tm > 1 ? 6 * (tm - 1) : 1;

    i32* const rev = static_cast<i32*>(take_block(state, static_cast<usize>(half), sizeof(i32)));
    i32* const offsets = static_cast<i32*>(take_block(state, static_cast<usize>(stages), sizeof(i32)));
    // [ cos : half + 1 | sin : half + 1 | cs : 2 alloc_count | fterm : fterm_count ]
    const usize entries = static_cast<usize>(half) + 1;
    const usize trig_count = 2 * entries + 2 * static_cast<usize>(alloc_count) + static_cast<usize>(fterm_count);
    double* const trig = static_cast<double*>(take_block(state, trig_count, sizeof(double)));
    if (rev == nullptr || offsets == nullptr || trig == nullptr) return false;
    double* const cos_table = trig;
    double* const sin_table = trig + entries;
    double* const cs = trig + 2 * entries;
    double* const fterm = cs + 2 * alloc_count;

    for (i32 b = 0; b < half; ++b) rev[b] = bitrev(b, logn - 1);
    for (i32 k = 0; k <= half; ++k) {
        math::sincospi(static_cast<double>(2 * k) / static_cast<double>(n), sin_table[k], cos_table[k]);
    }
    i32 offset = 0;
    i32 stage = 0;
    for (i32 s = 4; s <= n; s <<= 1) {
        offsets[stage] = offset;
        const i32 q = s >> 2;
        for (i32 k = 1; k < q; ++k) {
            math::sincospi(static_cast<double>(2 * k) / static_cast<double>(s), cs[2 * offset + 1], cs[2 * offset]);
            offset = offset + 1;
        }
        stage = stage + 1;
    }
    for (i32 i = 1; i < tm; ++i) {
        double* const record = fterm + 6 * (i - 1);
        record[0] = cos_table[2 * i];
        record[1] = sin_table[2 * i];
        record[2] = cos_table[i];
        record[3] = cos_table[q4 - i];
        record[4] = sin_table[i];
        record[5] = sin_table[q4 - i];
    }
    tables.rev = rev;
    tables.twiddle_offset = offsets;
    tables.cos = cos_table;
    tables.sin = sin_table;
    tables.cs = cs;
    tables.fterm_cs = fterm;
    return true;
}

// The blocks build_dit takes, in its order (Plan64::bytes; keep in step
// with build_dit).
void tally_dit(BlockTally& tally, const i32 n) noexcept {
    const i32 half = n >> 1;
    i32 stages = 0;
    i32 twiddle_count = 0;
    for (i32 s = 4; s <= n; s <<= 1) {
        stages = stages + 1;
        const i32 q = s >> 2;
        if (q > 1) twiddle_count = twiddle_count + (q - 1);
    }
    const i32 alloc_count = twiddle_count == 0 ? 1 : twiddle_count;
    const i32 tm = n >> 3;
    const i32 fterm_count = tm > 1 ? 6 * (tm - 1) : 1;
    const usize entries = static_cast<usize>(half) + 1;
    const usize trig_count = 2 * entries + 2 * static_cast<usize>(alloc_count) + static_cast<usize>(fterm_count);
    tally_plan_block(tally, static_cast<usize>(half), sizeof(i32));
    tally_plan_block(tally, static_cast<usize>(stages), sizeof(i32));
    tally_plan_block(tally, trig_count, sizeof(double));
}

// DIT and the PSFT run from N = 16; below that a plan runs DIF. The shifted
// mode runs its walk (walk_plan.cpp, "The shifted walk") where a direction
// names Engine::walk and BFFT's BODFT otherwise (read as dif); below N = 16
// it runs BODFT, as dif, dif.
[[nodiscard]] Engines effective_engines(const Engines engines, const Mode mode, const usize size) noexcept {
    Engines result{};
    if (size < 16) return result;
    if (mode == Mode::plain) result = engines;
    if (mode == Mode::shifted) {
        result.forward = engines.forward == Engine::walk ? Engine::walk : Engine::dif;
        result.inverse = engines.inverse == Engine::walk ? Engine::walk : Engine::dif;
    }
    return result;
}

[[nodiscard]] bool runs(const Engines engines, const Engine engine) noexcept {
    return engines.forward == engine || engines.inverse == engine;
}

// The scratch a plain plan's transforms take beyond the staging area
// ("Workspace").
// The scratch starts on a boundary of this many bytes (a cache line;
// "Workspace").
constexpr usize scratch_alignment = 64;

[[nodiscard]] usize scratch_of(const PlanState& plan) noexcept {
    usize scratch = 0;
    if (runs(plan.engines, Engine::walk)) scratch = plan.walk.work_count;
    if (runs(plan.engines, Engine::dif) || runs(plan.engines, Engine::dit)) {
        const usize classic = 3 * plan.size + 4;
        if (classic > scratch) scratch = classic;
    }
    return scratch;
}

// ---------------------------------------------------------------------------
// BODFT tables (BFFT bodft_kernel.hpp, plan_t's constructor).
// ---------------------------------------------------------------------------

// BFFT's gen_perm: the radix-4 digit reversal, the order in which the
// leaves consume input samples. Depth at most log4 N (15).
// recursion-bound: radix4_depth_limit; stack 64 bytes per level
void bodft_perm(i32* const perm, const i32 base, const i32 stride, const i32 count, i32& index) noexcept {
    if (count == 2) {
        perm[index] = base;
        perm[index + 1] = base + stride;
        index = index + 2;
        return;
    }
    if (count == 4) {
        for (i32 j = 0; j < 4; ++j) {
            perm[index] = base + j * stride;
            index = index + 1;
        }
        return;
    }
    for (i32 r = 0; r < 4; ++r) bodft_perm(perm, base + r * stride, stride * 4, count / 4, index);
}

// e^(i pi x) as (cos, sin) through sincospi.
[[nodiscard]] Complex64 half_turn(const double x) noexcept {
    Complex64 result;
    math::sincospi(x, result.im, result.re);
    return result;
}

[[nodiscard]] Complex32 rounded(const Complex64 value) noexcept {
    const Complex32 result{.re = static_cast<float>(value.re), .im = static_cast<float>(value.im)};
    return result;
}

[[nodiscard]] bool build_bodft(PlanState& state, const i32 n, const Precision precision) noexcept {
    BodftTables& tables = state.bodft;
    const i32 p = std::countr_zero(static_cast<u32>(n));
    const bool leaf4 = (p & 1) == 0;  // p even: radix-4 leaves, else radix-2
    tables.n = n;
    tables.leafsize = leaf4 ? 4 : 2;
    tables.leafbins = tables.leafsize / 2;
    tables.numleaves = n / tables.leafsize;
    tables.passes = 0;
    usize twiddles = 0;
    for (i32 s = tables.leafsize * 4; s <= n; s <<= 2) {
        tables.passes = tables.passes + 1;
        twiddles = twiddles + 3 * static_cast<usize>(s / 8);
    }

    // Radix-4 leaf root: e^(-i pi/4).
    tables.root4 = half_turn(-0.25);
    tables.root4f = rounded(tables.root4);

    i32* const perm = static_cast<i32*>(take_block(state, static_cast<usize>(n), sizeof(i32)));
    if (perm == nullptr) return false;
    i32 index = 0;
    bodft_perm(perm, 0, 1, n, index);
    tables.perm = perm;

    // Per combine level s, the powers t, t^2, t^3 of t_k = e^(-2 pi i (k + 1/2)/s),
    // k = 0 .. s/8 - 1, each straight from the multiplied angle as BFFT
    // builds them: angle / pi = -(2k + 1)/s, times 1, 2 and 3. BFFT fills
    // every level s = 8 .. N; the combine passes read only s = 4 leafsize,
    // 16 leafsize, ... <= N, which are the levels filled here.
    const usize element = precision == Precision::float64 ? sizeof(Complex64) : sizeof(Complex32);
    void* const block = twiddles == 0 ? nullptr : take_block(state, twiddles, element);
    if (twiddles != 0 && block == nullptr) return false;
    usize offset = 0;
    for (i32 s = tables.leafsize * 4; s <= n; s <<= 2) {
        const i32 lg = std::countr_zero(static_cast<u32>(s));
        const i32 length = s / 8;
        const double scale = static_cast<double>(s);
        if (precision == Precision::float64) {
            Complex64* const base = static_cast<Complex64*>(block) + offset;
            Complex64* const t1 = base;
            Complex64* const t2 = base + length;
            Complex64* const t3 = base + 2 * length;
            for (i32 k = 0; k < length; ++k) {
                const double odd = static_cast<double>(2 * k + 1);
                t1[k] = half_turn(-odd / scale);
                t2[k] = half_turn(-2.0 * odd / scale);
                t3[k] = half_turn(-3.0 * odd / scale);
            }
            tables.level64[lg] = BodftLevel64{.t1 = t1, .t2 = t2, .t3 = t3};
        } else {
            Complex32* const base = static_cast<Complex32*>(block) + offset;
            Complex32* const t1 = base;
            Complex32* const t2 = base + length;
            Complex32* const t3 = base + 2 * length;
            for (i32 k = 0; k < length; ++k) {
                const double odd = static_cast<double>(2 * k + 1);
                t1[k] = rounded(half_turn(-odd / scale));
                t2[k] = rounded(half_turn(-2.0 * odd / scale));
                t3[k] = rounded(half_turn(-3.0 * odd / scale));
            }
            tables.level32[lg] = BodftLevel32{.t1 = t1, .t2 = t2, .t3 = t3};
        }
        offset = offset + 3 * static_cast<usize>(length);
    }

    // Two ping-pong work buffers of N/2 complex each.
    void* const scratch = take_block(state, static_cast<usize>(n), element);
    if (scratch == nullptr) return false;
    if (precision == Precision::float64) {
        tables.scratch64 = static_cast<Complex64*>(scratch);
    } else {
        tables.scratch32 = static_cast<Complex32*>(scratch);
    }
    return true;
}

// The blocks build_bodft takes, in its order (Plan64::bytes; keep in step
// with build_bodft).
void tally_bodft(BlockTally& tally, const i32 n, const Precision precision) noexcept {
    const i32 p = std::countr_zero(static_cast<u32>(n));
    const i32 leafsize = (p & 1) == 0 ? 4 : 2;
    usize twiddles = 0;
    for (i32 s = leafsize * 4; s <= n; s <<= 2) twiddles = twiddles + 3 * static_cast<usize>(s / 8);
    const usize element = precision == Precision::float64 ? sizeof(Complex64) : sizeof(Complex32);
    tally_plan_block(tally, static_cast<usize>(n), sizeof(i32));
    if (twiddles != 0) tally_plan_block(tally, twiddles, element);
    tally_plan_block(tally, static_cast<usize>(n), element);
}

// make's clauses, as include/stxlib/fft_plan64.ic.toml and fft_plan32.ic.toml
// state them (the generated checks).
[[nodiscard]] bool mode_admitted(const u8 mode, const bool float64) noexcept {
    const bool result = float64 ? ::stxlib::detail::ic::fft_plan64::admits_make_mode(mode)
                                : ::stxlib::detail::ic::fft_plan32::admits_make_mode(mode);
    return result;
}

[[nodiscard]] bool size_within_limit(const usize size, const bool float64) noexcept {
    const bool result = float64 ? ::stxlib::detail::ic::fft_plan64::admits_make_size_limit(size)
                                : ::stxlib::detail::ic::fft_plan32::admits_make_size_limit(size);
    return result;
}

[[nodiscard]] bool size_shaped(const usize size, const u8 mode, const bool float64) noexcept {
    const bool result = float64 ? ::stxlib::detail::ic::fft_plan64::admits_make_size_shape(size, mode)
                                : ::stxlib::detail::ic::fft_plan32::admits_make_size_shape(size, mode);
    return result;
}

// bytes' clauses, the same text as make's, declared as bytes' own.
[[nodiscard]] bool bytes_mode_admitted(const u8 mode, const bool float64) noexcept {
    const bool result = float64 ? ::stxlib::detail::ic::fft_plan64::admits_bytes_mode(mode)
                                : ::stxlib::detail::ic::fft_plan32::admits_bytes_mode(mode);
    return result;
}

[[nodiscard]] bool bytes_size_within_limit(const usize size, const bool float64) noexcept {
    const bool result = float64 ? ::stxlib::detail::ic::fft_plan64::admits_bytes_size_limit(size)
                                : ::stxlib::detail::ic::fft_plan32::admits_bytes_size_limit(size);
    return result;
}

[[nodiscard]] bool bytes_size_shaped(const usize size, const u8 mode, const bool float64) noexcept {
    const bool result = float64 ? ::stxlib::detail::ic::fft_plan64::admits_bytes_size_shape(size, mode)
                                : ::stxlib::detail::ic::fft_plan32::admits_bytes_size_shape(size, mode);
    return result;
}

// A new plan state at `level`, its tables built; null with `failure` set
// when the arguments are refused or an allocation fails. measure_state
// counts the same blocks without taking them: a change to the blocks taken
// here changes it too.
[[nodiscard]] PlanState* make_state(const usize size, const Mode mode, const Precision precision,
                                    const simd::Level level, const Engines engines, const WalkOptions& walk,
                                    ErrorRecord& failure) noexcept {
    const u8 mode_value = static_cast<u8>(mode);
    const bool float64 = precision == Precision::float64;
    if (!mode_admitted(mode_value, float64)) {
        failure = ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.fft.make",
                                    ErrorDetail{.message = "the mode is not plain or shifted"});
        return nullptr;
    }
    if (!size_within_limit(size, float64)) {
        failure = ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.fft.make",
                                    ErrorDetail{.message = "the size is above fft::max_size (2^30)"});
        return nullptr;
    }
    if (!size_shaped(size, mode_value, float64)) {
        failure = ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.fft.make",
                                    ErrorDetail{.message = "the size is not a power of two at least the mode's minimum"});
        return nullptr;
    }
    const WalkTier tier = walk.automatic_tier ? walk_tier_for(level) : walk.tier;
    if (!walk_tier_runs(tier)) {
        failure = ErrorRecord::make(ErrorKind::unsupported, "stxlib.fft.make",
                                    ErrorDetail{.message = "this build or machine does not run the walk tier"});
        return nullptr;
    }
    void* const block = memory::allocate(sizeof(PlanState), alignof(PlanState));
    if (block == nullptr) {
        failure = exhausted();
        return nullptr;
    }
    PlanState* const state = ::new (block) PlanState();
    PlanState& plan = *state;
    plan.requested = sizeof(PlanState);
    plan.size = size;
    plan.mode = mode;
    plan.level = level;
    plan.kernels = &kernels_for(level);
    plan.engines = effective_engines(engines, mode, size);
    const i32 n = static_cast<i32>(size);
    bool built = false;
    plan.walk_tier = tier;
    plan.walk_kernels = &walk_kernels_for(tier);
    if (mode == Mode::plain) {
        built = true;
        if (runs(plan.engines, Engine::dif)) built = build_dif(plan, n, precision);
        if (built && runs(plan.engines, Engine::dit)) built = build_dit(plan, n, precision);
        if (built && runs(plan.engines, Engine::walk)) built = build_walk(plan, n, float64, walk, false, nullptr);
    }
    if (mode == Mode::shifted) {
        // BODFT where a direction reads dif (it reads a flushed staging copy);
        // the walk flushes as it loads and stores, and works in the plan's
        // workspace (work_size stays 0: the shifted mode has no *_with_work).
        const usize element = precision == Precision::float32 ? sizeof(float) : sizeof(double);
        built = true;
        if (runs(plan.engines, Engine::dif)) {
            built = build_bodft(plan, n, precision);
            if (built) {
                plan.staging = take_block(plan, size + 2, element);
                built = plan.staging != nullptr;
            }
        }
        if (built && runs(plan.engines, Engine::walk)) {
            WalkOptions shifted_walk = walk;
            shifted_walk.straight_line = false;
            built = build_walk(plan, n, float64, shifted_walk, true, nullptr);
            if (built) {
                plan.workspace = take_block(plan, scratch_alignment / element + plan.walk.work_count, element);
                built = plan.workspace != nullptr;
            }
        }
    }
    if (built && mode == Mode::plain) {
        const usize element = precision == Precision::float32 ? sizeof(float) : sizeof(double);
        const bool classic = runs(plan.engines, Engine::dif) || runs(plan.engines, Engine::dit);
        plan.staging_count = classic ? size + 2 : 0;
        plan.work_size = plan.staging_count + scratch_alignment / element + scratch_of(plan);
        plan.workspace = take_block(plan, plan.work_size, element);
        built = plan.workspace != nullptr;
    }
    if (!built) {
        destroy_state(state);
        failure = exhausted();
        return nullptr;
    }
    return state;
}

// The bytes make_state would ask the allocator for and keep with the same
// arguments: the plan record, then each block with its guard, counted in
// make_state's order without taking them. False with `failure` set where
// make_state refuses the arguments (the same refusals, as bytes' clauses),
// where it would fail for a block it cannot take (out_of_memory), and where
// the walk's temporary schedule scratch is refused (out_of_memory).
[[nodiscard]] bool measure_state(const usize size, const Mode mode, const Precision precision,
                                 const simd::Level level, const Engines engines, const WalkOptions& walk,
                                 usize& bytes, ErrorRecord& failure) noexcept {
    const u8 mode_value = static_cast<u8>(mode);
    const bool float64 = precision == Precision::float64;
    if (!bytes_mode_admitted(mode_value, float64)) {
        failure = ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.fft.bytes",
                                    ErrorDetail{.message = "the mode is not plain or shifted"});
        return false;
    }
    if (!bytes_size_within_limit(size, float64)) {
        failure = ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.fft.bytes",
                                    ErrorDetail{.message = "the size is above fft::max_size (2^30)"});
        return false;
    }
    if (!bytes_size_shaped(size, mode_value, float64)) {
        failure = ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.fft.bytes",
                                    ErrorDetail{.message = "the size is not a power of two at least the mode's minimum"});
        return false;
    }
    const WalkTier tier = walk.automatic_tier ? walk_tier_for(level) : walk.tier;
    if (!walk_tier_runs(tier)) {
        failure = ErrorRecord::make(ErrorKind::unsupported, "stxlib.fft.bytes",
                                    ErrorDetail{.message = "this build or machine does not run the walk tier"});
        return false;
    }
    // A record that never holds a block: the walk's builder sets its counts
    // (work_count) in it as in make_state, and scratch_of reads them.
    PlanState probe{};
    probe.size = size;
    probe.mode = mode;
    probe.engines = effective_engines(engines, mode, size);
    const usize element = precision == Precision::float32 ? sizeof(float) : sizeof(double);
    const i32 n = static_cast<i32>(size);
    BlockTally tally{};
    bool built = true;
    if (mode == Mode::plain) {
        if (runs(probe.engines, Engine::dif)) tally_dif(tally, n, precision);
        if (runs(probe.engines, Engine::dit)) tally_dit(tally, n);
        if (runs(probe.engines, Engine::walk)) built = build_walk(probe, n, float64, walk, false, &tally);
        if (built) {
            const bool classic = runs(probe.engines, Engine::dif) || runs(probe.engines, Engine::dit);
            const usize staging_count = classic ? size + 2 : 0;
            tally_plan_block(tally, staging_count + scratch_alignment / element + scratch_of(probe), element);
        }
    }
    if (mode == Mode::shifted) {
        if (runs(probe.engines, Engine::dif)) {
            tally_bodft(tally, n, precision);
            tally_plan_block(tally, size + 2, element);
        }
        if (runs(probe.engines, Engine::walk)) {
            WalkOptions shifted_walk = walk;
            shifted_walk.straight_line = false;
            built = build_walk(probe, n, float64, shifted_walk, true, &tally);
            if (built) tally_plan_block(tally, scratch_alignment / element + probe.walk.work_count, element);
        }
    }
    if (!built || tally.refused || tally.bytes > usize_max - sizeof(PlanState)) {
        failure = ErrorRecord::make(ErrorKind::out_of_memory, "stxlib.fft.bytes");
        return false;
    }
    bytes = sizeof(PlanState) + tally.bytes;
    return true;
}

[[nodiscard]] usize bins_of(const PlanState* const state) noexcept {
    if (state == nullptr) return 0;
    const PlanState& plan = *state;
    if (plan.mode == Mode::shifted) return plan.size / 2;
    return plan.size / 2 + 1;
}

// Whether two byte ranges share a byte (the transforms' pointers are
// restricted: input and output never overlap).
[[nodiscard]] bool overlap(const void* const a, const usize a_bytes, const void* const b, const usize b_bytes) noexcept {
    const usize a_begin = reinterpret_cast<usize>(a);
    const usize b_begin = reinterpret_cast<usize>(b);
    return a_begin < b_begin + b_bytes && b_begin < a_begin + a_bytes;
}

// Why a transform is refused; none lets it go ahead.
enum class Refusal : u8 {
    none,
    empty_plan,
    input_count,
    output_count,
    overlap,
    work_count,
    work_overlap,
};

[[nodiscard]] ErrorRecord refused(const Refusal refusal) noexcept {
    TextView message = "the transform was refused";
    switch (refusal) {
    case Refusal::empty_plan:
        message = "the plan is empty";
        break;
    case Refusal::input_count:
        message = "the input count is not the plan's";
        break;
    case Refusal::output_count:
        message = "the output count is not the plan's";
        break;
    case Refusal::overlap:
        message = "the input and output overlap";
        break;
    case Refusal::work_count:
        message = "the work count is below the plan's work_size";
        break;
    case Refusal::work_overlap:
        message = "the work overlaps the input or the output";
        break;
    case Refusal::none:
    default:
        break;
    }
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::invalid_argument, "stxlib.fft.transform", ErrorDetail{.message = message});
    return record;
}

// The transforms' count clauses, as the declarations state them (the
// generated checks of Plan64's and Plan32's rfft and irfft; `input` picks the
// input's clause, else the output's).
[[nodiscard]] bool counts_admitted(const usize input_count, const usize output_count, const usize samples,
                                   const usize bins, const bool forward, const bool float64,
                                   const bool input) noexcept {
    namespace plan64 = ::stxlib::detail::ic::fft_plan64;
    namespace plan32 = ::stxlib::detail::ic::fft_plan32;
    if (forward && input) {
        if (float64) return plan64::admits_rfft_input(input_count, samples);
        return plan32::admits_rfft_input(input_count, samples);
    }
    if (forward) {
        if (float64) return plan64::admits_rfft_output(output_count, bins);
        return plan32::admits_rfft_output(output_count, bins);
    }
    if (input) {
        if (float64) return plan64::admits_irfft_input(input_count, bins);
        return plan32::admits_irfft_input(input_count, bins);
    }
    if (float64) return plan64::admits_irfft_output(output_count, samples);
    return plan32::admits_irfft_output(output_count, samples);
}

// magnitude's count clauses (the generated checks; `input` picks the
// input's clause, else the output's).
[[nodiscard]] bool magnitude_admitted(const usize input_count, const usize output_count, const usize samples,
                                      const usize bins, const bool float64, const bool input) noexcept {
    namespace plan64 = ::stxlib::detail::ic::fft_plan64;
    namespace plan32 = ::stxlib::detail::ic::fft_plan32;
    if (input) {
        if (float64) return plan64::admits_magnitude_input(input_count, samples);
        return plan32::admits_magnitude_input(input_count, samples);
    }
    if (float64) return plan64::admits_magnitude_output(output_count, bins);
    return plan32::admits_magnitude_output(output_count, bins);
}

// rfft_with_work's clauses: `input` picks the input's, else `output`
// the output's, else the work's.
[[nodiscard]] bool rfft_work_admitted(const usize input_count, const usize output_count, const usize work_count,
                                      const usize samples, const usize bins, const usize work_size,
                                      const bool float64, const bool input, const bool output) noexcept {
    namespace plan64 = ::stxlib::detail::ic::fft_plan64;
    namespace plan32 = ::stxlib::detail::ic::fft_plan32;
    if (input) {
        if (float64) return plan64::admits_work_rfft_input(input_count, samples);
        return plan32::admits_work_rfft_input(input_count, samples);
    }
    if (output) {
        if (float64) return plan64::admits_work_rfft_output(output_count, bins);
        return plan32::admits_work_rfft_output(output_count, bins);
    }
    if (float64) return plan64::admits_work_rfft_work(work_count, work_size);
    return plan32::admits_work_rfft_work(work_count, work_size);
}

// irfft_with_work's clauses: `input` picks the input's, else `output`
// the output's, else the work's.
[[nodiscard]] bool irfft_work_admitted(const usize input_count, const usize output_count, const usize work_count,
                                       const usize samples, const usize bins, const usize work_size,
                                       const bool float64, const bool input, const bool output) noexcept {
    namespace plan64 = ::stxlib::detail::ic::fft_plan64;
    namespace plan32 = ::stxlib::detail::ic::fft_plan32;
    if (input) {
        if (float64) return plan64::admits_work_irfft_input(input_count, bins);
        return plan32::admits_work_irfft_input(input_count, bins);
    }
    if (output) {
        if (float64) return plan64::admits_work_irfft_output(output_count, samples);
        return plan32::admits_work_irfft_output(output_count, samples);
    }
    if (float64) return plan64::admits_work_irfft_work(work_count, work_size);
    return plan32::admits_work_irfft_work(work_count, work_size);
}

// magnitude_with_work's clauses: `input` picks the input's, else `output`
// the output's, else the work's.
[[nodiscard]] bool magnitude_work_admitted(const usize input_count, const usize output_count, const usize work_count,
                                           const usize samples, const usize bins, const usize work_size,
                                           const bool float64, const bool input, const bool output) noexcept {
    namespace plan64 = ::stxlib::detail::ic::fft_plan64;
    namespace plan32 = ::stxlib::detail::ic::fft_plan32;
    if (input) {
        if (float64) return plan64::admits_work_magnitude_input(input_count, samples);
        return plan32::admits_work_magnitude_input(input_count, samples);
    }
    if (output) {
        if (float64) return plan64::admits_work_magnitude_output(output_count, bins);
        return plan32::admits_work_magnitude_output(output_count, bins);
    }
    if (float64) return plan64::admits_work_magnitude_work(work_count, work_size);
    return plan32::admits_work_magnitude_work(work_count, work_size);
}

// The checks every transform makes before it writes: a plan, the counts,
// no overlap.
[[nodiscard]] Refusal transform_refusal(const PlanState* const state, const usize input_count,
                                        const usize input_element, const void* const input,
                                        const usize output_count, const usize output_element,
                                        const void* const output, const bool forward, const bool float64) noexcept {
    if (state == nullptr) return Refusal::empty_plan;
    const usize samples = (*state).size;
    const usize bins = bins_of(state);
    if (!counts_admitted(input_count, output_count, samples, bins, forward, float64, true)) return Refusal::input_count;
    if (!counts_admitted(input_count, output_count, samples, bins, forward, float64, false)) {
        return Refusal::output_count;
    }
    if (overlap(input, input_count * input_element, output, output_count * output_element)) {
        return Refusal::overlap;
    }
    return Refusal::none;
}

// Whether any of `count` reals, or any part of `count` complex values, is
// subnormal. Blocks of 64 with no exit inside a block, so the test of a block
// is one vectorised OR (core/subnormal.hpp, subnormal_bit); the scan stops
// at the first block holding a subnormal.
constexpr usize subnormal_block = 64;

template <typename Real>
[[nodiscard]] bool any_subnormal(const Real* const values, const usize count) noexcept {
    for (usize start = 0; start < count; start += subnormal_block) {
        const usize end = count - start < subnormal_block ? count : start + subnormal_block;
        decltype(stxlib::detail::subnormal_bit(Real{})) hits = 0;
        for (usize index = start; index < end; ++index) hits |= stxlib::detail::subnormal_bit(values[index]);
        if (hits != 0) return true;
    }
    return false;
}

template <typename Complex>
[[nodiscard]] bool any_subnormal_part(const Complex* const values, const usize count) noexcept {
    for (usize start = 0; start < count; start += subnormal_block) {
        const usize end = count - start < subnormal_block ? count : start + subnormal_block;
        decltype(stxlib::detail::subnormal_bit(values[0].re)) hits = 0;
        for (usize index = start; index < end; ++index) {
            const Complex& value = values[index];
            hits |= stxlib::detail::subnormal_bit(value.re) | stxlib::detail::subnormal_bit(value.im);
        }
        if (hits != 0) return true;
    }
    return false;
}

// STXlib's subnormal rule (A1 rule 4) on a transform's results: a subnormal
// output is zero of its sign. A scan first (read only, vectorised); the
// values are rewritten only when one is subnormal, which is rare.
void flush_outputs(double* const values, const usize count) noexcept {
    if (!any_subnormal(values, count)) return;
    for (usize index = 0; index < count; ++index) values[index] = stxlib::detail::flush_subnormal(values[index]);
}

void flush_outputs(float* const values, const usize count) noexcept {
    if (!any_subnormal(values, count)) return;
    for (usize index = 0; index < count; ++index) values[index] = stxlib::detail::flush_subnormal(values[index]);
}

void flush_outputs(Complex64* const values, const usize count) noexcept {
    if (!any_subnormal_part(values, count)) return;
    for (usize index = 0; index < count; ++index) {
        Complex64& value = values[index];
        value.re = stxlib::detail::flush_subnormal(value.re);
        value.im = stxlib::detail::flush_subnormal(value.im);
    }
}

void flush_outputs(Complex32* const values, const usize count) noexcept {
    if (!any_subnormal_part(values, count)) return;
    for (usize index = 0; index < count; ++index) {
        Complex32& value = values[index];
        value.re = stxlib::detail::flush_subnormal(value.re);
        value.im = stxlib::detail::flush_subnormal(value.im);
    }
}

// STXlib's subnormal rule on a transform's arguments: a subnormal input is
// read as zero of its sign. The input itself when it holds no subnormal (no
// copy), else the plan's staging block holding the flushed copy; the kernels
// then read the staging block, never the caller's memory. Bit-for-bit the
// same as flushing every input value, since the rest pass unchanged.
template <typename Real>
[[nodiscard]] const Real* flushed_reals(void* const staging_block, const Real* const values,
                                        const usize count) noexcept {
    if (!any_subnormal(values, count)) return values;
    Real* const staging = static_cast<Real*>(staging_block);
    for (usize index = 0; index < count; ++index) staging[index] = stxlib::detail::flush_subnormal(values[index]);
    return staging;
}

[[nodiscard]] const double* flushed_inputs(const PlanState& plan, const double* const values,
                                           const usize count) noexcept {
    return flushed_reals(plan.staging, values, count);
}

[[nodiscard]] const float* flushed_inputs(const PlanState& plan, const float* const values,
                                          const usize count) noexcept {
    return flushed_reals(plan.staging, values, count);
}

// A complex input is flushed part by part.
template <typename Complex>
[[nodiscard]] const Complex* flushed_complex(void* const staging_block, const Complex* const values,
                                             const usize count) noexcept {
    if (!any_subnormal_part(values, count)) return values;
    Complex* const staging = static_cast<Complex*>(staging_block);
    for (usize index = 0; index < count; ++index) {
        const Complex& value = values[index];
        Complex& copy = staging[index];
        copy.re = stxlib::detail::flush_subnormal(value.re);
        copy.im = stxlib::detail::flush_subnormal(value.im);
    }
    return staging;
}

[[nodiscard]] const Complex64* flushed_inputs(const PlanState& plan, const Complex64* const values,
                                              const usize count) noexcept {
    static_assert(sizeof(Complex64) == 2 * sizeof(double) && alignof(Complex64) <= block_alignment);
    return flushed_complex(plan.staging, values, count);
}

[[nodiscard]] const Complex32* flushed_inputs(const PlanState& plan, const Complex32* const values,
                                              const usize count) noexcept {
    static_assert(sizeof(Complex32) == 2 * sizeof(float) && alignof(Complex32) <= block_alignment);
    return flushed_complex(plan.staging, values, count);
}

// ---------------------------------------------------------------------------
// The plain mode's transforms on a workspace ("Workspace"): `work` holds
// plan.work_size reals; the checks are the caller's.
// ---------------------------------------------------------------------------

// The scratch's first real: the first scratch_alignment boundary at or
// after the staging area ("Workspace"). `work` holds whole reals, so the
// distance is a whole number of them.
template <typename Real>
[[nodiscard]] Real* scratch_in(Real* const work, const usize staging_count) noexcept {
    Real* const after = work + staging_count;
    const usize misalignment = static_cast<usize>(reinterpret_cast<std::uintptr_t>(after) % scratch_alignment);
    const usize pad = misalignment == 0 ? 0 : (scratch_alignment - misalignment) / sizeof(Real);
    return after + pad;
}

void plain_forward64(const PlanState& plan, const double* const input, Complex64* const output,
                     double* const work) noexcept {
    const usize n = plan.size;
    double* const scratch = scratch_in(work, plan.staging_count);
    if (plan.engines.forward == Engine::walk) {
        (*plan.walk_kernels).forward64(plan.walk, input, output, scratch);
        return; // the PSFT flushes as it loads and stores (walk_lanes.inc)
    }
    const double* const source = flushed_reals(static_cast<void*>(work), input, n);
    if (plan.engines.forward == Engine::dit) {
        (*plan.kernels).dit_forward64(plan.dit, source, output, scratch);
    } else {
        (*plan.kernels).dif_forward64(plan.dif, source, output, scratch, complex_in_reals(scratch + n, n / 2 + 1));
    }
    flush_outputs(output, n / 2 + 1);
}

void plain_forward32(const PlanState& plan, const float* const input, Complex32* const output,
                     float* const work) noexcept {
    const usize n = plan.size;
    float* const scratch = scratch_in(work, plan.staging_count);
    if (plan.engines.forward == Engine::walk) {
        (*plan.walk_kernels).forward32(plan.walk, input, output, scratch);
        return; // the PSFT flushes as it loads and stores (walk_lanes.inc)
    }
    const float* const source = flushed_reals(static_cast<void*>(work), input, n);
    if (plan.engines.forward == Engine::dit) {
        (*plan.kernels).dit_forward32(plan.dit, source, output, scratch);
    } else {
        (*plan.kernels).dif_forward32(plan.dif, source, output, scratch);
    }
    flush_outputs(output, n / 2 + 1);
}

void plain_inverse64(const PlanState& plan, const Complex64* const input, double* const output,
                     double* const work) noexcept {
    const usize n = plan.size;
    double* const scratch = scratch_in(work, plan.staging_count);
    if (plan.engines.inverse == Engine::walk) {
        (*plan.walk_kernels).inverse64(plan.walk, input, output, scratch);
        return; // the PSFT flushes as it loads and stores (walk_lanes.inc)
    }
    const Complex64* const source = flushed_complex(static_cast<void*>(work), input, n / 2 + 1);
    if (plan.engines.inverse == Engine::dit) {
        (*plan.kernels).dit_inverse64(plan.dit, source, output, scratch);
    } else {
        (*plan.kernels).dif_inverse64(plan.dif, source, output);
    }
    flush_outputs(output, n);
}

void plain_inverse32(const PlanState& plan, const Complex32* const input, float* const output,
                     float* const work) noexcept {
    const usize n = plan.size;
    float* const scratch = scratch_in(work, plan.staging_count);
    if (plan.engines.inverse == Engine::walk) {
        (*plan.walk_kernels).inverse32(plan.walk, input, output, scratch);
        return; // the PSFT flushes as it loads and stores (walk_lanes.inc)
    }
    const Complex32* const source = flushed_complex(static_cast<void*>(work), input, n / 2 + 1);
    if (plan.engines.inverse == Engine::dit) {
        (*plan.kernels).dit_inverse32(plan.dit, source, output, scratch);
    } else {
        (*plan.kernels).dif_inverse32(plan.dif, source, output);
    }
    flush_outputs(output, n);
}

// |X[k]|: the PSFT's own magnitude pass, or DIF's or DIT's spectrum (in the
// scratch's last N + 2 reals) and sqrt(re^2 + im^2).
void plain_magnitude64(const PlanState& plan, const double* const input, double* const output,
                       double* const work) noexcept {
    const usize n = plan.size;
    const usize bins = n / 2 + 1;
    double* const scratch = scratch_in(work, plan.staging_count);
    if (plan.engines.forward == Engine::walk) {
        (*plan.walk_kernels).magnitude64(plan.walk, input, output, scratch);
        return; // the PSFT flushes as it loads and stores (walk_lanes.inc)
    }
    const double* const source = flushed_reals(static_cast<void*>(work), input, n);
    Complex64* const spectrum = complex_in_reals(scratch + 2 * n + 2, bins);
    if (plan.engines.forward == Engine::dit) {
        (*plan.kernels).dit_forward64(plan.dit, source, spectrum, scratch);
    } else {
        (*plan.kernels).dif_forward64(plan.dif, source, spectrum, scratch,
                                      complex_in_reals(scratch + n, bins));
    }
    for (usize k = 0; k < bins; ++k) {
        const Complex64& value = spectrum[k];
        output[k] = std::sqrt(value.re * value.re + value.im * value.im);
    }
    flush_outputs(output, bins);
}

void plain_magnitude32(const PlanState& plan, const float* const input, float* const output,
                       float* const work) noexcept {
    const usize n = plan.size;
    const usize bins = n / 2 + 1;
    float* const scratch = scratch_in(work, plan.staging_count);
    if (plan.engines.forward == Engine::walk) {
        (*plan.walk_kernels).magnitude32(plan.walk, input, output, scratch);
        return; // the PSFT flushes as it loads and stores (walk_lanes.inc)
    }
    const float* const source = flushed_reals(static_cast<void*>(work), input, n);
    Complex32* const spectrum = complex_in_reals(scratch + 2 * n + 2, bins);
    if (plan.engines.forward == Engine::dit) {
        (*plan.kernels).dit_forward32(plan.dit, source, spectrum, scratch);
    } else {
        (*plan.kernels).dif_forward32(plan.dif, source, spectrum, scratch);
    }
    for (usize k = 0; k < bins; ++k) {
        const Complex32& value = spectrum[k];
        output[k] = std::sqrt(value.re * value.re + value.im * value.im);
    }
    flush_outputs(output, bins);
}

// A plain-only call on a plan of another mode.
[[nodiscard]] ErrorRecord not_plain() noexcept {
    const ErrorRecord record = ErrorRecord::make(ErrorKind::unsupported, "stxlib.fft.transform",
                                                 ErrorDetail{.message = "the plan's mode is not plain"});
    return record;
}

// Whether the work shares a byte with the input or the output.
[[nodiscard]] bool work_overlaps(const void* const work, const usize work_bytes, const void* const input,
                                 const usize input_bytes, const void* const output, const usize output_bytes) noexcept {
    return overlap(work, work_bytes, input, input_bytes) || overlap(work, work_bytes, output, output_bytes);
}

} // namespace

// ---------------------------------------------------------------------------
// PlanAccess: the factories behind make, at a chosen tier.
// ---------------------------------------------------------------------------

// The engine policy (owner, 2026-11-23: two tiers, the fused and the exact
// walk, both 128-bit at most): the PSFT in both directions from N = 16 at
// every tier, DIF below (where the PSFT has no kernel). The tier picks only
// the PSFT's build (walk_tier_for), not the engine.
Engines engine_policy(const simd::Level level, const usize size, const bool float64) noexcept {
    static_cast<void>(level);
    static_cast<void>(float64);
    Engines engines{};
    if (size < 16) return engines;
    engines.forward = Engine::walk;
    engines.inverse = Engine::walk;
    return engines;
}

OperationResult<Plan64> PlanAccess::make64(const usize size, const Mode mode, const simd::Level level) noexcept {
    return make64(size, mode, level, engine_policy(level, size, true));
}

OperationResult<Plan32> PlanAccess::make32(const usize size, const Mode mode, const simd::Level level) noexcept {
    return make32(size, mode, level, engine_policy(level, size, false));
}

OperationResult<Plan64> PlanAccess::make64(const usize size, const Mode mode, const simd::Level level,
                                           const Engines engines) noexcept {
    return make64(size, mode, level, engines, WalkOptions{});
}

OperationResult<Plan64> PlanAccess::make64(const usize size, const Mode mode, const simd::Level level,
                                           const Engines engines, const WalkOptions walk) noexcept {
    ErrorRecord failure = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.make");
    PlanState* const state = make_state(size, mode, Precision::float64, level, engines, walk, failure);
    if (state == nullptr) return OperationResult<Plan64>::failure(failure);
    Plan64 plan;
    plan.state_ = state;
    return OperationResult<Plan64>::success(static_cast<Plan64&&>(plan));
}

OperationResult<Plan32> PlanAccess::make32(const usize size, const Mode mode, const simd::Level level,
                                           const Engines engines) noexcept {
    return make32(size, mode, level, engines, WalkOptions{});
}

OperationResult<Plan32> PlanAccess::make32(const usize size, const Mode mode, const simd::Level level,
                                           const Engines engines, const WalkOptions walk) noexcept {
    ErrorRecord failure = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.make");
    PlanState* const state = make_state(size, mode, Precision::float32, level, engines, walk, failure);
    if (state == nullptr) return OperationResult<Plan32>::failure(failure);
    Plan32 plan;
    plan.state_ = state;
    return OperationResult<Plan32>::success(static_cast<Plan32&&>(plan));
}

simd::Level PlanAccess::level(const Plan64& plan) noexcept {
    if (plan.state_ == nullptr) return simd::Level::scalar;
    return (*plan.state_).level;
}

simd::Level PlanAccess::level(const Plan32& plan) noexcept {
    if (plan.state_ == nullptr) return simd::Level::scalar;
    return (*plan.state_).level;
}

Engines PlanAccess::engines(const Plan64& plan) noexcept {
    if (plan.state_ == nullptr) return Engines{};
    return (*plan.state_).engines;
}

WalkTier PlanAccess::walk_tier(const Plan64& plan) noexcept {
    if (plan.state_ == nullptr) return WalkTier::exact_portable;
    return (*plan.state_).walk_tier;
}

const PlanState* PlanAccess::state(const Plan64& plan) noexcept { return plan.state_; }

const PlanState* PlanAccess::state(const Plan32& plan) noexcept { return plan.state_; }

usize PlanAccess::bytes(const Plan64& plan) noexcept { return plan.state_ == nullptr ? 0 : plan.state_->bytes; }

usize PlanAccess::bytes(const Plan32& plan) noexcept { return plan.state_ == nullptr ? 0 : plan.state_->bytes; }

usize PlanAccess::requested_bytes(const Plan64& plan) noexcept {
    return plan.state_ == nullptr ? 0 : (*plan.state_).requested;
}

usize PlanAccess::requested_bytes(const Plan32& plan) noexcept {
    return plan.state_ == nullptr ? 0 : (*plan.state_).requested;
}

OperationResult<usize> PlanAccess::measure64(const usize size, const Mode mode, const simd::Level level,
                                             const Engines engines, const WalkOptions walk) noexcept {
    ErrorRecord failure = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.bytes");
    usize bytes = 0;
    if (!measure_state(size, mode, Precision::float64, level, engines, walk, bytes, failure)) {
        return OperationResult<usize>::failure(failure);
    }
    return OperationResult<usize>::success(bytes);
}

OperationResult<usize> PlanAccess::measure32(const usize size, const Mode mode, const simd::Level level,
                                             const Engines engines, const WalkOptions walk) noexcept {
    ErrorRecord failure = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.bytes");
    usize bytes = 0;
    if (!measure_state(size, mode, Precision::float32, level, engines, walk, bytes, failure)) {
        return OperationResult<usize>::failure(failure);
    }
    return OperationResult<usize>::success(bytes);
}

bool PlanAccess::straight_line(const Plan64& plan) noexcept {
    if (plan.state_ == nullptr) return false;
    return (*plan.state_).walk.straight_line;
}

Engines PlanAccess::engines(const Plan32& plan) noexcept {
    if (plan.state_ == nullptr) return Engines{};
    return (*plan.state_).engines;
}

WalkTier PlanAccess::walk_tier(const Plan32& plan) noexcept {
    if (plan.state_ == nullptr) return WalkTier::exact_portable;
    return (*plan.state_).walk_tier;
}

bool PlanAccess::straight_line(const Plan32& plan) noexcept {
    if (plan.state_ == nullptr) return false;
    return (*plan.state_).walk.straight_line;
}

void PlanAccess::use_kernels(Plan64& plan, const Kernels& kernels) noexcept {
    if (plan.state_ == nullptr) return;
    (*plan.state_).kernels = &kernels;
}

void PlanAccess::use_kernels(Plan32& plan, const Kernels& kernels) noexcept {
    if (plan.state_ == nullptr) return;
    (*plan.state_).kernels = &kernels;
}

} // namespace stxlib::fft::detail

namespace stxlib::fft {

// ---------------------------------------------------------------------------
// Plan64
// ---------------------------------------------------------------------------

OperationResult<Plan64> Plan64::make(const usize size, const Mode mode) noexcept {
    return detail::PlanAccess::make64(size, mode, simd::selected_level());
}

// make's arguments: the selected level, the engine policy and the default
// walk options (PlanAccess::make64).
OperationResult<usize> Plan64::bytes(const usize size, const Mode mode) noexcept {
    const simd::Level level = simd::selected_level();
    ErrorRecord failure = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.bytes");
    usize held = 0;
    if (!detail::measure_state(size, mode, detail::Precision::float64, level, detail::engine_policy(level, size, true),
                               detail::WalkOptions{}, held, failure)) {
        return OperationResult<usize>::failure(failure);
    }
    return OperationResult<usize>::success(held);
}

Plan64::Plan64(Plan64&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

Plan64& Plan64::operator=(Plan64&& other) noexcept {
    if (this == &other) return *this;
    detail::PlanState* const taken = other.state_;
    other.state_ = nullptr;
    detail::PlanState* const previous = state_;
    state_ = taken;
    if (previous != nullptr) detail::destroy_state(previous);
    return *this;
}

Plan64::~Plan64() { release(); }

void Plan64::release() noexcept {
    detail::PlanState* const held = state_;
    state_ = nullptr;
    detail::destroy_state(held);
}

bool Plan64::empty() const noexcept { return state_ == nullptr; }
usize Plan64::size() const noexcept { return state_ == nullptr ? 0 : (*state_).size; }
usize Plan64::bins() const noexcept { return detail::bins_of(state_); }
Mode Plan64::mode() const noexcept { return state_ == nullptr ? Mode::plain : (*state_).mode; }

OperationStatus Plan64::rfft(const View<double> input, const MutableView<Complex64> output) noexcept {
    const detail::Refusal refusal = detail::transform_refusal(state_, input.count(), sizeof(double), input.data(),
                                                          output.count(), sizeof(Complex64), output.data(), true, true);
    if (refusal != detail::Refusal::none) return OperationStatus::failure(detail::refused(refusal));
    const detail::PlanState& plan = *state_;
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), nullptr, 0);
    const detail::Kernels& kernels = *plan.kernels;
    if (plan.mode == Mode::plain) {
        detail::plain_forward64(plan, input.data(), output.data(), static_cast<double*>(plan.workspace));
        return OperationStatus::success();
    }
    if (plan.engines.forward == detail::Engine::walk) {
        // The shifted walk flushes as it loads and stores (walk_lanes.inc).
        (*plan.walk_kernels).forward64(plan.walk, input.data(), output.data(),
                                        detail::scratch_in(static_cast<double*>(plan.workspace), 0));
        return OperationStatus::success();
    }
    const double* const source = detail::flushed_inputs(plan, input.data(), input.count());
    if (plan.mode == Mode::shifted) kernels.bodft_forward64(plan.bodft, source, output.data());
    detail::flush_outputs(output.data(), output.count());
    return OperationStatus::success();
}

OperationStatus Plan64::irfft(const View<Complex64> input, const MutableView<double> output) noexcept {
    const detail::Refusal refusal = detail::transform_refusal(state_, input.count(), sizeof(Complex64), input.data(),
                                                          output.count(), sizeof(double), output.data(), false, true);
    if (refusal != detail::Refusal::none) return OperationStatus::failure(detail::refused(refusal));
    const detail::PlanState& plan = *state_;
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), nullptr, 0);
    const detail::Kernels& kernels = *plan.kernels;
    if (plan.mode == Mode::plain) {
        detail::plain_inverse64(plan, input.data(), output.data(), static_cast<double*>(plan.workspace));
        return OperationStatus::success();
    }
    if (plan.engines.inverse == detail::Engine::walk) {
        (*plan.walk_kernels).inverse64(plan.walk, input.data(), output.data(),
                                        detail::scratch_in(static_cast<double*>(plan.workspace), 0));
        return OperationStatus::success();
    }
    const Complex64* const source = detail::flushed_inputs(plan, input.data(), input.count());
    if (plan.mode == Mode::shifted) kernels.bodft_inverse64(plan.bodft, source, output.data());
    detail::flush_outputs(output.data(), output.count());
    return OperationStatus::success();
}

usize Plan64::work_size() const noexcept { return state_ == nullptr ? 0 : (*state_).work_size; }

OperationStatus Plan64::magnitude(const View<double> input, const MutableView<double> output) noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    if (!detail::magnitude_admitted(input.count(), output.count(), (*state_).size, detail::bins_of(state_), true,
                                    true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::magnitude_admitted(input.count(), output.count(), (*state_).size, detail::bins_of(state_), true,
                                    false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (detail::overlap(input.data(), input.count() * sizeof(double), output.data(),
                        output.count() * sizeof(double))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), nullptr, 0);
    detail::plain_magnitude64(plan, input.data(), output.data(), static_cast<double*>(plan.workspace));
    return OperationStatus::success();
}

OperationStatus Plan64::rfft_with_work(const View<double> input, const MutableView<Complex64> output,
                                       const MutableView<double> work) const noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    const usize bins = detail::bins_of(state_);
    if (!detail::rfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                    true, true, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::rfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                    true, false, true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (!detail::rfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                    true, false, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_count));
    }
    if (detail::overlap(input.data(), input.count() * sizeof(double), output.data(),
                        output.count() * sizeof(Complex64))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    if (detail::work_overlaps(work.data(), work.count() * sizeof(double), input.data(),
                              input.count() * sizeof(double), output.data(), output.count() * sizeof(Complex64))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), work.data(), work.count() * sizeof(*work.data()));
    detail::plain_forward64(plan, input.data(), output.data(), work.data());
    return OperationStatus::success();
}

OperationStatus Plan64::irfft_with_work(const View<Complex64> input, const MutableView<double> output,
                                        const MutableView<double> work) const noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    const usize bins = detail::bins_of(state_);
    if (!detail::irfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                     true, true, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::irfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                     true, false, true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (!detail::irfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                     true, false, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_count));
    }
    if (detail::overlap(input.data(), input.count() * sizeof(Complex64), output.data(),
                        output.count() * sizeof(double))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    if (detail::work_overlaps(work.data(), work.count() * sizeof(double), input.data(),
                              input.count() * sizeof(Complex64), output.data(), output.count() * sizeof(double))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), work.data(), work.count() * sizeof(*work.data()));
    detail::plain_inverse64(plan, input.data(), output.data(), work.data());
    return OperationStatus::success();
}

OperationStatus Plan64::magnitude_with_work(const View<double> input, const MutableView<double> output,
                                            const MutableView<double> work) const noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    const usize bins = detail::bins_of(state_);
    if (!detail::magnitude_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                         true, true, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::magnitude_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                         true, false, true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (!detail::magnitude_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                         true, false, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_count));
    }
    if (detail::overlap(input.data(), input.count() * sizeof(double), output.data(),
                        output.count() * sizeof(double))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    if (detail::work_overlaps(work.data(), work.count() * sizeof(double), input.data(),
                              input.count() * sizeof(double), output.data(), output.count() * sizeof(double))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), work.data(), work.count() * sizeof(*work.data()));
    detail::plain_magnitude64(plan, input.data(), output.data(), work.data());
    return OperationStatus::success();
}

// ---------------------------------------------------------------------------
// Plan32
// ---------------------------------------------------------------------------

OperationResult<Plan32> Plan32::make(const usize size, const Mode mode) noexcept {
    return detail::PlanAccess::make32(size, mode, simd::selected_level());
}

// make's arguments: the selected level, the engine policy and the default
// walk options (PlanAccess::make32).
OperationResult<usize> Plan32::bytes(const usize size, const Mode mode) noexcept {
    const simd::Level level = simd::selected_level();
    ErrorRecord failure = ErrorRecord::make(ErrorKind::internal_failure, "stxlib.fft.bytes");
    usize held = 0;
    if (!detail::measure_state(size, mode, detail::Precision::float32, level, detail::engine_policy(level, size, false),
                               detail::WalkOptions{}, held, failure)) {
        return OperationResult<usize>::failure(failure);
    }
    return OperationResult<usize>::success(held);
}

Plan32::Plan32(Plan32&& other) noexcept : state_(other.state_) { other.state_ = nullptr; }

Plan32& Plan32::operator=(Plan32&& other) noexcept {
    if (this == &other) return *this;
    detail::PlanState* const taken = other.state_;
    other.state_ = nullptr;
    detail::PlanState* const previous = state_;
    state_ = taken;
    if (previous != nullptr) detail::destroy_state(previous);
    return *this;
}

Plan32::~Plan32() { release(); }

void Plan32::release() noexcept {
    detail::PlanState* const held = state_;
    state_ = nullptr;
    detail::destroy_state(held);
}

bool Plan32::empty() const noexcept { return state_ == nullptr; }
usize Plan32::size() const noexcept { return state_ == nullptr ? 0 : (*state_).size; }
usize Plan32::bins() const noexcept { return detail::bins_of(state_); }
Mode Plan32::mode() const noexcept { return state_ == nullptr ? Mode::plain : (*state_).mode; }

OperationStatus Plan32::rfft(const View<float> input, const MutableView<Complex32> output) noexcept {
    const detail::Refusal refusal = detail::transform_refusal(state_, input.count(), sizeof(float), input.data(),
                                                          output.count(), sizeof(Complex32), output.data(), true,
                                                          false);
    if (refusal != detail::Refusal::none) return OperationStatus::failure(detail::refused(refusal));
    const detail::PlanState& plan = *state_;
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), nullptr, 0);
    const detail::Kernels& kernels = *plan.kernels;
    if (plan.mode == Mode::plain) {
        detail::plain_forward32(plan, input.data(), output.data(), static_cast<float*>(plan.workspace));
        return OperationStatus::success();
    }
    if (plan.engines.forward == detail::Engine::walk) {
        // The shifted walk flushes as it loads and stores (walk_lanes.inc).
        (*plan.walk_kernels).forward32(plan.walk, input.data(), output.data(),
                                        detail::scratch_in(static_cast<float*>(plan.workspace), 0));
        return OperationStatus::success();
    }
    const float* const source = detail::flushed_inputs(plan, input.data(), input.count());
    if (plan.mode == Mode::shifted) kernels.bodft_forward32(plan.bodft, source, output.data());
    detail::flush_outputs(output.data(), output.count());
    return OperationStatus::success();
}

OperationStatus Plan32::irfft(const View<Complex32> input, const MutableView<float> output) noexcept {
    const detail::Refusal refusal = detail::transform_refusal(state_, input.count(), sizeof(Complex32), input.data(),
                                                          output.count(), sizeof(float), output.data(), false, false);
    if (refusal != detail::Refusal::none) return OperationStatus::failure(detail::refused(refusal));
    const detail::PlanState& plan = *state_;
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), nullptr, 0);
    const detail::Kernels& kernels = *plan.kernels;
    if (plan.mode == Mode::plain) {
        detail::plain_inverse32(plan, input.data(), output.data(), static_cast<float*>(plan.workspace));
        return OperationStatus::success();
    }
    if (plan.engines.inverse == detail::Engine::walk) {
        (*plan.walk_kernels).inverse32(plan.walk, input.data(), output.data(),
                                        detail::scratch_in(static_cast<float*>(plan.workspace), 0));
        return OperationStatus::success();
    }
    const Complex32* const source = detail::flushed_inputs(plan, input.data(), input.count());
    if (plan.mode == Mode::shifted) kernels.bodft_inverse32(plan.bodft, source, output.data());
    detail::flush_outputs(output.data(), output.count());
    return OperationStatus::success();
}

usize Plan32::work_size() const noexcept { return state_ == nullptr ? 0 : (*state_).work_size; }

OperationStatus Plan32::magnitude(const View<float> input, const MutableView<float> output) noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    if (!detail::magnitude_admitted(input.count(), output.count(), (*state_).size, detail::bins_of(state_), false,
                                    true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::magnitude_admitted(input.count(), output.count(), (*state_).size, detail::bins_of(state_), false,
                                    false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (detail::overlap(input.data(), input.count() * sizeof(float), output.data(),
                        output.count() * sizeof(float))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), nullptr, 0);
    detail::plain_magnitude32(plan, input.data(), output.data(), static_cast<float*>(plan.workspace));
    return OperationStatus::success();
}

OperationStatus Plan32::rfft_with_work(const View<float> input, const MutableView<Complex32> output,
                                       const MutableView<float> work) const noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    const usize bins = detail::bins_of(state_);
    if (!detail::rfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                    false, true, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::rfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                    false, false, true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (!detail::rfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                    false, false, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_count));
    }
    if (detail::overlap(input.data(), input.count() * sizeof(float), output.data(),
                        output.count() * sizeof(Complex32))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    if (detail::work_overlaps(work.data(), work.count() * sizeof(float), input.data(),
                              input.count() * sizeof(float), output.data(), output.count() * sizeof(Complex32))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), work.data(), work.count() * sizeof(*work.data()));
    detail::plain_forward32(plan, input.data(), output.data(), work.data());
    return OperationStatus::success();
}

OperationStatus Plan32::irfft_with_work(const View<Complex32> input, const MutableView<float> output,
                                        const MutableView<float> work) const noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    const usize bins = detail::bins_of(state_);
    if (!detail::irfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                     false, true, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::irfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                     false, false, true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (!detail::irfft_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                     false, false, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_count));
    }
    if (detail::overlap(input.data(), input.count() * sizeof(Complex32), output.data(),
                        output.count() * sizeof(float))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    if (detail::work_overlaps(work.data(), work.count() * sizeof(float), input.data(),
                              input.count() * sizeof(Complex32), output.data(), output.count() * sizeof(float))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), work.data(), work.count() * sizeof(*work.data()));
    detail::plain_inverse32(plan, input.data(), output.data(), work.data());
    return OperationStatus::success();
}

OperationStatus Plan32::magnitude_with_work(const View<float> input, const MutableView<float> output,
                                            const MutableView<float> work) const noexcept {
    if (state_ == nullptr) return OperationStatus::failure(detail::refused(detail::Refusal::empty_plan));
    const detail::PlanState& plan = *state_;
    const usize bins = detail::bins_of(state_);
    if (!detail::magnitude_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                         false, true, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::input_count));
    }
    if (!detail::magnitude_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                         false, false, true)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::output_count));
    }
    if (plan.mode != Mode::plain) return OperationStatus::failure(detail::not_plain());
    if (!detail::magnitude_work_admitted(input.count(), output.count(), work.count(), plan.size, bins, plan.work_size,
                                         false, false, false)) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_count));
    }
    if (detail::overlap(input.data(), input.count() * sizeof(float), output.data(),
                        output.count() * sizeof(float))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::overlap));
    }
    if (detail::work_overlaps(work.data(), work.count() * sizeof(float), input.data(),
                              input.count() * sizeof(float), output.data(), output.count() * sizeof(float))) {
        return OperationStatus::failure(detail::refused(detail::Refusal::work_overlap));
    }
    detail::CheckedExtentScope extents;
    detail::register_transform(extents, *state_, input.data(), input.count() * sizeof(*input.data()), output.data(),
                               output.count() * sizeof(*output.data()), work.data(), work.count() * sizeof(*work.data()));
    detail::plain_magnitude32(plan, input.data(), output.data(), work.data());
    return OperationStatus::success();
}

} // namespace stxlib::fft
