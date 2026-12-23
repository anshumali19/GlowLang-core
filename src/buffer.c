/* buffer.c: typed buffers, for numbers a list would box one by one.

   buffer.zeros(count, dtype)      -> count zeros
   buffer.from_list(items, dtype)  -> the numbers of a list
   buffer.shared(count, dtype)     -> count zeros that workers can read in place
   fs.mmap_buffer(path, dtype)     -> the numbers of a file (process.c)
   b[i], b[i] = x, len(b), b.dtype, for each x in b
   b.slice(offset, count)          -> a view of the same memory
   b.to_list()                     -> the numbers, copied into a list

   The elements lie side by side inside the buffer's own GC object, from its
   first 64-byte boundary on. So the collector counts and frees them with the
   object, and never looks at them. Those of a shared buffer or a mapped file
   lie outside the heap, in a BufferMemory. It counts the buffer objects that
   use it, in any heap, and the last one the collector frees ends it. A slice is
   a buffer object without elements: data points into the buffer it was made
   from, which owner keeps alive.

   Every store goes through glow_buffer_put, which refuses a value the type
   cannot hold: nothing wraps around and no fraction is dropped. */
#include "glowlang.h"
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <windows.h>
#endif

#define BUFFER_ALIGN 64
/* 1 TB, or a quarter of the address space where that is less (32-bit WASM). */
#define BUFFER_MAX_BYTES ((uint64_t)(SIZE_MAX / 4) < ((uint64_t)1 << 40) ? (uint64_t)(SIZE_MAX / 4) : (uint64_t)1 << 40)

static const struct { const char *name; int size; const char *holds; } dtypes[BUF_DTYPE_COUNT] = {
    [BUF_FLOAT32] = {"float32", 4, "numbers"},
    [BUF_FLOAT16] = {"float16", 2, "numbers"},
    [BUF_INT32]   = {"int32",   4, "whole numbers from -2147483648 to 2147483647"},
    [BUF_INT8]    = {"int8",    1, "whole numbers from -128 to 127"},
    [BUF_UINT8]   = {"uint8",   1, "whole numbers from 0 to 255"},
};

