/* Workers for lib/parallel.glow. A worker is a thread with an interpreter
   (GlowVM) and a heap of its own: it runs GlowLang under its own GIL, at the
   same time as the program and as the other workers. It loads one module,
   once, then runs batches of calls of that module's functions.

   The heaps share nothing but the numbers of shared buffers: a batch's items
   and its results move between them as transfers (below), the values JSON
   would carry but without turning numbers into text and back.

   parallel.fill gives each call a part of one shared buffer to write. While it
   runs, nothing else may use that memory in a worker: see buffers_claim().

   A worker outlives the map or Pool that took it: given back, it waits with
   its module loaded for the next map or Pool on that module. Once it has
   waited WORKER_IDLE_MS untaken (as a spawned thread waits SPAWN_IDLE_MS),
   it ends, and its thread frees its heap and its interpreter. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include "glowlang.h"
#include "glowlang_embed.h"

/* ---- sending values between heaps ----
   none, true/false, numbers, strings, buffers, and lists and dicts of those
   are sent; any other value arrives as none, as it would through JSON. A
   buffer arrives as a buffer of its own, a slice without the rest of the
   buffer it views. Numbers in a BufferMemory (buffer.shared, a mapped file)
   are not copied: the buffer that arrives reads the same ones, and may only
   read them. measure() refuses a list nested deeper than MAX_DEPTH, or one
   that contains itself, before anything is sent.

   A value goes as a transfer, in one of two ways, chosen by its size:
   - packed: the sender writes it as bytes, the receiver builds it from
     them, object by object;
   - moved: the sender copies it into a heap of its own (a transfer heap,
     never collected), and the receiver adopts that heap's objects
     (gc_heap_adopt), a step per block, not per object. The copy is the
     sender's work: a worker copies its results on its own thread, at the
     same time as the others.
   Either way the sender copies once. Moving takes the receiver's work, the
   rebuilding, onto the sender, and costs a block of the collector's (1 MB)
   per transfer, which stays taken while anything in it lives; packing
   costs the receiver time per object (about 3.5 ms per MB of small dicts,
   measured). So moving pays only where the receiver is the one that waits:
   the program, taking the results of every worker in turn. Results of
   MOVE_MIN bytes or more move; items, which the workers rebuild at the
   same time as each other, and smaller results are packed.

   Dict keys are string objects, so a moved dict's keys are copied with it,
   once per distinct key string (Transfer.key_cache). */
#define MAX_DEPTH 1000
#define MAX_FILL_ARGS 253   /* and the part and its start: 255, the most a call takes */
#define WORKER_IDLE_MS 10000
#define MOVE_MIN ((size_t)64 * 1024)
#define KEY_CACHE 256

static void *must(void *p) {
    if (!p) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    return p;
}

/* The bytes of b's numbers that a transfer copies. */
static size_t buffer_bytes(const GlowBuffer *b) { return glow_buffer_memory(b) ? 0 : (size_t)b->count * (size_t)glow_buffer_dtype_size(b->dtype); }

static Value new_buffer(BufferDtype dtype, int64_t count, const void *numbers) {
    Value v = glow_buffer_copy(dtype, count, numbers);
    must(AS_BUFFER(v));
    return v;
}

/* Adds about the heap bytes v takes to *bytes; 0 if v nests too deep. */
static int measure(Value v, int depth, size_t *bytes) {
    if (depth > MAX_DEPTH) return 0;
    if (!value_is_heap_ref(v)) return 1;
    if (is_bigint(v)) { *bytes += 64; return 1; }
    switch (GET_TYPE(v)) {
    case VAL_STRING: *bytes += 32 + rope_length(v); return 1;
    case VAL_LIST: {
        List *l = AS_LIST(v);
        *bytes += 48 + sizeof(Value) * (size_t)l->size;
        for (int i = 0; i < l->size; i++)
            if (value_is_heap_ref(l->items[i]) && !measure(l->items[i], depth + 1, bytes)) return 0;
        return 1;
    }
    case VAL_DICT: {
        Dict *d = AS_DICT(v);
        *bytes += 64 + 32 * (size_t)d->size;
        for (int e = 0; e < d->used; e++) {
            if (GET_TYPE(d->keys[e]) != VAL_STRING) continue;
            *bytes += strlen(DICT_KEY_TEXT(d->keys[e]));
            if (!measure(d->values[e], depth + 1, bytes)) return 0;
        }
        return 1;
    }
    case VAL_OBJECT:
        if (is_buffer(v)) *bytes += sizeof(GlowBuffer) + 64 + buffer_bytes(AS_BUFFER(v));
        return 1;
    default: return 1;
    }
}

