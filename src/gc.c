#include "glowlang.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <setjmp.h>
#include <time.h>
#ifdef _WIN32
#include "win_pthread.h"
#else
#include <pthread.h>
#include <sys/mman.h>
#endif
#ifdef __linux__
#include <malloc.h>
#include <unistd.h>
#endif
#include <sqlite3.h>

/* ================================================================
 *  Garbage collector
 *
 *  Non-moving mark-sweep. Roots are:
 *    - precise: globals, constant strings, every thread's VM register stack,
 *      pending exceptions, values handed to threads that have not started;
 *    - conservative: every word on every thread's native C stack (and its
 *      saved callee-saved registers). This keeps alive objects that native
 *      code holds only in C locals while it allocates more (e.g. a list being
 *      filled, the halves of a string concatenation), which a precise-only
 *      scan would free from under it.
 *
 *  Collection only runs on the thread that holds the GIL; every other thread
 *  is parked with its stack bounds and registers recorded (see vm.c).
 *
 *  Everything a heap owns (its blocks, counters, remembered set, ...) is in
 *  one GlowHeap (glowlang.h), and each thread works on the heap glow_heap
 *  points to. Today every thread points to the one main heap.
 *
 *  Small objects live in 1MB blocks, and the sweep works on each block's
 *  bitmaps rather than on the objects: marking sets a bit per live object,
 *  so the dead objects of a block are `starts & ~marks`, found a word at a
 *  time. A dead object is only read when its `finals` bit says it owns
 *  memory outside the heap (a list or dict that grew out of its inline
 *  storage, a closure's captures, ...), so freeing garbage mostly costs
 *  nothing per object; a block with nothing live goes back to a pool.
 *  The space dead objects leave between live ones is allocated from again,
 *  in runs of free 128-byte lines that the marker records (gc_block_next_hole),
 *  so a few survivors do not pin a whole block.
 *  Large objects are kept on a list (glow_heap->large_objects) and swept one by one.
 *
 *  Generational, without moving anything. An object that survives two
 *  minor collections (or any major one) becomes old: its header's
 *  `generation`, and its mark bit, which stays set ("sticky" marks). Most
 *  collections are minor: they mark only young objects, starting from the
 *  roots and from the remembered set, treat every old object as live, and
 *  free only young garbage. A young object that survives its first minor
 *  collection stays young for one more (its `age` is 1 and its mark bit is
 *  cleared after the sweep), so the data a program is building at the
 *  moment of a collection, usually garbage soon after, is not made old.
 *
 *  The remembered set holds every old object that may point to a young
 *  one: those written to since the last collection (gc_write_barrier), and
 *  those that still point to a young object after one (an old object kept
 *  from the set, or one just made old, whose child stays young). A major
 *  collection (once the heap's footprint has doubled the live data) clears
 *  the marks, traces everything and makes every survivor old, as the
 *  collector always used to.
 *
 *  A store into an old object that skips the barrier would let a minor
 *  collection free a young object still in use. GLOW_GC_VERIFY=1 checks
 *  after every minor collection that every reachable object was marked and
 *  that every old object pointing to a young one is in the remembered set,
 *  and names the object whose store missed the barrier.
 *  GLOW_GC_GENERATIONAL=0 makes every collection a major one.
 *
 *  Large objects keep the number of the collection that marked them in
 *  their `marked` byte (glow_heap->epoch); block objects use the marks bitmap.
 * ================================================================ */

/* The conservative scan reads memory the program does not own as objects:
   stack slots ASan may poison, and the stacks of threads in a blocking
   native call, which run on without the GIL and write their own C locals
   meanwhile. Those locals hold no heap pointers (a thread touches the heap
   only with the GIL), so a torn read is at worst a spurious mark; neither
   sanitizer is told about these reads. */
#if defined(__clang__) || defined(__GNUC__)
#define GC_NO_SANITIZE __attribute__((no_sanitize("address", "thread")))
#define GC_NOINLINE __attribute__((noinline))
#define GC_INLINE static inline __attribute__((always_inline))
#elif defined(_MSC_VER)
#define GC_NO_SANITIZE
#define GC_NOINLINE __declspec(noinline)
#define GC_INLINE static __forceinline
#else
#define GC_NO_SANITIZE
#define GC_NOINLINE
#define GC_INLINE static inline
#endif

static void gc_mark_value(Value v);

#define GC_MIN_THRESHOLD ((size_t)32 * 1024 * 1024)
/* The nursery while at most GC_LITTLE bytes are alive: the CPU's caches still
   hold most of it when it is used again, which they do not with 32 MB. With
   more alive, collecting this often costs more than the caches save. */
#define GC_SMALL_NURSERY ((size_t)4 * 1024 * 1024)
#define GC_LITTLE ((size_t)256 * 1024)
#define GC_HEAP_INIT { .threshold = GC_MIN_THRESHOLD, .major_threshold = (size_t)32 * 1024 * 1024, .outside_limit = GC_OUTSIDE, .epoch = 1 }
static GlowHeap gc_main_heap = GC_HEAP_INIT;
THREAD_LOCAL GlowHeap *glow_heap = &gc_main_heap;

static int gc_stress = 0;          /* GLOWLANG_GC_STRESS=1: collect very often */
int gc_generational = 1;           /* GLOW_GC_GENERATIONAL=0: every collection is major */
static int gc_verify = 0;          /* GLOW_GC_VERIFY=1 */
static void gc_remset_keep(GCObject *o) {
    if (glow_heap->remset_next_len == glow_heap->remset_next_cap) {
        glow_heap->remset_next_cap = glow_heap->remset_next_cap ? glow_heap->remset_next_cap * 2 : 1024;
        glow_heap->remset_next = realloc(glow_heap->remset_next, sizeof(GCObject*) * (size_t)glow_heap->remset_next_cap);
        if (!glow_heap->remset_next) { fprintf(stderr, "Fatal: out of memory (remembered set)\n"); abort(); }
    }
    glow_heap->remset_next[glow_heap->remset_next_len++] = o;
}
static void gc_aged_push(GCObject *o) {
    if (glow_heap->aged_len == glow_heap->aged_cap) {
        glow_heap->aged_cap = glow_heap->aged_cap ? glow_heap->aged_cap * 2 : 4096;
        glow_heap->aged = realloc(glow_heap->aged, sizeof(GCObject*) * glow_heap->aged_cap);
        if (!glow_heap->aged) { fprintf(stderr, "Fatal: out of memory (GC)\n"); abort(); }
    }
    glow_heap->aged[glow_heap->aged_len++] = o;
}
void gc_remember(GCObject *o) {
    o->in_remembered_set = 1;
    /* A list remembered without an index is rescanned whole;
       gc_write_barrier_list narrows this after calling here. */
    if (o->type == OBJ_LIST) ((List*)o)->dirty_from = 0;
    if (glow_heap->remset_len == glow_heap->remset_cap) {
        glow_heap->remset_cap = glow_heap->remset_cap ? glow_heap->remset_cap * 2 : 1024;
        glow_heap->remset = realloc(glow_heap->remset, sizeof(GCObject*) * (size_t)glow_heap->remset_cap);
        if (!glow_heap->remset) { fprintf(stderr, "Fatal: out of memory (remembered set)\n"); abort(); }
    }
    glow_heap->remset[glow_heap->remset_len++] = o;
}

extern void gc_mark_pending_spawn_roots(void (*mark)(Value));

/* GLOW_GC_STATS=1: at exit, print how many collections ran, where their
   time went, the longest single pause and the most 1MB blocks the heap
   held at once, on stderr. */
static int gc_stats = 0;
static void gc_print_stats(void) {
    fprintf(stderr, "[gc] %ld collections (%ld minor): roots %.3fs, mark %.3fs, sweep %.3fs; "
            "%lld objects freed, %lld kept (summed over collections); %zu bytes live\n"
            "[gc] longest pause: minor %.2f ms, full %.2f ms\n"
            "[gc] most blocks held: %d MB\n",
            glow_heap->stats.full + glow_heap->stats.minor, glow_heap->stats.minor, glow_heap->stats.roots, glow_heap->stats.mark, glow_heap->stats.sweep, glow_heap->stats.freed, glow_heap->stats.kept, glow_heap->allocated,
            glow_heap->stats.longest_minor * 1000, glow_heap->stats.longest_full * 1000, glow_heap->stats.peak_blocks);
}

/* ---- Heap blocks -------------------------------------------------------
   Small objects are bump-allocated from 1MB blocks. Each block keeps three
   bitmaps with one bit per 8-byte granule:
     starts - where an object starts (so the conservative scanner can map any
              address to the object containing it);
     marks  - objects the current collection found live;
     finals - objects that own memory outside the heap, which the sweep has
              to free (see gc_note_external_storage).
   and one with a bit per 128-byte line:
     lines  - lines that hold part of an object a collection found live. The
              marker sets them (push_grey), as it has the object's size at
              hand; a major collection clears them first, a minor one keeps
              them, as it keeps old objects' marks. So the lines of an
              object that survived one minor collection and died before
              the next stay used until a major one.
   Allocation bumps a pointer through a free run of a block, [bump, limit):
   its free tail, or a run of free lines between live objects. `used` is the
   high-water mark: nothing starts at or above it. */
