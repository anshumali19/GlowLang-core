/* Workers for lib/parallel.glow. A worker is a thread with an interpreter
   (GlowVM) and a heap of its own: it runs GlowLang under its own GIL, at the
   same time as the program and as the other workers. It loads one module,
   once, then runs batches of calls of that module's functions.

   The heaps share nothing: a batch's items and its results are copied as
   packed bytes (pack and unpack below), the values JSON would carry but
   without turning numbers into text and back.

   A worker outlives the map or Pool that took it: given back, it waits with
   its module loaded for the next map or Pool on that module.
   shortcut: a worker's interpreter is never freed, so a program keeps a set
   of workers for every module it ran in parallel (and for every module that
   failed to load) until it exits; free them if programs come to use many. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "glowlang.h"
#include "glowlang_embed.h"

/* ---- copying values between heaps ----
   none, true/false, numbers, strings, and lists and dicts of those, which
   is what json.stringify takes; any other value arrives as none, as it
   would through JSON. A list nested deeper than PACK_MAX_DEPTH, or one that
   contains itself, is refused. A list of only numbers, true/false and none
   is copied as one block of its items. */
#define PACK_MAX_DEPTH 1000

typedef struct { unsigned char *p; size_t n, cap; } Packed;

static void pk_add(Packed *b, const void *s, size_t n) {
    if (b->n + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + n) cap *= 2;
        unsigned char *p = realloc(b->p, cap);
        if (!p) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
}
static void pk_tag(Packed *b, unsigned char t) { pk_add(b, &t, 1); }
static void pk_u64(Packed *b, uint64_t x) { pk_add(b, &x, 8); }
static void pk_text(Packed *b, const char *s, size_t n) { pk_u64(b, n); pk_add(b, s, n); }

static int pack(Packed *b, Value v, int depth) {
    if (depth > PACK_MAX_DEPTH) return 0;
    if (IS_FLOAT_BITS(v)) { double d = AS_FLOAT(v); pk_tag(b, 'd'); pk_add(b, &d, 8); return 1; }
    if (is_bigint(v)) {
        char *s = bigint_to_new_string(AS_BIGINT(v));
        pk_tag(b, 'b'); pk_text(b, s, strlen(s) + 1);
        free(s);
        return 1;
    }
    switch (GET_TYPE(v)) {
    case VAL_INT: pk_tag(b, 'i'); pk_u64(b, (uint64_t)AS_INT(v)); return 1;
    case VAL_BOOL: pk_tag(b, AS_BOOL(v) ? 't' : 'f'); return 1;
    case VAL_STRING:
        if (!(v & MASK_PAYLOAD)) break;
        { const char *s = AS_STRING(v); pk_tag(b, 's'); pk_text(b, s, rope_length(v)); }
        return 1;
    case VAL_LIST: {
        List *l = AS_LIST(v);
        /* A list that points to nothing in the heap is copied as one block:
           its items mean the same in the other heap. */
        int plain = 0;
        while (plain < l->size && !value_is_heap_ref(l->items[plain])) plain++;
        if (plain == l->size) {
            pk_tag(b, 'a'); pk_u64(b, (uint64_t)l->size);
            pk_add(b, l->items, sizeof(Value) * (size_t)l->size);
            return 1;
        }
        pk_tag(b, 'l'); pk_u64(b, (uint64_t)l->size);
        for (int i = 0; i < l->size; i++) if (!pack(b, l->items[i], depth + 1)) return 0;
        return 1;
    }
    case VAL_DICT: {
        Dict *d = AS_DICT(v);
        pk_tag(b, 'm');
        size_t at = b->n;
        uint64_t count = 0;
        pk_u64(b, 0);
        for (int i = 0; i < d->capacity; i++) {
            if (GET_TYPE(d->keys[i]) == VAL_NONE) continue;
            const char *key = (const char *)(uintptr_t)(d->keys[i] & MASK_PAYLOAD);
            pk_text(b, key, strlen(key) + 1);
            if (!pack(b, d->values[i], depth + 1)) return 0;
            count++;
        }
        memcpy(b->p + at, &count, 8);
        return 1;
    }
    default: break;
    }
    pk_tag(b, 'n');
    return 1;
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
    case 'l': {
        size_t n = up_u64(p);
        List *l = list_new(n ? (int)n : 1);
        Value out = value_list(l);
        for (size_t i = 0; i < n; i++) list_push(l, unpack(p));
        return out;
    }
    case 'a': {
        size_t n = up_u64(p);
        List *l = list_new(n ? (int)n : 1);   /* new, so young: no write barrier */
        memcpy(l->items, *p, sizeof(Value) * n);
        l->size = (int)n;
        *p += sizeof(Value) * n;
        return value_list(l);
    }
    case 'm': {
        size_t n = up_u64(p);
        Dict *d = dict_new(8);
        Value out = value_dict(d);
        for (size_t i = 0; i < n; i++) {
            size_t len = up_u64(p);
            const char *key = intern_string((const char *)*p);
            *p += len;
            dict_set(d, key, unpack(p));
        }
        return out;
    }
    default: return value_none();
    }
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
    /* A batch: the caller sets name and items, then job; the worker sets
       results (or fatal, an error for the whole batch), then done. */
    int busy, job, done;
    char name[128];
    Packed items, results;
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

