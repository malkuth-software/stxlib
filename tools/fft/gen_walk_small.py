"""Write stx_fft's straight-line walk kernels (src/algorithms/fft/walk_small_f64.inc, walk_small_f32.inc).

Each kernel is the same walk as walk.inc (the same passes and cells, the same operations in the same order), written
out as single-assignment vector code for one size: the state is N/L vectors of L lanes that the compiler keeps in
registers, with no plan records and no loops. Every twiddle is read from the plan's table C. The only shuffles are
the terminal's: one layer to bring the last time bit out of the lane, one to interleave real and imaginary parts.

Ported from the walk's prototype (~/Developer/work/fft/ideal/gen_small.py, 2026-11-23); the generated text differs
only in spelling (named casts, initialised arrays, noexcept), not in any operation.

Before writing, the generator proves every memory access of every kernel within its buffer's extent (the extent
proof, below `pruned`; STXC C1) and refuses to write anything on a miss. Each kernel opens with a static_assert that
binds the lane width the proof assumed to the policy's P::L, and declares one name per declaration.

Run from the repository root:
  python3 -B tools/fft/gen_walk_small.py              writes both files (after the proof)
  python3 -B tools/fft/gen_walk_small.py --check      fails unless both files are the generator's current output
  python3 -B tools/fft/gen_walk_small.py --self-test  fails unless every planted miss is refused
"""
import math
from fractions import Fraction

NQ = 0   # N of the kernel being written; the cosine table C has N/4 + 1 entries
K = "C[HALFQ]"   # cos(pi/4); HALFQ is replaced per kernel


class Emit:
    def __init__(self):
        self.lines, self.n = [], 0

    def new(self, expr):
        self.n += 1
        self.lines.append(f"    const V v{self.n} = {expr};")
        return f"v{self.n}"

    def raw(self, text):
        self.lines.append("    " + text)

    @staticmethod
    def val(i, scale=1.0):
        return f"C[{i}]" if scale == 1.0 else f"static_cast<T>({scale!r}) * C[{i}]"

    def const2(self, a, b, scale=1.0):
        if scale == 1.0 and b == a + 1:
            return f"P::ld(C + {a})"
        return f"P::ld2s(C + {a}, C + {b})" if scale == 1.0 else f"P::set2({self.val(a, scale)}, {self.val(b, scale)})"

    def const4(self, a, b, c, d, scale=1.0):
        return "P::set4(" + ", ".join(self.val(i, scale) for i in (a, b, c, d)) + ")"


def local4(name):
    """A local array of four reals, registered as a checked-lane extent (STXC C2; free in a release build)."""
    return f"T {name}[4]{{}}; const CheckedLocalExtent extent_{name}({name});"


def decls(*pairs):
    """One `const T name = value;` per declarator (STXC D1: one declarator per declaration)."""
    return " ".join(f"const T {name} = {value};" for name, value in pairs)


def cs(turns):
    """Table positions of the cosine and the sine of an angle given in turns.
    The table holds (cos, sin) pairs for angles up to an eighth of a turn."""
    i = turns * NQ
    assert i.denominator == 1 and 0 <= i <= NQ // 4, (turns, NQ)
    a = int(i)
    if a <= NQ // 8:
        return 2 * a, 2 * a + 1
    b = NQ // 4 - a
    return 2 * b + 1, 2 * b


def rot(e, turns, a, b, swap=False, scale=1.0):
    """(r, i) = (c a - s b, s a + c b); swap exchanges c and s."""
    c, s = cs(turns)
    if swap:
        c, s = s, c
    if turns == Fraction(1, 8):
        k = f"P::set1({Emit.val(2 * (NQ // 8), scale)})"
        return e.new(f"P::mul({k}, P::sub({a}, {b}))"), e.new(f"P::mul({k}, P::add({a}, {b}))")
    C, S = f"P::set1({Emit.val(c, scale)})", f"P::set1({Emit.val(s, scale)})"
    return (e.new(f"P::fms(P::mul({C}, {a}), {S}, {b})"), e.new(f"P::fma(P::mul({S}, {a}), {C}, {b})"))


def irot(e, turns, x, y, swap=False, scale=1.0):
    """(c x + s y, c y - s x)."""
    c, s = cs(turns)
    if swap:
        c, s = s, c
    if turns == Fraction(1, 8):
        k = f"P::set1({Emit.val(2 * (NQ // 8), scale)})"
        return e.new(f"P::mul({k}, P::add({x}, {y}))"), e.new(f"P::mul({k}, P::sub({y}, {x}))")
    C, S = f"P::set1({Emit.val(c, scale)})", f"P::set1({Emit.val(s, scale)})"
    return (e.new(f"P::fma(P::mul({C}, {x}), {S}, {y})"), e.new(f"P::fms(P::mul({C}, {y}), {S}, {x})"))


def row(m, t, k):
    s, a = m - 1 - t, 0
    for bit in range(t):
        if (k >> bit) & 1:
            a |= 1 << ((m - 1 - bit) if bit <= s else bit)
    return a


def passes(m):
    h = m // 2
    plain, t, out = m - h, 0, []
    if plain & 1:
        out.append((2, t)); t += 1
    while t < plain:
        out.append((4, t)); t += 2
    if h & 1:
        out.append((2, t)); t += 1
    while t < m - 2:
        out.append((4, t)); t += 2
    return out, t


