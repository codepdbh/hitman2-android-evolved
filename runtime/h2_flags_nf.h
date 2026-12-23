/*
 * h2_flags_nf.h - flag-free twins of the cpu.h helpers, for statements whose flags nothing can read.
 * recomp/flag_liveness.py rewrites `flags_add(c, a, b, sz)` to `nf_add(a, b, sz)` (and so on) when the flags it
 * would write are dead. Each twin returns exactly what its flag-writing original returns; the only difference is
 * that it does not touch the CPU struct. Appended to the generated cpu.h by tools/gen_portable_cpu.py.
 */
#ifndef H2_FLAGS_NF_H
#define H2_FLAGS_NF_H

static inline uint32_t nf_add(uint32_t a, uint32_t b, int sz) { return (a + b) & mask_sz(sz); }
static inline uint32_t nf_sub(uint32_t a, uint32_t b, int sz) { return (a - b) & mask_sz(sz); }
static inline uint32_t nf_logicz(uint32_t r, int sz) { return r & mask_sz(sz); }
static inline uint32_t nf_incs(uint32_t a, int sz) { return (a + 1u) & mask_sz(sz); }
static inline uint32_t nf_decs(uint32_t a, int sz) { return (a - 1u) & mask_sz(sz); }
/* shifts by a constant count in 1..31 (the lifter only asks for those) */
static inline uint32_t nf_shl(uint32_t v, uint32_t cnt, int sz) { return (v << (cnt & 31u)) & mask_sz(sz); }
static inline uint32_t nf_shr(uint32_t v, uint32_t cnt, int sz) { return (v & mask_sz(sz)) >> (cnt & 31u); }
static inline uint32_t nf_sar(uint32_t v, uint32_t cnt, int sz) {
    uint32_t m = mask_sz(sz), s = sign_sz(sz); v &= m; cnt &= 31u;
    uint32_t ext = (v & s) ? (m << (sz * 8 - cnt)) & m : 0;
    return ((v >> cnt) | ext) & m;
}

#endif