/* Runs w's batch: name(item) for each item, as [true, result] or, at the
   first error, [false, its text] and no more. */
static void worker_run(Worker *w) {
    const unsigned char *p = w->items.p;
    Value items = unpack(&p);
    free(w->items.p);
    w->items = (Packed){0};
    Value fn = (Value)glow_embed_get_global(w->name);
    if (GET_TYPE(fn) == VAL_NONE) {
        snprintf(w->fatal, sizeof w->fatal, "parallel.map: the module defines no function %s", w->name);
        return;
    }
    List *l = AS_LIST(items);
    Packed *r = &w->results;
    pk_tag(r, 'l');
    size_t at = r->n;
    uint64_t count = 0;
    pk_u64(r, 0);
    for (int i = 0; i < l->size; i++) {
        GlowValue out;
        int failed = glow_embed_call(fn, 1, (const GlowValue *)&l->items[i], &out);
        const char *error = failed ? glow_embed_last_error() : NULL;
        size_t mark = r->n;
        count++;
        pk_tag(r, 'l'); pk_u64(r, 2);
        if (!failed) {
            pk_tag(r, 't');
            if (pack(r, (Value)out, 0)) continue;
            r->n = mark;
            pk_tag(r, 'l'); pk_u64(r, 2);
            error = "its result nests more than 1000 levels deep (or contains itself)";
        }
        pk_tag(r, 'f');
        pk_tag(r, 's'); pk_text(r, error, strlen(error));
        break;
    }
    memcpy(r->p + at, &count, 8);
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
    if (failed) { glow_gil_release(); return NULL; }
    for (;;) {
        glow_gil_release();
        pthread_mutex_lock(&w->mutex);
        while (!w->job) pthread_cond_wait(&w->changed, &w->mutex);
        pthread_mutex_unlock(&w->mutex);
        glow_gil_acquire();
        worker_run(w);
        pthread_mutex_lock(&w->mutex);
        w->job = 0;
        w->done = 1;
        pthread_cond_broadcast(&w->changed);
        pthread_mutex_unlock(&w->mutex);
    }
    return NULL;
}

/* A new worker for module, owned by the caller, added to the table and
   started (called with workers_mutex held). */
