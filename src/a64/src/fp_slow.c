/* SPDX-License-Identifier: GPL-3.0-or-later */

#include "biwa/a64/fp.h"

static void finish_exact(BiwaCpu* fp, uint32_t* fpsr, const BiwaFpEnvironment* caller) {
    sem_fp_fold(fp);
    *fpsr |= fp->fpsr;
    biwa_fp_restore(caller);
}

SemVector biwa_fp_binary_exact(uint32_t fpcr, uint32_t* fpsr, unsigned op, bool dbl, unsigned lanes,
                              SemVector a, SemVector b) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);  /* Exact semantics implement FZ in software. */
    SemVector result = {0, 0};
    const unsigned size = dbl ? 3 : 2;
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t bits = sem_fp3_lane(&fp, op, dbl, sem_vector_extract(a, size, i),
                                           sem_vector_extract(b, size, i), 0);
        result = sem_vector_insert(result, size, i, bits);
    }
    finish_exact(&fp, fpsr, &caller);
    return result;
}

uint32_t biwa_fp_compare_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, bool signal, SemVector a, SemVector b) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);
    const unsigned size = dbl ? 3 : 2;
    const uint32_t result = sem_fcmp(&fp, dbl, sem_vector_extract(a, size, 0), sem_vector_extract(b, size, 0), signal);
    finish_exact(&fp, fpsr, &caller);
    return result;
}

SemVector biwa_fp_convert_exact(uint32_t fpcr, uint32_t* fpsr, unsigned from, unsigned to, unsigned lanes,
                               SemVector a) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);
    SemVector result = {0, 0};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t bits = sem_vector_extract(a, from, i);
        const uint64_t converted = from == 1 ? sem_fp_from_half(&fp, to == 3, bits)
                                 : to == 1 ? sem_fp_to_half(&fp, from == 3, bits)
                                           : sem_fp_convert(&fp, from == 3, bits);
        result = sem_vector_insert(result, to, i, converted);
    }
    finish_exact(&fp, fpsr, &caller);
    return result;
}

SemVector biwa_fp_vector_round_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, unsigned lanes, unsigned rounding,
                                     bool current, bool exact, SemVector a) {
    BiwaCpu fp = {.fpcr = fpcr};
    const unsigned size = dbl ? 3 : 2;
    const unsigned mode = current ? sem_fp_rounding(&fp) : rounding;
    SemVector result = {0, 0};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t bits = sem_vector_extract(a, size, i);
        result = sem_vector_insert(result, size, i, sem_fp_round_int(&fp, dbl, bits, mode, exact));
    }
    *fpsr |= fp.fpsr;
    return result;
}

SemVector biwa_fp_round_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, unsigned rounding, bool current,
                              bool exact, SemVector a) {
    return biwa_fp_vector_round_exact(fpcr, fpsr, dbl, 1, rounding, current, exact, a);
}

SemVector biwa_fp_unary_exact(uint32_t fpcr, uint32_t* fpsr, unsigned op, bool dbl, unsigned lanes, SemVector a) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);
    const unsigned size = dbl ? 3 : 2;
    SemVector result = {0, 0};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t input = sem_vector_extract(a, size, i);
        const uint64_t bits = sem_fp1_lane(&fp, op, dbl, input, 0, false, 0, false);
        result = sem_vector_insert(result, size, i, bits);
    }
    finish_exact(&fp, fpsr, &caller);
    return result;
}

SemVector biwa_fp_sqrt_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, SemVector a) {
    return biwa_fp_unary_exact(fpcr, fpsr, SEM_VF1_SQRT, dbl, 1, a);
}

SemVector biwa_fp_rsqrt_estimate_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, unsigned lanes, SemVector a) {
    return biwa_fp_unary_exact(fpcr, fpsr, SEM_VF1_RSQRTE, dbl, lanes, a);
}

SemVector biwa_fp_accumulate_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, unsigned lanes, bool subtract,
                                   SemVector a, SemVector b, SemVector accumulator) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);
    const unsigned size = dbl ? 3 : 2;
    const unsigned op = subtract ? SEM_VF_MLS : SEM_VF_MLA;
    SemVector result = {0, 0};
    for (unsigned i = 0; i < lanes; ++i) {
        const uint64_t bits = sem_fp3_lane(&fp, op, dbl, sem_vector_extract(a, size, i),
                                           sem_vector_extract(b, size, i), sem_vector_extract(accumulator, size, i));
        result = sem_vector_insert(result, size, i, bits);
    }
    finish_exact(&fp, fpsr, &caller);
    return result;
}

SemVector biwa_fp_fma_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, bool negate_product, bool negate_addend,
                           SemVector n, SemVector m, SemVector a) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);
    const unsigned size = dbl ? 3 : 2;
    const uint64_t sign = sem_fp_sign_bit(dbl);
    const uint64_t multiplicand = sem_vector_extract(n, size, 0) ^ (negate_product ? sign : 0);
    const uint64_t addend = sem_vector_extract(a, size, 0) ^ (negate_addend ? sign : 0);
    const uint64_t result = sem_fp_muladd(&fp, dbl, addend, multiplicand, sem_vector_extract(m, size, 0));
    finish_exact(&fp, fpsr, &caller);
    return sem_vector_halves(result, 0);
}

SemVector biwa_fp_from_integer_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, uint64_t value, unsigned bits,
                                     bool is_unsigned) {
    const BiwaFpEnvironment caller = biwa_fp_save();
    BiwaCpu fp = {.fpcr = fpcr};
    sem_fp_enter(&fp);
    const uint64_t result = sem_int_to_fp(dbl, value, bits, is_unsigned, 0);
    finish_exact(&fp, fpsr, &caller);
    return sem_vector_halves(result, 0);
}

uint64_t biwa_fp_to_integer_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, SemVector value, unsigned rounding,
                                 unsigned bits, bool is_unsigned, unsigned fractional_bits) {
    BiwaCpu fp = {.fpcr = fpcr};
    const uint64_t result = sem_fp_to_int(&fp, dbl, sem_vector_extract(value, dbl ? 3 : 2, 0), fractional_bits,
                                          rounding, bits, is_unsigned);
    *fpsr |= fp.fpsr;
    return result;
}