def forward(m, L=2, mag=False):
    global NQ
    n = 1 << m
    NQ = n
    e = Emit()
    st = {a: e.new(f"walk_get<P>(x + {a})") for a in range(0, n, L)}
    ps, t0 = passes(m)
    add = lambda a, b: e.new(f"P::add({a}, {b})")
    sub = lambda a, b: e.new(f"P::sub({a}, {b})")
    for radix, t in ps:
        nx = {}
        if radix == 4:
            q = n >> (t + 2)
            off = [row(m, t + 2, c << t) for c in range(4)]
            R = lambda k: row(m, t + 2, k)
            for i in range(0, q, L):
                a, b, c, d = (st[tau * q + i] for tau in range(4))
                p0, p1 = add(a, c), add(b, d)
                nx[R(0) + i], nx[R(2 << t) + i] = add(p0, p1), sub(p0, p1)
                nx[R(1 << t) + i], nx[R(3 << t) + i] = sub(a, c), sub(b, d)
            if t >= 1:
                k = 1 << (t - 1)
                base = row(m, t, k)
                for i in range(0, q, L):
                    a, b, c, d = (st[base + tau * q + i] for tau in range(4))
                    r = e.new(f"P::mul(P::set1({K}), P::sub({b}, {d}))")
                    im = e.new(f"P::mul(P::set1({K}), P::add({b}, {d}))")
                    nx[R(k) + i], nx[R(7 * k) + i] = add(a, r), add(c, im)
                    nx[R(3 * k) + i], nx[R(5 * k) + i] = sub(a, r), sub(im, c)
            top = 1 << t
            for k in range(1, top >> 1):
                ire, iim, oo, ob = row(m, t, k), row(m, t, top - k), R(k), R(top - k)
                t1, t2 = Fraction(k, 2 << t), Fraction(k, 4 << t)
                for i in range(0, q, L):
                    ar, br, cr, dr = (st[ire + tau * q + i] for tau in range(4))
                    ai, bi, ci, di = (st[iim + tau * q + i] for tau in range(4))
                    r1, i1 = rot(e, t1, cr, ci)
                    r2, i2 = rot(e, t1, dr, di)
                    laA, laB, haA, haB = add(ar, r1), add(ai, i1), sub(ar, r1), sub(i1, ai)
                    lbA, lbB, hbA, hbB = add(br, r2), add(bi, i2), sub(br, r2), sub(i2, bi)
                    r3, i3 = rot(e, t2, lbA, lbB)
                    r4, i4 = rot(e, t2, hbA, hbB, swap=True)
                    nx[oo + off[0] + i], nx[ob + off[3] + i] = add(laA, r3), add(laB, i3)
                    nx[ob + off[1] + i], nx[oo + off[2] + i] = sub(laA, r3), sub(i3, laB)
                    nx[ob + off[0] + i], nx[oo + off[3] + i] = add(haA, r4), add(haB, i4)
                    nx[oo + off[1] + i], nx[ob + off[2] + i] = sub(haA, r4), sub(i4, haB)
        else:
            q = n >> (t + 1)
            R = lambda k: row(m, t + 1, k)
            for i in range(0, q, L):
                nx[R(0) + i], nx[R(1 << t) + i] = add(st[i], st[q + i]), sub(st[i], st[q + i])
            if t >= 1:
                k = 1 << (t - 1)
                base = row(m, t, k)
                for i in range(0, q, L):
                    nx[R(k) + i], nx[R(3 * k) + i] = st[base + i], st[base + q + i]
            top = 1 << t
            for k in range(1, top >> 1):
                ire, iim = row(m, t, k), row(m, t, top - k)
                for i in range(0, q, L):
                    ea, oa, eb, ob = st[ire + i], st[ire + q + i], st[iim + i], st[iim + q + i]
                    r, im = rot(e, Fraction(k, 2 << t), oa, ob)
                    nx[R(k) + i], nx[R(2 * top - k) + i] = add(ea, r), add(eb, im)
                    nx[R(top - k) + i], nx[R(top + k) + i] = sub(ea, r), sub(im, eb)
        assert len(nx) == n // L
        st = nx
    # terminal
    quarter, half = n >> 2, n >> 1
    top = 1 << t0
    nb = row(m, t0, top >> 1)
    k8 = quarter >> 1
    if L == 2:
        dcv = local4("a") + f" P::st(a, {st[0]}); P::st(a + 2, {st[2]});"
        nyv = local4("c") + f" P::st(c, {st[nb]}); P::st(c + 2, {st[nb + 2]});"
    else:
        dcv = local4("a") + f" P::st(a, {st[0]});"
        nyv = local4("c") + f" P::st(c, {st[nb]});"
    # rows 0 and N/8: a = (a, b, c, e) of the row
    if mag:
        e.raw(f"{{ {dcv} " + decls(("s0", "a[0] + a[2]"), ("s1", "a[1] + a[3]"), ("d0", "a[0] - a[2]"), ("d1", "a[1] - a[3]")) + " "
              f"X[0] = walk_flush<T>(std::fabs(s0 + s1)); X[{half}] = walk_flush<T>(std::fabs(s0 - s1)); X[{quarter}] = walk_flush<T>(std::sqrt(d0 * d0 + d1 * d1)); }}")
        e.raw(f"{{ {nyv} " + decls(("rr", f"{K} * (c[1] - c[3])"), ("ii", f"{K} * (c[1] + c[3])"), ("p", "c[0] + rr"), ("q", "c[2] + ii"),
                                     ("u", "c[0] - rr"), ("w", "c[2] - ii")) + " "
              f"X[{k8}] = walk_flush<T>(std::sqrt(p * p + q * q)); X[{quarter + k8}] = walk_flush<T>(std::sqrt(u * u + w * w)); }}")
    else:
        e.raw(f"{{ {dcv} " + decls(("s0", "a[0] + a[2]"), ("s1", "a[1] + a[3]")) + " "
              f"X[0] = walk_flush<T>(s0 + s1); X[1] = static_cast<T>(0); X[{2*half}] = walk_flush<T>(s0 - s1); X[{2*half+1}] = static_cast<T>(0); "
              f"X[{2*quarter}] = walk_flush<T>(a[0] - a[2]); X[{2*quarter+1}] = walk_flush<T>(a[3] - a[1]); }}")
        e.raw(f"{{ {nyv} " + decls(("rr", f"{K} * (c[1] - c[3])"), ("ii", f"{K} * (c[1] + c[3])")) + " "
              f"X[{2*k8}] = walk_flush<T>(c[0] + rr); X[{2*k8+1}] = walk_flush<T>(-(c[2] + ii)); X[{2*(quarter+k8)}] = walk_flush<T>(c[0] - rr); X[{2*(quarter+k8)+1}] = walk_flush<T>(c[2] - ii); }}")
    rows = list(range(1, top >> 1))
    if L == 2:
        for k in rows:
            ire, iim = row(m, t0, k), row(m, t0, top - k)
            R0, R1, I0, I1 = st[ire], st[ire + 2], st[iim], st[iim + 2]
            r, i = rot(e, Fraction(k, 2 << t0), R1, I1)
            LA, LB, HA, HB = add(R0, r), add(I0, i), sub(R0, r), sub(i, I0)
            U, Vv = e.new(f"P::zip2({LA}, {HA})"), e.new(f"P::zip2({LB}, {HB})")
            PA, PB = e.new(f"P::zip1({LA}, {HA})"), e.new(f"P::zip1({LB}, {HB})")
            c2, s2 = cs(Fraction(k, 4 << t0))
            ia, ib = e.const2(c2, s2), e.const2(s2, c2)
            Tc, Ts = e.new(ia), e.new(ib)
            r34 = e.new(f"P::fms(P::mul({Tc}, {U}), {Ts}, {Vv})")
            i34 = e.new(f"P::fma(P::mul({Ts}, {U}), {Tc}, {Vv})")
            S1, S2 = add(PA, r34), sub(PA, r34)
            if mag:
                T1, T2 = add(PB, i34), sub(PB, i34)
                M1 = e.new(f"P::sqrt(P::fma(P::mul({S1}, {S1}), {T1}, {T1}))")
                M2 = e.new(f"P::sqrt(P::fma(P::mul({S2}, {S2}), {T2}, {T2}))")
                e.raw(f"walk_putl<P>(X + {k}, {M1}, 0); walk_putl<P>(X + {quarter-k}, {M1}, 1); walk_putl<P>(X + {half-k}, {M2}, 0); walk_putl<P>(X + {quarter+k}, {M2}, 1);")
            else:
                N1, N2 = e.new(f"P::neg(P::add({PB}, {i34}))"), sub(PB, i34)
                e.raw(f"walk_put<P>(X + {2*k}, P::zip1({S1}, {N1})); walk_put<P>(X + {2*(quarter-k)}, P::zip2({S1}, {N1}));")
                e.raw(f"walk_put<P>(X + {2*(half-k)}, P::zip1({S2}, {N2})); walk_put<P>(X + {2*(quarter+k)}, P::zip2({S2}, {N2}));")
    else:
        pairs = [(rows[i], rows[min(i + 1, len(rows) - 1)]) for i in range(0, len(rows), 2)]
        for k1, k2 in pairs:
            ra, rb = st[row(m, t0, k1)], st[row(m, t0, k2)]
            ja, jb = st[row(m, t0, top - k1)], st[row(m, t0, top - k2)]
            R0, R1 = e.new(f"P::cat_lo({ra}, {rb})"), e.new(f"P::cat_hi({ra}, {rb})")
            I0, I1 = e.new(f"P::cat_lo({ja}, {jb})"), e.new(f"P::cat_hi({ja}, {jb})")
            (ca, sa), (cb, sb) = cs(Fraction(k1, 2 << t0)), cs(Fraction(k2, 2 << t0))
            ic, isn = e.const4(ca, ca, cb, cb), e.const4(sa, sa, sb, sb)
            C1, S1v = e.new(ic), e.new(isn)
            r = e.new(f"P::fms(P::mul({C1}, {R1}), {S1v}, {I1})")
            i = e.new(f"P::fma(P::mul({S1v}, {R1}), {C1}, {I1})")
            LA, LB, HA, HB = add(R0, r), add(I0, i), sub(R0, r), sub(i, I0)
            U, Vv = e.new(f"P::trn2({LA}, {HA})"), e.new(f"P::trn2({LB}, {HB})")
            PA, PB = e.new(f"P::trn1({LA}, {HA})"), e.new(f"P::trn1({LB}, {HB})")
            (c2a, s2a), (c2b, s2b) = cs(Fraction(k1, 4 << t0)), cs(Fraction(k2, 4 << t0))
            ia, ib = e.const4(c2a, s2a, c2b, s2b), e.const4(s2a, c2a, s2b, c2b)
            Tc, Ts = e.new(ia), e.new(ib)
            r34 = e.new(f"P::fms(P::mul({Tc}, {U}), {Ts}, {Vv})")
            i34 = e.new(f"P::fma(P::mul({Ts}, {U}), {Tc}, {Vv})")
            S1, S2 = add(PA, r34), sub(PA, r34)
            # lanes: S1 = bins (k1, quarter-k1, k2, quarter-k2), S2 = (half-k1, quarter+k1, half-k2, quarter+k2)
            if mag:
                T1, T2 = add(PB, i34), sub(PB, i34)
                M1 = e.new(f"P::sqrt(P::fma(P::mul({S1}, {S1}), {T1}, {T1}))")
                M2 = e.new(f"P::sqrt(P::fma(P::mul({S2}, {S2}), {T2}, {T2}))")
                # A pair whose rows are one (k1 == k2, the odd row out) holds the same bins in lanes 2 and 3
                # as in 0 and 1: storing them again would write the same values twice (found by the extent
                # check below), so only the first lanes are stored.
                if k1 != k2:
                    e.raw(f"walk_putl<P>(X + {k1}, {M1}, 0); walk_putl<P>(X + {quarter-k1}, {M1}, 1); walk_putl<P>(X + {k2}, {M1}, 2); walk_putl<P>(X + {quarter-k2}, {M1}, 3);")
                    e.raw(f"walk_putl<P>(X + {half-k1}, {M2}, 0); walk_putl<P>(X + {quarter+k1}, {M2}, 1); walk_putl<P>(X + {half-k2}, {M2}, 2); walk_putl<P>(X + {quarter+k2}, {M2}, 3);")
                else:
                    e.raw(f"walk_putl<P>(X + {k1}, {M1}, 0); walk_putl<P>(X + {quarter-k1}, {M1}, 1);")
                    e.raw(f"walk_putl<P>(X + {half-k1}, {M2}, 0); walk_putl<P>(X + {quarter+k1}, {M2}, 1);")
            else:
                N1, N2 = e.new(f"P::neg(P::add({PB}, {i34}))"), sub(PB, i34)
                z1, z2 = e.new(f"P::zip1({S1}, {N1})"), e.new(f"P::zip2({S1}, {N1})")
                z3, z4 = e.new(f"P::zip1({S2}, {N2})"), e.new(f"P::zip2({S2}, {N2})")
                # As for the magnitudes: a pair with k1 == k2 stores its bins once (z2 and z4 repeat z1 and z3,
                # and the pruning drops them).
                if k1 != k2:
                    e.raw(f"walk_put_lo<P>(X + {2*k1}, {z1}); walk_put_hi<P>(X + {2*(quarter-k1)}, {z1}); walk_put_lo<P>(X + {2*k2}, {z2}); walk_put_hi<P>(X + {2*(quarter-k2)}, {z2});")
                    e.raw(f"walk_put_lo<P>(X + {2*(half-k1)}, {z3}); walk_put_hi<P>(X + {2*(quarter+k1)}, {z3}); walk_put_lo<P>(X + {2*(half-k2)}, {z4}); walk_put_hi<P>(X + {2*(quarter+k2)}, {z4});")
                else:
                    e.raw(f"walk_put_lo<P>(X + {2*k1}, {z1}); walk_put_hi<P>(X + {2*(quarter-k1)}, {z1});")
                    e.raw(f"walk_put_lo<P>(X + {2*(half-k1)}, {z3}); walk_put_hi<P>(X + {2*(quarter+k1)}, {z3});")
    return e