static Worker *worker_new(const char *module) {
    static const Worker fresh = { .mutex = PTHREAD_MUTEX_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER };
    Worker *w = malloc(sizeof *w);
    GlowVM *vm = glow_vm_new();
    char *path = strdup(module);
    if (!w || !vm || !path || (worker_count == worker_cap &&
        !(workers = realloc(workers, sizeof(Worker *) * (size_t)(worker_cap = worker_cap ? worker_cap * 2 : 16))))) {
        fprintf(stderr, "Fatal: out of memory\n");
        abort();
    }
    *w = fresh;
    w->id = worker_count;
    w->module = path;
    w->vm = vm;
    vm->worker = w;
    w->owner = glow_vm;
    w->state = W_LOADING;
    workers[worker_count++] = w;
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
        return worker_fail("parallel.map: a worker's module calls parallel.map itself; keep the function in a module of its own");
    if (argc < 2 || GET_TYPE(args[0]) != VAL_STRING || GET_TYPE(args[1]) != VAL_INT)
        return worker_fail("__glow_worker_take(module, count)");
    const char *path = AS_STRING(args[0]);
    int64_t n = AS_INT(args[1]);
    if (n < 1 || n > 4096) return worker_fail("parallel.map: workers must be between 1 and 4096");
    if (strpbrk(path, "\"\r\n")) return worker_fail("parallel.map: the module's path must not contain a double quote or a line break");
    Worker **got = malloc(sizeof(Worker *) * (size_t)n);
    if (!got) return worker_fail("parallel.map: out of memory");
    int have = 0;
    pthread_mutex_lock(&workers_mutex);
    for (int i = 0; i < worker_count && have < n; i++) {
        Worker *w = workers[i];
        if (!w->owner && w->state == W_READY && strcmp(w->module, path) == 0) { w->owner = glow_vm; got[have++] = w; }
    }
    int reused = have;
    while (have < n) got[have++] = worker_new(path);
    pthread_mutex_unlock(&workers_mutex);

    glow_gil_release();
    const char *error = NULL;
    for (int i = reused; i < n; i++) {
        pthread_mutex_lock(&got[i]->mutex);
        while (got[i]->state == W_LOADING) pthread_cond_wait(&got[i]->changed, &got[i]->mutex);
        if (got[i]->state == W_FAILED && !error) error = got[i]->error;
        pthread_mutex_unlock(&got[i]->mutex);
    }
    glow_gil_acquire();

    if (error) {
        pthread_mutex_lock(&workers_mutex);
        for (int i = 0; i < n; i++) got[i]->owner = NULL;   /* a failed one is never taken again */
        pthread_mutex_unlock(&workers_mutex);
        free(got);
        return worker_fail("parallel.map: loading %s failed: %s", path, error);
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
    if (GET_TYPE(h) == VAL_INT && AS_INT(h) >= 0 && AS_INT(h) < worker_count && workers[AS_INT(h)]->owner == glow_vm)
        w = workers[AS_INT(h)];
    pthread_mutex_unlock(&workers_mutex);
    return w;
}

/* __glow_worker_call(handle, name, items): runs name(item) for each item
   in the worker and gives [[true, result], ...], ending with [false, error
   text] at the first error. Other threads run while it waits. */
static Value worker_call(int argc, Value *args) {
    Worker *w = argc >= 3 ? worker_get(args[0]) : NULL;
    if (!w) return worker_fail("parallel.map: that worker was given back, or belongs to another program");
    if (GET_TYPE(args[1]) != VAL_STRING || rope_length(args[1]) >= sizeof w->name)
        return worker_fail("parallel.map: the function name must be a plain name");
    if (GET_TYPE(args[2]) != VAL_LIST) return worker_fail("parallel.map: items must be a list");
    Packed items = {0};
    if (!pack(&items, args[2], 0)) {
        free(items.p);
        return worker_fail("parallel.map: an item nests more than 1000 levels deep (or contains itself)");
    }
    pthread_mutex_lock(&w->mutex);
    if (w->busy) {
        pthread_mutex_unlock(&w->mutex);
        free(items.p);
        return worker_fail("parallel.map: that worker is already running a batch");
    }
    w->busy = 1;
    snprintf(w->name, sizeof w->name, "%s", AS_STRING(args[1]));
    w->items = items;
    w->fatal[0] = '\0';
    w->done = 0;
    w->job = 1;
    pthread_cond_broadcast(&w->changed);
    pthread_mutex_unlock(&w->mutex);

    glow_gil_release();
    pthread_mutex_lock(&w->mutex);
    while (!w->done) pthread_cond_wait(&w->changed, &w->mutex);
    Packed results = w->results;
    w->results = (Packed){0};
    char fatal[sizeof w->fatal];
    memcpy(fatal, w->fatal, sizeof fatal);
    w->busy = 0;
    pthread_mutex_unlock(&w->mutex);
    glow_gil_acquire();

    if (fatal[0]) { free(results.p); return worker_fail("%s", fatal); }
    const unsigned char *p = results.p;
    Value out = unpack(&p);
    free(results.p);
    return out;
}

/* __glow_worker_give(handles): the workers wait for the next taker. */
static Value worker_give(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return value_none();
    List *l = AS_LIST(args[0]);
    pthread_mutex_lock(&workers_mutex);
    for (int i = 0; i < l->size; i++) {
        Value h = l->items[i];
        if (GET_TYPE(h) == VAL_INT && AS_INT(h) >= 0 && AS_INT(h) < worker_count && workers[AS_INT(h)]->owner == glow_vm)
            workers[AS_INT(h)]->owner = NULL;
    }
    pthread_mutex_unlock(&workers_mutex);
    return value_none();
}

void glow_worker_init(void) {
    var_set("__glow_worker_take", native_func_new("__glow_worker_take", worker_take));
    var_set("__glow_worker_call", native_func_new("__glow_worker_call", worker_call));
    var_set("__glow_worker_give", native_func_new("__glow_worker_give", worker_give));
}