static Value fail(const char *msg) {
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

const char *glow_buffer_dtype_name(BufferDtype t) { return dtypes[t].name; }
int glow_buffer_dtype_size(BufferDtype t) { return dtypes[t].size; }

/* The type whose name is the first n bytes of s, or -1. */
int glow_buffer_dtype_find(const char *s, size_t n) {
    for (int t = 0; t < BUF_DTYPE_COUNT; t++) if (strlen(dtypes[t].name) == n && memcmp(s, dtypes[t].name, n) == 0) return t;
    return -1;
}

/* ---- float16 (IEEE binary16): no C type every compiler here has ---- */

/* Rounded once, from the double, to nearest with ties to even. Going through
   float would round twice. */
static uint16_t half_from_double(double d) {
    uint16_t sign = signbit(d) ? 0x8000 : 0;
    double a = fabs(d);
    if (isnan(d)) return 0x7E00;
    if (a >= 65520.0) return sign | 0x7C00;                  /* nearer to 65536 than to 65504, the largest */
    if (a < 0x1p-14) return sign | (uint16_t)rint(a * 0x1p24);   /* subnormal: counts of 2^-24 */
    int e;
    double m = frexp(a, &e);                                 /* a = m * 2^e, 0.5 <= m < 1 */
    /* 11 bits of m; rounding up to 2048 carries into the exponent. */
    return sign | (uint16_t)(((e + 14) << 10) + ((int)rint(m * 2048.0) - 1024));
}

double glow_half_to_double(uint16_t h) {
    int e = (h >> 10) & 31, f = h & 1023;
    double a = e == 0 ? ldexp(f, -24) : e == 31 ? (f ? (double)NAN : (double)INFINITY) : ldexp(1024 + f, e - 25);
    return h & 0x8000 ? -a : a;
}

/* ---- elements ---- */

/* The element idx names (negative: from the end). 0 when idx is not a whole
   number or lies outside b. */
int glow_buffer_pos(const GlowBuffer *b, Value idx, int64_t *i) {
    if (!index_value(idx, i)) return 0;
    if (*i < 0) *i += b->count;
    return *i >= 0 && *i < b->count;
}

/* Raises the error for an idx glow_buffer_pos refused. */
void glow_buffer_index_error(const GlowBuffer *b, Value idx) {
    int64_t i;
    if (!index_value(idx, &i)) index_error("Buffer index must be a whole number", 0, 0);
    else index_error("Buffer index out of range", i, b->count);
}

Value glow_buffer_at(const GlowBuffer *b, int64_t i) {
    switch (b->dtype) {
        case BUF_FLOAT32: return value_float(((const float*)b->data)[i]);
        case BUF_FLOAT16: return value_float(glow_half_to_double(((const uint16_t*)b->data)[i]));
        case BUF_INT32:   return value_int(((const int32_t*)b->data)[i]);
        case BUF_INT8:    return value_int(((const int8_t*)b->data)[i]);
        case BUF_UINT8:   return value_int(((const uint8_t*)b->data)[i]);
        case BUF_DTYPE_COUNT: break;
    }
    return value_none();
}

/* b[i] = v, for an i inside b. 0, with nothing stored, when the type cannot
   hold v or b may only be read. */
int glow_buffer_put(GlowBuffer *b, int64_t i, Value v) {
    if (b->readonly) return 0;
    if (b->dtype == BUF_FLOAT32 || b->dtype == BUF_FLOAT16) {
        if (GET_TYPE(v) != VAL_INT && GET_TYPE(v) != VAL_FLOAT && !is_bigint(v)) return 0;
        double d = val_to_double(v);
        if (b->dtype == BUF_FLOAT32) ((float*)b->data)[i] = (float)d;
        else ((uint16_t*)b->data)[i] = half_from_double(d);
        return 1;
    }
    int64_t n;
    if (!index_value(v, &n)) return 0;
    switch (b->dtype) {
        case BUF_INT32: if (n < INT32_MIN || n > INT32_MAX) return 0; ((int32_t*)b->data)[i] = (int32_t)n; return 1;
        case BUF_INT8:  if (n < INT8_MIN || n > INT8_MAX) return 0; ((int8_t*)b->data)[i] = (int8_t)n; return 1;
        case BUF_UINT8: if (n < 0 || n > UINT8_MAX) return 0; ((uint8_t*)b->data)[i] = (uint8_t)n; return 1;
        default: return 0;
    }
}

/* Raises the error for a value glow_buffer_put refused. */
void glow_buffer_value_error(const GlowBuffer *b, Value v) {
    if (b->readonly) { fail("this buffer is read-only: shared numbers can be changed only through the buffer they were made with"); return; }
    char msg[200], what[64];
    if (GET_TYPE(v) == VAL_INT || GET_TYPE(v) == VAL_FLOAT || is_bigint(v)) {
        char *s = value_to_new_cstring(v);
        snprintf(what, sizeof what, "%s", s);
        free(s);
    } else snprintf(what, sizeof what, "a %s", glow_type_name(v));
    snprintf(msg, sizeof msg, "%s does not fit in a buffer of %s (it holds %s)", what, dtypes[b->dtype].name, dtypes[b->dtype].holds);
    fail(msg);
}

/* ---- making buffers ---- */

static Value buffer_value(GlowBuffer *b) { return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)b); }

/* The type args[1] names; -1 with an error raised. */
int glow_buffer_dtype_arg(int argc, Value *args, const char *fn) {
    char msg[200];
    if (argc >= 2 && GET_TYPE(args[1]) == VAL_STRING) {
        int t = glow_buffer_dtype_find(AS_STRING(args[1]), strlen(AS_STRING(args[1])));
        if (t >= 0) return t;
        snprintf(msg, sizeof msg, "%s: unknown type '%.40s' (float32, float16, int32, int8 or uint8)", fn, AS_STRING(args[1]));
    } else snprintf(msg, sizeof msg, "%s needs a type: float32, float16, int32, int8 or uint8", fn);
    fail(msg);
    return -1;
}

static Value no_memory(int64_t count, BufferDtype dtype) {
    char msg[120];
    snprintf(msg, sizeof msg, "not enough memory for a buffer of %lld %s", (long long)count, dtypes[dtype].name);
    return fail(msg);
}