/* -- packed -- */
typedef struct { unsigned char *p; size_t n, cap; } Packed;

static void pk_add(Packed *b, const void *s, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n) cap *= 2;
        b->p = must(realloc(b->p, cap));
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}
static void pk_tag(Packed *b, unsigned char t) { pk_add(b, &t, 1); }
static void pk_u64(Packed *b, uint64_t x) { pk_add(b, &x, 8); }
static void pk_text(Packed *b, const char *s, size_t n) { pk_u64(b, n); pk_add(b, s, n); }

static void pack(Packed *b, Value v) {
    if (IS_FLOAT_BITS(v)) { double d = AS_FLOAT(v); pk_tag(b, 'd'); pk_add(b, &d, 8); return; }
    if (is_bigint(v)) {
        char *s = bigint_to_new_string(AS_BIGINT(v));
        pk_tag(b, 'b'); pk_text(b, s, strlen(s) + 1);
        free(s);
        return;
    }
    switch (GET_TYPE(v)) {
    case VAL_INT: pk_tag(b, 'i'); pk_u64(b, (uint64_t)AS_INT(v)); return;
    case VAL_BOOL: pk_tag(b, AS_BOOL(v) ? 't' : 'f'); return;
    case VAL_STRING:
        if (!(v & MASK_PAYLOAD)) break;
        { const char *s = AS_STRING(v); pk_tag(b, 's'); pk_text(b, s, rope_length(v)); }
        return;
    case VAL_LIST: {
        List *l = AS_LIST(v);
        /* A list that points to nothing in the heap is copied as one block:
           its items mean the same in the other heap. */
        int plain = 0;
        while (plain < l->size && !value_is_heap_ref(l->items[plain])) plain++;
        if (plain == l->size) {
            pk_tag(b, 'a'); pk_u64(b, (uint64_t)l->size);
            pk_add(b, l->items, sizeof(Value) * (size_t)l->size);
            return;
        }
        pk_tag(b, 'l'); pk_u64(b, (uint64_t)l->size);
        for (int i = 0; i < l->size; i++) pack(b, l->items[i]);
        return;
    }
    case VAL_DICT: {
        Dict *d = AS_DICT(v);
        pk_tag(b, 'm'); pk_u64(b, (uint64_t)d->size);
        for (int e = 0; e < d->used; e++) {
            if (GET_TYPE(d->keys[e]) != VAL_STRING) continue;
            const char *key = DICT_KEY_TEXT(d->keys[e]);
            pk_text(b, key, strlen(key) + 1);
            pack(b, d->values[e]);
        }
        return;
    }
    case VAL_OBJECT:
        if (!is_buffer(v)) break;
        {
            GlowBuffer *n = AS_BUFFER(v);
            BufferMemory *m = glow_buffer_memory(n);
            pk_tag(b, 'u'); pk_tag(b, (unsigned char)n->dtype); pk_u64(b, (uint64_t)n->count);
            pk_add(b, &m, sizeof m);
            if (m) { glow_buffer_memory_keep(m); pk_add(b, &n->data, sizeof n->data); }
            else pk_add(b, n->data, buffer_bytes(n));
        }
        return;
    default: break;
    }
    pk_tag(b, 'n');
}

static uint64_t up_u64(const unsigned char **p) { uint64_t x; memcpy(&x, *p, 8); *p += 8; return x; }

/* Builds in the current heap what pack wrote (C locals keep the parts
   alive: the collector scans the C stack). */
