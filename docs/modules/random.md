# Random numbers and entropy

Headers: `include/stxlib/random.hpp` (namespace `stxlib::random`),
`include/stxlib/entropy.hpp` (namespace `stxlib`). Tests:
`tests/random_tests.cpp`.

Randomness with named, frozen algorithms. It replaces `rand`, `srand`,
`std::random_device`, the standard engines and distributions, and
`std::shuffle`.

## When to use it

- Anything that must not be predictable (shuffles a server trusts,
  temporary names, tokens): `ChaCha12Stream`, seeded by `entropy_seed()`.
  This is the default.
- Hot loops where speed matters and security never will (particles,
  noise): `Xoshiro256PlusPlus`, chosen by name.
- A sequence that must repeat (a deal number, a level seed, a test case):
  either generator, seeded by `seed_from_number`.
- Raw bytes from the host's cryptographic generator: `fill_entropy`.

## Generators and seeds

- A `Seed` is 256 bits that fix a generator's whole sequence.
- `entropy_seed()` gives an unpredictable seed from the host.
- `seed_from_number(n)` expands a 64-bit number with SplitMix64.
- `ChaCha12Stream(seed, stream)` is ChaCha with 12 rounds over a 256-bit
  key. One seed gives 2^64 independent streams, each 2^64 blocks long.
  `fill` writes bytes.
- `Xoshiro256PlusPlus(seed)` is xoshiro256++ 1.0. `jump()` advances by 2^128
  outputs and `long_jump()` by 2^192, for non-overlapping parallel
  subsequences. An all-zero seed is replaced by `seed_from_number(0)`.

A type is a generator only if it declares `is_stxlib_generator`; having a
`next()` member is not enough.

## Distributions

| Call | Result |
|---|---|
| `uniform_below(generator, bound)` | an integer in [0, bound), by Lemire's nearly divisionless method |
| `uniform_between(generator, low, high)` | an integer in [low, high], inclusive |
| `uniform_unit(generator)` | a double in [0, 1), a multiple of 2^-53 |
| `uniform_unit_float(generator)` | a float in [0, 1), a multiple of 2^-24 |
| `uniform_real(generator, low, high)` | a double in [low, high) |
| `chance(generator, probability)` | true with that probability |
| `shuffle(generator, elements)` | Fisher-Yates, from the last element down |

## Guarantees

- **Reproducibility.** A seed and a generator name fix the whole sequence
  on every host and toolchain, for good. The distributions are specified
  here, not by a standard library (whose distributions differ between
  libc++, libstdc++ and MSVC for the same engine and seed). Changing any of
  them would break stored seeds, so a new algorithm gets a new name instead.
- **Entropy fails closed.** With no entropy source, `entropy_seed()` and
  `fill_entropy` fail; there is no fallback and never a weak seed. A failed
  `fill_entropy` returns `foreign_failure` with the host's code and zeroes
  its output.
- **Hosts.** macOS and the BSDs use `arc4random_buf`; glibc and musl
  `getentropy`; Windows `BCryptGenRandom` with the system-preferred
  generator.
- **Memory.** Generators are fixed-size values; nothing allocates.
- **Subnormals.** `uniform_real` reads subnormal bounds as zero of their
  sign and never returns a subnormal.

## Example

```cpp
#include <stxlib/random.hpp>

stxlib::OperationResult<stxlib::random::Seed> seed = stxlib::random::entropy_seed();
if (seed.failed()) return;   // no entropy source: refuse, never weaken
stxlib::random::ChaCha12Stream stream(*seed.value());
const stxlib::u64 card = stxlib::random::uniform_below(stream, 52);

stxlib::random::Xoshiro256PlusPlus noise(stxlib::random::seed_from_number(level_number));
const double jitter = stxlib::random::uniform_real(noise, -0.5, 0.5);
```

## Limits

- `Xoshiro256PlusPlus` is predictable from its output; never use it where
  an attacker sees results.
- No normal, exponential or other non-uniform distributions are provided.
- `shuffle` needs elements that are nothrow move constructible and move
  assignable.