static void *first_element(void *after) {
    return (void*)(((uintptr_t)after + BUFFER_ALIGN - 1) & ~(uintptr_t)(BUFFER_ALIGN - 1));
}

/* count zeros; NULL with an error raised when they cannot be had. */
static GlowBuffer *buffer_new(int64_t count, BufferDtype dtype) {
    uint64_t size = (uint64_t)dtypes[dtype].size;
    GlowBuffer *b = NULL;
    if ((uint64_t)count <= BUFFER_MAX_BYTES / size)
        b = gc_alloc_or_null(sizeof *b + BUFFER_ALIGN - 1 + (size_t)((uint64_t)count * size), OBJ_BUFFER);
    if (!b) { no_memory(count, dtype); return NULL; }
    b->data = first_element(b + 1);
    b->count = count;
    b->dtype = dtype;
    return b;
}

static Value buffer_zeros(int argc, Value *args) {
    int64_t count;
    if (argc < 1 || !index_value(args[0], &count) || count < 0) return fail("buffer.zeros needs a count: a whole number, 0 or more");
    int dtype = glow_buffer_dtype_arg(argc, args, "buffer.zeros");
    if (dtype < 0) return value_none();
    GlowBuffer *b = buffer_new(count, (BufferDtype)dtype);
    return b ? buffer_value(b) : value_none();
}

static Value buffer_from_list(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return fail("buffer.from_list needs a list of numbers");
    int dtype = glow_buffer_dtype_arg(argc, args, "buffer.from_list");
    if (dtype < 0) return value_none();
    List *l = AS_LIST(args[0]);
    GlowBuffer *b = buffer_new(l->size, (BufferDtype)dtype);
    if (!b) return value_none();
    for (int i = 0; i < l->size; i++) {
        if (!glow_buffer_put(b, i, l->items[i])) { glow_buffer_value_error(b, l->items[i]); return value_none(); }
    }
    return buffer_value(b);
}

/* A new buffer with the count numbers at data. */
Value glow_buffer_copy(BufferDtype dtype, int64_t count, const void *data) {
    GlowBuffer *b = buffer_new(count, dtype);
    if (!b) return value_none();
    memcpy(b->data, data, (size_t)count * (size_t)dtypes[dtype].size);
    return buffer_value(b);
}

/* ---- memory outside the heaps ---- */

/* The memory outside the heap that b's numbers lie in, or NULL. */
BufferMemory *glow_buffer_memory(const GlowBuffer *b) { return b->owner ? b->owner->memory : b->memory; }

/* Adds n to *p, which threads of other heaps use too, and gives the sum. */
static int64_t shared_add(int64_t *p, int64_t n) {
#if defined(_MSC_VER) && !defined(__clang__)
    return InterlockedExchangeAdd64((volatile LONG64 *)p, n) + n;
#else
    return __atomic_add_fetch(p, n, __ATOMIC_ACQ_REL);
#endif
}

static int64_t memories;   /* how many there are, in the whole program */
int glow_buffer_memory_exists(void) { return shared_add(&memories, 0) != 0; }

void glow_buffer_memory_keep(BufferMemory *m) { shared_add(&m->users, 1); }

void glow_buffer_memory_drop(BufferMemory *m) {
    if (shared_add(&m->users, -1)) return;
    shared_add(&memories, -1);
    if (m->mapped) glow_unmap_file(m->data, m->mapped);
    free(m);
}

void glow_buffer_free(GlowBuffer *b) {
    if (!b->memory) return;
    glow_heap->external -= b->memory->bytes;
    glow_buffer_memory_drop(b->memory);
}

/* A buffer of the count numbers at data, which lie in m. It takes over one
   user of m from the caller. */
Value glow_buffer_view(BufferMemory *m, void *data, int64_t count, BufferDtype dtype, int readonly) {
    GlowBuffer *b = gc_alloc(sizeof *b, OBJ_BUFFER);
    b->data = data;
    b->count = count;
    b->memory = m;
    b->dtype = dtype;
    b->readonly = readonly;
    glow_heap->external += m->bytes;
    gc_note_external_storage(&b->obj);
    return buffer_value(b);
}