static Value unpack(const unsigned char **p) {
    unsigned char t = *(*p)++;
    switch (t) {
    case 't': return value_bool(1);
    case 'f': return value_bool(0);
    case 'i': return value_int((int64_t)up_u64(p));
    case 'd': { double d; memcpy(&d, *p, 8); *p += 8; return value_float(d); }
    case 'b': { size_t n = up_u64(p); Value v = value_bigint(bigint_from_string((const char *)*p)); *p += n; return v; }
    case 's': { size_t n = up_u64(p); Value v = value_string_copy_len((const char *)*p, n); *p += n; return v; }
    case 'a': {
        size_t n = up_u64(p);
        List *l = list_new(n ? (int)n : 1);   /* new, so young: no write barrier */
        memcpy(l->items, *p, sizeof(Value) * n);
        l->size = (int)n;
        *p += sizeof(Value) * n;
        return value_list(l);
    }
    case 'l': {
        size_t n = up_u64(p);
        List *l = list_new(n ? (int)n : 1);
        Value out = value_list(l);
        for (size_t i = 0; i < n; i++) list_push(l, unpack(p));
        return out;
    }
    case 'm': {
        size_t n = up_u64(p);
        Dict *d = dict_new((int)n);
        Value out = value_dict(d);
        for (size_t i = 0; i < n; i++) {
            size_t len = up_u64(p);
            const char *key = (const char *)*p;
            *p += len;
            dict_set(d, key, unpack(p));
        }
        return out;
    }
    case 'u': {
        BufferDtype dtype = (BufferDtype)*(*p)++;
        int64_t count = (int64_t)up_u64(p);
        BufferMemory *m;
        memcpy(&m, *p, sizeof m); *p += sizeof m;
        if (m) {
            void *data;
            memcpy(&data, *p, sizeof data); *p += sizeof data;
            return glow_buffer_view(m, data, count, dtype, 1);
        }
        Value v = new_buffer(dtype, count, *p);
        *p += buffer_bytes(AS_BUFFER(v));
        return v;
    }
    default: return value_none();
    }
}

/* -- moved -- */
typedef struct {
    Packed packed;                /* a packed value */
    GlowHeap *heap;               /* or a moved one's objects, until adopted */
    struct { Value from, to; } key_cache[KEY_CACHE];   /* keys copied so far */
    Value value;
} Transfer;

/* Key k of a dict being copied, as a string in t's heap. */
static Value transfer_key(Transfer *t, Value k) {
    uintptr_t p = (uintptr_t)(k & MASK_PAYLOAD);
    size_t slot = (p >> 4) % KEY_CACHE;
    if (t->key_cache[slot].from == k) return t->key_cache[slot].to;
    Value out = value_string_copy_of(k);
    ((GCString*)(uintptr_t)(out & MASK_PAYLOAD))->key_hash = glow_string_key_hash(k);
    t->key_cache[slot].from = k;
    t->key_cache[slot].to = out;
    return out;
}

/* Copies v into t's heap, which must be the current one: v's objects are
   only read. */
static Value copy(Transfer *t, Value v) {
    if (!value_is_heap_ref(v)) return v;
    if (is_bigint(v)) {
        char *s = bigint_to_new_string(AS_BIGINT(v));
        Value out = value_bigint(bigint_from_string(s));
        free(s);
        return out;
    }
    switch (GET_TYPE(v)) {
    case VAL_STRING: return value_string_copy_of(v);
    case VAL_LIST: {
        List *from = AS_LIST(v);
        int n = from->size;
        List *l = list_new(n ? n : 1);   /* new, so young: no write barrier */
        int plain = 0;
        while (plain < n && !value_is_heap_ref(from->items[plain])) plain++;
        if (plain == n) {
            memcpy(l->items, from->items, sizeof(Value) * (size_t)n);
        } else {
            for (int i = 0; i < n; i++) l->items[i] = copy(t, from->items[i]);
        }
        l->size = n;
        return value_list(l);
    }
    case VAL_DICT: {
        Dict *from = AS_DICT(v);
        Dict *d = dict_new(from->size);
        for (int e = 0; e < from->used; e++) {
            if (GET_TYPE(from->keys[e]) != VAL_STRING) continue;
            Value item = copy(t, from->values[e]);
            dict_set_v(d, transfer_key(t, from->keys[e]), item);
        }
        return value_dict(d);
    }
    case VAL_OBJECT: {
        if (!is_buffer(v)) return value_none();
        GlowBuffer *b = AS_BUFFER(v);
        BufferMemory *m = glow_buffer_memory(b);
        if (!m) return new_buffer(b->dtype, b->count, b->data);
        glow_buffer_memory_keep(m);
        return glow_buffer_view(m, b->data, b->count, b->dtype, 1);
    }
    default: return value_none();
    }
}