def inverse(m, L=2):
    global NQ
    n = 1 << m
    NQ = n
    e = Emit()
    ps, t0 = passes(m)
    quarter, half = n >> 2, n >> 1
    top = 1 << t0
    add = lambda a, b: e.new(f"P::add({a}, {b})")
    sub = lambda a, b: e.new(f"P::sub({a}, {b})")
    st = {}
    e.raw(local4("dc") + " { " + decls(("o0", "walk_flush<T>(X[0])"), ("o1", f"walk_flush<T>(X[{2*half}])"), ("o2", f"walk_flush<T>(X[{2*quarter}])"),
                                     ("o3", f"-walk_flush<T>(X[{2*quarter+1}])"), ("su", "static_cast<T>(0.25) * (o0 + o1)"),
                                     ("di", "static_cast<T>(0.25) * (o0 - o1)")) + " "
          f"dc[0] = su + static_cast<T>(0.5) * o2; dc[2] = su - static_cast<T>(0.5) * o2; dc[1] = di + static_cast<T>(0.5) * o3; dc[3] = di - static_cast<T>(0.5) * o3; }}")
    k8 = quarter >> 1
    kh = 'static_cast<T>(0.5) * C[HALFQ]'
    e.raw(local4("ny") + " { " + decls(("o0", f"walk_flush<T>(X[{2*k8}])"), ("o1", f"-walk_flush<T>(X[{2*k8+1}])"),
                                     ("o2", f"walk_flush<T>(X[{2*(quarter+k8)}])"), ("o3", f"-walk_flush<T>(X[{2*(quarter+k8)+1}])"),
                                     ("r2", "o0 - o2"), ("i2", "o1 + o3")) + " "
          f"ny[0] = static_cast<T>(0.5) * (o0 + o2); ny[2] = static_cast<T>(0.5) * (o1 - o3); ny[1] = ({kh}) * (i2 + r2); ny[3] = ({kh}) * (i2 - r2); }}")
    nb = row(m, t0, top >> 1)
    rows = list(range(1, top >> 1))
    if L == 2:
        st[0], st[2] = e.new("P::ld(dc)"), e.new("P::ld(dc + 2)")
        st[nb], st[nb + 2] = e.new("P::ld(ny)"), e.new("P::ld(ny + 2)")
        for k in rows:
            ire, iim = row(m, t0, k), row(m, t0, top - k)
            a0, a1 = e.new(f"walk_get<P>(X + {2*k})"), e.new(f"walk_get<P>(X + {2*(quarter-k)})")
            a2, a3 = e.new(f"walk_get<P>(X + {2*(half-k)})"), e.new(f"walk_get<P>(X + {2*(quarter+k)})")
            S1, N1 = e.new(f"P::zip1({a0}, {a1})"), e.new(f"P::zip2({a0}, {a1})")
            S2, N2 = e.new(f"P::zip1({a2}, {a3})"), e.new(f"P::zip2({a2}, {a3})")
            PA, R2, PB, In = add(S1, S2), sub(S1, S2), sub(N2, N1), add(N1, N2)
            c2, s2 = cs(Fraction(k, 4 << t0))
            ia, ib = e.const2(c2, s2), e.const2(s2, c2)
            Tc, Ts = e.new(ia), e.new(ib)
            U = e.new(f"P::fms(P::mul({Tc}, {R2}), {Ts}, {In})")
            Vv = e.new(f"P::neg(P::fma(P::mul({Ts}, {R2}), {Tc}, {In}))")
            LA, HA = e.new(f"P::zip1({PA}, {U})"), e.new(f"P::zip2({PA}, {U})")
            LB, HB = e.new(f"P::zip1({PB}, {Vv})"), e.new(f"P::zip2({PB}, {Vv})")
            rr, ii = sub(LA, HA), add(LB, HB)
            st[ire] = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::add({LA}, {HA}))")
            st[iim] = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::sub({LB}, {HB}))")
            st[ire + 2], st[iim + 2] = irot(e, Fraction(k, 2 << t0), rr, ii, scale=0.25)
    else:
        st[0], st[nb] = e.new("P::ld(dc)"), e.new("P::ld(ny)")
        pairs = [(rows[i], rows[min(i + 1, len(rows) - 1)]) for i in range(0, len(rows), 2)]
        for k1, k2 in pairs:
            A = e.new(f"walk_get2<P>(X + {2*k1}, X + {2*(quarter-k1)})")
            B = e.new(f"walk_get2<P>(X + {2*k2}, X + {2*(quarter-k2)})")
            Cc = e.new(f"walk_get2<P>(X + {2*(half-k1)}, X + {2*(quarter+k1)})")
            D = e.new(f"walk_get2<P>(X + {2*(half-k2)}, X + {2*(quarter+k2)})")
            S1, N1 = e.new(f"P::uzp1({A}, {B})"), e.new(f"P::uzp2({A}, {B})")
            S2, N2 = e.new(f"P::uzp1({Cc}, {D})"), e.new(f"P::uzp2({Cc}, {D})")
            PA, R2, PB, In = add(S1, S2), sub(S1, S2), sub(N2, N1), add(N1, N2)
            (c2a, s2a), (c2b, s2b) = cs(Fraction(k1, 4 << t0)), cs(Fraction(k2, 4 << t0))
            ia, ib = e.const4(c2a, s2a, c2b, s2b), e.const4(s2a, c2a, s2b, c2b)
            Tc, Ts = e.new(ia), e.new(ib)
            U = e.new(f"P::fms(P::mul({Tc}, {R2}), {Ts}, {In})")
            Vv = e.new(f"P::neg(P::fma(P::mul({Ts}, {R2}), {Tc}, {In}))")
            LA, HA = e.new(f"P::trn1({PA}, {U})"), e.new(f"P::trn2({PA}, {U})")
            LB, HB = e.new(f"P::trn1({PB}, {Vv})"), e.new(f"P::trn2({PB}, {Vv})")
            rr, ii = sub(LA, HA), add(LB, HB)
            R0 = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::add({LA}, {HA}))")
            I0 = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::sub({LB}, {HB}))")
            (ca, sa), (cb, sb) = cs(Fraction(k1, 2 << t0)), cs(Fraction(k2, 2 << t0))
            ic, isn = e.const4(ca, ca, cb, cb, scale=0.25), e.const4(sa, sa, sb, sb, scale=0.25)
            C1, S1v = e.new(ic), e.new(isn)
            R1 = e.new(f"P::fma(P::mul({C1}, {rr}), {S1v}, {ii})")
            I1 = e.new(f"P::fms(P::mul({C1}, {ii}), {S1v}, {rr})")
            st[row(m, t0, k1)], st[row(m, t0, k2)] = e.new(f"P::cat_lo({R0}, {R1})"), e.new(f"P::cat_hi({R0}, {R1})")
            st[row(m, t0, top - k1)], st[row(m, t0, top - k2)] = e.new(f"P::cat_lo({I0}, {I1})"), e.new(f"P::cat_hi({I0}, {I1})")
    for radix, t in reversed(ps):
        pv = {}
        if radix == 4:
            q = n >> (t + 2)
            off = [row(m, t + 2, c << t) for c in range(4)]
            R = lambda k: row(m, t + 2, k)
            for i in range(0, q, L):
                x0, x1, x2, x3 = st[R(0) + i], st[R(2 << t) + i], st[R(1 << t) + i], st[R(3 << t) + i]
                su = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::add({x0}, {x1}))")
                di = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::sub({x0}, {x1}))")
                pv[i], pv[2 * q + i] = e.new(f"P::fma({su}, P::set1(static_cast<T>(0.5)), {x2})"), e.new(f"P::fms({su}, P::set1(static_cast<T>(0.5)), {x2})")
                pv[q + i], pv[3 * q + i] = e.new(f"P::fma({di}, P::set1(static_cast<T>(0.5)), {x3})"), e.new(f"P::fms({di}, P::set1(static_cast<T>(0.5)), {x3})")
            if t >= 1:
                k = 1 << (t - 1)
                base = row(m, t, k)
                for i in range(0, q, L):
                    x0, x1, x2, x3 = st[R(k) + i], st[R(7 * k) + i], st[R(3 * k) + i], st[R(5 * k) + i]
                    r2, i2 = sub(x0, x2), add(x1, x3)
                    pv[base + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.5)), P::add({x0}, {x2}))")
                    pv[base + 2 * q + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.5)), P::sub({x1}, {x3}))")
                    pv[base + q + i] = e.new(f"P::mul(P::set1({kh}), P::add({i2}, {r2}))")
                    pv[base + 3 * q + i] = e.new(f"P::mul(P::set1({kh}), P::sub({i2}, {r2}))")
            top_t = 1 << t
            for k in range(1, top_t >> 1):
                ire, iim, oo, ob = row(m, t, k), row(m, t, top_t - k), R(k), R(top_t - k)
                t1, t2 = Fraction(k, 2 << t), Fraction(k, 4 << t)
                for i in range(0, q, L):
                    o0, o1, o2, o3 = (st[oo + off[c] + i] for c in range(4))
                    b0, b1, b2, b3 = st[ob + off[3] + i], st[ob + off[0] + i], st[ob + off[1] + i], st[ob + off[2] + i]
                    LA, R3, LB, I3 = add(o0, b2), sub(o0, b2), sub(b0, o2), add(b0, o2)
                    HA, R4, HB, I4 = add(b1, o1), sub(b1, o1), sub(o3, b3), add(o3, b3)
                    lbA, lbB = irot(e, t2, R3, I3, scale=0.25)
                    hbA, hbB = irot(e, t2, R4, I4, swap=True, scale=0.25)
                    rr, ii = sub(LA, HA), add(LB, HB)
                    r2, i2 = sub(lbA, hbA), add(lbB, hbB)
                    pv[ire + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::add({LA}, {HA}))")
                    pv[iim + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.25)), P::sub({LB}, {HB}))")
                    pv[ire + 2 * q + i], pv[iim + 2 * q + i] = irot(e, t1, rr, ii, scale=0.25)
                    pv[ire + q + i], pv[iim + q + i] = add(lbA, hbA), sub(lbB, hbB)
                    pv[ire + 3 * q + i], pv[iim + 3 * q + i] = irot(e, t1, r2, i2)
        else:
            q = n >> (t + 1)
            R = lambda k: row(m, t + 1, k)
            for i in range(0, q, L):
                x0, x1 = st[R(0) + i], st[R(1 << t) + i]
                pv[i] = e.new(f"P::mul(P::set1(static_cast<T>(0.5)), P::add({x0}, {x1}))")
                pv[q + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.5)), P::sub({x0}, {x1}))")
            if t >= 1:
                k = 1 << (t - 1)
                base = row(m, t, k)
                for i in range(0, q, L):
                    pv[base + i], pv[base + q + i] = st[R(k) + i], st[R(3 * k) + i]
            top_t = 1 << t
            for k in range(1, top_t >> 1):
                ire, iim = row(m, t, k), row(m, t, top_t - k)
                for i in range(0, q, L):
                    x0, x1, x2, x3 = st[R(k) + i], st[R(2 * top_t - k) + i], st[R(top_t - k) + i], st[R(top_t + k) + i]
                    rr, ii = sub(x0, x2), add(x1, x3)
                    pv[ire + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.5)), P::add({x0}, {x2}))")
                    pv[iim + i] = e.new(f"P::mul(P::set1(static_cast<T>(0.5)), P::sub({x1}, {x3}))")
                    pv[ire + q + i], pv[iim + q + i] = irot(e, Fraction(k, 2 << t), rr, ii, scale=0.5)
        assert len(pv) == n // L, (m, radix, t, len(pv))
        st = pv
    for a in range(0, n, L):
        e.raw(f"walk_put<P>(y + {a}, {st[a]});")
    return e