static Value buffer_shared(int argc, Value *args) {
    int64_t count;
    if (argc < 1 || !index_value(args[0], &count) || count < 0) return fail("buffer.shared needs a count: a whole number, 0 or more");
    int dtype = glow_buffer_dtype_arg(argc, args, "buffer.shared");
    if (dtype < 0) return value_none();
    uint64_t size = (uint64_t)dtypes[dtype].size;
    BufferMemory *m = NULL;
    if ((uint64_t)count <= BUFFER_MAX_BYTES / size) {
        size_t bytes = sizeof *m + BUFFER_ALIGN - 1 + (size_t)((uint64_t)count * size);
        m = calloc(1, bytes);
        glow_advise_huge_pages(m, bytes);
        if (m) m->bytes = bytes;
    }
    if (!m) return no_memory(count, (BufferDtype)dtype);
    shared_add(&memories, 1);
    m->users = 1;
    m->data = first_element(m + 1);
    glow_heap->allocated += m->bytes;   /* so that a loop that makes many starts a collection */
    return glow_buffer_view(m, m->data, count, (BufferDtype)dtype, 0);
}

/* The numbers in a mapped file, which end the mapping when the last buffer that
   uses them is freed. bytes is a whole number of elements. An empty file has no
   mapping. */
Value glow_buffer_of_mapping(void *data, size_t bytes, struct MappedFile *mapped, BufferDtype dtype) {
    if (!bytes) { GlowBuffer *b = buffer_new(0, dtype); return b ? buffer_value(b) : value_none(); }
    int64_t count = (int64_t)(bytes / (size_t)dtypes[dtype].size);
    BufferMemory *m = malloc(sizeof *m);
    if (!m) { glow_unmap_file(data, mapped); return no_memory(count, dtype); }
    shared_add(&memories, 1);
    *m = (BufferMemory){ .users = 1, .data = data, .mapped = mapped };
    return glow_buffer_view(m, data, count, dtype, 0);
}

/* ---- methods (args[0] is the buffer) ---- */

Value glow_buffer_slice(int argc, Value *args) {
    GlowBuffer *b = AS_BUFFER(args[0]);
    int64_t offset, count;
    if (argc < 3 || !index_value(args[1], &offset) || !index_value(args[2], &count))
        return fail("slice(offset, count) needs two whole numbers");
    if (offset < 0 || count < 0 || offset > b->count || count > b->count - offset) {
        char msg[160];
        snprintf(msg, sizeof msg, "slice(%lld, %lld) is outside the buffer (length %lld)", (long long)offset, (long long)count, (long long)b->count);
        return fail(msg);
    }
    GlowBuffer *s = gc_alloc(sizeof *s, OBJ_BUFFER);
    s->data = (char*)b->data + offset * dtypes[b->dtype].size;
    s->count = count;
    s->dtype = b->dtype;
    s->owner = b->owner ? b->owner : b;
    /* Nothing but the part itself may write once parallel.fill is over. */
    s->readonly = b->readonly || b == glow_vm->fill_part;
    return buffer_value(s);
}

Value glow_buffer_fill(int argc, Value *args) {
    if (argc != 2) return fail("fill(value) needs one value");
    GlowBuffer *b = AS_BUFFER(args[0]);
    /* Convert once with the indexed store rules, even for an empty view. */
    union { float f; uint16_t h; int32_t i; int8_t s; uint8_t u; } x;
    GlowBuffer one = { .data = &x, .count = 1, .dtype = b->dtype };
    if (b->readonly || !glow_buffer_put(&one, 0, args[1])) {
        glow_buffer_value_error(b, args[1]);
        return value_none();
    }
    if (!b->count) return value_none();
    switch (b->dtype) {
        case BUF_FLOAT32:
            for (int64_t i = 0; i < b->count; i++) ((float*)b->data)[i] = x.f;
            break;
        case BUF_FLOAT16:
            for (int64_t i = 0; i < b->count; i++) ((uint16_t*)b->data)[i] = x.h;
            break;
        case BUF_INT32:
            for (int64_t i = 0; i < b->count; i++) ((int32_t*)b->data)[i] = x.i;
            break;
        case BUF_INT8: memset(b->data, x.s, (size_t)b->count); break;
        case BUF_UINT8: memset(b->data, x.u, (size_t)b->count); break;
        case BUF_DTYPE_COUNT: break;
    }
    return value_none();
}