/* -- either -- */

/* Puts v, which measure() found to take about `bytes`, in transfer t:
   moved if `move` and it is big enough, else packed. */
static void transfer_make(Transfer *t, Value v, size_t bytes, int move) {
    if (!move || bytes < MOVE_MIN) { pack(&t->packed, v); return; }
    t->heap = must(gc_heap_new());
    t->heap->transfer = 1;
    GlowHeap *mine = glow_heap;
    glow_heap = t->heap;
    t->value = copy(t, v);
    glow_heap = mine;
}

/* The receiver's side: t's value, in the current heap; t is empty again. */
static Value transfer_take(Transfer *t) {
    Value v = value_none();
    if (t->heap) {
        gc_heap_adopt(t->heap);
        v = t->value;
    } else if (t->packed.p) {
        const unsigned char *p = t->packed.p;
        v = unpack(&p);
        free(t->packed.p);
    }
    *t = (Transfer){0};
    return v;
}

/* ---- workers ---- */
enum { W_LOADING, W_READY, W_FAILED };

typedef struct Worker {
    int id;                       /* its handle: its index in workers */
    char *module;                 /* the absolute path of the module it loaded */
    GlowVM *vm;
    GlowVM *owner;                /* the interpreter using it; NULL while it waits */
    pthread_mutex_t mutex;        /* guards what follows */
    pthread_cond_t changed;
    int state;
    char error[512];              /* why the module did not load */
    /* A batch: the caller sets name, items and part, then job; the worker sets
       results (or fatal, an error for the whole batch), then done. */
    int busy, job, done;
    char name[128];
    Transfer items, results;
    struct { BufferMemory *memory; void *data; int64_t start, count; BufferDtype dtype; } part;   /* of a fill, else no memory */
    char fatal[256];
} Worker;

static pthread_mutex_t workers_mutex = PTHREAD_MUTEX_INITIALIZER;   /* the table and every owner */
static Worker **workers;
static int worker_count, worker_cap;