import os
import re
import sys
from collections import Counter


def pruned(lines):
    """Drops `const V vN = ...;` definitions nothing reads (the inverse's
    unused halves): every one is a pure value, so the kernel computes the
    same bits without them."""
    definition = re.compile(r"^\s*const V (v\d+) = ")
    while True:
        defined = {}
        for index, line in enumerate(lines):
            m = definition.match(line)
            if m:
                defined[m.group(1)] = index
        text = "\n".join(lines)
        unused = [name for name in defined if len(re.findall(r"\b" + name + r"\b", text)) == 1]
        if not unused:
            return lines
        drop = {defined[name] for name in unused}
        lines = [line for index, line in enumerate(lines) if index not in drop]


# ---------------------------------------------------------------------------
# The extent proof (STXC C1, STXC-CPP-8: every index within its extent).
#
# Before anything is written, every memory access in every emitted kernel is
# read back out of the emitted text and checked against the extent of the
# buffer it touches:
#   x  (fwd, mag input)   N reals          read only
#   X  (fwd output)       N + 2 reals      written, each element exactly once
#   X  (mag output)       N/2 + 1 reals    written, each element exactly once
#   X  (inv input)        N + 2 reals      read only
#   y  (inv output)       N reals          written, each element exactly once
#   C  (twiddle table)    N/4 + 2 reals    read only (walk_plan.cpp, build_walk_of: 2 (N/8 + 1))
#   locals `T name[K]{}`  K reals          read and written; each registered for the checked-lane run
#                                          (`const CheckedLocalExtent extent_name(name);`, STXC C2)
# An access is an offset and a width: L reals for walk_get, walk_put, P::ld
# and P::st (L is the policy's lane count, bound to P::L by the static_assert
# each kernel opens with), L/2 for walk_put_lo/hi and for each half of
# walk_get2, one for walk_putl (whose lane must be below L), P::ld2s and a
# subscript. Any mention of a buffer that is not one of these forms is
# refused, so a new access form cannot slip past the check. Every offset is a
# literal in the emitted text: the kernels are straight-line, so the proof is
# complete for the code as compiled and adds no instruction to it.
# ---------------------------------------------------------------------------

