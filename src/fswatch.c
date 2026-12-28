/* fs.watch: being told when files change, instead of looking again and again.

   fs.watch(dir)                 -> a watcher for dir and every folder below it
   fs.changes(watcher, ms=none)  -> the paths changed since the last call; waits
                                    for the first one, at most ms milliseconds
                                    ([] when none came in time)
   fs.unwatch(watcher)

   The system reports the changes: inotify on Linux, FSEvents on macOS,
   ReadDirectoryChangesW on Windows. The thread sleeps while it waits, with
   the GIL released. A path may be reported more than once, and a folder
   whose events were too many to keep is reported as the folder itself. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "glowlang.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#if defined(_WIN32)
#include <windows.h>
#define FSW_SEP '\\'
#elif defined(__linux__)
#include <dirent.h>
#include <limits.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#define FSW_SEP '/'
#elif defined(__APPLE__)
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <limits.h>
#include <sys/stat.h>
#include <time.h>
#define FSW_SEP '/'
#endif

static Value fsw_fail(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

#if defined(_WIN32) || defined(__linux__) || defined(__APPLE__)

/* Changed paths gathered by one wait, without repeats. */
typedef struct { char **items; int n, cap; } PathList;

static void paths_add(PathList *l, const char *path, size_t len) {
    for (int i = 0; i < l->n; i++)
        if (strlen(l->items[i]) == len && !memcmp(l->items[i], path, len)) return;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 16;
        char **grown = realloc(l->items, (size_t)cap * sizeof *grown);
        if (!grown) return;
        l->items = grown; l->cap = cap;
    }
    char *s = malloc(len + 1);
    if (!s) return;
    memcpy(s, path, len); s[len] = '\0';
    l->items[l->n++] = s;
}

static void paths_add_joined(PathList *l, const char *dir, const char *name, size_t name_len) {
    size_t dl = strlen(dir);
    char *s = malloc(dl + 1 + name_len + 1);
    if (!s) return;
    memcpy(s, dir, dl);
    size_t n = dl;
    if (name_len) { s[n++] = FSW_SEP; memcpy(s + n, name, name_len); n += name_len; }
    paths_add(l, s, n);
    free(s);
}

static void paths_free(PathList *l) {
    for (int i = 0; i < l->n; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL; l->n = l->cap = 0;
}

typedef struct Watcher {
    int gen;
    int in_use;            /* a slot of the table */
    int waiting;           /* a thread is in fs.changes */
    char *root;            /* as the program gave it */
#if defined(__linux__)
    int fd, root_wd;
    struct { int wd; char *path; } *dirs;
    int ndirs, dirs_cap;
#elif defined(_WIN32)
    HANDLE dir, event;
    OVERLAPPED ov;
    DWORD buf[16384];      /* 64 KB of FILE_NOTIFY_INFORMATION, DWORD-aligned */
    int reading;           /* a ReadDirectoryChangesW is outstanding */
#elif defined(__APPLE__)
    FSEventStreamRef stream;
    dispatch_queue_t queue;
    pthread_mutex_t lock;
    pthread_cond_t arrived;
    PathList pending;      /* filled by the FSEvents queue */
    int gone;              /* the folder was removed or moved */
    char real[PATH_MAX];   /* root with symlinks resolved, as FSEvents reports it */
    struct timespec began; /* when watching began, on the clock file times use */
#endif
} Watcher;

#define FSW_MAX 64
static Watcher *watchers[FSW_MAX];
static int watcher_gen;
static pthread_mutex_t watchers_lock = PTHREAD_MUTEX_INITIALIZER;

/* The watcher for a handle, marked as waited on, or NULL with an error set
   (none for a closed one when closed_ok). */
static Watcher *watcher_take(Value h, const char *fn, int closed_ok) {
    if (GET_TYPE(h) != VAL_INT) { fsw_fail("%s: not a watcher", fn); return NULL; }
    int64_t id = AS_INT(h);
    int idx = (int)(id & 0xFFFF) - 1;
    Watcher *w = NULL;
    pthread_mutex_lock(&watchers_lock);
    if (idx >= 0 && idx < FSW_MAX && watchers[idx] && watchers[idx]->gen == (int)(id >> 16)) w = watchers[idx];
    if (w && w->waiting) { pthread_mutex_unlock(&watchers_lock); fsw_fail("%s: another thread is waiting on this watcher", fn); return NULL; }
    if (w) w->waiting = 1;
    pthread_mutex_unlock(&watchers_lock);
    if (!w && !closed_ok) fsw_fail("%s: the watcher is closed", fn);
    return w;
}

static void watcher_put(Watcher *w) {
    pthread_mutex_lock(&watchers_lock);
    w->waiting = 0;
    pthread_mutex_unlock(&watchers_lock);
}

/* ---- Linux: inotify, one watch per folder ---- */
#if defined(__linux__)

#define FSW_MASK (IN_MODIFY | IN_CLOSE_WRITE | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | \
                  IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR)