static Value worker_fail(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

/* name(part, start, ...args) for parallel.fill: 0, or 1 with an error. */
static int worker_fill(Worker *w, Value fn, const List *args) {
    GlowValue argv[2 + MAX_FILL_ARGS];
    Value part = glow_buffer_view(w->part.memory, w->part.data, w->part.count, w->part.dtype, 0);
    argv[0] = part;
    argv[1] = value_int(w->part.start);
    for (int i = 0; i < args->size; i++) argv[2 + i] = args->items[i];
    glow_vm->fill_part = AS_BUFFER(part);
    int failed = glow_embed_call(fn, 2 + args->size, argv, NULL);
    glow_vm->fill_part = NULL;
    AS_BUFFER(part)->readonly = 1;   /* the function may have kept it */
    return failed;
}

/* Runs w's batch: name(item) for each item, as [true, result] or, at the
   first error, [false, its text] and no more; or the one call of a fill. The
   results are kept here until the batch is done, then sent as one transfer. */
static void worker_run(Worker *w) {
    Value items = transfer_take(&w->items);
    Value fn = (Value)glow_embed_get_global(w->name);
    if (GET_TYPE(fn) == VAL_NONE) {
        snprintf(w->fatal, sizeof w->fatal, "parallel: the module defines no function %s", w->name);
        if (w->part.memory) glow_buffer_memory_drop(w->part.memory);
        return;
    }
    List *l = AS_LIST(items);
    List *out = list_new(l->size ? l->size : 1);
    Value results = value_list(out);
    size_t bytes = 64;
    int calls = w->part.memory ? 1 : l->size;
    for (int i = 0; i < calls; i++) {
        GlowValue result = value_none();
        int failed = w->part.memory ? worker_fill(w, fn, l) : glow_embed_call(fn, 1, (const GlowValue *)&l->items[i], &result);
        const char *error = failed ? glow_embed_last_error() : NULL;
        List *pair = list_new(2);
        list_push(out, value_list(pair));
        if (!failed && measure((Value)result, 1, &bytes)) {
            list_push(pair, value_bool(1));
            list_push(pair, (Value)result);
        } else {
            if (!failed) error = "its result nests more than 1000 levels deep (or contains itself)";
            Value text = value_string_copy(error);
            list_push(pair, value_bool(0));
            list_push(pair, text);
            measure(text, 1, &bytes);
        }
        bytes += 64;   /* the pair, and its place in out */
        if (error) break;
    }
    transfer_make(&w->results, results, bytes, 1);
}

/* Called on w's thread, without its GIL, after w waited WORKER_IDLE_MS
   for a job: whether w ends. It does once nothing owns it and no thread its
   module started is left, and then leaves the table, so no one takes it. */
static int worker_retire(Worker *w) {
    GlowVM *vm = w->vm;
    pthread_mutex_lock(&workers_mutex);
    pthread_mutex_lock(&vm->threads.mutex);
    int ends = !w->owner && vm->threads.count == 1;
    pthread_mutex_unlock(&vm->threads.mutex);
    pthread_mutex_lock(&vm->threads.done_mutex);
    ends = ends && vm->threads.alive == 0;
    pthread_mutex_unlock(&vm->threads.done_mutex);
    if (ends) workers[w->id] = NULL;
    pthread_mutex_unlock(&workers_mutex);
    return ends;
}

/* Ends w on its thread, which holds w's GIL: its paused generators run
   their finally blocks, then its heap, its interpreter and w are freed. */
static void worker_end(Worker *w) {
    glow_gen_close_all();
    gc_heap_free();
    glow_vm_free_tables();
    glow_gil_release();
    glow_vm_free(w->vm);
#ifndef _WIN32   /* SRW locks and condition variables own nothing */
    pthread_mutex_destroy(&w->mutex);
    pthread_cond_destroy(&w->changed);
#endif
    free(w->module);
    free(w);
#if defined(__GLIBC__)
    /* glibc keeps freed memory for later mallocs; give it back. */
    malloc_trim(0);
#endif
}

static void *worker_main(void *arg) {
    Worker *w = arg;
    glow_vm = w->vm;
    glow_heap = gc_heap_new();
    glow_gil_acquire();
    var_table_init();
    func_table_init();
    vm_stack_init();
    intern_table_init();
    std_init();
    /* Loaded the way `use` loads it, so its own `use` lines find their
       files from its folder. */
    size_t n = strlen(w->module) + 8;
    char *src = malloc(n);
    snprintf(src, n, "use \"%s\"\n", w->module);
    int failed = glow_embed_eval(src, NULL, NULL);
    free(src);
    pthread_mutex_lock(&w->mutex);
    if (failed) snprintf(w->error, sizeof w->error, "%s", glow_embed_last_error());
    w->state = failed ? W_FAILED : W_READY;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->mutex);
    /* A worker whose module failed is never taken again: it only waits
       to end, like an idle one. */
    for (;;) {
        glow_gil_release();
        int ends = 0;
        pthread_mutex_lock(&w->mutex);
        while (!w->job && !ends) {
            if (glow_cond_timed_wait(&w->changed, &w->mutex, WORKER_IDLE_MS) && !w->job) {
                pthread_mutex_unlock(&w->mutex);
                ends = worker_retire(w);
                pthread_mutex_lock(&w->mutex);
            }
        }
        pthread_mutex_unlock(&w->mutex);
        glow_gil_acquire();
        if (ends) break;
        worker_run(w);
        pthread_mutex_lock(&w->mutex);
        w->job = 0;
        w->done = 1;
        pthread_cond_broadcast(&w->changed);
        pthread_mutex_unlock(&w->mutex);
        gc_collect_external();   /* a waiting worker keeps no memory the program is done with */
    }
    worker_end(w);
    return NULL;
}