class ExtentError(Exception):
    pass


LOCAL = re.compile(r"\bT (\w+)\[(\d+)\]\{\};(?: const CheckedLocalExtent extent_(\w+)\((\w+)\);)?")


def access_forms(lanes):
    """(pattern, [(buffer group, offset group, width, writes)]) for each access form, in matching order."""
    half = lanes // 2
    return [
        (re.compile(r"walk_get2<P>\((\w+) \+ (\d+), (\w+) \+ (\d+)\)"), [(1, 2, half, False), (3, 4, half, False)]),
        (re.compile(r"walk_get<P>\((\w+) \+ (\d+)\)"), [(1, 2, lanes, False)]),
        (re.compile(r"walk_put<P>\((\w+) \+ (\d+), "), [(1, 2, lanes, True)]),
        (re.compile(r"walk_put_(?:lo|hi)<P>\((\w+) \+ (\d+), "), [(1, 2, half, True)]),
        (re.compile(r"P::ld2s\((\w+) \+ (\d+), (\w+) \+ (\d+)\)"), [(1, 2, 1, False), (3, 4, 1, False)]),
        (re.compile(r"P::ld\((\w+)(?: \+ (\d+))?\)"), [(1, 2, lanes, False)]),
        (re.compile(r"P::st\((\w+)(?: \+ (\d+))?, "), [(1, 2, lanes, True)]),
        (re.compile(r"\b(\w+)\[(\d+)\](?= = )"), [(1, 2, 1, True)]),
        (re.compile(r"\b(\w+)\[(\d+)\]"), [(1, 2, 1, False)]),
    ]


