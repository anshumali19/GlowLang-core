/* Workers for lib/parallel.glow. A worker is a thread with an interpreter
   (GlowVM) and a heap of its own: it runs GlowLang under its own GIL, at the
   same time as the program and as the other workers. It loads one module,
   once, then runs batches of calls of that module's functions.

   The heaps share nothing: a batch's items and its results move between
   them as transfers (below), the values JSON would carry but without
   turning numbers into text and back.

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

/* ---- moving values between heaps ----
   A value goes to another interpreter as a transfer: the sender copies it
   into a heap of its own (a transfer heap, never collected), and the
   receiver adopts that heap's objects into its own heap (gc_heap_adopt),
   which costs a step per block, not per object. Only the copy is done
   object by object, and by the sender: a worker copies its results on its
   own thread, at the same time as the others.

   Dict keys are interned per interpreter, and the sender's table may free
   a key once no dict of the sender uses it, so a transfer carries its own
   copy of each key (intern_key_place) and the receiver interns them
   (dict_intern_keys).

   none, true/false, numbers, strings, and lists and dicts of those are
   copied, which is what json.stringify takes; any other value arrives as
   none, as it would through JSON. A list nested deeper than COPY_MAX_DEPTH,
   or one that contains itself, is refused. */
#define COPY_MAX_DEPTH 1000
#define KEY_CHUNK 65536

typedef struct KeyChunk { struct KeyChunk *next; size_t used, size; char data[]; } KeyChunk;

typedef struct {
    GlowHeap *heap;               /* the objects, until the receiver adopts them */
    KeyChunk *keys;
    Dict **dicts; size_t ndicts, dicts_cap;   /* the dicts using those keys */
    Value value;
} Transfer;

static void *must(void *p) {
    if (!p) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    return p;
}

/* Makes t's heap the current one; gives back the one to restore. */
static GlowHeap *transfer_enter(Transfer *t) {
    if (!t->heap) {
        t->heap = must(gc_heap_new());
        t->heap->transfer = 1;
    }
    GlowHeap *mine = glow_heap;
    glow_heap = t->heap;
    return mine;
}

static const char *transfer_key(Transfer *t, const char *s) {
    size_t n = (intern_key_size(s) + 7) & ~(size_t)7;
    if (!t->keys || t->keys->used + n > t->keys->size) {
        size_t size = n > KEY_CHUNK ? n : KEY_CHUNK;
        KeyChunk *c = must(malloc(sizeof(KeyChunk) + size));
        c->next = t->keys;
        c->used = 0;
        c->size = size;
        t->keys = c;
    }
    void *mem = t->keys->data + t->keys->used;
    t->keys->used += n;
    return intern_key_place(mem, s);
}

/* Copies v into t's heap, which must be the current one: v's objects are
   only read. */
static int copy(Transfer *t, Value v, int depth, Value *out) {
    if (depth > COPY_MAX_DEPTH) return 0;
    if (!value_is_heap_ref(v)) { *out = v; return 1; }
    if (is_bigint(v)) {
        char *s = bigint_to_new_string(AS_BIGINT(v));
        *out = value_bigint(bigint_from_string(s));
        free(s);
        return 1;
    }
    switch (GET_TYPE(v)) {
    case VAL_STRING: *out = value_string_copy_of(v); return 1;
    case VAL_LIST: {
        List *from = AS_LIST(v);
        int n = from->size;
        List *l = list_new(n ? n : 1);   /* new, so young: no write barrier */
        *out = value_list(l);
        /* A list that points to nothing in the heap is copied as one block:
           its items mean the same in the other heap. */
        int plain = 0;
        while (plain < n && !value_is_heap_ref(from->items[plain])) plain++;
        if (plain == n) {
            memcpy(l->items, from->items, sizeof(Value) * (size_t)n);
            l->size = n;
            return 1;
        }
        for (int i = 0; i < n; i++) {
            if (!copy(t, from->items[i], depth + 1, &l->items[i])) return 0;
            l->size = i + 1;
        }
        return 1;
    }
    case VAL_DICT: {
        Dict *from = AS_DICT(v);
        Dict *d = dict_new(from->size);
        *out = value_dict(d);
        if (t->ndicts == t->dicts_cap) {
            t->dicts_cap = t->dicts_cap ? t->dicts_cap * 2 : 64;
            t->dicts = must(realloc(t->dicts, sizeof(Dict *) * t->dicts_cap));
        }
        t->dicts[t->ndicts++] = d;
        for (int e = 0; e < from->used; e++) {
            if (GET_TYPE(from->keys[e]) != VAL_STRING) continue;
            Value item;
            if (!copy(t, from->values[e], depth + 1, &item)) return 0;
            dict_set_key(d, transfer_key(t, (const char *)(uintptr_t)(from->keys[e] & MASK_PAYLOAD)), item);
        }
        return 1;
    }
    default:
        *out = value_none();
        return 1;
    }
}