static const char *dir_of(Watcher *w, int wd) {
    for (int i = 0; i < w->ndirs; i++) if (w->dirs[i].wd == wd) return w->dirs[i].path;
    return NULL;
}

/* Watches dir and the folders below it. 0 when dir itself cannot be watched;
   a folder below that cannot be (gone already, no permission) is skipped.
   For a folder that has just appeared, found gets what is already in it:
   it was written before its watch began. */
static int watch_tree(Watcher *w, const char *dir, PathList *found) {
    int wd = inotify_add_watch(w->fd, dir, FSW_MASK);
    if (wd < 0) return 0;
    if (!dir_of(w, wd)) {
        if (w->ndirs == w->dirs_cap) {
            int cap = w->dirs_cap ? w->dirs_cap * 2 : 16;
            void *grown = realloc(w->dirs, (size_t)cap * sizeof *w->dirs);
            if (!grown) return 1;
            w->dirs = grown; w->dirs_cap = cap;
        }
        w->dirs[w->ndirs].wd = wd;
        w->dirs[w->ndirs].path = strdup(dir);
        w->ndirs++;
    }
    DIR *d = opendir(dir);
    if (!d) return 1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof sub, "%s/%s", dir, e->d_name) >= (int)sizeof sub) continue;
        if (found) paths_add(found, sub, strlen(sub));
        struct stat st;
        if (lstat(sub, &st) == 0 && S_ISDIR(st.st_mode)) watch_tree(w, sub, found);
    }
    closedir(d);
    return 1;
}

static int watcher_open(Watcher *w, char *err, size_t errlen) {
    w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (w->fd < 0) { snprintf(err, errlen, "%s", strerror(errno)); return 0; }
    if (!watch_tree(w, w->root, NULL) || !w->ndirs) { snprintf(err, errlen, "%s", strerror(errno)); close(w->fd); free(w->dirs); return 0; }
    w->root_wd = w->dirs[0].wd;
    return 1;
}

static void watcher_close(Watcher *w) {
    close(w->fd);
    for (int i = 0; i < w->ndirs; i++) free(w->dirs[i].path);
    free(w->dirs);
}

/* Reads every event waiting; new folders are watched too. */
static void read_events(Watcher *w, PathList *out) {
    char buf[65536] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t n = read(w->fd, buf, sizeof buf);
        if (n <= 0) return;
        for (char *p = buf; p < buf + n; ) {
            struct inotify_event *ev = (struct inotify_event*)p;
            p += sizeof *ev + ev->len;
            if (ev->mask & IN_Q_OVERFLOW) { paths_add(out, w->root, strlen(w->root)); continue; }
            const char *dir = dir_of(w, ev->wd);
            if (!dir) continue;
            if (ev->mask & IN_IGNORED) {
                for (int i = 0; i < w->ndirs; i++) if (w->dirs[i].wd == ev->wd) {
                    free(w->dirs[i].path);
                    w->dirs[i] = w->dirs[--w->ndirs];
                    break;
                }
                continue;
            }
            size_t nl = ev->len ? strlen(ev->name) : 0;
            paths_add_joined(out, dir, ev->name, nl);
            if ((ev->mask & IN_ISDIR) && (ev->mask & (IN_CREATE | IN_MOVED_TO))) {
                char sub[PATH_MAX];
                if (snprintf(sub, sizeof sub, "%s/%s", dir, ev->name) < (int)sizeof sub) watch_tree(w, sub, out);
            }
        }
    }
}

