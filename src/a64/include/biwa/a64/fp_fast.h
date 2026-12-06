/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_A64_FP_FAST_H
#define BIWA_A64_FP_FAST_H

#include "biwa/a64/fp.h"

#if defined(__x86_64__)

typedef uint64_t BiwaFpDoubleBits __attribute__((ext_vector_type(2)));
typedef float BiwaFpSinglePair __attribute__((ext_vector_type(2)));
typedef float BiwaFpSingles __attribute__((ext_vector_type(4)));
typedef double BiwaFpDoubles __attribute__((ext_vector_type(2)));

static inline SemVector biwa_fp_low_lanes(SemVector value, unsigned size, unsigned lanes) {
    const unsigned bits = lanes * (8u << size);
    return bits == 128 ? value : sem_vector_halves(value[0] & (UINT64_MAX >> (64 - bits)), 0);
}

static inline SemVector biwa_fp_magnitudes(bool dbl, SemVector value) {
    return dbl ? (SemVector)((BiwaFpDoubleBits)value & UINT64_C(0x7fffffffffffffff))
               : (SemVector)((SemVectorWords)value & UINT32_C(0x7fffffff));
}

static inline SemVector biwa_fp_equal_bits(bool dbl, SemVector value, uint64_t constant) {
    return dbl ? (SemVector)((BiwaFpDoubleBits)value == constant)
               : (SemVector)((SemVectorWords)value == (uint32_t)constant);
}

static inline SemVector biwa_fp_less_bits(bool dbl, SemVector value, uint64_t constant) {
    return dbl ? (SemVector)((BiwaFpDoubleBits)value < constant)
               : (SemVector)((SemVectorWords)value < (uint32_t)constant);
}

static inline bool biwa_fp_any_active(bool dbl, unsigned lanes, SemVector mask) {
    const unsigned bits = dbl ? (unsigned)_mm_movemask_pd((__m128d)mask) : (unsigned)_mm_movemask_ps((__m128)mask);
    return (bits & ((1u << lanes) - 1)) != 0;
}

static inline bool biwa_fp_has_nan(bool dbl, unsigned lanes, SemVector a) {
    const SemVector ordered = biwa_fp_less_bits(dbl, biwa_fp_magnitudes(dbl, a), sem_fp_infinity(dbl) + 1);
    return biwa_fp_any_active(dbl, lanes, ~ordered);
}

static inline SemVector biwa_fp_flush_input(uint32_t* fpsr, bool dbl, unsigned lanes, SemVector a) {
    const SemVector magnitude = biwa_fp_magnitudes(dbl, a);
    const SemVector denormal = biwa_fp_less_bits(dbl, magnitude, sem_fp_min_normal(dbl));
    if (biwa_fp_any_active(dbl, lanes, denormal & ~biwa_fp_equal_bits(dbl, magnitude, 0))) {
        *fpsr |= SEM_FPSR_IDC;
    }
    /* Clear magnitude in integer code so compare and min/max also work if lowered to bit tests. */
    return a & ~(denormal & magnitude);
}

static inline bool biwa_fp_near_underflow(bool dbl, unsigned lanes, bool flush, SemVector result) {
    const SemVector magnitude = biwa_fp_magnitudes(dbl, result);
    const uint64_t minimum = sem_fp_min_normal(dbl);
    // A minimum-normal result can have been tiny before rounding. Under FTZ a zero can too.
    return biwa_fp_any_active(dbl, lanes, flush ? biwa_fp_less_bits(dbl, magnitude, minimum + 1)
                                               : biwa_fp_equal_bits(dbl, magnitude, minimum));
}

static inline __attribute__((always_inline)) SemVector biwa_fp_native_arithmetic(unsigned op, bool dbl, unsigned lanes,
                                                                               SemVector a, SemVector b) {
#pragma STDC FENV_ACCESS ON
#pragma clang fp contract(off)
#define BIWA_FP_ARITHMETIC(x, y) \
    (op == SEM_VF_ADD ? (x) + (y) : op == SEM_VF_SUB || op == SEM_VF_ABD ? (x) - (y) \
        : op == SEM_VF_MUL ? (x) * (y) : (x) / (y))
    if (lanes == 1) {
        if (dbl) {
            const double x = sem_f64(a[0]), y = sem_f64(b[0]);
            return sem_vector_halves(sem_f64_bits(BIWA_FP_ARITHMETIC(x, y)), 0);
        }
        const float x = sem_f32((uint32_t)a[0]), y = sem_f32((uint32_t)b[0]);
        return sem_vector_halves(sem_f32_bits(BIWA_FP_ARITHMETIC(x, y)), 0);
    }
    if (dbl) {
        const BiwaFpDoubles x = (BiwaFpDoubles)a, y = (BiwaFpDoubles)b;
        return (SemVector)BIWA_FP_ARITHMETIC(x, y);
    }
    if (lanes == 2) {
        // Duplicate active inputs so packed division cannot raise 0/0 in an unused lane.
        a = __builtin_shufflevector(a, a, 0, 0);
        b = __builtin_shufflevector(b, b, 0, 0);
    }
    const BiwaFpSingles x = (BiwaFpSingles)a, y = (BiwaFpSingles)b;
    return (SemVector)BIWA_FP_ARITHMETIC(x, y);
#undef BIWA_FP_ARITHMETIC
}

static inline SemVector biwa_fp_native_compare(unsigned op, bool dbl, SemVector a, SemVector b) {
    if (dbl) {
        const __m128d x = (__m128d)a, y = (__m128d)b;
        return (SemVector)(op == SEM_VF_CMEQ ? _mm_cmpeq_pd(x, y) : op == SEM_VF_CMGE ? _mm_cmpge_pd(x, y)
                                                                                  : _mm_cmpgt_pd(x, y));
    }
    const __m128 x = (__m128)a, y = (__m128)b;
    return (SemVector)(op == SEM_VF_CMEQ ? _mm_cmpeq_ps(x, y) : op == SEM_VF_CMGE ? _mm_cmpge_ps(x, y)
                                                                              : _mm_cmpgt_ps(x, y));
}