Value glow_buffer_copy_from(int argc, Value *args) {
    if (argc != 2 || !is_buffer(args[1])) return fail("copy_from(other) needs one buffer");
    GlowBuffer *b = AS_BUFFER(args[0]), *src = AS_BUFFER(args[1]);
    if (b->dtype != src->dtype) return fail("copy_from: buffers must have the same element type");
    if (b->count != src->count) return fail("copy_from: buffers must have the same length");
    if (b->readonly) {
        glow_buffer_value_error(b, value_none());
        return value_none();
    }
    if (b->count) memmove(b->data, src->data, (size_t)b->count * dtypes[b->dtype].size);
    return value_none();
}

Value glow_buffer_to_list(int argc, Value *args) {
    (void)argc;
    GlowBuffer *b = AS_BUFFER(args[0]);
    if (b->count > INT_MAX) return fail("to_list(): the buffer is too long for a list");
    List *l = list_new(b->count > 0 ? (int)b->count : 1);
    Value out = value_list(l);
    for (int64_t i = 0; i < b->count; i++) list_push(l, glow_buffer_at(b, i));
    return out;
}

/* Runs body for each number x of b, in its own C type. */
#define EACH_AS(b, T, x, body) \
    for (int64_t i_ = 0; i_ < (b)->count; i_++) { T x = ((const T*)(b)->data)[i_]; body }
#define EACH_NUMBER(b, x, body) switch ((b)->dtype) { \
    case BUF_FLOAT32: EACH_AS(b, float, x, body) break; \
    case BUF_FLOAT16: for (int64_t i_ = 0; i_ < (b)->count; i_++) { double x = glow_half_to_double(((const uint16_t*)(b)->data)[i_]); body } break; \
    case BUF_INT32: EACH_AS(b, int32_t, x, body) break; \
    case BUF_INT8: EACH_AS(b, int8_t, x, body) break; \
    case BUF_UINT8: EACH_AS(b, uint8_t, x, body) break; \
    case BUF_DTYPE_COUNT: break; }
static int holds_floats(const GlowBuffer *b) { return b->dtype == BUF_FLOAT32 || b->dtype == BUF_FLOAT16; }

Value glow_buffer_sum(const GlowBuffer *b) {
    if (holds_floats(b)) {
        double sum = 0;
        EACH_NUMBER(b, x, sum += x;)
        return value_from_double(sum);
    }
    /* 2^32 numbers of at most 2^31 each: the most an int64 surely holds. */
    if (b->count > ((int64_t)1 << 32)) return fail("sum(): the buffer has more than 4294967296 whole numbers");
    int64_t sum = 0;
    EACH_NUMBER(b, x, sum += (int64_t)x;)
    if (sum >= -INT53_MAX && sum <= INT53_MAX) return value_from_double((double)sum);
    return value_bigint(bigint_from_int64(sum));
}

/* The largest number (want 1) or the smallest (want -1) of a buffer that has
   one; the first of equal ones. A double holds every type's values exactly. */
Value glow_buffer_extreme(const GlowBuffer *b, int want) {
    Value first = glow_buffer_at(b, 0);
    double best = val_to_double(first);
    if (want > 0) EACH_NUMBER(b, x, if (x > best) best = x;)
    else EACH_NUMBER(b, x, if (x < best) best = x;)
    return holds_floats(b) ? value_float(best) : value_int((int64_t)best);
}

int glow_buffer_has(const GlowBuffer *b, double d) {
    EACH_NUMBER(b, x, if (x == d) return 1;)
    return 0;
}

void glow_buffer_init(void) {
    Dict *m = dict_new(4);
    dict_set(m, "zeros", native_func_new("zeros", buffer_zeros));
    dict_set(m, "from_list", native_func_new("from_list", buffer_from_list));
    dict_set(m, "shared", native_func_new("shared", buffer_shared));
    var_set("buffer", value_dict(m));
}