static int watcher_wait(Watcher *w, double ms, PathList *out) {
    double end = glow_monotonic_s() + ms / 1000;
    for (;;) {
        read_events(w, out);
        if (out->n) return 1;
        if (!dir_of(w, w->root_wd)) return 0;   /* the folder was removed */
        int t = -1;
        if (ms >= 0) {
            double left = (end - glow_monotonic_s()) * 1000;
            if (left <= 0) return 1;
            t = left >= INT_MAX ? INT_MAX : (int)left + 1;
        }
        struct pollfd p = { w->fd, POLLIN, 0 };
        if (poll(&p, 1, t) < 0 && errno != EINTR) return 0;
    }
}

/* ---- Windows: ReadDirectoryChangesW over the whole tree ---- */
#elif defined(_WIN32)

#define FSW_FILTER (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | \
                    FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION)

static int start_read(Watcher *w) {
    ResetEvent(w->event);
    memset(&w->ov, 0, sizeof w->ov);
    w->ov.hEvent = w->event;
    w->reading = ReadDirectoryChangesW(w->dir, w->buf, sizeof w->buf, TRUE, FSW_FILTER, NULL, &w->ov, NULL) != 0;
    return w->reading;
}

static int watcher_open(Watcher *w, char *err, size_t errlen) {
    int wn = MultiByteToWideChar(CP_UTF8, 0, w->root, -1, NULL, 0);
    wchar_t *wroot = wn > 0 ? malloc((size_t)wn * sizeof(wchar_t)) : NULL;
    if (!wroot) { snprintf(err, errlen, "the folder name is not valid UTF-8"); return 0; }
    MultiByteToWideChar(CP_UTF8, 0, w->root, -1, wroot, wn);
    w->dir = CreateFileW(wroot, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    free(wroot);
    if (w->dir == INVALID_HANDLE_VALUE) { snprintf(err, errlen, "error %lu", GetLastError()); return 0; }
    w->event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!w->event || !start_read(w)) {
        snprintf(err, errlen, "error %lu", GetLastError());
        if (w->event) CloseHandle(w->event);
        CloseHandle(w->dir);
        return 0;
    }
    return 1;
}

static void watcher_close(Watcher *w) {
    if (w->reading) {
        DWORD n;
        CancelIoEx(w->dir, &w->ov);
        GetOverlappedResult(w->dir, &w->ov, &n, TRUE);
    }
    CloseHandle(w->event);
    CloseHandle(w->dir);
}

/* 0 once the folder can no longer be read: it was removed, say. */
static int watcher_wait(Watcher *w, double ms, PathList *out) {
    double end = glow_monotonic_s() + ms / 1000;
    while (!out->n && w->reading) {
        DWORD t = INFINITE;
        if (ms >= 0) {
            double left = (end - glow_monotonic_s()) * 1000;
            if (left <= 0) return 1;
            t = left >= 4e9 ? 4000000000u : (DWORD)left + 1;
        }
        if (WaitForSingleObject(w->event, t) != WAIT_OBJECT_0) return 1;
        DWORD n = 0;
        if (!GetOverlappedResult(w->dir, &w->ov, &n, FALSE)) { w->reading = 0; break; }
        if (n == 0) paths_add(out, w->root, strlen(w->root));   /* more changes than the buffer held */
        for (char *p = (char*)w->buf; n; ) {
            FILE_NOTIFY_INFORMATION *fi = (FILE_NOTIFY_INFORMATION*)p;
            char name[4 * MAX_PATH];
            int len = WideCharToMultiByte(CP_UTF8, 0, fi->FileName, (int)(fi->FileNameLength / sizeof(WCHAR)),
                                          name, sizeof name, NULL, NULL);
            if (len > 0) paths_add_joined(out, w->root, name, (size_t)len);
            if (!fi->NextEntryOffset) break;
            p += fi->NextEntryOffset;
        }
        start_read(w);
    }
    return out->n || w->reading;
}

