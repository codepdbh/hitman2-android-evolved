/*
 * h2_dispatch.c - guest control transfers: address -> lifted body or import.
 *
 * The table is the X-macro the lift driver writes (funcs_list.h, sorted by
 * address), so this file must be compiled with the generated directory on the
 * include path. It is the only place where a guest code address is looked up.
 */
#include "recomp_prelude.h"
#include "h2_log.h"
#include "h2_dispatch.h"

#include "funcs_all.h"      /* every lifted module, ascending by guest address (scripts/lift_image.py) */

#define X(a) void L_##a(CPU *c);
LIFTED_FUNCS(X)
#undef X

typedef void (*lifted_fn)(CPU *);
static const struct { uint32_t va; lifted_fn fn; } k_funcs[] = {
#define X(a) { 0x##a##u, L_##a },
LIFTED_FUNCS(X)
#undef X
};
#define N_FUNCS (sizeof k_funcs / sizeof k_funcs[0])

/* Address -> body lookup, fast. Indirect calls run hundreds of thousands of times per frame, so a binary search over
 * ~21,000 sorted entries (15 unpredictable branches and cache misses per call) was 26 % of all CPU time on a phone.
 *   1. a small direct-mapped cache (16 KiB, stays in L1): the hot set of call targets repeats constantly. An entry
 *      with fn == NULL means "this address is an import thunk" and goes straight to the import hook;
 *   2. an open-addressing hash table over the whole function list, built once;
 *   3. only then the import hook, whose answer is cached.
 * Guest threads run one at a time (cooperative, baton passing), so none of this needs a lock. */
#define HT_BITS 16u
#define HT_SIZE (1u << HT_BITS)
_Static_assert(N_FUNCS * 2 <= HT_SIZE, "function table grew: raise HT_BITS");
typedef struct { uint32_t va, idx; } HtEntry;           /* idx + 1 into k_funcs; 0 = empty slot */
static HtEntry g_ht[HT_SIZE];
static int g_ht_built;
#define DC_SIZE 1024u
typedef struct { uint32_t va; lifted_fn fn; } CacheEntry;
static CacheEntry g_dc[DC_SIZE];                         /* va == 0 never matches a real code address */

static inline unsigned ht_hash(uint32_t va) { return (va * 2654435761u) >> (32u - HT_BITS); }
static inline unsigned dc_slot(uint32_t va) { return (va ^ (va >> 10) ^ (va >> 20)) & (DC_SIZE - 1u); }

static void ht_build(void)
{
    for (size_t i = 0; i < N_FUNCS; i++) {
        unsigned h = ht_hash(k_funcs[i].va);
        while (g_ht[h].idx) h = (h + 1u) & (HT_SIZE - 1u);
        g_ht[h].va = k_funcs[i].va; g_ht[h].idx = (uint32_t)i + 1u;
    }
    g_ht_built = 1;
}

static inline lifted_fn ht_find(uint32_t va)
{
    unsigned h = ht_hash(va);
    for (;;) {
        const HtEntry *e = &g_ht[h];
        if (e->va == va && e->idx) return k_funcs[e->idx - 1u].fn;
        if (!e->idx) return 0;
        h = (h + 1u) & (HT_SIZE - 1u);
    }
}

static h2_import_hook g_import_hook;
static unsigned g_diag;                 /* non-zero while any watch (below) is armed: the hot path skips them all otherwise */
static uint64_t g_count, g_budget;
static uint32_t g_trail[H2_TRAIL_LEN];
static unsigned g_trail_pos;

void h2_dispatch_set_import_hook(h2_import_hook hook) { g_import_hook = hook; }
void h2_dispatch_set_budget(uint64_t max_dispatches) { g_budget = max_dispatches; }
uint64_t h2_dispatch_count(void) { return g_count; }
size_t h2_dispatch_function_count(void) { return N_FUNCS; }

size_t h2_dispatch_trail(uint32_t *out, size_t max)
{
    size_t n = g_count < H2_TRAIL_LEN ? (size_t)g_count : H2_TRAIL_LEN, i;
    if (n > max) n = max;
    for (i = 0; i < n; i++)                         /* oldest first */
        out[i] = g_trail[(g_trail_pos + H2_TRAIL_LEN - n + i) % H2_TRAIL_LEN];
    return n;
}

int h2_dispatch_has(uint32_t va)
{
    size_t lo = 0, hi = N_FUNCS;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (k_funcs[mid].va == va) return 1;
        if (k_funcs[mid].va < va) lo = mid + 1; else hi = mid;
    }
    return 0;
}