/* Copies v into a new transfer; 0 if it nests too deep. */
static int transfer_make(Transfer *t, Value v) {
    GlowHeap *mine = transfer_enter(t);
    int ok = copy(t, v, 0, &t->value);
    glow_heap = mine;
    return ok;
}

/* The receiver's side: t's objects join the current heap, and t is empty
   again. Gives t's value. */
static Value transfer_take(Transfer *t) {
    if (t->heap) gc_heap_adopt(t->heap);
    for (size_t i = 0; i < t->ndicts; i++) dict_intern_keys(t->dicts[i]);
    while (t->keys) { KeyChunk *next = t->keys->next; free(t->keys); t->keys = next; }
    free(t->dicts);
    Value v = t->value;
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
    /* A batch: the caller sets name and items, then job; the worker sets
       results (or fatal, an error for the whole batch), then done. */
    int busy, job, done;
    char name[128];
    Transfer items, results;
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
   first error, [false, its text] and no more. The results are built in a
   transfer, for the caller to adopt. */
static void worker_run(Worker *w) {
    Value items = transfer_take(&w->items);
    Value fn = (Value)glow_embed_get_global(w->name);
    if (GET_TYPE(fn) == VAL_NONE) {
        snprintf(w->fatal, sizeof w->fatal, "parallel.map: the module defines no function %s", w->name);
        return;
    }
    List *l = AS_LIST(items);
    Transfer *r = &w->results;
    GlowHeap *mine = transfer_enter(r);
    List *out = list_new(l->size ? l->size : 1);
    r->value = value_list(out);
    glow_heap = mine;
    for (int i = 0; i < l->size; i++) {
        GlowValue result;
        int failed = glow_embed_call(fn, 1, (const GlowValue *)&l->items[i], &result);
        const char *error = failed ? glow_embed_last_error() : NULL;
        transfer_enter(r);
        List *pair = list_new(2);
        list_push(out, value_list(pair));
        Value copied;
        if (!failed && copy(r, (Value)result, 0, &copied)) {
            list_push(pair, value_bool(1));
            list_push(pair, copied);
        } else {
            if (!failed) error = "its result nests more than 1000 levels deep (or contains itself)";
            list_push(pair, value_bool(0));
            list_push(pair, value_string_copy(error));
        }
        glow_heap = mine;
        if (error) break;
    }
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
    Transfer items = {0};
    if (!transfer_make(&items, args[2])) {
        transfer_take(&items);   /* its part copy becomes garbage here */
        return worker_fail("parallel.map: an item nests more than 1000 levels deep (or contains itself)");
    }
    pthread_mutex_lock(&w->mutex);
    if (w->busy) {
        pthread_mutex_unlock(&w->mutex);
        transfer_take(&items);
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
    Transfer results = w->results;
    w->results = (Transfer){0};
    char fatal[sizeof w->fatal];
    memcpy(fatal, w->fatal, sizeof fatal);
    w->busy = 0;
    pthread_mutex_unlock(&w->mutex);
    glow_gil_acquire();

    Value out = transfer_take(&results);
    if (fatal[0]) return worker_fail("%s", fatal);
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