/* ---- macOS: an FSEvents stream on a queue of its own ---- */
#elif defined(__APPLE__)

/* FSEvents numbers a change when its daemon gets to it, so a change made
   just before the stream started can still be delivered. The kernel sets a
   file's ctime on every change and nothing can set it back, so a created or
   modified path whose ctime is older than the watcher changed before it.
   Renames and removals are kept: a moved file keeps its old ctime, and a
   removed one has none. */
static int changed_before(Watcher *w, const char *path, FSEventStreamEventFlags f) {
    if (f & (kFSEventStreamEventFlagItemRenamed | kFSEventStreamEventFlagItemRemoved |
             kFSEventStreamEventFlagRootChanged | kFSEventStreamEventFlagMustScanSubDirs)) return 0;
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    return st.st_ctimespec.tv_sec < w->began.tv_sec ||
           (st.st_ctimespec.tv_sec == w->began.tv_sec && st.st_ctimespec.tv_nsec < w->began.tv_nsec);
}

static void fsevents_cb(ConstFSEventStreamRef s, void *info, size_t n, void *paths,
                        const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)s; (void)ids;
    Watcher *w = info;
    char **p = paths;
    size_t rl = strlen(w->real);
    pthread_mutex_lock(&w->lock);
    for (size_t i = 0; i < n; i++) {
        if (flags[i] & kFSEventStreamEventFlagRootChanged) w->gone = 1;
        if (changed_before(w, p[i], flags[i])) continue;
        /* Report it under the folder name the program gave. */
        if (!strncmp(p[i], w->real, rl) && (p[i][rl] == '/' || !p[i][rl])) {
            const char *rest = p[i][rl] ? p[i] + rl + 1 : "";
            paths_add_joined(&w->pending, w->root, rest, strlen(rest));
        } else paths_add(&w->pending, p[i], strlen(p[i]));
    }
    pthread_cond_broadcast(&w->arrived);
    pthread_mutex_unlock(&w->lock);
}