/* Diagnostic: report registers and the first stack words every time one of these addresses is entered. */
static uint32_t g_watch[8];
static unsigned g_nwatch;
void h2_dispatch_watch(uint32_t va) { if (g_nwatch < 8) g_watch[g_nwatch++] = va; g_diag = 1; }
/* ... or every time something is entered whose return address (top of stack) is `ret`. */
static uint32_t g_watch_ret[8];
static unsigned g_nwatch_ret;
void h2_dispatch_watch_ret(uint32_t ret) { if (g_nwatch_ret < 8) g_watch_ret[g_nwatch_ret++] = ret; g_diag = 1; }

/* Memory watch: checked at every dispatch, so the report names the dispatch AFTER which the value changed. */
static const char *(*g_import_name)(uint32_t);
void h2_dispatch_set_name_resolver(const char *(*fn)(uint32_t)) { g_import_name = fn; }
static uint32_t g_wmem_addr[4], g_wmem_val[4];
static unsigned g_nwmem;
static uint32_t g_wmem_prev_va;
void h2_dispatch_watch_mem(uint32_t addr) { if (g_nwmem < 4) { g_wmem_addr[g_nwmem] = addr; g_wmem_val[g_nwmem++] = 0xDEADBEEFu; } g_diag = 1; }

static void dispatch_diagnostics(CPU *c, uint32_t va)
{
    for (unsigned i = 0; i < g_nwmem; i++) {
        uint32_t now = rd32(g_wmem_addr[i]);
        if (now != g_wmem_val[i]) {
            const char *nm = g_import_name ? g_import_name(g_wmem_prev_va) : 0;
            h2_log(H2_LOG_MEMORY, H2_LVL_INFO, "MEMWATCH [%08X] %08X -> %08X, changed since the dispatch of %08X%s%s%s (now entering %08X, #%llu, esp=%08X)",
                   g_wmem_addr[i], g_wmem_val[i], now, g_wmem_prev_va, nm ? " (" : "", nm ? nm : "", nm ? ")" : "", va, (unsigned long long)g_count, c->esp);
            g_wmem_val[i] = now;
        }
    }
    g_wmem_prev_va = va;
    for (unsigned i = 0; i < g_nwatch_ret; i++)
        if (rd32(c->esp) == g_watch_ret[i])
            h2_log(H2_LOG_CPU, H2_LVL_INFO, "WATCH-RET %08X entered %08X #%llu esi=%08X ebx=%08X edi=%08X esp=%08X", g_watch_ret[i], va,
                   (unsigned long long)g_count, c->esi, c->ebx, c->edi, c->esp);
    for (unsigned i = 0; i < g_nwatch; i++)
        if (g_watch[i] == va)
            h2_log(H2_LOG_CPU, H2_LVL_INFO, "WATCH %08X #%llu eax=%08X ecx=%08X edx=%08X ebx=%08X esi=%08X edi=%08X ebp=%08X esp=%08X [esp]=%08X %08X %08X %08X",
                   va, (unsigned long long)g_count, c->eax, c->ecx, c->edx, c->ebx, c->esi, c->edi, c->ebp, c->esp,
                   rd32(c->esp), rd32(c->esp + 4), rd32(c->esp + 8), rd32(c->esp + 12));
}

void dispatch(CPU *c, uint32_t va)
{
    g_trail[g_trail_pos] = va; g_trail_pos = (g_trail_pos + 1) % H2_TRAIL_LEN;
    if (__builtin_expect(g_diag, 0)) dispatch_diagnostics(c, va);
    if (__builtin_expect(++g_count == g_budget, 0))
        h2_guest_stop(H2_STOP_BUDGET, "dispatch budget of %llu reached at guest %08X",
                      (unsigned long long)g_budget, va);
    CacheEntry *e = &g_dc[dc_slot(va)];
    if (__builtin_expect(e->va == va, 1)) {
        if (e->fn) { e->fn(c); return; }
        if (g_import_hook && g_import_hook(c, va)) return;      /* cached as an import thunk (an empty slot has va 0: falls through to the stop) */
    }
    if (__builtin_expect(!g_ht_built, 0)) ht_build();
    lifted_fn fn = ht_find(va);
    if (fn) { e->va = va; e->fn = fn; fn(c); return; }
    if (g_import_hook && g_import_hook(c, va)) { e->va = va; e->fn = 0; return; }
    /* The lifted call site already pushed its return address: [esp] names the caller. */
    h2_guest_stop(H2_STOP_UNRESOLVED, "no lifted body for guest %08X (return address %08X)", va, rd32(c->esp));
}

void dispatch_jmp(CPU *c, uint32_t va) { dispatch(c, va); }