/* A new worker for module, owned by the caller, added to the table and
   started (called with workers_mutex held). */
static Worker *worker_new(const char *module) {
    static const Worker fresh = { .mutex = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER };
    Worker *w = malloc(sizeof *w);
    GlowVM *vm = glow_vm_new();
    char *path = strdup(module);
    int id = 0;
    while (id < worker_count && workers[id]) id++;   /* a slot an ended worker left */
    if (!w || !vm || !path || (id == worker_cap &&
        !(workers = realloc(workers, sizeof(Worker *) * (size_t)(worker_cap = worker_cap ? worker_cap * 2 : 16))))) {
        fprintf(stderr, "Fatal: out of memory\n");
        abort();
    }
    *w = fresh;
    w->id = id;
    w->module = path;
    w->vm = vm;
    vm->worker = w;
    w->owner = glow_vm;
    w->state = W_LOADING;
    workers[id] = w;
    if (id == worker_count) worker_count++;
    pthread_t t;
#ifdef _WIN32
    int rc = pthread_create(&t, NULL, worker_main, w);   /* the stack /STACK sets */
#else
    /* As much stack as the program's own thread (see CMakeLists.txt), so
       recursion goes as deep in a worker. */
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, (size_t)64 * 1024 * 1024);
    int rc = pthread_create(&t, &attr, worker_main, w);
    pthread_attr_destroy(&attr);
#endif
    if (rc != 0) {
        w->state = W_FAILED;
        snprintf(w->error, sizeof w->error, "could not start a thread");
    } else {
        pthread_detach(t);
    }
    return w;
}

/* __glow_worker_take(module, n): n workers that have loaded module (its
   absolute path), as a list of handles. Idle ones are reused; the rest
   start, and load the module, at the same time. */
static Value worker_take(int argc, Value *args) {
    if (glow_vm->worker)
        return worker_fail("parallel: a worker's module uses parallel itself; keep the function in a module of its own");
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_INT)
        return worker_fail("__glow_worker_take(module, count)");
    const char *path = AS_STRING(args[0]);
    int64_t n = AS_INT(args[1]);
    if (n < 1 || n > 4096) return worker_fail("parallel: workers must be between 1 and 4096");
    if (strpbrk(path, "\"\r\n")) return worker_fail("parallel: the module's path must not contain a double quote or a line break");
    Worker **got = malloc(sizeof(Worker *) * (size_t)n);
    if (!got) return worker_fail("parallel: out of memory");
    int have = 0;
    pthread_mutex_lock(&workers_mutex);
    for (int i = 0; i < worker_count && have < n; i++) {
        Worker *w = workers[i];
        if (w && !w->owner && w->state == W_READY && strcmp(w->module, path) == 0) { w->owner = glow_vm; got[have++] = w; }
    }
    int reused = have;
    while (have < n) got[have++] = worker_new(path);
    pthread_mutex_unlock(&workers_mutex);

    glow_gil_release();
    int failed = 0;
    char error[sizeof got[0]->error];   /* a copy: given back, a worker may end */
    for (int i = reused; i < n; i++) {
        pthread_mutex_lock(&got[i]->mutex);
        while (got[i]->state == W_LOADING) pthread_cond_wait(&got[i]->changed, &got[i]->mutex);
        if (got[i]->state == W_FAILED && !failed++) snprintf(error, sizeof error, "%s", got[i]->error);
        pthread_mutex_unlock(&got[i]->mutex);
    }
    glow_gil_acquire();

    if (failed) {
        pthread_mutex_lock(&workers_mutex);
        for (int i = 0; i < n; i++) got[i]->owner = NULL;   /* a failed one is never taken again */
        pthread_mutex_unlock(&workers_mutex);
        free(got);
        return worker_fail("parallel: loading %s failed: %s", path, error);
    }
    List *l = list_new((int)n);
    Value out = value_list(l);
    for (int i = 0; i < n; i++) list_push(l, value_int(got[i]->id));
    free(got);
    return out;
}