static int watcher_open(Watcher *w, char *err, size_t errlen) {
    if (!realpath(w->root, w->real)) { snprintf(err, errlen, "%s", strerror(errno)); return 0; }
    clock_gettime(CLOCK_REALTIME, &w->began);
    pthread_mutex_init(&w->lock, NULL);
    pthread_cond_init(&w->arrived, NULL);
    CFStringRef dir = CFStringCreateWithCString(NULL, w->real, kCFStringEncodingUTF8);
    CFArrayRef dirs = CFArrayCreate(NULL, (const void **)&dir, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext ctx = { 0, w, NULL, NULL, NULL };
    w->stream = FSEventStreamCreate(NULL, fsevents_cb, &ctx, dirs, kFSEventStreamEventIdSinceNow, 0.05,
                                    kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                    kFSEventStreamCreateFlagWatchRoot);
    CFRelease(dirs);
    CFRelease(dir);
    if (!w->stream) { snprintf(err, errlen, "FSEvents refused it"); return 0; }
    w->queue = dispatch_queue_create("glowlang.fs.watch", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(w->stream, w->queue);
    if (!FSEventStreamStart(w->stream)) {
        FSEventStreamInvalidate(w->stream);
        FSEventStreamRelease(w->stream);
        dispatch_release(w->queue);
        snprintf(err, errlen, "FSEvents could not start");
        return 0;
    }
    return 1;
}

static void watcher_close(Watcher *w) {
    FSEventStreamStop(w->stream);
    FSEventStreamInvalidate(w->stream);   /* no callback runs after this */
    FSEventStreamRelease(w->stream);
    dispatch_release(w->queue);
    paths_free(&w->pending);
    pthread_cond_destroy(&w->arrived);
    pthread_mutex_destroy(&w->lock);
}

static int watcher_wait(Watcher *w, double ms, PathList *out) {
    double end = glow_monotonic_s() + ms / 1000;
    pthread_mutex_lock(&w->lock);
    while (!w->pending.n && !w->gone) {
        if (ms < 0) { pthread_cond_wait(&w->arrived, &w->lock); continue; }
        double left = (end - glow_monotonic_s()) * 1000;
        if (left <= 0) break;
        glow_cond_timed_wait(&w->arrived, &w->lock, left >= 2e9 ? 2000000000L : (long)left + 1);
    }
    *out = w->pending;
    memset(&w->pending, 0, sizeof w->pending);
    int ok = out->n || !w->gone;
    pthread_mutex_unlock(&w->lock);
    return ok;
}
#endif

static Value fs_watch(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return fsw_fail("fs.watch: give the folder to watch");
    if (!glow_check_os_text(args[0], "fs.watch")) return value_none();
    const char *root = AS_STRING(args[0]);
    Watcher *w = calloc(1, sizeof *w);
    if (!w || !(w->root = strdup(root))) { free(w); return fsw_fail("fs.watch: out of memory"); }
    char err[256] = "";
    glow_gil_release();
    int ok = watcher_open(w, err, sizeof err);
    glow_gil_acquire();
    if (!ok) { free(w->root); free(w); return fsw_fail("fs.watch: cannot watch %s: %s", root, err); }
    pthread_mutex_lock(&watchers_lock);
    int idx = -1;
    for (int i = 0; i < FSW_MAX; i++) if (!watchers[i]) { idx = i; break; }
    if (idx >= 0) { w->gen = ++watcher_gen & 0x7FFF; watchers[idx] = w; }
    pthread_mutex_unlock(&watchers_lock);
    if (idx < 0) {
        watcher_close(w); free(w->root); free(w);
        return fsw_fail("fs.watch: %d folders are watched already", FSW_MAX);
    }
    return value_int(((int64_t)w->gen << 16) | (idx + 1));
}

static Value fs_changes(int argc, Value *args) {
    if (argc < 1) return fsw_fail("fs.changes: give the watcher");
    double ms = -1;
    if (argc > 1 && GET_TYPE(args[1]) != VAL_NONE) {
        if (GET_TYPE(args[1]) != VAL_INT && GET_TYPE(args[1]) != VAL_FLOAT) return fsw_fail("fs.changes: the timeout is in milliseconds");
        ms = val_to_double(args[1]);
        if (ms < 0) ms = 0;
    }
    Watcher *w = watcher_take(args[0], "fs.changes", 0);
    if (!w) return value_none();
    PathList got = {0};
    glow_gil_release();
    int ok = watcher_wait(w, ms, &got);
    glow_gil_acquire();
    /* Before watcher_put: once put, another thread may unwatch and free it. */
    if (!ok) fsw_fail("fs.changes: %s is gone or can no longer be watched", w->root);
    watcher_put(w);
    if (!ok) { paths_free(&got); return value_none(); }
    List *l = list_new(got.n ? got.n : 1);
    Value lv = value_list(l);
    for (int i = 0; i < got.n; i++) list_push(l, value_string_copy(got.items[i]));
    paths_free(&got);
    return lv;
}

static Value fs_unwatch(int argc, Value *args) {
    if (argc < 1) return fsw_fail("fs.unwatch: give the watcher");
    Watcher *w = watcher_take(args[0], "fs.unwatch", 1);   /* closing twice is fine */
    if (!w) return value_none();
    pthread_mutex_lock(&watchers_lock);
    watchers[(AS_INT(args[0]) & 0xFFFF) - 1] = NULL;
    pthread_mutex_unlock(&watchers_lock);
    watcher_close(w);
    free(w->root);
    free(w);
    return value_none();
}

#else

static Value fs_watch(int argc, Value *args) {
    (void)argc; (void)args;
    return fsw_fail("fs.watch: not supported on this system");
}
static Value fs_changes(int argc, Value *args) { return fs_watch(argc, args); }
static Value fs_unwatch(int argc, Value *args) { return fs_watch(argc, args); }

#endif

void glow_fswatch_register(Dict *fs) {
    dict_set(fs, "watch", native_func_new("watch", fs_watch));
    dict_set(fs, "changes", native_func_new("changes", fs_changes));
    dict_set(fs, "unwatch", native_func_new("unwatch", fs_unwatch));
}
