// The DIF and DIT kernels and their table, included once per form in
// that form's namespace after its lanes (variant.inc, kernels_v128.cpp).

namespace {

// BFFT's ilog2_pow2 and bfft_ctz_u32 (n and x are powers of two here).
inline i32 ilog2_pow2(i32 n) noexcept { return std::countr_zero(static_cast<u32>(n)); }
inline u32 ctz_u32(u32 x) noexcept { return static_cast<u32>(std::countr_zero(x)); }

#include "dif.inc"

#include "dit.inc"

void dif_forward64(const DifTables& tables, const double* input, Complex64* output, double* work,
                   Complex64* native) noexcept {
    const DifKernel kernel(tables);
    kernel.forward_standard(input, output, work, native);
}

void dif_inverse64(const DifTables& tables, const Complex64* input, double* output) noexcept {
    const DifKernel kernel(tables);
    kernel.inverse(input, output);
}

void dif_forward32(const DifTables& tables, const float* input, Complex32* output, float* work) noexcept {
    const DifKernel kernel(tables);
    kernel.forward_standard_f32(input, output, work);
}

void dif_inverse32(const DifTables& tables, const Complex32* input, float* output) noexcept {
    const DifKernel kernel(tables);
    kernel.inverse_f32(input, output);
}

void dit_forward64(const DitTables& tables, const double* input, Complex64* output, double* work) noexcept {
    const DitKernel kernel(tables);
    kernel.forward64(input, output, work);
}

void dit_inverse64(const DitTables& tables, const Complex64* input, double* output, double* work) noexcept {
    const DitKernel kernel(tables);
    kernel.inverse64(input, output, work);
}

void dit_forward32(const DitTables& tables, const float* input, Complex32* output, float* work) noexcept {
    const DitKernel kernel(tables);
    kernel.forward32(input, output, work);
}

void dit_inverse32(const DitTables& tables, const Complex32* input, float* output, float* work) noexcept {
    const DitKernel kernel(tables);
    kernel.inverse32(input, output, work);
}

} // namespace

const Kernels kernels = {
    .dif_forward64 = &dif_forward64,
    .dif_inverse64 = &dif_inverse64,
    .dif_forward32 = &dif_forward32,
    .dif_inverse32 = &dif_inverse32,
    .dit_forward64 = &dit_forward64,
    .dit_inverse64 = &dit_inverse64,
    .dit_forward32 = &dit_forward32,
    .dit_inverse32 = &dit_inverse32,
};