static Worker *worker_get(Value h) {
    Worker *w = NULL;
    pthread_mutex_lock(&workers_mutex);
    if (GET_TYPE(h) == VAL_INT && AS_INT(h) >= 0 && AS_INT(h) < worker_count && workers[AS_INT(h)] &&
        workers[AS_INT(h)]->owner == glow_vm)
        w = workers[AS_INT(h)];
    pthread_mutex_unlock(&workers_mutex);
    return w;
}

/* __glow_worker_call(handle, name, items): runs name(item) for each item
   in the worker and gives [[true, result], ...], ending with [false, error
   text] at the first error. With (..., out, start, count) it runs
   name(part, start, ...items) once instead, where part is those numbers of
   out, and gives [[true, none]] or [[false, error text]]. Other threads run
   while it waits. */
static Value worker_call(int argc, Value *args) {
    Worker *w = argc >= 3 ? worker_get(args[0]) : NULL;
    if (!w) return worker_fail("parallel: that worker was given back, or belongs to another program");
    if (GET_TYPE(args[1]) != VAL_STRING || rope_length(args[1]) >= sizeof w->name)
        return worker_fail("parallel: the function name must be a plain name");
    if (GET_TYPE(args[2]) != VAL_LIST) return worker_fail("parallel: items must be a list");
    GlowBuffer *out = NULL;
    int64_t start = 0, count = 0;
    if (argc > 3) {
        if (argc < 6 || !is_buffer(args[3]) || GET_TYPE(args[4]) != VAL_INT || GET_TYPE(args[5]) != VAL_INT)
            return worker_fail("__glow_worker_call(handle, name, items, out, start, count)");
        out = AS_BUFFER(args[3]);
        start = AS_INT(args[4]);
        count = AS_INT(args[5]);
        if (!glow_buffer_memory(out) || out->readonly || start < 0 || count < 0 || start > out->count || count > out->count - start)
            return worker_fail("parallel.fill: no such part to write");
        if (AS_LIST(args[2])->size > MAX_FILL_ARGS) return worker_fail("parallel.fill: at most %d arguments can be passed on", MAX_FILL_ARGS);
    }
    size_t bytes = 0;
    if (!measure(args[2], 0, &bytes))
        return worker_fail("parallel: an item nests more than 1000 levels deep (or contains itself)");
    Transfer items = {0};
    transfer_make(&items, args[2], bytes, 0);   /* packed: see "sending values" */
    pthread_mutex_lock(&w->mutex);
    if (w->busy) {
        pthread_mutex_unlock(&w->mutex);
        transfer_take(&items);
        return worker_fail("parallel: that worker is already running a batch");
    }
    w->busy = 1;
    snprintf(w->name, sizeof w->name, "%s", AS_STRING(args[1]));
    w->items = items;
    w->part.memory = NULL;
    if (out) {
        w->part.memory = glow_buffer_memory(out);
        glow_buffer_memory_keep(w->part.memory);   /* the worker's view takes this user over */
        w->part.data = (char*)out->data + (size_t)start * glow_buffer_dtype_size(out->dtype);
        w->part.start = start;
        w->part.count = count;
        w->part.dtype = out->dtype;
    }
    w->fatal[0] = '\0';
    w->done = 0;
    w->job = 1;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->mutex);

    glow_gil_release();
    pthread_mutex_lock(&w->mutex);
    while (!w->done) pthread_cond_wait(&w->changed, &w->mutex);
    Transfer results = w->results;
    w->results = (Transfer){0};
    char fatal[sizeof w->fatal];
    memcpy(fatal, w->fatal, sizeof fatal);
    w->busy = 0;
    pthread_mutex_unlock(&w->mutex);
    glow_gil_acquire();

    gc_collect_external();   /* earlier results the program is done with */
    Value replies = transfer_take(&results);
    if (fatal[0]) return worker_fail("%s", fatal);
    return replies;
}

/* Adds to list every buffer in v whose numbers workers read in place; 0 when v
   nests too deep. */