static inline SemVector biwa_fp_native_minmax(bool max, bool dbl, SemVector a, SemVector b) {
    SemVector result;
    if (dbl) {
        result = (SemVector)(max ? _mm_max_pd((__m128d)a, (__m128d)b) : _mm_min_pd((__m128d)a, (__m128d)b));
    } else {
        result = (SemVector)(max ? _mm_max_ps((__m128)a, (__m128)b) : _mm_min_ps((__m128)a, (__m128)b));
    }
    const SemVector zero_ties = biwa_fp_equal_bits(dbl, biwa_fp_magnitudes(dbl, a | b), 0);
    return (result & ~zero_ties) | ((max ? a & b : a | b) & zero_ties);
}

#endif /* __x86_64__ */

static inline SemVector biwa_fp_binary_fast(uint32_t fpcr, uint32_t* fpsr, unsigned op, bool dbl, unsigned lanes,
                                           SemVector a, SemVector b) {
#if defined(__x86_64__)
    const bool flush = (fpcr & SEM_FPCR_FZ) != 0;
    if (flush) {
        a = biwa_fp_flush_input(fpsr, dbl, lanes, a);
        b = biwa_fp_flush_input(fpsr, dbl, lanes, b);
    }
    if (!biwa_fp_has_nan(dbl, lanes, a) && !biwa_fp_has_nan(dbl, lanes, b)) {
        const unsigned size = dbl ? 3 : 2;
        a = biwa_fp_low_lanes(a, size, lanes);
        b = biwa_fp_low_lanes(b, size, lanes);
        if (op >= SEM_VF_CMEQ) {
            return biwa_fp_low_lanes(biwa_fp_native_compare(op, dbl, a, b), size, lanes);
        }
        if (op >= SEM_VF_MAX && op <= SEM_VF_MINNM) {
            const bool max = op == SEM_VF_MAX || op == SEM_VF_MAXNM;
            return biwa_fp_low_lanes(biwa_fp_native_minmax(max, dbl, a, b), size, lanes);
        }
        const unsigned before = flush ? _mm_getcsr() : 0;
        const SemVector result = biwa_fp_native_arithmetic(op, dbl, lanes, a, b);
        if (!biwa_fp_has_nan(dbl, lanes, result) && !biwa_fp_near_underflow(dbl, lanes, flush, result)) {
            return biwa_fp_low_lanes(op == SEM_VF_ABD ? biwa_fp_magnitudes(dbl, result) : result, size, lanes);
        }
        if (flush) {
            // The exact FZ path may suppress a speculative x86 inexact flag.
            _mm_setcsr(before);
        }
    }
#endif
    return biwa_fp_binary_exact(fpcr, fpsr, op, dbl, lanes, a, b);
}

static inline uint32_t biwa_fp_compare_fast(uint32_t fpcr, uint32_t* fpsr, bool dbl, bool signal,
                                           SemVector a, SemVector b) {
#if defined(__x86_64__)
    if ((fpcr & SEM_FPCR_FZ) != 0) {
        a = biwa_fp_flush_input(fpsr, dbl, 1, a);
        b = biwa_fp_flush_input(fpsr, dbl, 1, b);
    }
    if (!biwa_fp_has_nan(dbl, 1, a) && !biwa_fp_has_nan(dbl, 1, b)) {
        const double x = sem_fp_value(dbl, dbl ? a[0] : (uint32_t)a[0]);
        const double y = sem_fp_value(dbl, dbl ? b[0] : (uint32_t)b[0]);
        return x == y ? SEM_FLAG_Z | SEM_FLAG_C : x < y ? SEM_FLAG_N : SEM_FLAG_C;
    }
#endif
    return biwa_fp_compare_exact(fpcr, fpsr, dbl, signal, a, b);
}

static inline __attribute__((always_inline)) SemVector biwa_fp_convert_fast(uint32_t fpcr, uint32_t* fpsr, unsigned from,
                                                                          unsigned to, unsigned lanes, SemVector a) {
#if defined(__x86_64__)
#pragma STDC FENV_ACCESS ON
    if (from != 1 && to != 1) {
        const bool dbl = from == 3;
        const bool flush = (fpcr & SEM_FPCR_FZ) != 0;
        if (flush) {
            a = biwa_fp_flush_input(fpsr, dbl, lanes, a);
        }
        if (!biwa_fp_has_nan(dbl, lanes, a)) {
            a = biwa_fp_low_lanes(a, from, lanes);
            if (!dbl) {
                const BiwaFpSingles singles = (BiwaFpSingles)a;
                const BiwaFpSinglePair low = __builtin_shufflevector(singles, singles, 0, 1);
                return biwa_fp_low_lanes((SemVector)__builtin_convertvector(low, BiwaFpDoubles), to, lanes);
            }
            const unsigned before = flush ? _mm_getcsr() : 0;
            const BiwaFpSinglePair low = __builtin_convertvector((BiwaFpDoubles)a, BiwaFpSinglePair);
            const SemVector result = sem_vector_halves(__builtin_bit_cast(uint64_t, low), 0);
            if (!biwa_fp_near_underflow(false, lanes, flush, result)) {
                return biwa_fp_low_lanes(result, to, lanes);
            }
            if (flush) {
                _mm_setcsr(before);
            }
        }
    }
#endif
    return biwa_fp_convert_exact(fpcr, fpsr, from, to, lanes, a);
}

#endif /* BIWA_A64_FP_FAST_H */
