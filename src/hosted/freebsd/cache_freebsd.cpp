// The cache module on FreeBSD (hosted/cache_backend.hpp). FreeBSD publishes
// no cache sizes through sysctl at releng/15.2 (sys/kern/subr_smp.c's
// kern.sched.topology_spec names the cache levels each group of cores
// shares, without sizes), so the facts come from the processor itself,
// asked from user mode:
//   - x86-64: CPUID's deterministic cache parameters, leaf 4 on Intel and
//     leaf 0x8000001D on AMD (with topology extensions, leaf 0x80000001
//     ECX bit 22). Each subleaf describes one cache: EAX[4:0] the type (0
//     none, 1 data, 2 instruction, 3 unified), EAX[7:5] the level,
//     EBX[11:0] the line size less one, EBX[21:12] the partitions less one,
//     EBX[31:22] the ways less one, ECX the sets less one; the size is
//     ways * partitions * line * sets (Intel SDM vol. 2A, CPUID leaf 04H;
//     AMD APM vol. 3, CPUID Fn8000_001D). Read from the published manuals,
//     not at a pin.
//   - aarch64: CTR_EL0, which FreeBSD lets user mode read (SCTLR_EL1.UCT
//     set by the kernel's initial SCTLR value, sys/arm64/arm64/locore.S at
//     releng/15.2; unconfirmed on the Pi 4's kernel until a run): DminLine,
//     bits [19:16], is log2 of the smallest data cache line in words, so the
//     line is 4 << DminLine bytes. CLIDR_EL1 and CCSIDR_EL1, which hold the
//     sizes, are EL1 registers, so the sizes keep the caller's defaults
//     (the Pi 4's Cortex-A72: 32 KiB L1D, 2-way, and 1 MiB of shared L2).
// The walk's layout changes speed only (cache_backend.hpp), so a fact this
// module cannot read changes nothing else.

#include "hosted/cache_backend.hpp"

#if defined(__x86_64__)
#include <cpuid.h>
#endif

namespace stxlib::cache_backend {

namespace {

#if defined(__x86_64__)

// The CPUID registers of one leaf and subleaf; all zero when the leaf is
// beyond the processor's largest.
struct Registers final {
    u32 eax{0};
    u32 ebx{0};
    u32 ecx{0};
    u32 edx{0};
};

[[nodiscard]] Registers cpuid(const u32 leaf, const u32 subleaf) noexcept {
    Registers result;
    unsigned int eax = 0;
    unsigned int ebx = 0;
    unsigned int ecx = 0;
    unsigned int edx = 0;
    if (__get_cpuid_count(leaf, subleaf, &eax, &ebx, &ecx, &edx) != 0) {
        result.eax = static_cast<u32>(eax);
        result.ebx = static_cast<u32>(ebx);
        result.ecx = static_cast<u32>(ecx);
        result.edx = static_cast<u32>(edx);
    }
    return result;
}

// The deterministic cache leaf this processor answers: 4, 0x8000001D, or 0
// for neither.
[[nodiscard]] u32 cache_leaf() noexcept {
    const Registers vendor = cpuid(0, 0);
    // "GenuineIntel": EBX "Genu", EDX "ineI", ECX "ntel".
    const bool intel = vendor.ebx == 0x756e6547u && vendor.edx == 0x49656e69u && vendor.ecx == 0x6c65746eu;
    if (intel && vendor.eax >= 4) return 4;
    const Registers extended = cpuid(0x80000000u, 0);
    if (extended.eax < 0x8000001Du) return 0;
    const Registers features = cpuid(0x80000001u, 0);
    const bool topology = (features.ecx & (u32{1} << 22)) != 0;
    const u32 result = topology ? 0x8000001Du : 0;
    return result;
}

#endif

} // namespace

void read_data_caches(DataCaches& caches) noexcept {
#if defined(__x86_64__)
    const u32 leaf = cache_leaf();
    if (leaf == 0) return;
    // At most 16 subleaves; the list ends at type 0.
    for (u32 subleaf = 0; subleaf < 16; ++subleaf) {
        const Registers described = cpuid(leaf, subleaf);
        const u32 type = described.eax & 0x1fu;
        if (type == 0) break;
        if (type != 1 && type != 3) continue;
        const u32 level = (described.eax >> 5) & 0x7u;
        const usize line = static_cast<usize>(described.ebx & 0xfffu) + 1;
        const usize partitions = static_cast<usize>((described.ebx >> 12) & 0x3ffu) + 1;
        const usize ways = static_cast<usize>((described.ebx >> 22) & 0x3ffu) + 1;
        const usize sets = static_cast<usize>(described.ecx) + 1;
        const usize size = ways * partitions * line * sets;
        if (level == 1) {
            caches.level1 = size;
            caches.ways = ways;
            caches.line = line;
        }
        if (level == 2) caches.level2 = size;
    }
#elif defined(__aarch64__)
    u64 ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const u64 dminline = (ctr >> 16) & 0xfu;
    // Words of 4 bytes; a plausible line is 16 to 2048 bytes.
    if (dminline >= 2 && dminline <= 9) caches.line = static_cast<usize>(4) << dminline;
#else
    static_cast<void>(caches);
#endif
}

} // namespace stxlib::cache_backend