static int shared_buffers(Value v, int depth, List *list) {
    if (depth > MAX_DEPTH) return 0;
    if (GET_TYPE(v) == VAL_LIST) {
        List *l = AS_LIST(v);
        for (int i = 0; i < l->size; i++)
            if (value_is_heap_ref(l->items[i]) && !shared_buffers(l->items[i], depth + 1, list)) return 0;
    } else if (GET_TYPE(v) == VAL_DICT) {
        Dict *d = AS_DICT(v);
        for (int e = 0; e < d->used; e++)
            if (value_is_heap_ref(d->values[e]) && !shared_buffers(d->values[e], depth + 1, list)) return 0;
    } else if (is_buffer(v) && glow_buffer_memory(AS_BUFFER(v))) {
        list_push(list, v);
    }
    return 1;
}

static void buffers_unclaim(const List *l, int n) {
    for (int i = 0; i < n; i++) {
        BufferMemory *m = is_buffer(l->items[i]) ? glow_buffer_memory(AS_BUFFER(l->items[i])) : NULL;
        if (m && m->jobs) m->jobs += m->jobs < 0 ? 1 : -1;
    }
}

/* __glow_buffers_claim(values, out): before a map or fill starts, notes that
   its workers read the shared buffers in values and write out (none for a
   map). Any number of calls may read one memory, or one fill may write it; the
   rest is refused here. Gives the list to release when every worker is done.
   Only the program's own interpreter comes here, so its GIL guards jobs. */
static Value buffers_claim(int argc, Value *args) {
    if (argc < 2) return worker_fail("__glow_buffers_claim(values, out)");
    List *l = list_new(4);
    Value claimed = value_list(l);
    int first = 0;
    if (is_buffer(args[1])) {
        BufferMemory *m = glow_buffer_memory(AS_BUFFER(args[1]));
        if (!m) return worker_fail("parallel.fill: out must be a buffer made by buffer.shared or fs.mmap_buffer");
        if (AS_BUFFER(args[1])->readonly) return worker_fail("parallel.fill: out is read-only");
        if (m->jobs) return worker_fail("parallel.fill: workers are already using the memory of out");
        list_push(l, args[1]);
        first = 1;
    }
    /* A list can be long, and few programs share a buffer at all. */
    if (glow_buffer_memory_exists() && !shared_buffers(args[0], 0, l)) return worker_fail("parallel: an item nests more than 1000 levels deep (or contains itself)");
    if (first) glow_buffer_memory(AS_BUFFER(args[1]))->jobs = -1;
    for (int i = first; i < l->size; i++) {
        BufferMemory *m = glow_buffer_memory(AS_BUFFER(l->items[i]));
        if (m->jobs < 0) {
            buffers_unclaim(l, i);
            return worker_fail("parallel: workers cannot read a buffer in the memory that parallel.fill writes");
        }
        m->jobs++;
    }
    return claimed;
}

/* __glow_buffers_release(claimed) */
static Value buffers_release(int argc, Value *args) {
    if (argc > 0 && GET_TYPE(args[0]) == VAL_LIST) buffers_unclaim(AS_LIST(args[0]), AS_LIST(args[0])->size);
    return value_none();
}

/* __glow_worker_give(handles): the workers wait for the next taker. */
static Value worker_give(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return value_none();
    List *l = AS_LIST(args[0]);
    pthread_mutex_lock(&workers_mutex);
    for (int i = 0; i < l->size; i++) {
        Value h = l->items[i];
        if (GET_TYPE(h) == VAL_INT && AS_INT(h) >= 0 && AS_INT(h) < worker_count && workers[AS_INT(h)] &&
            workers[AS_INT(h)]->owner == glow_vm)
            workers[AS_INT(h)]->owner = NULL;
    }
    pthread_mutex_unlock(&workers_mutex);
    return value_none();
}

void glow_worker_init(void) {
    var_set("__glow_worker_take", native_func_new("__glow_worker_take", worker_take));
    var_set("__glow_worker_call", native_func_new("__glow_worker_call", worker_call));
    var_set("__glow_worker_give", native_func_new("__glow_worker_give", worker_give));
    var_set("__glow_buffers_claim", native_func_new("__glow_buffers_claim", buffers_claim));
    var_set("__glow_buffers_release", native_func_new("__glow_buffers_release", buffers_release));
}
