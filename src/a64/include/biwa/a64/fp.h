/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef BIWA_A64_FP_H
#define BIWA_A64_FP_H

#include "biwa/a64/a64_sem.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BiwaFpEnvironment {
#if defined(__x86_64__)
    unsigned mxcsr;
#else
    fenv_t fenv;
#endif
} BiwaFpEnvironment;

static inline BiwaFpEnvironment biwa_fp_save(void) {
    BiwaFpEnvironment environment;
#if defined(__x86_64__)
    environment.mxcsr = _mm_getcsr();
#else
    fegetenv(&environment.fenv);
#endif
    return environment;
}

static inline void biwa_fp_restore(const BiwaFpEnvironment* environment) {
#if defined(__x86_64__)
    _mm_setcsr(environment->mxcsr);
#else
    fesetenv(&environment->fenv);
#endif
}

static inline void biwa_fp_enter(const BiwaCpu* cpu) {
#if defined(__x86_64__)
    const unsigned flush = (cpu->fpcr & SEM_FPCR_FZ) ? (1u << 6) | (1u << 15) : 0; /* DAZ and FTZ */
    _mm_setcsr(SEM_MXCSR_MASKS | sem_mxcsr_rounding(cpu->fpcr) | flush);
#else
    sem_fp_enter(cpu);
#endif
}

static inline uint32_t biwa_fp_read_status(BiwaCpu* cpu) {
    sem_fp_fold(cpu);
    return cpu->fpsr;
}

static inline void biwa_fp_write_status(BiwaCpu* cpu, uint64_t value) {
    cpu->fpsr = (uint32_t)value & SEM_FPSR_MASK;
    sem_host_clear_flags();
}

static inline void biwa_fp_write_control(BiwaCpu* cpu, uint64_t value) {
    sem_fp_fold(cpu);
    cpu->fpcr = (uint32_t)value & SEM_FPCR_MASK;
    biwa_fp_enter(cpu);
}

/* The exact helpers preserve the caller's FP environment while computing all guest flags. */
__attribute__((noinline, cold)) SemVector biwa_fp_binary_exact(uint32_t fpcr, uint32_t* fpsr, unsigned op,
                                                             bool dbl, unsigned lanes, SemVector a, SemVector b);
__attribute__((noinline, cold)) uint32_t biwa_fp_compare_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                             bool signal, SemVector a, SemVector b);
__attribute__((noinline, cold)) SemVector biwa_fp_convert_exact(uint32_t fpcr, uint32_t* fpsr, unsigned from,
                                                              unsigned to, unsigned lanes, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_round_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                            unsigned rounding, bool current, bool exact, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_vector_round_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                                    unsigned lanes, unsigned rounding, bool current,
                                                                    bool exact, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_unary_exact(uint32_t fpcr, uint32_t* fpsr, unsigned op,
                                                            bool dbl, unsigned lanes, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_sqrt_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_rsqrt_estimate_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                                     unsigned lanes, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_accumulate_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                                  unsigned lanes, bool subtract,
                                                                  SemVector a, SemVector b, SemVector accumulator);
__attribute__((noinline, cold)) SemVector biwa_fp_fma_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                          bool negate_product, bool negate_addend,
                                                          SemVector n, SemVector m, SemVector a);
__attribute__((noinline, cold)) SemVector biwa_fp_from_integer_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                                   uint64_t value, unsigned bits, bool is_unsigned);
__attribute__((noinline, cold)) uint64_t biwa_fp_to_integer_exact(uint32_t fpcr, uint32_t* fpsr, bool dbl,
                                                                SemVector value, unsigned rounding, unsigned bits,
                                                                bool is_unsigned, unsigned fractional_bits);

#ifdef __cplusplus
}
#endif

#endif /* BIWA_A64_FP_H */