PUTL = re.compile(r"walk_putl<P>\((\w+) \+ (\d+), v\d+, (\d+)\)")
MULTIPLE_DECLARATORS = re.compile(r"\bconst (?:T|V) \w+ = [^;{}]*?, \w+ = ")


def check_kernel(label, kind, n, lanes, body):
    """Proves every access of one kernel body within its extent, or raises ExtentError naming the first miss."""
    if kind == "inv":
        extents = {"X": n + 2, "y": n, "C": n // 4 + 2}
        inputs, outputs = {"X", "C"}, {"y"}
    else:
        extents = {"x": n, "X": n + 2 if kind == "fwd" else n // 2 + 1, "C": n // 4 + 2}
        inputs, outputs = {"x", "C"}, {"X"}
    locals_ = {}
    stores = Counter()
    forms = access_forms(lanes)

    def touch(line, buffer, offset, width, writes):
        if buffer not in extents and buffer not in locals_:
            raise ExtentError(f"{label}: access to unknown buffer `{buffer}`: {line.strip()}")
        extent = extents.get(buffer, locals_.get(buffer))
        if offset < 0 or offset + width > extent:
            raise ExtentError(f"{label}: `{buffer}` [{offset}, {offset + width}) outside its extent {extent}: {line.strip()}")
        if buffer in locals_:
            return
        if writes and buffer not in outputs:
            raise ExtentError(f"{label}: write to input `{buffer}`: {line.strip()}")
        if not writes and buffer not in inputs:
            raise ExtentError(f"{label}: read of output `{buffer}`: {line.strip()}")
        if writes:
            for index in range(offset, offset + width):
                stores[(buffer, index)] += 1

    for line in body:
        if MULTIPLE_DECLARATORS.search(line):
            raise ExtentError(f"{label}: more than one declarator in a declaration: {line.strip()}")
        rest = line
        for m in LOCAL.finditer(rest):
            if m.group(3) != m.group(1) or m.group(4) != m.group(1):
                raise ExtentError(f"{label}: local `{m.group(1)}` not registered as a checked-lane extent: {line.strip()}")
            locals_[m.group(1)] = int(m.group(2))
        rest = LOCAL.sub("@", rest)
        for m in PUTL.finditer(rest):
            lane = int(m.group(3))
            if lane >= lanes:
                raise ExtentError(f"{label}: lane {lane} of a {lanes}-lane vector: {line.strip()}")
            touch(line, m.group(1), int(m.group(2)), 1, True)
        rest = PUTL.sub("@", rest)
        for pattern, parts in forms:
            for m in pattern.finditer(rest):
                if m.group(1) in ("static_cast",):
                    continue
                for buffer_group, offset_group, width, writes in parts:
                    offset = m.group(offset_group)
                    touch(line, m.group(buffer_group), int(offset) if offset else 0, width, writes)
            rest = pattern.sub("@", rest)
        names = set(extents) | set(locals_)
        stray = [w for w in re.findall(r"\b\w+\b", rest) if w in names]
        if stray or "[" in rest:
            raise ExtentError(f"{label}: unrecognised access form ({', '.join(stray) or '['}): {line.strip()}")
    for buffer in outputs:
        for index in range(extents[buffer]):
            count = stores[(buffer, index)]
            if count != 1:
                what = "never written" if count == 0 else f"written {count} times"
                raise ExtentError(f"{label}: `{buffer}[{index}]` {what}")


def kernels(lanes, sizes):
    """(label, kind, n, body lines) for every kernel of one file, pruned and with HALFQ resolved."""
    sfx = "f64" if lanes == 2 else "f32"
    for m in sizes:
        n = 1 << m
        for kind, e in (("fwd", forward(m, lanes)), ("mag", forward(m, lanes, True)), ("inv", inverse(m, lanes))):
            yield f"small_{kind}_{sfx}_{n}", kind, n, pruned([l.replace("HALFQ", str(2 * (n // 8))) for l in e.lines])


FILES = (("walk_small_f64.inc", 2, [4, 5, 6, 7]), ("walk_small_f32.inc", 4, [4, 5, 6, 7, 8]))


def render(lanes, sizes):
    """The whole text of one file; refuses (ExtentError) before returning if any access misses its extent."""
    sfx = "f64" if lanes == 2 else "f32"
    out = ["// Generated by tools/fft/gen_walk_small.py; edit the generator, not this file.",
           "// stx_fft's straight-line walk kernels in " + ("float64 (two lanes), N = 16 .. 128." if lanes == 2 else "float32 (four lanes), N = 16 .. 256."),
           "// P is the tier's straight-line policy (walk_lanes.inc, WalkPolicies<T>::S). fwd writes interleaved",
           "// (re, im); mag writes the N/2 + 1 magnitudes; inv reads interleaved bins. C is the plan's twiddle table:",
           "// C[2a] = cos(2 pi a / N), C[2a + 1] = sin(2 pi a / N), a = 0 .. N/8.",
           "// Every memory access below was checked against its buffer's extent by the generator (its extent proof);",
           "// each kernel's static_assert binds the lane width that proof assumed to the policy's P::L."]
    for label, kind, n, body in kernels(lanes, sizes):
        check_kernel(label, kind, n, lanes, body)
        src, dst = ("X", "y") if kind == "inv" else ("x", "X")
        out.append("template <typename P>")
        out.append(f"inline void {label}(const typename P::t* const {src}, typename P::t* const {dst}, const typename P::t* const C) noexcept {{")
        out.append(f"    static_assert(P::L == {lanes}, \"{label}: the generator proved its accesses for {lanes} lanes\");")
        out.append("    using V = typename P::v;")
        out.append("    using T = typename P::t;")
        out += body
        out.append("}")
    return "\n".join(out) + "\n"


def self_test():
    """Planted misses: each must be refused. Exit status 0 only if all are."""
    good = ["    const V v1 = walk_get<P>(X + 0);", "    walk_put<P>(y + 0, v1);"]
    planted = {
        "read past the input": (["    const V v1 = walk_get<P>(X + 17);"], "inv", 16, 2),
        "SIMD width past the input's end": (["    const V v1 = walk_get<P>(x + 14);"], "fwd", 16, 4),
        "twiddle past the table": (["    const V v1 = P::set1(C[6]);"], "fwd", 16, 2),
        "lane past the vector": (["    walk_putl<P>(X + 0, v1, 4);"], "mag", 16, 4),
        "unknown access form": (["    const V v1 = P::ld3(x + 0);"], "fwd", 16, 2),
        "write to an input": (["    walk_put<P>(x + 0, v1);"], "fwd", 16, 2),
        "duplicate store": (["    walk_put<P>(y + 0, v1);"] * 2, "inv", 16, 2),
        "missing store": (good, "inv", 16, 2),
        "two declarators": (["    { const T s0 = C[0], s1 = C[1]; }"], "fwd", 16, 2),
        "unregistered local": (["    { T a[4]{}; P::st(a, v1); }"], "fwd", 16, 2),
    }
    failures = 0
    for name, (body, kind, n, lanes) in planted.items():
        try:
            check_kernel("planted " + name, kind, n, lanes, body)
        except ExtentError as refusal:
            print("refused as it should be:", refusal)
            continue
        print("NOT REFUSED:", name)
        failures += 1
    # The real kernels must pass.
    for _, lanes, sizes in FILES:
        render(lanes, sizes)
    return 1 if failures else 0


def main(argv):
    if "--self-test" in argv:
        return self_test()
    check_only = "--check" in argv
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "algorithms", "fft")
    try:
        texts = {fname: render(lanes, sizes) for fname, lanes, sizes in FILES}
    except ExtentError as refusal:
        print("gen_walk_small: refusing to emit:", refusal, file=sys.stderr)
        return 1
    stale = 0
    for fname, text in texts.items():
        path = os.path.join(root, fname)
        if check_only:
            with open(path) as f:
                if f.read() != text:
                    print(f"gen_walk_small: {fname} is not the generator's output; run tools/fft/gen_walk_small.py", file=sys.stderr)
                    stale += 1
            continue
        with open(path, "w") as f:
            f.write(text)
        print("wrote", fname, len(text) // 1024, "KiB")
    return 1 if stale else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