#define GC_BLOCK_BYTES ((size_t)1 << 20)
#define GC_GRANULE 8
#define GC_BITMAP_WORDS (GC_BLOCK_BYTES / GC_GRANULE / 64)
#define GC_LINE 128
#define GC_LINE_WORDS (GC_BLOCK_BYTES / GC_LINE / 64)

typedef struct GCBlock {
    struct GCBlock *next;
    size_t size;
    size_t used;
    size_t bump, limit;
    size_t live_count;
    uint64_t starts[GC_BITMAP_WORDS];
    uint64_t marks[GC_BITMAP_WORDS];
    uint64_t finals[GC_BITMAP_WORDS];
    uint64_t lines[GC_LINE_WORDS];
    char data[];  /* 16-byte aligned: the header above is a multiple of 16 */
} GCBlock;

#define GC_BLOCK_DATA_SIZE (GC_BLOCK_BYTES - sizeof(GCBlock))



static int addr_index_floor(const GCAddrIndex *ix, uintptr_t a) {
    int lo = 0, hi = ix->count - 1, ans = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (ix->addr[mid] <= a) { ans = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    return ans;
}

static void addr_index_insert(GCAddrIndex *ix, uintptr_t a) {
    if (ix->count == ix->cap) {
        ix->cap = ix->cap ? ix->cap * 2 : 64;
        ix->addr = glow_must(realloc(ix->addr, sizeof(uintptr_t) * (size_t)ix->cap));
    }
    int pos = addr_index_floor(ix, a) + 1;
    memmove(&ix->addr[pos + 1], &ix->addr[pos], sizeof(uintptr_t) * (size_t)(ix->count - pos));
    ix->addr[pos] = a;
    ix->count++;
}

static void addr_index_remove(GCAddrIndex *ix, uintptr_t a) {
    int pos = addr_index_floor(ix, a);
    if (pos < 0 || ix->addr[pos] != a) return;
    memmove(&ix->addr[pos], &ix->addr[pos + 1], sizeof(uintptr_t) * (size_t)(ix->count - pos - 1));
    ix->count--;
}

static inline int gc_highest_bit(uint64_t x) {
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long idx;
    _BitScanReverse64(&idx, x);
    return (int)idx;
#else
    return 63 - __builtin_clzll(x);
#endif
}

static inline int gc_lowest_bit(uint64_t x) {
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long idx;
    _BitScanForward64(&idx, x);
    return (int)idx;
#else
    return __builtin_ctzll(x);
#endif
}

static inline int gc_popcount(uint64_t x) {
#if defined(_MSC_VER) && !defined(__clang__)
    return (int)__popcnt64(x);
#else
    return __builtin_popcountll(x);
#endif
}

static inline void gc_block_set_start(GCBlock *b, void *obj) {
    size_t g = (size_t)((char*)obj - b->data) / GC_GRANULE;
    b->starts[g / 64] |= (uint64_t)1 << (g % 64);
}

static inline void gc_block_set_final(GCBlock *b, void *obj) {
    size_t g = (size_t)((char*)obj - b->data) / GC_GRANULE;
    b->finals[g / 64] |= (uint64_t)1 << (g % 64);
}


static void gc_update_heap_bounds(void) {
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    if (glow_heap->block_index.count) {
        lo = glow_heap->block_index.addr[0];
        hi = glow_heap->block_index.addr[glow_heap->block_index.count - 1] + GC_BLOCK_BYTES;
    }
    if (glow_heap->large_index.count) {
        uintptr_t llo = glow_heap->large_index.addr[0];
        GCObject *last = (GCObject*)glow_heap->large_index.addr[glow_heap->large_index.count - 1];
        uintptr_t lhi = (uintptr_t)last + last->sz;
        if (llo < lo) lo = llo;
        if (lhi > hi) hi = lhi;
    }
    glow_heap->lo = lo; glow_heap->hi = hi;
}

/* Map an arbitrary address to the live heap object containing it, or NULL. */
GC_NO_SANITIZE static GCObject *gc_find_object(uintptr_t p) {
    if (p < glow_heap->lo || p >= glow_heap->hi) return NULL;
    int bi = addr_index_floor(&glow_heap->block_index, p);
    if (bi >= 0) {
        GCBlock *b = (GCBlock*)glow_heap->block_index.addr[bi];
        if (p < (uintptr_t)b + GC_BLOCK_BYTES) {
            uintptr_t d = (uintptr_t)b->data;
            if (p < d || p >= d + b->used) return NULL;
            size_t g = (size_t)(p - d) / GC_GRANULE;
            size_t w = g / 64;
            uint64_t bits = b->starts[w] & (((uint64_t)2 << (g % 64)) - 1);
            for (;;) {
                if (bits) {
                    size_t sg = w * 64 + (size_t)gc_highest_bit(bits);
                    GCObject *o = (GCObject*)(d + sg * GC_GRANULE);
                    return (p < (uintptr_t)o + o->sz) ? o : NULL;
                }
                if (w == 0) return NULL;
                bits = b->starts[--w];
            }
        }
    }
    int li = addr_index_floor(&glow_heap->large_index, p);
    if (li >= 0) {
        GCObject *o = (GCObject*)glow_heap->large_index.addr[li];
        if (p < (uintptr_t)o + o->sz) return o;
    }
    return NULL;
}

/* Frozen string literals produced by OP_CONST_STRING are allocated once and
   shared (see vm_get_const_string in vm.c). They are kept alive for the life
   of the process by being registered here as permanent GC roots, so the
   collector never frees a literal that later loads still reference. */
/* Generators paused inside a try (vm.c registers them when they yield
   there). After marking, one that nothing reaches but that still needs its
   finally blocks run is kept alive and queued; the interpreter closes the
   queue's generators at its next call (glow_gen_run_pending). The queue is
   a root until then. */
void gc_gen_register(Generator *g) {
    if (glow_heap->gen_reg_len == glow_heap->gen_reg_cap) {
        glow_heap->gen_reg_cap = glow_heap->gen_reg_cap ? glow_heap->gen_reg_cap * 2 : 32;
        glow_heap->gen_reg = glow_must(realloc(glow_heap->gen_reg, sizeof(Generator*) * (size_t)glow_heap->gen_reg_cap));
    }
    glow_heap->gen_reg[glow_heap->gen_reg_len++] = g;
}
void gc_gen_pending_add(Generator *g) {
    for (int i = 0; i < glow_heap->gen_pending_count; i++) if (glow_heap->gen_pending[i] == g) return;
    if (glow_heap->gen_pending_count == glow_heap->gen_pending_cap) {
        glow_heap->gen_pending_cap = glow_heap->gen_pending_cap ? glow_heap->gen_pending_cap * 2 : 16;
        glow_heap->gen_pending = glow_must(realloc(glow_heap->gen_pending, sizeof(Generator*) * (size_t)glow_heap->gen_pending_cap));
    }
    glow_heap->gen_pending[glow_heap->gen_pending_count++] = g;
}
Generator *gc_gen_pending_peek(void) { return glow_heap->gen_pending_count ? glow_heap->gen_pending[0] : NULL; }
void gc_gen_pending_pop(void) {
    if (!glow_heap->gen_pending_count) return;
    memmove(glow_heap->gen_pending, glow_heap->gen_pending + 1, sizeof(Generator*) * (size_t)(glow_heap->gen_pending_count - 1));
    glow_heap->gen_pending_count--;
}
void gc_gen_for_each_registered(void (*fn)(Generator *)) {
    for (int i = 0; i < glow_heap->gen_reg_len; i++) fn(glow_heap->gen_reg[i]);
}


void gc_register_constant_root(Value v) {
    pthread_mutex_lock(&gc_mutex);
    if (glow_heap->const_roots_len == glow_heap->const_roots_cap) {
        int ncap = glow_heap->const_roots_cap ? glow_heap->const_roots_cap * 2 : 64;
        glow_heap->const_roots = glow_must(realloc(glow_heap->const_roots, ncap * sizeof(Value)));
        glow_heap->const_roots_cap = ncap;
    }
    glow_heap->const_roots[glow_heap->const_roots_len++] = v;
    pthread_mutex_unlock(&gc_mutex);
}

/* Fresh memory is faulted in on first touch, one 4 KB page at a time, and a
   fault costs about 2 microseconds on WSL 2: programs that fill a few tens
   of MB of new blocks and tables spent a quarter of their time there. Large
   regions ask Linux for 2 MB pages instead, one fault each (it gives them
   when transparent huge pages are "madvise" or "always"). p is from malloc;
   the advice covers its whole chunk, so a chunk that is its own mapping is
   not split and realloc can still move it with mremap. */
void glow_advise_huge_pages(void *p, size_t n) {
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (!p || n < ((size_t)2 << 20)) return;
    uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
    uintptr_t a = (uintptr_t)p & ~(page - 1);
    uintptr_t b = ((uintptr_t)p + malloc_usable_size(p) + page - 1) & ~(page - 1);
    madvise((void*)a, b - a, MADV_HUGEPAGE);
#else
    (void)p; (void)n;
#endif
}

/* Blocks come straight from the system and go straight back to it. Through
   malloc, glibc keeps freed blocks (after the first one is freed it raises
   its mmap threshold, so later ones come from the main heap), and the
   process kept the memory of every block it ever had at once. (Windows'
   heap hands allocations this large back on its own.)
   Freed blocks first go to a pool shared by every heap, so a heap reuses
   memory another heap (or a worker's transfer heap) just freed instead of
   faulting in a fresh block page by page. The heaps and the pool together
   keep at most the most blocks the heaps held at once lately. That peak
   halves every second, and the pool gives back what no longer fits when a
   heap next gives up a block: within seconds while a program runs, and
   when its idle workers end (after 10 seconds) once it waits. A pool of a
   fixed 64 blocks was too small for four workers: the rest went back to
   the system and were faulted in again, five to eight times the page
   faults of this pool (150 rounds of parallel workers building dicts). */
static pthread_mutex_t gc_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static void *gc_pool;             /* free blocks, each holding the next's address */
static size_t gc_pool_count;
static size_t gc_blocks_used;     /* blocks the heaps hold */
static size_t gc_blocks_peak;     /* the most they held lately */
static double gc_peak_time;       /* when the peak last halved */
static size_t gc_blocks_from_system;   /* blocks not taken from the pool, ever */

/* For os.gc_info(): how many GC blocks every heap together has taken from
   the system rather than from the pool of freed ones. */
size_t gc_system_blocks(void) {
    pthread_mutex_lock(&gc_pool_lock);
    size_t n = gc_blocks_from_system;
    pthread_mutex_unlock(&gc_pool_lock);
    return n;
}
#ifndef _WIN32
static void *gc_spare_block;      /* the second block of the last pair mapped */

/* Two blocks mapped as one 2 MB-aligned region, which Linux can back with
   one huge page (see glow_advise_huge_pages): the first is returned, the
   second kept in gc_spare_block. The first pair stays in 4 KB pages, so a
   small program does not hold 2 MB it never touches. */
static void *gc_block_map_pair(int huge) {
    size_t pair = 2 * GC_BLOCK_BYTES;
    char *raw = mmap(NULL, 2 * pair, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) return NULL;
    char *p = (char*)(((uintptr_t)raw + pair - 1) & ~(uintptr_t)(pair - 1));
    if (p > raw) munmap(raw, (size_t)(p - raw));
    munmap(p + pair, (size_t)(raw + 2 * pair - (p + pair)));
#ifdef MADV_HUGEPAGE
    if (huge) madvise(p, pair, MADV_HUGEPAGE);
#else
    (void)huge;
#endif
    pthread_mutex_lock(&gc_pool_lock);
    void *old = gc_spare_block;
    gc_spare_block = p + GC_BLOCK_BYTES;
    pthread_mutex_unlock(&gc_pool_lock);
    if (old) munmap(old, GC_BLOCK_BYTES);   /* another thread mapped a pair meanwhile */
    return p;
}
#endif

static void *gc_block_os_alloc(void) {
    pthread_mutex_lock(&gc_pool_lock);
    void *p = gc_pool;
    if (p) {
        gc_pool = *(void **)p;
        gc_pool_count--;
    }
    if (!p) gc_blocks_from_system++;
#ifndef _WIN32
    if (!p && gc_spare_block) { p = gc_spare_block; gc_spare_block = NULL; }
#endif
    if (++gc_blocks_used > gc_blocks_peak) gc_blocks_peak = gc_blocks_used;
    size_t used = gc_blocks_used;
    pthread_mutex_unlock(&gc_pool_lock);
    if (p) return p;
#ifdef _WIN32
    (void)used;
    return malloc(GC_BLOCK_BYTES);
#else
    return gc_block_map_pair(used > 2);
#endif
}
static void gc_block_system_free(void *p) {
#ifdef _WIN32
    free(p);
#else
    munmap(p, GC_BLOCK_BYTES);
#endif
}
/* A heap gives block p up: to the pool if `keep` and the pool has room,
   else to the system, with any blocks the pool no longer has room for. */
static void gc_block_os_free(void *p, int keep) {
    void *spare = NULL;
    double now = glow_monotonic_s();
    pthread_mutex_lock(&gc_pool_lock);
    gc_blocks_used--;
    if (now - gc_peak_time >= 1.0) {
        double gone = now - gc_peak_time;
        gc_blocks_peak >>= gone >= 63 ? 63 : (int)gone;   /* halved per second */
        gc_peak_time = now;
    }
    if (gc_blocks_peak < gc_blocks_used) gc_blocks_peak = gc_blocks_used;
    size_t room = gc_blocks_peak - gc_blocks_used;
    if (keep && gc_pool_count < room) {
        *(void **)p = gc_pool;
        gc_pool = p;
        gc_pool_count++;
        p = NULL;
    }
    while (gc_pool_count > room) {
        void *b = gc_pool;
        gc_pool = *(void **)b;
        gc_pool_count--;
        *(void **)b = spare;
        spare = b;
    }
    pthread_mutex_unlock(&gc_pool_lock);
    if (p) gc_block_system_free(p);
    while (spare) {
        void *next = *(void **)spare;
        gc_block_system_free(spare);
        spare = next;
    }
}

/* NULL when the system has no memory for it. */
static GCBlock* gc_block_new(void) {
    GCBlock *b = gc_block_os_alloc();
    if (!b) return NULL;
    b->size = GC_BLOCK_DATA_SIZE;
    b->used = 0;
    b->bump = 0;
    b->limit = b->size;
    b->live_count = 0;
    memset(b->starts, 0, sizeof(b->starts));
    memset(b->marks, 0, sizeof(b->marks));
    memset(b->finals, 0, sizeof(b->finals));
    memset(b->lines, 0, sizeof(b->lines));
    b->next = glow_heap->block_list;
    glow_heap->block_list = b;
    addr_index_insert(&glow_heap->block_index, (uintptr_t)b);
    if (glow_heap->block_index.count > glow_heap->stats.peak_blocks) glow_heap->stats.peak_blocks = glow_heap->block_index.count;
    gc_update_heap_bounds();
    return b;
}

/* Line l of b if its bit is `set`, else the next line at or after l whose
   bit is, or n when there is none below n. */
static size_t gc_line_find(const GCBlock *b, size_t l, size_t n, int set) {
    while (l < n) {
        uint64_t w = set ? b->lines[l / 64] : ~b->lines[l / 64];
        w &= ~(uint64_t)0 << (l % 64);
        if (w) {
            size_t r = (l & ~(size_t)63) + (size_t)gc_lowest_bit(w);
            return r < n ? r : n;
        }
        l = (l & ~(size_t)63) + 64;
    }
    return n;
}

/* Set the line bits of [off, off + sz) of b's data. */
static inline void gc_block_mark_lines(GCBlock *b, size_t off, size_t sz) {
    size_t first = off / GC_LINE, last = (off + sz - 1) / GC_LINE;
    size_t fw = first / 64, lw = last / 64;
    uint64_t fm = ~(uint64_t)0 << (first % 64), lm = ~(uint64_t)0 >> (63 - last % 64);
    if (fw == lw) { b->lines[fw] |= fm & lm; return; }
    b->lines[fw] |= fm;
    for (size_t w = fw + 1; w < lw; w++) b->lines[w] = ~(uint64_t)0;
    b->lines[lw] |= lm;
}

/* Make [bump, limit) the next run of free lines of b after the current run
   that holds sz bytes. Only the bitmap is read, never the objects. A run
   too small for sz is passed over until the next collection, except the
   free tail, which stays the current run for smaller objects. When the
   current run is the tail (it reaches the end of the block, as in a block
   not swept since it was made), there is no run after it: the tail serves
   sz if it can. */
static int gc_block_next_hole(GCBlock *b, size_t sz) {
    if (b->limit >= b->size) return b->size - b->bump >= sz;
    size_t n = (b->size + GC_LINE - 1) / GC_LINE, l = b->limit / GC_LINE;
    while ((l = gc_line_find(b, l, n, 0)) < n) {
        size_t e = gc_line_find(b, l, n, 1);
        size_t start = l * GC_LINE, end = e * GC_LINE < b->size ? e * GC_LINE : b->size;
        if (end - start >= sz || end == b->size) {
            b->bump = start;
            b->limit = end;
            return end - start >= sz;
        }
        l = e;
    }
    b->bump = b->limit = b->size;
    return 0;
}

/* The current block if it has room for sz bytes, else the next block not
   yet searched since the last collection that has, else a new block. When the
   system has none left, dead objects are freed first. */
static GCBlock* gc_block_find_fit(size_t sz) {
    for (int collected = 0;; collected = 1) {
        GCBlock *b = glow_heap->current_block;
        if (b && gc_block_next_hole(b, sz)) return b;
        while ((b = glow_heap->alloc_scan)) {
            glow_heap->alloc_scan = b->next;
            if (gc_block_next_hole(b, sz)) return b;
        }
        if ((b = gc_block_new())) return b;
        if (collected || !gc_make_room()) { fprintf(stderr, "Fatal: out of memory allocating GC block\n"); abort(); }
    }
}

/* Blocks with nothing live after a sweep go to the shared pool (see
   gc_block_os_free), where this heap or another one, such as a worker's
   transfer heap, picks them up again. */
static void gc_reclaim_empty_blocks(void) {
    GCBlock **pp = &glow_heap->block_list;
    int changed = 0;
    size_t footprint = 0;
    for (GCObject *o = glow_heap->large_objects; o; o = o->next) footprint += o->sz;
    while (*pp) {
        GCBlock *b = *pp;
        if (b->live_count) footprint += b->used;
        if (b->live_count == 0) {
            if (b == glow_heap->current_block) glow_heap->current_block = NULL;
            *pp = b->next;
            addr_index_remove(&glow_heap->block_index, (uintptr_t)b);
            gc_block_os_free(b, 1);
            changed = 1;
        } else {
            pp = &b->next;
        }
    }
    if (!glow_heap->current_block && glow_heap->block_list) glow_heap->current_block = glow_heap->block_list;
    glow_heap->alloc_scan = glow_heap->block_list;
    if (changed) gc_update_heap_bounds();
    glow_heap->footprint = footprint;
}


static void grey_push_raw(GCObject *obj) {
    if (glow_heap->grey_count >= glow_heap->grey_capacity) {
        glow_heap->grey_capacity = glow_heap->grey_capacity < 256 ? 256 : glow_heap->grey_capacity * 2;
        glow_heap->grey_stack = glow_must(realloc(glow_heap->grey_stack, glow_heap->grey_capacity * sizeof(GCObject*)));
    }
    glow_heap->grey_stack[glow_heap->grey_count++] = obj;
}

/* Mark obj live in this collection and queue it for tracing. A block
   object also gets its bit in the block's marks bitmap, which is what the
   sweep reads. (The bounds check only guards against a stray pointer: a
   real block is always inside the heap.) */
static void gc_verify_visit(GCObject *obj);
static inline void push_grey(GCObject *obj) {
    if (!obj) return;
    if (__builtin_expect(glow_heap->verifying, 0)) { gc_verify_visit(obj); return; }
    /* A minor collection takes old objects as live; the young objects they
       point to are reached through the remembered set. */
    if (glow_heap->minor && obj->generation) return;
    int marked = 0;
    if (obj->is_block_allocated) {
        GCBlock *b = (GCBlock*)obj->block_ptr;
        if ((uintptr_t)b >= glow_heap->lo && (uintptr_t)b < glow_heap->hi) {
            size_t g = (size_t)((char*)obj - b->data) / GC_GRANULE;
            if (g < GC_BITMAP_WORDS * 64) {
                uint64_t bit = (uint64_t)1 << (g % 64), *w = &b->marks[g / 64];
                if (*w & bit) { if (!obj->generation) glow_heap->young_child = 1; return; }
                *w |= bit;
                gc_block_mark_lines(b, g * GC_GRANULE, obj->sz);
                marked = 1;
            }
        }
    }
    if (!marked) {
        if (obj->marked == glow_heap->epoch) { if (!obj->generation) glow_heap->young_child = 1; return; }
        obj->marked = glow_heap->epoch;
    }
    if (glow_heap->minor && !obj->age) {
        /* First survival: young one more time. */
        obj->age = 1;
        glow_heap->young_child = 1;
        if (marked) gc_aged_push(obj);
        glow_heap->aged_bytes += obj->sz;
    } else {
        obj->generation = (unsigned char)gc_generational;   /* old from now on */
        /* Its field dict too: stores into it check the dict's own header. */
        if (obj->type == OBJ_INSTANCE) ((Instance*)obj)->fields.obj.generation = obj->generation;
    }
    glow_heap->live_bytes += obj->sz;
    /* Strings and big ints refer to nothing, so tracing them does nothing:
       leave them off the grey stack. Popping them later touched each one a
       second time, usually after it had left the cache (a list of a
       million strings pushes them all before popping any). */
    if (obj->type == OBJ_STRING || obj->type == OBJ_BIGINT) return;
    grey_push_raw(obj);
}
static void push_grey_fn(GCObject *obj) { push_grey(obj); }

static inline void gc_mark_value(Value v) {
    if (value_is_heap_ref(v)) push_grey((GCObject*)(uintptr_t)(v & MASK_PAYLOAD));
}

/* A dict's (or instance's) keys are string objects. */
static inline void gc_mark_dict_keys(Dict *d) {
    for (int i = 0; i < d->used; i++)
        if (GET_TYPE(d->keys[i]) == VAL_STRING) gc_mark_value(d->keys[i]);
}

/* Root slots (VM registers, globals) can hold stale or non-heap payloads, so
   only mark them when they really point at the start of a live object. */
static void gc_mark_root_checked(Value v) {
    if (!value_is_heap_ref(v)) return;
    uintptr_t p = (uintptr_t)(v & MASK_PAYLOAD);
    GCObject *o = gc_find_object(p);
    if (o && (uintptr_t)o == p) push_grey(o);
}

/* Ask for v's header ahead of marking it: the items of a big list or dict
   are scattered through the heap, and marking reads each one's header. */
#if defined(__GNUC__) || defined(__clang__)
#define GC_PREFETCH_VALUE(v) do { if (value_is_heap_ref(v)) __builtin_prefetch((const void*)(uintptr_t)((v) & MASK_PAYLOAD)); } while (0)
#else
#define GC_PREFETCH_VALUE(v) ((void)0)
#endif
#define GC_PREFETCH_AHEAD 8

#define mark_value gc_mark_value
#define mark_obj push_grey
static void gc_trace_object(GCObject *obj) {
    switch (obj->type) {
        case OBJ_LIST: {
            List *l = (List*)obj;
            int n = l->size;
            const Value *v = l->items;
            for (int i = 0; i < n; i++) {
                /* Whole numbers refer to nothing: pass over four of them at a time. */
                while (i + 4 <= n && !(((v[i] ^ MASK_NAN) | (v[i + 1] ^ MASK_NAN) | (v[i + 2] ^ MASK_NAN) | (v[i + 3] ^ MASK_NAN)) >> 48)) i += 4;
                if (i == n) break;
                if (i + GC_PREFETCH_AHEAD < n) GC_PREFETCH_VALUE(v[i + GC_PREFETCH_AHEAD]);
                mark_value(v[i]);
            }
            break;
        }
        case OBJ_ITERATOR: { Iterator *it = (Iterator*)obj; mark_value(it->iterable); break; }
        case OBJ_GENERATOR: {
            /* Its body, and the registers of a paused body (stale ones while
               it runs: the live values are then on the VM stack). */
            Generator *g = (Generator*)obj;
            mark_value(g->body);
            for (int i = 0; i < g->nregs; i++) mark_value(g->regs[i]);
            break;
        }
        case OBJ_SET: {
            GlowSet *s = (GlowSet*)obj;
            for (int i = 0; i < s->used; i++) {
                if (i + GC_PREFETCH_AHEAD < s->used) GC_PREFETCH_VALUE(s->entries[i + GC_PREFETCH_AHEAD].item);
                mark_value(s->entries[i].item);
            }
            break;
        }
        case OBJ_DICT: {
            Dict *d = (Dict*)obj;
            for (int i=0; i<d->capacity; i++) {
                if (i + GC_PREFETCH_AHEAD < d->capacity) GC_PREFETCH_VALUE(d->values[i + GC_PREFETCH_AHEAD]);
                if (GET_TYPE(d->keys[i]) != VAL_NONE) { mark_value(d->values[i]); }
            }
            gc_mark_dict_keys(d);
            break;
        }
        case OBJ_COUNTER: case OBJ_SQLITE_ITER: break;
        case OBJ_SQLITE_HANDLE: break;
        case OBJ_LOCK: case OBJ_TCP: break;
        case OBJ_BIGINT: break;
        case OBJ_CLASS: {
            Class *c = (Class*)obj;
            mark_obj((GCObject*)c->parent);
            mark_obj((GCObject*)c->methods);
            mark_obj((GCObject*)c->root_shape);
            mark_obj((GCObject*)c->stable_shape);
            break;
        }
        case OBJ_SHAPE: {
            Shape *s = (Shape*)obj;
            mark_obj((GCObject*)s->parent);
            mark_obj((GCObject*)s->transitions);
            break;
        }
        case OBJ_TRAIT: {
            Trait *t = (Trait*)obj;
            mark_obj((GCObject*)t->methods);
            break;
        }
        case OBJ_INSTANCE: {
            Instance *ins = (Instance*)obj;
            mark_obj((GCObject*)ins->klass);
            Dict *d = &ins->fields;
            for (int i = 0; i < d->used; i++) if (GET_TYPE(d->keys[i]) != VAL_NONE) mark_value(d->values[i]);
            gc_mark_dict_keys(d);
            break;
        }
        case OBJ_BOUND_METHOD: { BoundMethod *bm = (BoundMethod*)obj; mark_value(bm->instance); break; }
        case OBJ_CLOSURE: {
            Closure *c = (Closure*)obj;
            if (c->captured_values) for (int i = 0; i < c->captured_count; i++) mark_value(c->captured_values[i]);
            break;
        }
        case OBJ_ROPE: {
            RopeNode *rn = (RopeNode*)obj;
            if (rn->is_leaf) mark_value(rn->leaf.flat_string);
            else {
                mark_obj((GCObject*)rn->internal.left);
                mark_obj((GCObject*)rn->internal.right);
            }
            break;
        }
        case OBJ_PACKED_ARRAY: {
            PackedArray *pa = (PackedArray*)obj;
            if (pa->is_view && pa->base) mark_obj((GCObject*)pa->base);
            break;
        }
        case OBJ_BUFFER: mark_obj((GCObject*)((GlowBuffer*)obj)->owner); break;
        case OBJ_STRING_BUILDER: break;
        default: break;
    }
}
#undef mark_value
#undef mark_obj

static void process_grey_stack(void) {
    if (!glow_heap->minor) {
        while (glow_heap->grey_count > 0) gc_trace_object(glow_heap->grey_stack[--glow_heap->grey_count]);
        return;
    }
    while (glow_heap->grey_count > 0) {
        GCObject *obj = glow_heap->grey_stack[--glow_heap->grey_count];
        glow_heap->young_child = 0;
        gc_trace_object(obj);
        /* Made old just now, still pointing to a young object. */
        if (glow_heap->young_child && obj->generation) {
            if (obj->type == OBJ_LIST) ((List*)obj)->dirty_from = 0;
            gc_remset_keep(obj);
        }
    }
}

static void gc_free_object_payload(GCObject *unmarked) {
    if (unmarked->type == OBJ_LIST) list_free_storage((List*)unmarked);
    else if (unmarked->type == OBJ_DICT) dict_free_storage((Dict*)unmarked);
    else if (unmarked->type == OBJ_SET) free(((GlowSet*)unmarked)->entries);
    else if (unmarked->type == OBJ_GENERATOR) { free(((Generator*)unmarked)->regs); }
    else if (unmarked->type == OBJ_LOCK) glow_lock_destroy((GlowLock*)unmarked);
    else if (unmarked->type == OBJ_TCP) glow_tcp_destroy((GlowTcp*)unmarked);
    else if (unmarked->type == OBJ_BUFFER) glow_buffer_free((GlowBuffer*)unmarked);
    else if (unmarked->type == OBJ_SQLITE_ITER) { if (((SQLiteIter*)unmarked)->stmt) sqlite3_finalize(((SQLiteIter*)unmarked)->stmt); }
    /* close_v2: the handle and its query iterators may be swept in any order. */
    else if (unmarked->type == OBJ_SQLITE_HANDLE) { if (((SQLiteHandle*)unmarked)->db) sqlite3_close_v2(((SQLiteHandle*)unmarked)->db); }
    else if (unmarked->type == OBJ_INSTANCE) dict_free_storage(&((Instance*)unmarked)->fields);
    else if (unmarked->type == OBJ_CLASS) free((char*)((Class*)unmarked)->name);
    else if (unmarked->type == OBJ_TRAIT) free((char*)((Trait*)unmarked)->name);
    else if (unmarked->type == OBJ_PACKED_ARRAY) { if (!((PackedArray*)unmarked)->is_view) tensor_free(((PackedArray*)unmarked)->data, ((PackedArray*)unmarked)->capacity * (((PackedArray*)unmarked)->type == PACKED_FLOAT64 ? sizeof(double) : sizeof(int64_t)), ((PackedArray*)unmarked)->device); }
    else if (unmarked->type == OBJ_STRING_BUILDER) free(((StringBuilder*)unmarked)->buffer);
    else if (unmarked->type == OBJ_NATIVE_FUNC) { NativeFunc *nf = (NativeFunc*)unmarked; if (nf->finalize) nf->finalize(nf->data); }
    else if (unmarked->type == OBJ_CLOSURE) {
        Closure *c = (Closure*)unmarked;
        if (c->own_names) free(c->captured_names);
        if (c->captured_values) free(c->captured_values);
    }
}

/* Types whose objects always own memory outside the heap. Lists, dicts and
   instances only do once their storage outgrows the inline slots, and
   buffers only when they use a BufferMemory, which gc_note_external_storage records. */
static inline int gc_type_always_final(ObjType t) {
    switch (t) {
        case OBJ_CLASS: case OBJ_TRAIT: case OBJ_PACKED_ARRAY: case OBJ_STRING_BUILDER:
        case OBJ_NATIVE_FUNC: case OBJ_CLOSURE: case OBJ_SQLITE_ITER: case OBJ_SQLITE_HANDLE:
        case OBJ_GENERATOR: case OBJ_LOCK: case OBJ_TCP:
            return 1;
        default:
            return 0;
    }
}

void gc_note_external_storage(GCObject *o) {
    if (o && o->embedded) o = (GCObject*)o->block_ptr;
    if (!o || !o->is_block_allocated) return;  /* large objects are always swept one by one */
    GCBlock *b = (GCBlock*)o->block_ptr;
    if ((uintptr_t)b < glow_heap->lo || (uintptr_t)b >= glow_heap->hi) return;
    gc_block_set_final(b, o);
}

/* GLOWLANG_GC_STRESS: every dead object the sweep skips must really own
   nothing outside the heap (a missed gc_note_external_storage call would
   leak memory). */
static void gc_check_skipped(GCObject *o) {
    int owns = 0;
    switch (o->type) {
        case OBJ_LIST: { List *l = (List*)o; owns = l->items && (void*)l->items != (void*)(l + 1); break; }
        case OBJ_DICT: { Dict *d = (Dict*)o; owns = d->keys && (void*)d->keys != (void*)(d + 1); break; }
        case OBJ_INSTANCE: { Dict *d = &((Instance*)o)->fields; owns = d->keys && (void*)d->keys != (void*)(d + 1); break; }
        case OBJ_SET: owns = ((GlowSet*)o)->entries != NULL; break;
        case OBJ_BUFFER: owns = ((GlowBuffer*)o)->memory != 0; break;
        default: owns = gc_type_always_final((ObjType)o->type); break;
    }
    if (owns) {
        fprintf(stderr, "GC: a dead object (type %d) owns memory the sweep would not free\n", o->type);
        abort();
    }
}

/* Sweep every block by its bitmaps: dead = started & not marked. Only dead
   objects with a finals bit are read (to free what they own); the rest of
   the garbage is dropped by clearing bits. The block's free lines are then
   searched again from its start. */
static void gc_sweep_blocks(void) {
    for (GCBlock *b = glow_heap->block_list; b; b = b->next) {
        size_t words = (b->used / GC_GRANULE + 63) / 64;
        size_t live = 0;
        for (size_t w = 0; w < words; w++) {
            uint64_t m = b->marks[w];
            uint64_t dead = b->starts[w] & ~m;
            if (dead) {
                uint64_t fin = dead & b->finals[w];
                while (fin) {
                    int bit = gc_lowest_bit(fin);
                    fin &= fin - 1;
                    gc_free_object_payload((GCObject*)(b->data + (w * 64 + (size_t)bit) * GC_GRANULE));
                }
                if (gc_stress) {
                    uint64_t rest = dead & ~b->finals[w];
                    while (rest) {
                        int bit = gc_lowest_bit(rest);
                        rest &= rest - 1;
                        gc_check_skipped((GCObject*)(b->data + (w * 64 + (size_t)bit) * GC_GRANULE));
                    }
                    /* Overwrite every dead object, so that anything still
                       using one (a value the collector could not see) fails
                       at once instead of reading stale contents. Without
                       this, such a bug only shows when the space is reused. */
                    uint64_t all = dead;
                    while (all) {
                        int bit = gc_lowest_bit(all);
                        all &= all - 1;
                        GCObject *o = (GCObject*)(b->data + (w * 64 + (size_t)bit) * GC_GRANULE);
                        memset(o, 0xDB, o->sz);
                    }
                }
                b->starts[w] &= m;
                b->finals[w] &= m;
                if (gc_stats) glow_heap->stats.freed += gc_popcount(dead);
            }
            if (m) {
                live += (size_t)gc_popcount(m);
            }
        }
        b->live_count = live;
        b->bump = b->limit = 0;
        if (gc_stats) glow_heap->stats.kept += (long long)live;
    }
}

static void gc_sweep_large(int major) {
    GCObject **p = &glow_heap->large_objects;
    while (*p) {
        GCObject *obj = *p;
        if (obj->marked != glow_heap->epoch && (major || !obj->generation)) {
            *p = obj->next;
            gc_free_object_payload(obj);
            addr_index_remove(&glow_heap->large_index, (uintptr_t)obj);
            free(obj);
            if (gc_stats) glow_heap->stats.freed++;
        } else {
            if (gc_stats) glow_heap->stats.kept++;
            p = &obj->next;
        }
    }
    gc_update_heap_bounds();
}

/* ---- Conservative native-stack scanning ---- */
GC_NO_SANITIZE static void gc_scan_words(const void *lo, const void *hi, void (*mark_obj)(GCObject*)) {
    uintptr_t a = ((uintptr_t)lo + (sizeof(uintptr_t) - 1)) & ~(uintptr_t)(sizeof(uintptr_t) - 1);
    uintptr_t end = (uintptr_t)hi;
    for (; a + sizeof(uintptr_t) <= end; a += sizeof(uintptr_t)) {
        uintptr_t w = *(const uintptr_t*)a;
        GCObject *o = gc_find_object(w);
        if (!o && !IS_FLOAT_BITS(w)) o = gc_find_object((uintptr_t)(w & MASK_PAYLOAD));
        if (o) mark_obj(o);
    }
}

static void gc_scan_native_stacks(void *current_lo, void (*mark_obj)(GCObject*)) {
    for (ThreadStack *s = glow_vm->threads.stacks; s; s = s->next) {
        GlowThreadCtx *ctx = s->ctx;
        if (!ctx || !ctx->stack_hi) continue;
        if (ctx == &glow_thread_ctx) {
            if ((char*)current_lo < (char*)ctx->stack_hi) gc_scan_words(current_lo, ctx->stack_hi, mark_obj);
        } else {
            void *lo = ctx->stack_lo;
            if (lo && (char*)lo < (char*)ctx->stack_hi) gc_scan_words(lo, ctx->stack_hi, mark_obj);
            gc_scan_words(&ctx->regs, (char*)&ctx->regs + sizeof(ctx->regs), mark_obj);
        }
    }
}

static void gc_mark_precise_roots(void (*mark_root)(Value)) {
    for (int i=0; i<glow_vm->globals.count; i++) mark_root(glow_vm->globals.values[i]);
    if (glow_vm->last_class) mark_root(value_class(glow_vm->last_class));
    if (glow_vm->last_trait) mark_root(value_trait(glow_vm->last_trait));
    for (int i = 0; i < glow_heap->const_roots_len; i++) mark_root(glow_heap->const_roots[i]);
    for (int i = 0; i < glow_heap->gen_pending_count; i++) mark_root(make_value(VAL_OBJECT, (uintptr_t)glow_heap->gen_pending[i]));
    gc_mark_pending_spawn_roots(mark_root);
    for (ThreadStack *s = glow_vm->threads.stacks; s; s = s->next) {
        Value *stk = *s->vm_stack_ptr;
        int stk_sp = *s->top_ptr;
        if (stk) {
            int lim = stk_sp + 65536;
            if (lim > vm_stack_size) lim = vm_stack_size;
            for (int j=0; j<lim; j++) mark_root(stk[j]);
        }
        mark_root(*s->pending_exc_ptr);
        if (s->ctx && s->ctx->closure) mark_root(make_value(VAL_OBJECT, (uintptr_t)s->ctx->closure));
        /* A lambda called where it is written has no other reference while a
           function it calls runs. */
        VMFrame *frames = *s->frames_ptr;
        for (int i = 0; i < *s->frames_used_ptr; i++)
            if (frames[i].closure) mark_root(make_value(VAL_OBJECT, (uintptr_t)frames[i].closure));
    }
}

/* After a collection: the next one starts once GC_MIN_THRESHOLD or
   GC_SMALL_NURSERY more bytes (the nursery) have been allocated, or,
   collecting only fully, once the heap has doubled. */
static void gc_set_next_threshold(void) {
    glow_heap->allocated_at_last_gc = glow_heap->allocated;
    glow_heap->outside_limit = glow_heap->outside + (glow_heap->outside > GC_OUTSIDE ? glow_heap->outside : GC_OUTSIDE);
    if (gc_stress) { glow_heap->threshold = glow_heap->allocated + 64 * 1024; return; }
    if (gc_generational) {
        size_t alive = glow_heap->allocated + glow_heap->external + (size_t)vm_stack_top * sizeof(Value);
        glow_heap->threshold = glow_heap->allocated + (alive <= GC_LITTLE ? GC_SMALL_NURSERY : GC_MIN_THRESHOLD);
        return;
    }
    size_t next_threshold = glow_heap->allocated * 2;
    if (next_threshold < GC_MIN_THRESHOLD) next_threshold = GC_MIN_THRESHOLD;
    glow_heap->threshold = next_threshold;
}

/* ---- GLOW_GC_VERIFY: after a minor collection, walk everything reachable
   and stop at any young object the collection did not mark (it would be
   freed while in use): the old object pointing to it was written to
   without gc_write_barrier. Slow; for finding missing barriers. */
static const char *gc_obj_type_name(int t) {
    static const char *names[] = { "string", "rope", "list", "dict", "closure", "class", "instance",
        "bound method", "shape", "trait", "native function", "packed array", "iterator",
        "string builder", "big int", "sqlite iterator", "sqlite handle", "set" };
    return t >= 0 && t < (int)(sizeof names / sizeof names[0]) ? names[t] : "object";
}
static int gcv_insert(GCObject *o) {
    if (glow_heap->gcv_count * 2 >= glow_heap->gcv_cap) {
        size_t ncap = glow_heap->gcv_cap ? glow_heap->gcv_cap * 2 : 1 << 16;
        GCObject **n = calloc(ncap, sizeof(GCObject*));
        for (size_t i = 0; i < glow_heap->gcv_cap; i++) {
            if (!glow_heap->gcv_seen[i]) continue;
            size_t h = ((uintptr_t)glow_heap->gcv_seen[i] >> 3) & (ncap - 1);
            while (n[h]) h = (h + 1) & (ncap - 1);
            n[h] = glow_heap->gcv_seen[i];
        }
        free(glow_heap->gcv_seen); glow_heap->gcv_seen = n; glow_heap->gcv_cap = ncap;
    }
    size_t h = ((uintptr_t)o >> 3) & (glow_heap->gcv_cap - 1);
    while (glow_heap->gcv_seen[h]) { if (glow_heap->gcv_seen[h] == o) return 0; h = (h + 1) & (glow_heap->gcv_cap - 1); }
    glow_heap->gcv_seen[h] = o; glow_heap->gcv_count++;
    return 1;
}
static int gc_marked_now(GCObject *o) {
    if (o->generation) return 1;
    if (o->is_block_allocated) {
        GCBlock *b = (GCBlock*)o->block_ptr;
        size_t g = (size_t)((char*)o - b->data) / GC_GRANULE;
        return (b->marks[g / 64] >> (g % 64)) & 1;
    }
    return o->marked == glow_heap->epoch;
}
/* After marking: registered generators nothing reaches. One that still
   needs closing is marked (with all it holds) and queued; the others are
   dropped from the list, as the sweep is about to free them. A minor
   collection takes old generators as live. */
static int gc_live_after_mark(GCObject *o, int major) {
    if (!major && o->generation) return 1;
    if (o->is_block_allocated) {
        GCBlock *b = (GCBlock*)o->block_ptr;
        size_t g = (size_t)((char*)o - b->data) / GC_GRANULE;
        return (b->marks[g / 64] >> (g % 64)) & 1;
    }
    return o->marked == glow_heap->epoch;
}
static void gc_rescue_generators(int major) {
    int keep = 0, rescued = 0;
    for (int i = 0; i < glow_heap->gen_reg_len; i++) {
        Generator *g = glow_heap->gen_reg[i];
        if (gc_live_after_mark((GCObject*)g, major)) {
            /* Still reachable: keep it listed while it may need closing. */
            if (g->state == GEN_DONE) g->registered = 0;
            else glow_heap->gen_reg[keep++] = g;
            continue;
        }
        g->registered = 0;
        if (glow_gen_needs_close(g)) {
            push_grey((GCObject*)g);
            gc_gen_pending_add(g);
            rescued = 1;
        }
    }
    glow_heap->gen_reg_len = keep;
    if (rescued) process_grey_stack();
}

static void gc_verify_visit(GCObject *obj) {
    GCObject *p = glow_heap->gcv_parent;
    if (p && p->generation && !obj->generation && !p->in_remembered_set &&
        !(p->type == OBJ_INSTANCE && ((Instance*)p)->fields.obj.in_remembered_set)) {
        fprintf(stderr, "GC verify: the old %s (%p) points to the young %s (%p) but is not in the remembered set.\n",
                gc_obj_type_name(p->type), (void*)p, gc_obj_type_name(obj->type), (void*)obj);
        abort();
    }
    if (!gcv_insert(obj)) return;
    if (!gc_marked_now(obj)) {
        fprintf(stderr, "GC verify: a young %s (%p) is reachable from %s %s (%p) but a minor collection did not mark it.\n"
                "The store that put it there missed gc_write_barrier.\n",
                gc_obj_type_name(obj->type), (void*)obj, p ? "the" : "a",
                p ? gc_obj_type_name(p->type) : "root", (void*)p);
        abort();
    }
    if (glow_heap->gcv_len == glow_heap->gcv_stack_cap) {
        glow_heap->gcv_stack_cap = glow_heap->gcv_stack_cap ? glow_heap->gcv_stack_cap * 2 : 4096;
        glow_heap->gcv_stack = glow_must(realloc(glow_heap->gcv_stack, sizeof(GCObject*) * glow_heap->gcv_stack_cap));
    }
    glow_heap->gcv_stack[glow_heap->gcv_len++] = obj;
}
/* marker: where the collection began to scan this thread's stack. Below it lie
   only leftovers of the collector's own calls. */
static void gc_verify_minor(char *marker) {
    glow_heap->verifying = 1;
    glow_heap->gcv_count = 0; if (glow_heap->gcv_seen) memset(glow_heap->gcv_seen, 0, sizeof(GCObject*) * glow_heap->gcv_cap);
    glow_heap->gcv_len = 0; glow_heap->gcv_parent = NULL;
    gc_mark_precise_roots(gc_mark_root_checked);
    gc_scan_native_stacks(marker, push_grey_fn);
    while (glow_heap->gcv_len > 0) {
        GCObject *o = glow_heap->gcv_stack[--glow_heap->gcv_len];
        glow_heap->gcv_parent = o;
        /* A remembered list is rescanned only from dirty_from. */
        if (o->type == OBJ_LIST && o->generation && o->in_remembered_set) {
            List *l = (List*)o;
            for (int j = 0; j < l->dirty_from && j < l->size; j++) {
                Value v = l->items[j];
                if (value_is_heap_ref(v) && !((GCObject*)(uintptr_t)(v & MASK_PAYLOAD))->generation) {
                    fprintf(stderr, "GC verify: the old list %p holds a young object at index %d, below where it is rescanned (%d).\n",
                            (void*)l, j, l->dirty_from);
                    abort();
                }
            }
        }
        gc_trace_object(o);
    }
    glow_heap->gcv_parent = NULL;
    glow_heap->verifying = 0;
}

/* Mark what the remembered set's old objects point to (a minor
   collection), keeping those that still point to a young object. A list
   keeps its dirty_from: its young items are all at or after it. */
static void gc_mark_remembered(void) {
    for (int i = 0; i < glow_heap->remset_len; i++) {
        GCObject *o = glow_heap->remset[i];
        glow_heap->young_child = 0;
        if (o->type == OBJ_LIST) {
            List *l = (List*)o;
            int from = l->dirty_from < 0 ? 0 : l->dirty_from;
            for (int j = from; j < l->size; j++) gc_mark_value(l->items[j]);
        } else {
            gc_trace_object(o);
        }
        if (glow_heap->young_child) gc_remset_keep(o);
    }
}
static void gc_clear_remembered(void) {
    for (int i = 0; i < glow_heap->remset_len; i++) glow_heap->remset[i]->in_remembered_set = 0;
    glow_heap->remset_len = 0;
}
/* After a minor collection's marking: the kept objects are the set. */
static void gc_remset_rebuild(void) {
    gc_clear_remembered();
    GCObject **t = glow_heap->remset; int tc = glow_heap->remset_cap;
    glow_heap->remset = glow_heap->remset_next; glow_heap->remset_cap = glow_heap->remset_next_cap; glow_heap->remset_len = glow_heap->remset_next_len;
    glow_heap->remset_next = t; glow_heap->remset_next_cap = tc; glow_heap->remset_next_len = 0;
    for (int i = 0; i < glow_heap->remset_len; i++) glow_heap->remset[i]->in_remembered_set = 1;
}
/* After the sweep: objects that survived their first minor collection lose
   their mark bits again (a set bit means old). */
static void gc_unmark_aged(void) {
    for (size_t i = 0; i < glow_heap->aged_len; i++) {
        GCObject *o = glow_heap->aged[i];
        GCBlock *b = (GCBlock*)o->block_ptr;
        size_t g = (size_t)((char*)o - b->data) / GC_GRANULE;
        b->marks[g / 64] &= ~((uint64_t)1 << (g % 64));
    }
    glow_heap->aged_len = 0;
}

GC_NOINLINE static void gc_collect_impl(int major) {
    double t0 = gc_stats ? glow_monotonic_s() : 0, t1 = 0, t2 = 0;
    /* A new number for this collection (large objects compare against it). */
    glow_heap->epoch = glow_heap->epoch >= 254 ? 1 : (unsigned char)(glow_heap->epoch + 1);
    glow_heap->live_bytes = 0;
    glow_heap->aged_bytes = 0;
    if (major) {
        /* Start from nothing marked: clear the sticky marks and line bits,
           the large objects' numbers (one could equal this epoch after
           wrapping), and forget the remembered set, which a full trace does
           not need. */
        for (GCBlock *b = glow_heap->block_list; b; b = b->next) {
            size_t words = (b->used / GC_GRANULE + 63) / 64;
            memset(b->marks, 0, words * sizeof(uint64_t));
            memset(b->lines, 0, sizeof(b->lines));
        }
        for (GCObject *o = glow_heap->large_objects; o; o = o->next) o->marked = 0;
        gc_clear_remembered();
    }
    glow_heap->minor = !major;
    char *stack_marker = GLOW_STACK_POS();
    gc_mark_precise_roots(gc_mark_root_checked);
    gc_scan_native_stacks(stack_marker, push_grey_fn);
    if (!major) gc_mark_remembered();
    if (gc_stats) t1 = glow_monotonic_s();
    process_grey_stack();
    if (glow_heap->gen_reg_len) gc_rescue_generators(major);
    glow_heap->minor = 0;
    if (gc_stats) t2 = glow_monotonic_s();
    if (major) gc_clear_remembered(); else gc_remset_rebuild();
    if (!major && gc_verify) gc_verify_minor(stack_marker);

    gc_sweep_blocks();
    gc_unmark_aged();
    gc_sweep_large(major);
    glow_heap->str_cursor[0].g = glow_heap->str_cursor[1].g = NULL;
    gc_reclaim_empty_blocks();
    if (major) {
        glow_heap->old_bytes = glow_heap->live_bytes;
        /* The next major once the footprint doubles the live data (and grows
           by half from now, so a fragmented heap does not collect fully
           every time). */
        size_t fp = glow_heap->footprint + glow_heap->external;
        size_t next = (glow_heap->old_bytes + glow_heap->external) * 2;
        if (next < fp + fp / 2) next = fp + fp / 2;
        glow_heap->major_threshold = next > GC_MIN_THRESHOLD ? next : GC_MIN_THRESHOLD;
    } else {
        glow_heap->old_bytes += glow_heap->live_bytes - glow_heap->aged_bytes;   /* made old now */
    }
    glow_heap->allocated = glow_heap->old_bytes + glow_heap->aged_bytes;
    gc_set_next_threshold();
    glow_heap->collections++;
    if (gc_stats) {
        double t3 = glow_monotonic_s();
        double *longest = major ? &glow_heap->stats.longest_full : &glow_heap->stats.longest_minor;
        if (t3 - t0 > *longest) *longest = t3 - t0;
        if (major) glow_heap->stats.full++; else glow_heap->stats.minor++;
        glow_heap->stats.roots += t1 - t0; glow_heap->stats.mark += t2 - t1; glow_heap->stats.sweep += t3 - t2;
    }
}

static void gc_collect(int major) {
    if (glow_heap->in_collection) return;
    glow_heap->in_collection = 1;
    /* Spill callee-saved registers into this frame so the conservative scan
       of the current thread's stack sees values that only live in registers. */
    jmp_buf regs;
    setjmp(regs);
    gc_collect_impl(major);
    /* Keep `regs` observably live across the call. */
    if (((volatile char*)&regs)[0] == 0x7f && glow_heap->in_collection == 2) abort();
    glow_heap->in_collection = 0;
}

void gc_full_collect(void) { gc_collect(1); }

/* The collection gc_alloc starts: minor, unless the heap's footprint has
   doubled the live data
   since the last major one (or generations are off).
   Under GLOWLANG_GC_STRESS every fourth one is major, so both kinds run
   often. */
static void gc_collect_auto(void) {
    int major = !gc_generational || glow_heap->footprint + glow_heap->external > glow_heap->major_threshold ||
                (gc_stress && glow_heap->collections % 4 == 3);
    gc_collect(major);
}

void gc_minor_collect(void) { gc_collect_auto(); }

/* A full collection when one is due: a small object can keep much memory
   outside the heap, long before the heap itself needs a collection. */
void gc_collect_external(void) {
    if (glow_heap->external && glow_heap->footprint + glow_heap->external > glow_heap->major_threshold) gc_collect(1);
}

static int gc_nogc;   /* GLOW_NOGC: never collect */

/* A large request failed: frees the dead objects, which may hold the memory it
   needs. 0 when there can be no collection now, so trying again is no use. */
GC_NOINLINE int gc_make_room(void) {
    if (gc_nogc || glow_heap->in_collection || glow_heap->transfer) return 0;
    gc_collect(1);
    return 1;
}

/* gc_alloc and gc_alloc_or_null. Inlined into both: every object made comes
   through here. NULL when a large object cannot be had. */
GC_INLINE void* alloc_object(size_t sz, ObjType type) {
    static int gc_env_checked = 0, gc_forcefull = 0;
    if (!gc_env_checked) {
        gc_env_checked = 1;
        const char *stress = getenv("GLOWLANG_GC_STRESS");
        if (stress && strcmp(stress, "1") == 0) { gc_stress = 1; glow_heap->threshold = 64 * 1024; }
        gc_nogc = getenv("GLOW_NOGC") != NULL;
        gc_forcefull = getenv("GLOW_FORCEFULL") != NULL;
        gc_stats = getenv("GLOW_GC_STATS") != NULL;
        if (gc_stats) atexit(gc_print_stats);
        const char *gen = getenv("GLOW_GC_GENERATIONAL");
        if (gen && strcmp(gen, "0") == 0) gc_generational = 0;
        gc_verify = getenv("GLOW_GC_VERIFY") != NULL;
    }
    GlowHeap *h = glow_heap;
    if (!gc_nogc && !h->in_collection && !h->transfer) {
        if (gc_forcefull) gc_full_collect();
        else if (h->allocated > h->threshold) gc_collect_auto();
    }

    sz = (sz + (GC_GRANULE - 1)) & ~(size_t)(GC_GRANULE - 1);
    GCObject *obj = NULL;
    if (sz < GC_BLOCK_DATA_SIZE / 4) {
        GCBlock *b = h->current_block;
        if (!b || b->bump + sz > b->limit) b = h->current_block = gc_block_find_fit(sz);
        obj = (GCObject*)(b->data + b->bump);
        b->bump += sz;
        if (b->bump > b->used) b->used = b->bump;
        b->live_count++;
        memset(obj, 0, sz);
        obj->is_block_allocated = 1;
        obj->block_ptr = b;
        gc_block_set_start(b, obj);
        if (gc_type_always_final(type)) gc_block_set_final(b, obj);
    } else {
        obj = calloc(1, sz);
        if (!obj && gc_make_room()) obj = calloc(1, sz);
        if (!obj) return NULL;
        glow_advise_huge_pages(obj, sz);
        obj->is_block_allocated = 0;
        obj->block_ptr = NULL;
        obj->sz = sz;
        obj->next = h->large_objects;
        h->large_objects = obj;
        addr_index_insert(&h->large_index, (uintptr_t)obj);
        gc_update_heap_bounds();
    }
    obj->type = type; obj->sz = sz; h->allocated += sz;
    return obj;
}

void* gc_alloc(size_t sz, ObjType type) {
    void *obj = alloc_object(sz, type);
    if (!obj) { fprintf(stderr, "Fatal: out of memory (%zu bytes)\n", sz); abort(); }
    return obj;
}

void* gc_alloc_or_null(size_t sz, ObjType type) { return alloc_object(sz, type); }

/* Escape-analysed "stack" allocation is disabled: the analysis did not prove
   that every use keeps the object frame-local (method-call arguments, for
   one, were not treated as escaping), so such objects could outlive their
   frame. Everything is heap allocated; the arena API is kept for callers. */
THREAD_LOCAL char *stack_arena = NULL;
THREAD_LOCAL size_t stack_arena_used = 0;

void* gc_alloc_stack(size_t sz, ObjType type) {
    return gc_alloc(sz, type);
}

void gc_free_stack_arena_range(size_t old_used, size_t new_used) {
    (void)old_used; (void)new_used;
}


static void gc_verify_one(GCObject *curr);

/* verify_gc(): check every object in the heap for impossible states. */
Value native_verify_gc(int argc, Value *args) {
    (void)argc; (void)args;
    pthread_mutex_lock(&gc_mutex);
    for (GCBlock *b = glow_heap->block_list; b; b = b->next) {
        size_t words = (b->used / GC_GRANULE + 63) / 64;
        for (size_t w = 0; w < words; w++) {
            uint64_t bits = b->starts[w];
            while (bits) {
                int bit = gc_lowest_bit(bits);
                bits &= bits - 1;
                gc_verify_one((GCObject*)(b->data + (w * 64 + (size_t)bit) * GC_GRANULE));
            }
        }
    }
    for (GCObject *o = glow_heap->large_objects; o; o = o->next) gc_verify_one(o);
    pthread_mutex_unlock(&gc_mutex);
    return value_bool(1);
}

static void gc_verify_one(GCObject *curr) {
    {
        if (curr->type >= OBJ_TYPE_COUNT) {
            fprintf(stderr, "Heap Corruption Detected: Invalid object type %d at %p\n", curr->type, (void*)curr);
            abort();
        }
        if (curr->sz <= 0 || (curr->is_block_allocated && curr->sz > GC_BLOCK_DATA_SIZE)) {
            fprintf(stderr, "Heap Corruption Detected: Invalid size %zu for object type %d at %p\n", curr->sz, curr->type, (void*)curr);
            abort();
        }
        switch (curr->type) {
            case OBJ_LIST: {
                List *l = (List*)curr;
                if (l->items == NULL && l->capacity > 0) {
                    fprintf(stderr, "Heap Corruption Detected: NULL items for List with capacity %d at %p\n", l->capacity, (void*)curr);
                    abort();
                }
                if (l->size < 0 || l->capacity < 0 || l->size > l->capacity) {
                    fprintf(stderr, "Heap Corruption Detected: List invalid size/capacity %d/%d at %p\n", l->size, l->capacity, (void*)curr);
                    abort();
                }
                break;
            }
            case OBJ_DICT: {
                Dict *d = (Dict*)curr;
                if (d->keys == NULL && d->capacity > 0) {
                    fprintf(stderr, "Heap Corruption Detected: NULL keys for Dict at %p\n", (void*)curr);
                    abort();
                }
                if (d->values == NULL && d->capacity > 0) {
                    fprintf(stderr, "Heap Corruption Detected: NULL values for Dict at %p\n", (void*)curr);
                    abort();
                }
                if (d->size < 0 || d->capacity < 0 || d->size > d->capacity) {
                    fprintf(stderr, "Heap Corruption Detected: Dict invalid size/capacity %d/%d at %p\n", d->size, d->capacity, (void*)curr);
                    abort();
                }
                break;
            }
            case OBJ_PACKED_ARRAY: {
                PackedArray *pa = (PackedArray*)curr;
                if (pa->data == NULL && pa->capacity > 0) {
                    fprintf(stderr, "Heap Corruption Detected: NULL data for PackedArray at %p\n", (void*)curr);
                    abort();
                }
                if (pa->size < 0 || pa->capacity < 0 || pa->size > pa->capacity) {
                    fprintf(stderr, "Heap Corruption Detected: PackedArray invalid size/capacity %d/%d at %p\n", pa->size, pa->capacity, (void*)curr);
                    abort();
                }
                break;
            }
            case OBJ_STRING_BUILDER: {
                StringBuilder *sb = (StringBuilder*)curr;
                if (sb->buffer == NULL && sb->capacity > 0) {
                    fprintf(stderr, "Heap Corruption Detected: NULL buffer for StringBuilder at %p\n", (void*)curr);
                    abort();
                }
                if (sb->size < 0 || sb->capacity < 0 || sb->size >= sb->capacity) {
                    fprintf(stderr, "Heap Corruption Detected: StringBuilder invalid size/capacity %d/%d at %p\n", sb->size, sb->capacity, (void*)curr);
                    abort();
                }
                break;
            }
            case OBJ_ROPE: {
                RopeNode *rn = (RopeNode*)curr;
                if (!rn->is_leaf) {
                    if (rn->internal.left) {
                        GCObject *left_obj = (GCObject*)rn->internal.left;
                        if (left_obj->type != OBJ_STRING && left_obj->type != OBJ_ROPE) {
                            fprintf(stderr, "Heap Corruption Detected: Invalid RopeNode left child type %d at %p\n", left_obj->type, (void*)curr);
                            abort();
                        }
                    }
                    if (rn->internal.right) {
                        GCObject *right_obj = (GCObject*)rn->internal.right;
                        if (right_obj->type != OBJ_STRING && right_obj->type != OBJ_ROPE) {
                            fprintf(stderr, "Heap Corruption Detected: Invalid RopeNode right child type %d at %p\n", right_obj->type, (void*)curr);
                            abort();
                        }
                    }
                }
                break;
            }
            case OBJ_CLOSURE: {
                Closure *cl = (Closure*)curr;
                if (cl->body == NULL) {
                    fprintf(stderr, "Heap Corruption Detected: NULL body for Closure at %p\n", (void*)curr);
                    abort();
                }
                break;
            }
            default:
                break;
        }
    }
}



GlowHeap *gc_heap_new(void) {
    static const GlowHeap fresh = GC_HEAP_INIT;
    GlowHeap *h = malloc(sizeof *h);
    if (!h) return NULL;
    *h = fresh;
    if (gc_stress) h->threshold = 64 * 1024;
    return h;
}

/* Nothing in `from` was ever collected, so its objects are young and
   unmarked, its remembered set is empty, and its blocks' bitmaps hold only
   starts and finals: they join glow_heap as they are, and its allocator
   searches them for free space again (gc_block_find_fit). */
void gc_heap_adopt(GlowHeap *from) {
    GlowHeap *h = glow_heap;
    size_t used = 0;
    GCBlock *b = from->block_list;
    if (b) {
        GCBlock *last = b;
        for (;; last = last->next) {
            used += last->used;
            addr_index_insert(&h->block_index, (uintptr_t)last);
            if (!last->next) break;
        }
        last->next = h->block_list;
        h->block_list = b;
        h->alloc_scan = b;
    }
    GCObject *o = from->large_objects;
    if (o) {
        GCObject *last = o;
        for (;; last = last->next) {
            used += last->sz;
            addr_index_insert(&h->large_index, (uintptr_t)last);
            if (!last->next) break;
        }
        last->next = h->large_objects;
        h->large_objects = o;
    }
    gc_update_heap_bounds();
    h->allocated += from->allocated;
    h->footprint += used;
    h->external += from->external;
    h->outside += from->outside;
    free(from->block_index.addr);
    free(from->large_index.addr);
    free(from);
}

/* What a sweep does to a dead object, done to every object: only those
   with a finals bit own memory outside the heap. The blocks go back to the
   system, not to the pool: the heap ends because its interpreter is idle,
   and the memory it held should not stay taken. */
void gc_heap_free(void) {
    GlowHeap *h = glow_heap;
    for (GCBlock *b = h->block_list, *next; b; b = next) {
        next = b->next;
        size_t words = (b->used / GC_GRANULE + 63) / 64;
        for (size_t w = 0; w < words; w++) {
            uint64_t fin = b->starts[w] & b->finals[w];
            while (fin) {
                int bit = gc_lowest_bit(fin);
                fin &= fin - 1;
                gc_free_object_payload((GCObject*)(b->data + (w * 64 + (size_t)bit) * GC_GRANULE));
            }
        }
        gc_block_os_free(b, 0);
    }
    for (GCObject *o = h->large_objects, *next; o; o = next) {
        next = o->next;
        gc_free_object_payload(o);
        free(o);
    }
    free(h->block_index.addr);
    free(h->large_index.addr);
    free(h->remset);
    free(h->remset_next);
    free(h->aged);
    free(h->grey_stack);
    free(h->gen_reg);
    free(h->gen_pending);
    free(h->const_roots);
    free(h->gcv_seen);
    free(h->gcv_stack);
    free(h);
    glow_heap = NULL;
}
