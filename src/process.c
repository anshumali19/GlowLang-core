/* process: run other programs and talk to them.
 *
 *   process.run(cmd, opts)    run to completion; returns
 *                             {code, stdout, stderr, ok, timed_out}
 *   process.start(cmd, opts)  start a long-running program with piped
 *                             stdin/stdout; returns a handle for
 *                             send / read_line / read_all / close_input /
 *                             wait / kill / alive / pid / close
 *   process.find(name)        full path of a program on PATH, or none
 *
 * cmd is a list ["python", "-c", "print(1)"], run directly with no shell, so
 * arguments are passed exactly as given; or a string, run by the system
 * shell (/bin/sh -c, or cmd.exe /c on Windows).
 *
 * opts (all optional): input (text for stdin), cwd, env (dict merged over
 * the current environment; a none value removes a variable), timeout
 * (seconds), stdout ("pipe" | "inherit" | "null"), stderr ("pipe" |
 * "stdout" | "inherit" | "null").
 *
 * Blocking waits release the GIL so other GlowLang threads keep running.
 * Started programs are killed when GlowLang exits; on timeout the whole
 * process tree is killed (a job object on Windows, a process group
 * elsewhere).
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* pipe2 */
#endif
#include "glowlang.h"
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#include <wctype.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#include <sys/event.h>
#define GLOW_KQUEUE 1
#endif
extern char **environ;
#endif

/* ---- values and errors ---- */

static Value proc_error(const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

/* Check the full text before a C string reaches the OS or a permission rule. */
int glow_check_os_text(Value v, const char *fn) {
    if (glow_text_has_nul(v)) {
        proc_error("%s: argument contains a NUL character", fn);
        return 0;
    }
    return 1;
}

static int is_str(Value v) { return GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD); }

static int is_number(Value v) { return GET_TYPE(v) == VAL_INT || GET_TYPE(v) == VAL_FLOAT; }

/* A malloc'd copy of a GlowLang string; *len gets its byte length. */
static char *dup_str(Value v, size_t *len) {
    const char *s = rope_flatten(v);
    size_t n = rope_length(v);
    char *out = malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, s, n);
    out[n] = '\0';
    if (len) *len = n;
    return out;
}

/* ---- byte buffer ---- */

typedef struct { char *p; size_t n, cap; } Buf;

static int buf_add(Buf *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        while (cap < b->n + n + 1) cap *= 2;
        char *p = realloc(b->p, cap);
        if (!p) return 0;
        b->p = p;
        b->cap = cap;
    }
    memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
    return 1;
}

static void buf_free(Buf *b) { free(b->p); b->p = NULL; b->n = b->cap = 0; }

/* ---- options ---- */

enum { IO_PIPE, IO_INHERIT, IO_NULL, IO_STDOUT };

typedef struct {
    char **argv;          /* NULL-terminated, when cmd is a list */
    int argc;
    char *shell;          /* the command string, when cmd is a string */
    char *cwd;
    int env_set;          /* opts has env */
    int env_n;
    char **env_keys;
    char **env_vals;      /* NULL entry: remove the variable */
    char *input;
    size_t input_len;
    int has_input;
    double timeout;       /* < 0: none */
    int out_mode, err_mode;
} Opts;

static void opts_free(Opts *o) {
    for (int i = 0; i < o->argc; i++) free(o->argv[i]);
    free(o->argv);
    free(o->shell);
    free(o->cwd);
    for (int i = 0; i < o->env_n; i++) { free(o->env_keys[i]); free(o->env_vals[i]); }
    free(o->env_keys);
    free(o->env_vals);
    free(o->input);
    memset(o, 0, sizeof(*o));
}

static int parse_mode(Value v, int allow_stdout, int *mode, const char *fn, const char *what) {
    if (GET_TYPE(v) == VAL_NONE) return 1;
    if (is_str(v) && !glow_check_os_text(v, fn)) return 0;
    const char *s = is_str(v) ? AS_STRING(v) : "";
    if (!strcmp(s, "pipe")) *mode = IO_PIPE;
    else if (!strcmp(s, "inherit")) *mode = IO_INHERIT;
    else if (!strcmp(s, "null")) *mode = IO_NULL;
    else if (allow_stdout && !strcmp(s, "stdout")) *mode = IO_STDOUT;
    else {
        proc_error("%s: %s must be \"pipe\", %s\"inherit\" or \"null\"", fn, what, allow_stdout ? "\"stdout\", " : "");
        return 0;
    }
    return 1;
}

/* Read cmd and opts into o. Returns 0 (with an exception set) on bad input. */
static int parse_args(const char *fn, int argc, Value *args, int started, Opts *o) {
    memset(o, 0, sizeof(*o));
    o->timeout = -1;
    o->out_mode = IO_PIPE;
    o->err_mode = started ? IO_INHERIT : IO_PIPE;
    if (argc < 1) { proc_error("%s: expected a command (a list of strings or a string)", fn); return 0; }

    Value cmd = args[0];
    if (is_str(cmd)) {
        if (rope_length(cmd) == 0) { proc_error("%s: the command is empty", fn); return 0; }
        if (!glow_check_os_text(cmd, fn)) return 0;
        o->shell = dup_str(cmd, NULL);
    } else if (GET_TYPE(cmd) == VAL_LIST) {
        List *l = AS_LIST(cmd);
        if (l->size == 0) { proc_error("%s: the command list is empty", fn); return 0; }
        o->argv = calloc((size_t)l->size + 1, sizeof(char *));
        for (int i = 0; i < l->size; i++) {
            if (!is_str(l->items[i])) { proc_error("%s: command item %d is not a string", fn, i); opts_free(o); return 0; }
            size_t n;
            o->argv[i] = dup_str(l->items[i], &n);
            o->argc = i + 1;
            if (strlen(o->argv[i]) != n) { proc_error("%s: command item %d contains a NUL character", fn, i); opts_free(o); return 0; }
        }
        if (o->argv[0][0] == '\0') { proc_error("%s: the program name is empty", fn); opts_free(o); return 0; }
    } else {
        proc_error("%s: expected a command (a list of strings or a string)", fn);
        return 0;
    }

    if (argc < 2 || GET_TYPE(args[1]) == VAL_NONE) return 1;
    if (GET_TYPE(args[1]) != VAL_DICT) { proc_error("%s: options must be a dict", fn); opts_free(o); return 0; }
    Dict *d = AS_DICT(args[1]);

    Value v = dict_get(d, "cwd");
    if (is_str(v) && !glow_check_os_text(v, fn)) { opts_free(o); return 0; }
    if (is_str(v)) o->cwd = dup_str(v, NULL);
    else if (GET_TYPE(v) != VAL_NONE) { proc_error("%s: cwd must be a string", fn); opts_free(o); return 0; }

    v = dict_get(d, "input");
    if (is_str(v)) {
        if (started) { proc_error("%s: input is for process.run; use process.send", fn); opts_free(o); return 0; }
        o->input = dup_str(v, &o->input_len);
        o->has_input = 1;
    } else if (GET_TYPE(v) != VAL_NONE) { proc_error("%s: input must be a string", fn); opts_free(o); return 0; }

    v = dict_get(d, "timeout");
    if (is_number(v)) {
        if (started) { proc_error("%s: timeout is for process.run; pass it to read_line or wait", fn); opts_free(o); return 0; }
        o->timeout = val_to_double(v);
        if (o->timeout < 0) o->timeout = 0;
    } else if (GET_TYPE(v) != VAL_NONE) { proc_error("%s: timeout must be a number of seconds", fn); opts_free(o); return 0; }

    if (!parse_mode(dict_get(d, "stdout"), 0, &o->out_mode, fn, "stdout")) { opts_free(o); return 0; }
    if (!parse_mode(dict_get(d, "stderr"), !started, &o->err_mode, fn, "stderr")) { opts_free(o); return 0; }
    if (started && o->err_mode == IO_PIPE) {
        /* An unread stderr pipe fills up and blocks the program. */
        proc_error("%s: stderr must be \"inherit\" or \"null\" for started programs", fn);
        opts_free(o); return 0;
    }

    v = dict_get(d, "env");
    if (GET_TYPE(v) == VAL_DICT) {
        Dict *e = AS_DICT(v);
        o->env_set = 1;
        o->env_keys = calloc((size_t)e->size + 1, sizeof(char *));
        o->env_vals = calloc((size_t)e->size + 1, sizeof(char *));
        for (int i = 0; i < e->capacity; i++) {
            if (GET_TYPE(e->keys[i]) == VAL_NONE) continue;
            const char *k = DICT_KEY_TEXT(e->keys[i]);
            Value ev = e->values[i];
            if (!glow_check_os_text(e->keys[i], fn) || !glow_check_os_text(ev, fn)) {
                opts_free(o);
                return 0;
            }
            if (!k[0] || strchr(k, '=')) { proc_error("%s: bad environment variable name \"%s\"", fn, k); opts_free(o); return 0; }
            char *val = NULL;
            if (is_str(ev)) val = dup_str(ev, NULL);
            else if (is_number(ev) || GET_TYPE(ev) == VAL_BOOL) {
                char tmp[64];
                if (GET_TYPE(ev) == VAL_BOOL) snprintf(tmp, sizeof(tmp), "%s", (ev & 1) ? "true" : "false");
                else if (GET_TYPE(ev) == VAL_INT) glow_int_to_text(AS_INT(ev), tmp);
                else snprintf(tmp, sizeof(tmp), "%.17g", val_to_double(ev));
                val = strdup(tmp);
            } else if (GET_TYPE(ev) != VAL_NONE) { proc_error("%s: env value for \"%s\" must be a string", fn, k); opts_free(o); return 0; }
            o->env_keys[o->env_n] = strdup(k);
            o->env_vals[o->env_n] = val;
            o->env_n++;
        }
    } else if (GET_TYPE(v) != VAL_NONE) { proc_error("%s: env must be a dict", fn); opts_free(o); return 0; }
    return 1;
}

/* The value PATH will have in the child. */
static const char *env_override(const Opts *o, const char *name, int *found) {
    for (int i = 0; i < o->env_n; i++) {
#ifdef _WIN32
        if (!_stricmp(o->env_keys[i], name)) { *found = 1; return o->env_vals[i]; }
#else
        if (!strcmp(o->env_keys[i], name)) { *found = 1; return o->env_vals[i]; }
#endif
    }
    *found = 0;
    return NULL;
}

/* ================================================================
 *  Windows
 * ================================================================ */
#ifdef _WIN32

static wchar_t *to_wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    if (n <= 0) return NULL;
    wchar_t *w = malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char *to_utf8(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *s = malloc((size_t)n);
    if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

static void win_error(char *err, size_t errsz, const char *what, DWORD code) {
    char sys[512] = "";
    FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, sys, sizeof(sys), NULL);
    size_t n = strlen(sys);
    while (n && (sys[n - 1] == '\n' || sys[n - 1] == '\r' || sys[n - 1] == '.')) sys[--n] = '\0';
    snprintf(err, errsz, "%s: %s", what, sys[0] ? sys : "unknown error");
}

static int is_file_w(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static int has_ext_w(const wchar_t *name) {
    const wchar_t *base = name;
    for (const wchar_t *p = name; *p; p++) if (*p == L'\\' || *p == L'/' || *p == L':') base = p + 1;
    return wcschr(base, L'.') != NULL;
}

/* Try dir\name, and dir\name + each PATHEXT extension when name has none. */
static wchar_t *try_candidates(const wchar_t *dir, size_t dirlen, const wchar_t *name, const wchar_t *pathext) {
    size_t nlen = wcslen(name);
    wchar_t *buf = malloc((dirlen + nlen + 64 + 2) * sizeof(wchar_t));
    if (!buf) return NULL;
    size_t at = 0;
    if (dirlen) {
        memcpy(buf, dir, dirlen * sizeof(wchar_t));
        at = dirlen;
        if (buf[at - 1] != L'\\' && buf[at - 1] != L'/') buf[at++] = L'\\';
    }
    memcpy(buf + at, name, (nlen + 1) * sizeof(wchar_t));
    if (has_ext_w(name)) {
        if (is_file_w(buf)) return buf;
        free(buf);
        return NULL;
    }
    const wchar_t *e = pathext;
    while (*e) {
        const wchar_t *end = wcschr(e, L';');
        size_t elen = end ? (size_t)(end - e) : wcslen(e);
        if (elen > 0 && elen < 60) {
            memcpy(buf + at + nlen, e, elen * sizeof(wchar_t));
            buf[at + nlen + elen] = 0;
            if (is_file_w(buf)) return buf;
        }
        if (!end) break;
        e = end + 1;
    }
    free(buf);
    return NULL;
}

/* Full path of a program: as given when it contains a path, else from PATH
   (the current folder is not searched). */
static wchar_t *resolve_program(const char *name, const Opts *o) {
    wchar_t *wname = to_wide(name);
    if (!wname) return NULL;
    wchar_t pathext[512];
    if (!GetEnvironmentVariableW(L"PATHEXT", pathext, 512)) wcscpy(pathext, L".COM;.EXE;.BAT;.CMD");
    wchar_t *found = NULL;
    if (wcspbrk(wname, L"\\/:")) {
        found = try_candidates(L"", 0, wname, pathext);
    } else {
        int over = 0;
        const char *opath = o ? env_override(o, "PATH", &over) : NULL;
        wchar_t *path = NULL;
        if (over) path = opath ? to_wide(opath) : NULL;
        else {
            DWORD n = GetEnvironmentVariableW(L"PATH", NULL, 0);
            if (n) { path = malloc(n * sizeof(wchar_t)); if (path) GetEnvironmentVariableW(L"PATH", path, n); }
        }
        for (wchar_t *d = path; d && *d && !found;) {
            wchar_t *end = wcschr(d, L';');
            size_t len = end ? (size_t)(end - d) : wcslen(d);
            wchar_t *dir = d;
            if (len >= 2 && dir[0] == L'"' && dir[len - 1] == L'"') { dir++; len -= 2; }
            if (len) found = try_candidates(dir, len, wname, pathext);
            if (!end) break;
            d = end + 1;
        }
        free(path);
    }
    free(wname);
    return found;
}

static int is_batch_w(const wchar_t *p) {
    size_t n = wcslen(p);
    return n > 4 && (!_wcsicmp(p + n - 4, L".bat") || !_wcsicmp(p + n - 4, L".cmd"));
}

/* Append one argument quoted the way CommandLineToArgvW and the C runtime
   read it back. */
static void append_arg(Buf *b, const char *a) {
    if (a[0] && !strpbrk(a, " \t\n\v\"")) { buf_add(b, a, strlen(a)); return; }
    buf_add(b, "\"", 1);
    for (const char *p = a;; p++) {
        size_t slashes = 0;
        while (*p == '\\') { slashes++; p++; }
        if (!*p) { for (size_t i = 0; i < slashes * 2; i++) buf_add(b, "\\", 1); break; }
        if (*p == '"') { for (size_t i = 0; i < slashes * 2 + 1; i++) buf_add(b, "\\", 1); }
        else { for (size_t i = 0; i < slashes; i++) buf_add(b, "\\", 1); }
        buf_add(b, p, 1);
    }
    buf_add(b, "\"", 1);
}

/* cmd.exe re-reads a batch file's command line with its own rules, so only
   arguments it cannot misread are allowed (see CVE-2024-24576). */
static int append_batch_arg(Buf *b, const char *a) {
    if (strpbrk(a, "\"%\r\n")) return 0;
    if (!a[0] || strpbrk(a, " \t&|<>()^,;=!")) { buf_add(b, "\"", 1); buf_add(b, a, strlen(a)); buf_add(b, "\"", 1); }
    else buf_add(b, a, strlen(a));
    return 1;
}

static wchar_t *system_cmd_exe(void) {
    wchar_t dir[MAX_PATH];
    UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (!n || n > MAX_PATH - 10) return _wcsdup(L"C:\\Windows\\System32\\cmd.exe");
    wchar_t *p = malloc((n + 10) * sizeof(wchar_t));
    swprintf(p, n + 10, L"%ls\\cmd.exe", dir);
    return p;
}

static int name_cmp(const void *a, const void *b) {
    const wchar_t *x = *(const wchar_t *const *)a, *y = *(const wchar_t *const *)b;
    /* Compare the names only (up to '='; a leading '=' is part of the name). */
    for (;; x++, y++) {
        wchar_t cx = (*x == L'=' && x != *(const wchar_t *const *)a) ? 0 : towupper(*x);
        wchar_t cy = (*y == L'=' && y != *(const wchar_t *const *)b) ? 0 : towupper(*y);
        if (cx != cy || !cx) return (int)cx - (int)cy;
    }
}

static int same_name(const wchar_t *entry, const wchar_t *name) {
    size_t n = wcslen(name);
    return !_wcsnicmp(entry, name, n) && entry[n] == L'=';
}

/* A sorted environment block: the current environment with the overrides. */
static wchar_t *build_env_block(const Opts *o) {
    wchar_t *cur = GetEnvironmentStringsW();
    size_t count = 0;
    for (wchar_t *p = cur; *p; p += wcslen(p) + 1) count++;
    wchar_t **items = calloc(count + (size_t)o->env_n + 1, sizeof(wchar_t *));
    wchar_t **wkeys = calloc((size_t)o->env_n + 1, sizeof(wchar_t *));
    size_t n = 0;
    for (int i = 0; i < o->env_n; i++) wkeys[i] = to_wide(o->env_keys[i]);
    for (wchar_t *p = cur; *p; p += wcslen(p) + 1) {
        int replaced = 0;
        for (int i = 0; i < o->env_n && !replaced; i++) if (wkeys[i] && same_name(p, wkeys[i])) replaced = 1;
        if (!replaced) items[n++] = _wcsdup(p);
    }
    for (int i = 0; i < o->env_n; i++) {
        if (!o->env_vals[i] || !wkeys[i]) continue;
        wchar_t *wv = to_wide(o->env_vals[i]);
        size_t len = wcslen(wkeys[i]) + wcslen(wv) + 2;
        items[n] = malloc(len * sizeof(wchar_t));
        swprintf(items[n], len, L"%ls=%ls", wkeys[i], wv);
        n++;
        free(wv);
    }
    FreeEnvironmentStringsW(cur);
    qsort(items, n, sizeof(wchar_t *), name_cmp);
    size_t total = 1;
    for (size_t i = 0; i < n; i++) total += wcslen(items[i]) + 1;
    wchar_t *block = malloc((total + 1) * sizeof(wchar_t)), *w = block;
    for (size_t i = 0; i < n; i++) {
        size_t len = wcslen(items[i]) + 1;
        memcpy(w, items[i], len * sizeof(wchar_t));
        w += len;
        free(items[i]);
    }
    *w++ = 0;
    if (n == 0) *w = 0;
    for (int i = 0; i < o->env_n; i++) free(wkeys[i]);
    free(wkeys);
    free(items);
    return block;
}

typedef struct {
    HANDLE proc, job;
    DWORD pid;
    HANDLE in_w, out_r, err_r;   /* parent's ends; NULL when not piped */
} Child;

static HANDLE open_null(int for_write) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    return CreateFileW(L"NUL", for_write ? GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
}

static HANDLE dup_inheritable(DWORD std, int for_write) {
    HANDLE h = GetStdHandle(std), out = NULL;
    if (h && h != INVALID_HANDLE_VALUE &&
        DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return out;
    return open_null(for_write);
}

/* Make a pipe whose child end is inheritable. */
static int make_pipe(HANDLE *child_end, HANDLE *parent_end, int child_reads) {
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE r, w;
    if (!CreatePipe(&r, &w, &sa, 0)) return 0;
    *child_end = child_reads ? r : w;
    *parent_end = child_reads ? w : r;
    SetHandleInformation(*parent_end, HANDLE_FLAG_INHERIT, 0);
    return 1;
}

/* Start the program. stdin is piped when pipe_in, else inherited. */
static int start_child(const Opts *o, int pipe_in, int kill_on_close, Child *c, char *err, size_t errsz) {
    memset(c, 0, sizeof(*c));
    wchar_t *app = NULL, *wcmd = NULL, *wcwd = NULL, *envb = NULL;
    Buf cmd = { 0 };
    HANDLE cin = NULL, cout = NULL, cerr = NULL;
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
    int ok = 0;

    if (o->shell) {
        app = system_cmd_exe();
        buf_add(&cmd, "cmd.exe /d /s /c \"", 18);
        buf_add(&cmd, o->shell, strlen(o->shell));
        buf_add(&cmd, "\"", 1);
    } else {
        app = resolve_program(o->argv[0], o);
        if (!app) { snprintf(err, errsz, "program not found: %s", o->argv[0]); goto done; }
        if (is_batch_w(app)) {
            char *app8 = to_utf8(app);
            wchar_t *shell = system_cmd_exe();
            buf_add(&cmd, "cmd.exe /d /e:ON /v:OFF /s /c \"", 31);
            int safe = append_batch_arg(&cmd, app8);
            for (int i = 1; i < o->argc && safe; i++) { buf_add(&cmd, " ", 1); safe = append_batch_arg(&cmd, o->argv[i]); }
            buf_add(&cmd, "\"", 1);
            free(app8);
            free(app);
            app = shell;
            if (!safe) { snprintf(err, errsz, "an argument contains \" %% or a line break, which cannot be passed safely to the batch file %s", o->argv[0]); goto done; }
        } else {
            for (int i = 0; i < o->argc; i++) { if (i) buf_add(&cmd, " ", 1); append_arg(&cmd, o->argv[i]); }
        }
    }
    wcmd = to_wide(cmd.p ? cmd.p : "");
    if (o->cwd) {
        wcwd = to_wide(o->cwd);
        DWORD a = GetFileAttributesW(wcwd);
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) { snprintf(err, errsz, "cwd is not a folder: %s", o->cwd); goto done; }
    }
    if (o->env_set) envb = build_env_block(o);

    if (pipe_in) { if (!make_pipe(&cin, &c->in_w, 1)) { win_error(err, errsz, "pipe", GetLastError()); goto done; } }
    else cin = dup_inheritable(STD_INPUT_HANDLE, 0);
    if (o->out_mode == IO_PIPE) { if (!make_pipe(&cout, &c->out_r, 0)) { win_error(err, errsz, "pipe", GetLastError()); goto done; } }
    else if (o->out_mode == IO_INHERIT) cout = dup_inheritable(STD_OUTPUT_HANDLE, 1);
    else cout = open_null(1);
    if (o->err_mode == IO_PIPE) { if (!make_pipe(&cerr, &c->err_r, 0)) { win_error(err, errsz, "pipe", GetLastError()); goto done; } }
    else if (o->err_mode == IO_STDOUT) {
        if (!DuplicateHandle(GetCurrentProcess(), cout, GetCurrentProcess(), &cerr, 0, TRUE, DUPLICATE_SAME_ACCESS)) cerr = open_null(1);
    }
    else if (o->err_mode == IO_INHERIT) cerr = dup_inheritable(STD_ERROR_HANDLE, 1);
    else cerr = open_null(1);

    /* Inherit only these three handles, so programs started at the same
       time from other threads do not keep each other's pipes open. */
    HANDLE list[3] = { cin, cout, cerr };
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    attrs = malloc(asz);
    if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &asz) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list, sizeof(list), NULL, NULL)) {
        win_error(err, errsz, "process attributes", GetLastError());
        free(attrs); attrs = NULL;
        goto done;
    }
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = cin;
    si.StartupInfo.hStdOutput = cout;
    si.StartupInfo.hStdError = cerr;
    si.lpAttributeList = attrs;

    c->job = CreateJobObjectW(NULL, NULL);
    if (c->job && kill_on_close) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(c->job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }

    PROCESS_INFORMATION pi;
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED;
    if (!CreateProcessW(app, wcmd, NULL, NULL, TRUE, flags, envb, wcwd, &si.StartupInfo, &pi)) {
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) snprintf(err, errsz, "program not found: %s", o->argv ? o->argv[0] : "cmd.exe");
        else win_error(err, errsz, o->argv ? o->argv[0] : "cmd.exe", e);
        goto done;
    }
    if (c->job) AssignProcessToJobObject(c->job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    c->proc = pi.hProcess;
    c->pid = pi.dwProcessId;
    ok = 1;

done:
    if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
    if (cin && cin != INVALID_HANDLE_VALUE) CloseHandle(cin);
    if (cout && cout != INVALID_HANDLE_VALUE) CloseHandle(cout);
    if (cerr && cerr != INVALID_HANDLE_VALUE) CloseHandle(cerr);
    if (!ok) {
        if (c->in_w) CloseHandle(c->in_w);
        if (c->out_r) CloseHandle(c->out_r);
        if (c->err_r) CloseHandle(c->err_r);
        if (c->job) CloseHandle(c->job);
        memset(c, 0, sizeof(*c));
    }
    free(app); free(wcmd); free(wcwd); free(envb); buf_free(&cmd);
    return ok;
}

typedef struct { HANDLE h; Buf buf; } ReadJob;
typedef struct { HANDLE h; const char *p; size_t n; } WriteJob;

static DWORD WINAPI reader_main(LPVOID arg) {
    ReadJob *j = arg;
    char tmp[65536];
    DWORD got;
    while (ReadFile(j->h, tmp, sizeof(tmp), &got, NULL) && got > 0) buf_add(&j->buf, tmp, got);
    return 0;
}

static DWORD WINAPI writer_main(LPVOID arg) {
    WriteJob *j = arg;
    size_t at = 0;
    DWORD put;
    while (at < j->n) {
        DWORD chunk = (DWORD)((j->n - at) > 65536 ? 65536 : (j->n - at));
        if (!WriteFile(j->h, j->p + at, chunk, &put, NULL)) break;
        at += put;
    }
    CloseHandle(j->h);
    j->h = NULL;
    return 0;
}

static Value process_run(int argc, Value *args) {
    Opts o;
    if (!parse_args("process.run", argc, args, 0, &o)) return value_none();
    char err[1200];
    Child c;
    if (!start_child(&o, o.has_input, 0, &c, err, sizeof(err))) { opts_free(&o); return proc_error("process.run: %s", err); }

    fflush(stdout); fflush(stderr);
    glow_gil_release();
    ReadJob out = { c.out_r, { 0 } }, er = { c.err_r, { 0 } };
    WriteJob in = { c.in_w, o.input, o.input_len };
    HANDLE threads[3];
    int nt = 0;
    if (c.out_r) threads[nt++] = CreateThread(NULL, 0, reader_main, &out, 0, NULL);
    if (c.err_r) threads[nt++] = CreateThread(NULL, 0, reader_main, &er, 0, NULL);
    if (c.in_w) threads[nt++] = CreateThread(NULL, 0, writer_main, &in, 0, NULL);

    int timed_out = 0;
    double deadline = o.timeout >= 0 ? glow_monotonic_s() + o.timeout : 0;
    DWORD wait_ms = o.timeout >= 0 ? (DWORD)(o.timeout * 1000.0 + 0.5) : INFINITE;
    if (WaitForSingleObject(c.proc, wait_ms) == WAIT_TIMEOUT) {
        timed_out = 1;
        if (c.job) TerminateJobObject(c.job, 1); else TerminateProcess(c.proc, 1);
        WaitForSingleObject(c.proc, INFINITE);
    }
    /* The pipes close once every program holding them has exited. */
    DWORD rest = INFINITE;
    if (o.timeout >= 0) { double left = deadline - glow_monotonic_s(); rest = left > 0 ? (DWORD)(left * 1000.0) : 0; }
    if (nt && WaitForMultipleObjects((DWORD)nt, threads, TRUE, timed_out ? 2000 : rest) == WAIT_TIMEOUT) {
        timed_out = 1;
        if (c.job) TerminateJobObject(c.job, 1);
        for (int i = 0; i < nt; i++) CancelSynchronousIo(threads[i]);
        WaitForMultipleObjects((DWORD)nt, threads, TRUE, 5000);
    }
    for (int i = 0; i < nt; i++) CloseHandle(threads[i]);
    DWORD code = 0;
    GetExitCodeProcess(c.proc, &code);
    if (in.h) CloseHandle(in.h);
    if (c.out_r) CloseHandle(c.out_r);
    if (c.err_r) CloseHandle(c.err_r);
    CloseHandle(c.proc);
    if (c.job) CloseHandle(c.job);
    glow_gil_acquire();

    Dict *d = dict_new(8);
    dict_set(d, "code", value_int((int64_t)(int32_t)code));
    dict_set(d, "stdout", value_string_copy_len(out.buf.p, out.buf.n));
    dict_set(d, "stderr", value_string_copy_len(er.buf.p, er.buf.n));
    dict_set(d, "ok", value_bool(code == 0 && !timed_out));
    dict_set(d, "timed_out", value_bool(timed_out));
    buf_free(&out.buf); buf_free(&er.buf);
    opts_free(&o);
    return value_dict(d);
}

int glow_run_program(char **argv, char *err, size_t errsz) {
    Opts o;
    memset(&o, 0, sizeof(o));
    o.argv = argv;
    while (argv[o.argc]) o.argc++;
    o.timeout = -1;
    o.out_mode = o.err_mode = IO_INHERIT;
    fflush(stdout); fflush(stderr);
    Child c;
    if (!start_child(&o, 0, 0, &c, err, errsz)) return -1;
    WaitForSingleObject(c.proc, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(c.proc, &code);
    CloseHandle(c.proc);
    if (c.job) CloseHandle(c.job);
    return (int)code;
}

/* ---- started programs ---- */

typedef struct {
    int used, gen;
    Child c;
    HANDLE reader;
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE cv;
    Buf buf;
    size_t pos;
    int eof;
} Proc;

static DWORD WINAPI start_reader(LPVOID arg) {
    Proc *p = arg;
    char tmp[65536];
    DWORD got;
    for (;;) {
        BOOL ok = ReadFile(p->c.out_r, tmp, sizeof(tmp), &got, NULL);
        EnterCriticalSection(&p->cs);
        if (!ok || got == 0) p->eof = 1;
        else buf_add(&p->buf, tmp, got);
        WakeAllConditionVariable(&p->cv);
        LeaveCriticalSection(&p->cs);
        if (!ok || got == 0) return 0;
    }
}

#else
/* ================================================================
 *  POSIX
 * ================================================================ */

static int is_exec_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode) && access(p, X_OK) == 0;
}

/* Full path of a program: as given when it contains '/', else from PATH. */
static char *resolve_program(const char *name, const Opts *o) {
    if (strchr(name, '/')) return strdup(name);
    int over = 0;
    const char *path = o ? env_override(o, "PATH", &over) : NULL;
    if (!over) path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    size_t nlen = strlen(name);
    for (const char *d = path;;) {
        const char *end = strchr(d, ':');
        size_t len = end ? (size_t)(end - d) : strlen(d);
        char *cand = malloc(len + nlen + 3);
        if (len) { memcpy(cand, d, len); cand[len] = '/'; memcpy(cand + len + 1, name, nlen + 1); }
        else { cand[0] = '.'; cand[1] = '/'; memcpy(cand + 2, name, nlen + 1); }
        if (is_exec_file(cand)) return cand;
        free(cand);
        if (!end) break;
        d = end + 1;
    }
    return NULL;
}

/* The environment for the child: environ with the overrides applied. */
static char **build_envp(const Opts *o) {
    size_t count = 0;
    for (char **e = environ; e && *e; e++) count++;
    char **out = calloc(count + (size_t)o->env_n + 1, sizeof(char *));
    size_t n = 0;
    for (char **e = environ; e && *e; e++) {
        int replaced = 0;
        for (int i = 0; i < o->env_n && !replaced; i++) {
            size_t kl = strlen(o->env_keys[i]);
            if (!strncmp(*e, o->env_keys[i], kl) && (*e)[kl] == '=') replaced = 1;
        }
        if (!replaced) out[n++] = strdup(*e);
    }
    for (int i = 0; i < o->env_n; i++) {
        if (!o->env_vals[i]) continue;
        size_t len = strlen(o->env_keys[i]) + strlen(o->env_vals[i]) + 2;
        out[n] = malloc(len);
        snprintf(out[n], len, "%s=%s", o->env_keys[i], o->env_vals[i]);
        n++;
    }
    out[n] = NULL;
    return out;
}

static void free_strv(char **v) {
    if (!v) return;
    for (char **p = v; *p; p++) free(*p);
    free(v);
}

typedef struct {
    pid_t pid;
    int in_w, out_r, err_r;   /* parent's ends; -1 when not piped */
} Child;

static void set_cloexec(int fd) { fcntl(fd, F_SETFD, fcntl(fd, F_GETFD) | FD_CLOEXEC); }

static int make_pipe(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC) == 0;
#else
    if (pipe(fds) != 0) return 0;
    set_cloexec(fds[0]);
    set_cloexec(fds[1]);
    return 1;
#endif
}

static void close_fd(int *fd) { if (*fd >= 0) { close(*fd); *fd = -1; } }

static int start_child(const Opts *o, int pipe_in, int kill_on_close, Child *c, char *err, size_t errsz) {
    (void)kill_on_close;
    c->pid = -1; c->in_w = c->out_r = c->err_r = -1;
    char *path = NULL, **argv = NULL, **envp = NULL;
    char *shell_argv[4] = { "sh", "-c", NULL, NULL };
    int in_p[2] = { -1, -1 }, out_p[2] = { -1, -1 }, err_p[2] = { -1, -1 }, exec_p[2] = { -1, -1 };
    int ok = 0;

    if (o->shell) { path = strdup("/bin/sh"); shell_argv[2] = o->shell; argv = shell_argv; }
    else {
        path = resolve_program(o->argv[0], o);
        if (!path) { snprintf(err, errsz, "program not found: %s", o->argv[0]); goto done; }
        argv = o->argv;
    }
    if (o->cwd) {
        struct stat st;
        if (stat(o->cwd, &st) != 0 || !S_ISDIR(st.st_mode)) { snprintf(err, errsz, "cwd is not a folder: %s", o->cwd); goto done; }
    }
    if (o->env_set) envp = build_envp(o);
    if ((pipe_in && !make_pipe(in_p)) || (o->out_mode == IO_PIPE && !make_pipe(out_p)) ||
        (o->err_mode == IO_PIPE && !make_pipe(err_p)) || !make_pipe(exec_p)) {
        snprintf(err, errsz, "pipe: %s", strerror(errno));
        goto done;
    }

    pid_t pid = fork();
    if (pid < 0) { snprintf(err, errsz, "fork: %s", strerror(errno)); goto done; }
    if (pid == 0) {
        /* Child: only async-signal-safe calls until exec. Its own process
           group lets a timeout kill everything it starts. */
        int stage = 0, e;
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        if (in_p[0] >= 0) dup2(in_p[0], 0);
        if (out_p[1] >= 0) dup2(out_p[1], 1);
        else if (o->out_mode == IO_NULL) { int fd = open("/dev/null", O_WRONLY); if (fd >= 0) dup2(fd, 1); }
        if (err_p[1] >= 0) dup2(err_p[1], 2);
        else if (o->err_mode == IO_STDOUT) dup2(1, 2);
        else if (o->err_mode == IO_NULL) { int fd = open("/dev/null", O_WRONLY); if (fd >= 0) dup2(fd, 2); }
        if (o->cwd && chdir(o->cwd) != 0) { stage = 1; goto fail; }
        execve(path, argv, envp ? envp : environ);
    fail:
        e = errno;
        { int msg[2] = { stage, e }; ssize_t w = write(exec_p[1], msg, sizeof(msg)); (void)w; }
        _exit(127);
    }

    close_fd(&in_p[0]); close_fd(&out_p[1]); close_fd(&err_p[1]); close_fd(&exec_p[1]);
    int msg[2];
    ssize_t got;
    do got = read(exec_p[0], msg, sizeof(msg)); while (got < 0 && errno == EINTR);
    if (got == (ssize_t)sizeof(msg)) {
        int st;
        waitpid(pid, &st, 0);
        const char *what = msg[0] == 1 ? o->cwd : (o->argv ? o->argv[0] : "/bin/sh");
        if (msg[0] == 0 && (msg[1] == ENOENT || msg[1] == ENOTDIR)) snprintf(err, errsz, "program not found: %s", what);
        else snprintf(err, errsz, "%s: %s", what, strerror(msg[1]));
        goto done;
    }
    c->pid = pid;
    c->in_w = in_p[1]; in_p[1] = -1;
    c->out_r = out_p[0]; out_p[0] = -1;
    c->err_r = err_p[0]; err_p[0] = -1;
    ok = 1;

done:
    close_fd(&in_p[0]); close_fd(&in_p[1]); close_fd(&out_p[0]); close_fd(&out_p[1]);
    close_fd(&err_p[0]); close_fd(&err_p[1]); close_fd(&exec_p[0]); close_fd(&exec_p[1]);
    free(path);
    free_strv(envp);
    return ok;
}

static void kill_tree(pid_t pid) {
    if (pid <= 0) return;
    if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
}

static int exit_code(int st) {
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return -WTERMSIG(st);
    return -1;
}

/* Waits for the child to exit until `deadline` (glow_monotonic_s time).
   1: exited (not reaped: the caller does that); 0: still running at the
   deadline; -1: waitid failed. It sleeps until the exit itself, so a long wait costs no
   wake-ups: on Linux 5.3 and later a pidfd turns readable when the child
   exits, on macOS and the BSDs kqueue reports it. Where neither is there
   it looks every few milliseconds, at most 20 apart. */
static int wait_until(pid_t pid, double deadline) {
    int fd = -1;
#if defined(__linux__) && defined(SYS_pidfd_open)
    fd = (int)syscall(SYS_pidfd_open, pid, 0);
#elif defined(GLOW_KQUEUE)
    fd = kqueue();
    if (fd >= 0) {
        struct kevent ev;
        EV_SET(&ev, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
        if (kevent(fd, &ev, 1, NULL, 0, NULL) < 0) { close(fd); fd = -1; }
    }
#endif
    int sleep_us = 500, res, look = WNOHANG;
    for (;;) {
        siginfo_t si;
        si.si_pid = 0;
        int r = waitid(P_PID, (id_t)pid, &si, WEXITED | look | WNOWAIT);
        if (r == 0 && si.si_pid == pid) { res = 1; break; }
        if (r < 0 && errno != EINTR) { res = -1; break; }
        double left = deadline - glow_monotonic_s();
        if (left <= 0) { res = 0; break; }
        if (fd >= 0) {
#ifdef GLOW_KQUEUE
            struct kevent out;
            struct timespec ts = { (time_t)left, (long)((left - (double)(time_t)left) * 1e9) };
            /* Reported once, and a moment before waitid can see it: wait for that. */
            if (kevent(fd, NULL, 0, &out, 1, &ts) > 0) look = 0;
#else
            struct pollfd pf = { fd, POLLIN, 0 };
            poll(&pf, 1, left > 86400 ? 86400000 : (int)(left * 1000.0) + 1);
#endif
        } else {
            struct timespec ts = { 0, (long)sleep_us * 1000 };
            nanosleep(&ts, NULL);
            if (sleep_us < 20000) sleep_us *= 2;
        }
    }
    if (fd >= 0) close(fd);
    return res;
}

static Value process_run(int argc, Value *args) {
    Opts o;
    if (!parse_args("process.run", argc, args, 0, &o)) return value_none();
    char err[1200];
    Child c;
    if (!start_child(&o, o.has_input, 0, &c, err, sizeof(err))) { opts_free(&o); return proc_error("process.run: %s", err); }

    fflush(stdout); fflush(stderr);
    glow_gil_release();
    Buf out = { 0 }, er = { 0 };
    size_t in_at = 0;
    if (c.in_w >= 0) fcntl(c.in_w, F_SETFL, fcntl(c.in_w, F_GETFL) | O_NONBLOCK);
    int timed_out = 0;
    double deadline = o.timeout >= 0 ? glow_monotonic_s() + o.timeout : 0, grace_end = 0;
    char tmp[65536];
    while (c.in_w >= 0 || c.out_r >= 0 || c.err_r >= 0) {
        if (c.in_w >= 0 && in_at >= o.input_len) { close_fd(&c.in_w); continue; }
        struct pollfd fds[3];
        int nf = 0, iw = -1, io = -1, ie = -1;
        if (c.in_w >= 0) { iw = nf; fds[nf].fd = c.in_w; fds[nf].events = POLLOUT; nf++; }
        if (c.out_r >= 0) { io = nf; fds[nf].fd = c.out_r; fds[nf].events = POLLIN; nf++; }
        if (c.err_r >= 0) { ie = nf; fds[nf].fd = c.err_r; fds[nf].events = POLLIN; nf++; }
        int wait_ms = -1;
        if (timed_out) {
            double left = grace_end - glow_monotonic_s();
            if (left <= 0) break;
            wait_ms = (int)(left * 1000.0) + 1;
        } else if (o.timeout >= 0) {
            double left = deadline - glow_monotonic_s();
            if (left <= 0) {
                timed_out = 1;
                kill_tree(c.pid);
                close_fd(&c.in_w);
                grace_end = glow_monotonic_s() + 2.0;
                continue;
            }
            wait_ms = (int)(left * 1000.0) + 1;
        }
        int r = poll(fds, (nfds_t)nf, wait_ms);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (iw >= 0 && fds[iw].revents) {
            if (fds[iw].revents & (POLLERR | POLLHUP | POLLNVAL)) close_fd(&c.in_w);
            else {
                ssize_t w = write(c.in_w, o.input + in_at, o.input_len - in_at);
                if (w > 0) in_at += (size_t)w;
                else if (w < 0 && errno != EAGAIN && errno != EINTR) close_fd(&c.in_w);
            }
        }
        if (io >= 0 && fds[io].revents) {
            ssize_t n = read(c.out_r, tmp, sizeof(tmp));
            if (n > 0) buf_add(&out, tmp, (size_t)n);
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) close_fd(&c.out_r);
        }
        if (ie >= 0 && fds[ie].revents) {
            ssize_t n = read(c.err_r, tmp, sizeof(tmp));
            if (n > 0) buf_add(&er, tmp, (size_t)n);
            else if (n == 0 || (errno != EAGAIN && errno != EINTR)) close_fd(&c.err_r);
        }
    }
    close_fd(&c.in_w); close_fd(&c.out_r); close_fd(&c.err_r);
    int st = 0;
    /* The program may still be running after closing its output (or have
       none piped): the timeout still applies while waiting for it. */
    if (!timed_out && o.timeout >= 0 && wait_until(c.pid, deadline) == 0) timed_out = 1;
    if (timed_out) kill_tree(c.pid);
    while (waitpid(c.pid, &st, 0) < 0 && errno == EINTR) {}
    glow_gil_acquire();

    int code = exit_code(st);
    Dict *d = dict_new(8);
    dict_set(d, "code", value_int(code));
    dict_set(d, "stdout", value_string_copy_len(out.p, out.n));
    dict_set(d, "stderr", value_string_copy_len(er.p, er.n));
    dict_set(d, "ok", value_bool(code == 0 && !timed_out));
    dict_set(d, "timed_out", value_bool(timed_out));
    buf_free(&out); buf_free(&er);
    opts_free(&o);
    return value_dict(d);
}

int glow_run_program(char **argv, char *err, size_t errsz) {
    Opts o;
    memset(&o, 0, sizeof(o));
    o.argv = argv;
    while (argv[o.argc]) o.argc++;
    o.timeout = -1;
    o.out_mode = o.err_mode = IO_INHERIT;
    fflush(stdout); fflush(stderr);
    Child c;
    if (!start_child(&o, 0, 0, &c, err, errsz)) return -1;
    int st = 0;
    while (waitpid(c.pid, &st, 0) < 0 && errno == EINTR) {}
    return exit_code(st);
}

typedef struct {
    int used, gen;
    Child c;
    Buf buf;
    size_t pos;
    int eof;
    /* One thread may wait for the program while another kills it. The
       program is reaped only with lock held, so a kill never signals a pid
       that was freed and given to another program. */
    pthread_mutex_t lock;
    int exited, code;
} Proc;

#endif

/* ================================================================
 *  Spawned-program handles (shared)
 * ================================================================ */

#define MAX_PROCS 1024
static Proc procs[MAX_PROCS];
static int procs_ready;
/* Taking and freeing slots: workers start programs at the same time as
   the program does. */
static pthread_mutex_t procs_mutex = PTHREAD_MUTEX_INITIALIZER;

static void procs_cleanup(void);
#ifndef _WIN32
static void procs_watch_signals(void);
#endif

static Proc *get_proc(int argc, Value *args, const char *fn) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT) { proc_error("%s: expected a process handle", fn); return NULL; }
    int64_t h = AS_INT(args[0]);
    int idx = (int)(h & 0xFFFF) - 1, gen = (int)(h >> 16);
    if (idx < 0 || idx >= MAX_PROCS || !procs[idx].used || procs[idx].gen != gen) {
        proc_error("%s: the process handle is closed or invalid", fn);
        return NULL;
    }
    return &procs[idx];
}

static double timeout_arg(int argc, Value *args, int i) {
    if (argc > i && is_number(args[i])) { double t = val_to_double(args[i]); return t < 0 ? 0 : t; }
    return -1;
}

static Value process_start(int argc, Value *args) {
    Opts o;
    if (!parse_args("process.start", argc, args, 1, &o)) return value_none();
    int idx = -1;
    pthread_mutex_lock(&procs_mutex);
    for (int i = 0; i < MAX_PROCS; i++) if (!procs[i].used) { idx = i; break; }
    if (idx < 0) { pthread_mutex_unlock(&procs_mutex); opts_free(&o); return proc_error("process.start: too many open processes (close some with process.close)"); }
    if (!procs_ready) {
        procs_ready = 1;
        atexit(procs_cleanup);
#ifndef _WIN32
        procs_watch_signals();
#endif
    }
    Proc *p = &procs[idx];
    int gen = p->gen + 1;
    memset(p, 0, sizeof(*p));
    p->gen = gen & 0x7FFFFFF;
    char err[1200];
    if (!start_child(&o, 1, 1, &p->c, err, sizeof(err))) { pthread_mutex_unlock(&procs_mutex); opts_free(&o); return proc_error("process.start: %s", err); }
    /* With stdout "inherit" or "null" there is nothing to read: read_line
       and read_all give none at once. */
    int piped = o.out_mode == IO_PIPE;
    if (!piped) p->eof = 1;
    opts_free(&o);
#ifdef _WIN32
    InitializeCriticalSection(&p->cs);
    InitializeConditionVariable(&p->cv);
    if (piped) p->reader = CreateThread(NULL, 0, start_reader, p, 0, NULL);
#else
    pthread_mutex_init(&p->lock, NULL);
#endif
    p->used = 1;
    pthread_mutex_unlock(&procs_mutex);
    return value_int(((int64_t)p->gen << 16) | (idx + 1));
}

/* Writes the whole text; false once the program has closed its input. */
static Value process_send(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.send");
    if (!p) return value_none();
    if (argc < 2 || !is_str(args[1])) return proc_error("process.send: expected text to write");
    size_t n;
    char *data = dup_str(args[1], &n);
    int ok = 1;
    glow_gil_release();
#ifdef _WIN32
    if (!p->c.in_w) ok = 0;
    for (size_t at = 0; ok && at < n;) {
        DWORD put;
        DWORD chunk = (DWORD)((n - at) > 65536 ? 65536 : (n - at));
        if (!WriteFile(p->c.in_w, data + at, chunk, &put, NULL)) ok = 0;
        else at += put;
    }
#else
    if (p->c.in_w < 0) ok = 0;
    for (size_t at = 0; ok && at < n;) {
        ssize_t w = write(p->c.in_w, data + at, n - at);
        if (w > 0) at += (size_t)w;
        else if (w < 0 && errno == EINTR) continue;
        else ok = 0;
    }
#endif
    glow_gil_acquire();
    free(data);
    return value_bool(ok);
}

/* Take bytes [pos, pos+n) out of the buffer as a string. */
static char *take(Proc *p, size_t n, size_t skip, size_t *outn) {
    char *s = glow_must(malloc(n + 1));
    memcpy(s, p->buf.p + p->pos, n);
    s[n] = '\0';
    *outn = n;
    p->pos += n + skip;
    if (p->pos == p->buf.n) p->pos = p->buf.n = 0;
    else if (p->pos > 65536 && p->pos * 2 > p->buf.n) {
        memmove(p->buf.p, p->buf.p + p->pos, p->buf.n - p->pos);
        p->buf.n -= p->pos;
        p->pos = 0;
    }
    return s;
}

/* Wait (with the GIL released) for a full line, the end of output, or the
   timeout. Returns the line without its line ending; NULL at the end of
   output (*timed is set when the timeout passed instead). */
static char *read_line_c(Proc *p, double timeout, int all, size_t *outn, int *timed) {
    double deadline = timeout >= 0 ? glow_monotonic_s() + timeout : 0;
    char *res = NULL;
    *timed = 0;
#ifdef _WIN32
    EnterCriticalSection(&p->cs);
#endif
    for (;;) {
        size_t avail = p->buf.n - p->pos;
        if (!all) {
            char *nl = avail ? memchr(p->buf.p + p->pos, '\n', avail) : NULL;
            if (nl) {
                size_t n = (size_t)(nl - (p->buf.p + p->pos));
                size_t keep = (n && nl[-1] == '\r') ? n - 1 : n;
                res = take(p, keep, n - keep + 1, outn);
                break;
            }
        }
        if (p->eof) {
            if (avail) res = take(p, avail, 0, outn);
            break;
        }
        double left = timeout >= 0 ? deadline - glow_monotonic_s() : -1;
        if (timeout >= 0 && left <= 0) { *timed = 1; break; }
#ifdef _WIN32
        SleepConditionVariableCS(&p->cv, &p->cs, timeout >= 0 ? (DWORD)(left * 1000.0) + 1 : INFINITE);
#else
        struct pollfd pf = { p->c.out_r, POLLIN, 0 };
        int r = poll(&pf, 1, timeout >= 0 ? (int)(left * 1000.0) + 1 : -1);
        if (r < 0 && errno != EINTR) { p->eof = 1; continue; }
        if (r > 0) {
            char tmp[65536];
            ssize_t n = read(p->c.out_r, tmp, sizeof(tmp));
            if (n > 0) buf_add(&p->buf, tmp, (size_t)n);
            else if (n == 0 || errno != EINTR) p->eof = 1;
        }
#endif
    }
#ifdef _WIN32
    LeaveCriticalSection(&p->cs);
#endif
    return res;
}

static Value read_common(int argc, Value *args, const char *fn, int all) {
    Proc *p = get_proc(argc, args, fn);
    if (!p) return value_none();
    double timeout = timeout_arg(argc, args, 1);
    size_t n = 0;
    int timed;
    glow_gil_release();
    char *s = read_line_c(p, timeout, all, &n, &timed);
    glow_gil_acquire();
    if (timed) return proc_error("%s: timed out after %g seconds", fn, timeout);
    if (!s) return all ? value_string_copy_len("", 0) : value_none();
    Value v = value_string_copy_len(s, n);
    free(s);
    return v;
}

/* The next line of output, or none when the program closed its output. */
static Value process_read_line(int argc, Value *args) { return read_common(argc, args, "process.read_line", 0); }

/* All remaining output (waits for the program to close its output). */
static Value process_read_all(int argc, Value *args) { return read_common(argc, args, "process.read_all", 1); }

static Value process_close_input(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.close_input");
    if (!p) return value_none();
#ifdef _WIN32
    if (p->c.in_w) { CloseHandle(p->c.in_w); p->c.in_w = NULL; }
#else
    close_fd(&p->c.in_w);
#endif
    return value_none();
}

/* 1: exited (code in *code), 0: still running after the timeout. */
static int wait_c(Proc *p, double timeout, int *code) {
#ifdef _WIN32
    DWORD r = WaitForSingleObject(p->c.proc, timeout >= 0 ? (DWORD)(timeout * 1000.0 + 0.5) : INFINITE);
    if (r == WAIT_TIMEOUT) return 0;
    DWORD c = 0;
    GetExitCodeProcess(p->c.proc, &c);
    *code = (int)(int32_t)c;
    return 1;
#else
    pthread_mutex_lock(&p->lock);
    int done = p->exited;
    pthread_mutex_unlock(&p->lock);
    if (!done) {
        /* Wait without the lock, and without reaping. */
        if (timeout >= 0) {
            if (wait_until(p->c.pid, glow_monotonic_s() + timeout) == 0) return 0;
        } else {
            siginfo_t si;
            while (waitid(P_PID, (id_t)p->c.pid, &si, WEXITED | WNOWAIT) < 0 && errno == EINTR) {}
        }
    }
    pthread_mutex_lock(&p->lock);
    if (!p->exited) {
        int st = 0;
        pid_t w;
        while ((w = waitpid(p->c.pid, &st, 0)) < 0 && errno == EINTR) {}
        p->exited = 1;
        p->code = w == p->c.pid ? exit_code(st) : -1;
    }
    *code = p->code;
    pthread_mutex_unlock(&p->lock);
    return 1;
#endif
}

/* The exit code, or none if the program is still running after timeout. */
static Value process_wait(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.wait");
    if (!p) return value_none();
    double timeout = timeout_arg(argc, args, 1);
    int code = 0, done;
    glow_gil_release();
    done = wait_c(p, timeout, &code);
    glow_gil_acquire();
    return done ? value_int(code) : value_none();
}

static Value process_alive(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.alive");
    if (!p) return value_none();
    int code;
    return value_bool(!wait_c(p, 0, &code));
}

static Value process_pid(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.pid");
    if (!p) return value_none();
    return value_int((int64_t)p->c.pid);
}

static void kill_proc(Proc *p) {
#ifdef _WIN32
    if (p->c.job) TerminateJobObject(p->c.job, 1);
    else if (p->c.proc) TerminateProcess(p->c.proc, 1);
#else
    pthread_mutex_lock(&p->lock);
    if (!p->exited) kill_tree(p->c.pid);
    pthread_mutex_unlock(&p->lock);
#endif
}

/* Kill the program and everything it started. */
static Value process_kill(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.kill");
    if (!p) return value_none();
    kill_proc(p);
    return value_none();
}

static void close_proc(Proc *p) {
    kill_proc(p);
#ifdef _WIN32
    if (p->c.in_w) CloseHandle(p->c.in_w);
    WaitForSingleObject(p->c.proc, 5000);
    if (p->reader) { WaitForSingleObject(p->reader, 5000); CloseHandle(p->reader); }
    if (p->c.out_r) CloseHandle(p->c.out_r);
    CloseHandle(p->c.proc);
    if (p->c.job) CloseHandle(p->c.job);
    DeleteCriticalSection(&p->cs);
#else
    int code;
    close_fd(&p->c.in_w);
    close_fd(&p->c.out_r);
    wait_c(p, -1, &code);
    pthread_mutex_destroy(&p->lock);
#endif
    buf_free(&p->buf);
    pthread_mutex_lock(&procs_mutex);
    int gen = p->gen;
    memset(p, 0, sizeof(*p));
    p->gen = gen;
    pthread_mutex_unlock(&procs_mutex);
}

/* Kill the program if it is still running and free the handle. */
static Value process_close(int argc, Value *args) {
    Proc *p = get_proc(argc, args, "process.close");
    if (!p) return value_none();
    glow_gil_release();
    close_proc(p);
    glow_gil_acquire();
    return value_none();
}

static void procs_cleanup(void) {
    for (int i = 0; i < MAX_PROCS; i++) if (procs[i].used) kill_proc(&procs[i]);
}

#ifndef _WIN32
/* Ctrl+C (SIGINT), SIGTERM or SIGHUP end GlowLang but not the programs that
   process.start ran, which have process groups of their own: stop them too,
   then end the way the signal would have. (On Windows the job object does
   this.) Only signals nobody else handles are taken over. */
static void procs_on_signal(int sig) {
    for (int i = 0; i < MAX_PROCS; i++) if (procs[i].used) kill_tree(procs[i].c.pid);
    signal(sig, SIG_DFL);
    raise(sig);
}

static void procs_watch_signals(void) {
    int sigs[] = { SIGINT, SIGTERM, SIGHUP };
    for (int i = 0; i < 3; i++) {
        struct sigaction old;
        if (sigaction(sigs[i], NULL, &old) == 0 && old.sa_handler == SIG_DFL) signal(sigs[i], procs_on_signal);
    }
}
#endif

/* The current folder, as an absolute path. */
static Value process_cwd(int argc, Value *args) {
    (void)argc; (void)args;
#ifdef _WIN32
    DWORD n = GetCurrentDirectoryW(0, NULL);
    wchar_t *w = n ? malloc(n * sizeof(wchar_t)) : NULL;
    if (!w || !GetCurrentDirectoryW(n, w)) { free(w); return value_none(); }
    char *s = to_utf8(w);
    free(w);
#else
    char *s = getcwd(NULL, 0);
#endif
    if (!s) return value_none();
    Value v = value_string_copy(s);
    free(s);
    return v;
}

static Value process_find(int argc, Value *args) {
    if (argc < 1 || !is_str(args[0])) return proc_error("process.find: expected a program name");
    if (!glow_check_os_text(args[0], "process.find")) return value_none();
    const char *name = AS_STRING(args[0]);
    if (!name[0]) return value_none();
#ifdef _WIN32
    wchar_t *w = resolve_program(name, NULL);
    if (!w) return value_none();
    char *s = to_utf8(w);
    free(w);
#else
    char *s = resolve_program(name, NULL);
    if (!s) return value_none();
#endif
    Value v = value_string_copy(s ? s : "");
    free(s);
    return v;
}

/* ================================================================
 * Scripting: os.args, environment, directories, stdin/stderr, and the
 * fs helpers shell scripts need (copy, move, remove_all, mkdirs, glob,
 * walk, path pieces). Paths are UTF-8 everywhere; on Windows they go
 * through the wide-character APIs.
 * ================================================================ */
#include <stdio.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <sys/stat.h>
#else
#include <dirent.h>
#endif

#ifndef _WIN32
extern char **environ;
#endif

static Value str_arg_or_raise(Value v, const char *fn, const char **out) {
    if (GET_TYPE(v) != VAL_STRING) return proc_error("%s: expected a string", fn);
    if (!glow_check_os_text(v, fn)) return value_none();
    *out = AS_STRING(v);
    return value_bool(1);
}
#define NEED_STR(v, fn, out) do { Value _r = str_arg_or_raise((v), (fn), (out)); if (has_exception) return _r; } while (0)

/* Called by main with the script path and the arguments after it. */
void glow_set_script_args(const char *script, int n, char **argv) {
    Value osv = var_get("os");
    if (GET_TYPE(osv) != VAL_DICT) return;
    Dict *os = AS_DICT(osv);
    List *l = list_new(n > 0 ? n : 1);
#ifdef _WIN32
    /* main's argv is in the ANSI code page; take the same arguments from the
       Unicode command line so non-ASCII text survives. */
    typedef LPWSTR *(WINAPI *CmdToArgv)(LPCWSTR, int*);
    HMODULE shell = LoadLibraryW(L"shell32.dll");
    CmdToArgv fn = shell ? (CmdToArgv)(void(*)(void))GetProcAddress(shell, "CommandLineToArgvW") : NULL;
    int wargc = 0;
    LPWSTR *wargv = fn ? fn(GetCommandLineW(), &wargc) : NULL;
    if (wargv && wargc >= n) {
        for (int i = wargc - n; i < wargc; i++) {
            char *s = to_utf8(wargv[i]);
            list_push(l, value_string_copy(s ? s : ""));
            free(s);
        }
    } else {
        for (int i = 0; i < n; i++) list_push(l, value_string_copy(argv[i]));
    }
    if (wargv) LocalFree(wargv);
#else
    for (int i = 0; i < n; i++) list_push(l, value_string_copy(argv[i]));
#endif
    dict_set(os, "args", value_list(l));
    dict_set(os, "script", script ? value_string_copy(script) : value_none());
}

/* os.setenv(name, value): also seen by programs started afterwards. */
static Value os_setenv(int argc, Value *args) {
    const char *name, *val;
    if (argc < 2) return proc_error("os.setenv(name, value)");
    NEED_STR(args[0], "os.setenv", &name);
    if (GET_TYPE(args[1]) != VAL_STRING) return proc_error("os.setenv: the value must be a string");
    NEED_STR(args[1], "os.setenv", &val);
    if (!name[0] || strchr(name, '=')) return proc_error("os.setenv: invalid name \"%s\"", name);
#ifdef _WIN32
    wchar_t *wn = to_wide(name), *wv = to_wide(val);
    int ok = wn && wv && SetEnvironmentVariableW(wn, wv) && _wputenv_s(wn, wv) == 0;
    free(wn); free(wv);
#else
    int ok = setenv(name, val, 1) == 0;
#endif
    if (!ok) return proc_error("os.setenv: could not set %s", name);
    return value_bool(1);
}

static Value os_unsetenv(int argc, Value *args) {
    const char *name;
    if (argc < 1) return proc_error("os.unsetenv(name)");
    NEED_STR(args[0], "os.unsetenv", &name);
#ifdef _WIN32
    wchar_t *wn = to_wide(name);
    if (wn) { SetEnvironmentVariableW(wn, NULL); _wputenv_s(wn, L""); }
    free(wn);
#else
    unsetenv(name);
#endif
    return value_bool(1);
}

/* os.getenv(name, default): the variable's value (UTF-8 on every
   platform), or default (none) when it is not set. */
static Value os_getenv_utf8(int argc, Value *args) {
    const char *name;
    if (argc < 1) return proc_error("os.getenv(name)");
    NEED_STR(args[0], "os.getenv", &name);
    Value missing = argc > 1 ? args[1] : value_none();
#ifdef _WIN32
    wchar_t *wn = to_wide(name);
    if (!wn) return missing;
    DWORD n = GetEnvironmentVariableW(wn, NULL, 0);
    if (n == 0) { free(wn); return missing; }
    wchar_t *buf = malloc(sizeof(wchar_t) * n);
    DWORD got = GetEnvironmentVariableW(wn, buf, n);
    free(wn);
    if (got >= n) { free(buf); return missing; }
    buf[got] = 0;
    char *s = to_utf8(buf);
    free(buf);
    Value v = value_string_copy(s ? s : "");
    free(s);
    return v;
#else
    const char *v = getenv(name);
    return v ? value_string_copy(v) : missing;
#endif
}

/* os.env(): every environment variable, as a dict. os.env(name) is
   os.getenv(name), as it always was. */
static Value os_env(int argc, Value *args) {
    if (argc > 0 && GET_TYPE(args[0]) != VAL_NONE) return os_getenv_utf8(argc, args);
    Dict *d = dict_new(64);
#ifdef _WIN32
    wchar_t *block = GetEnvironmentStringsW();
    for (wchar_t *p = block; p && *p; p += wcslen(p) + 1) {
        if (*p == L'=') continue;   /* hidden per-drive entries such as =C: */
        char *s = to_utf8(p);
        if (!s) continue;
        char *eq = strchr(s, '=');
        if (eq) { *eq = '\0'; dict_set(d, s, value_string_copy(eq + 1)); }
        free(s);
    }
    if (block) FreeEnvironmentStringsW(block);
#else
    for (char **e = environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq || eq == *e) continue;
        size_t n = (size_t)(eq - *e);
        char *k = malloc(n + 1);
        memcpy(k, *e, n); k[n] = '\0';
        dict_set(d, k, value_string_copy(eq + 1));
        free(k);
    }
#endif
    return value_dict(d);
}

static Value os_chdir(int argc, Value *args) {
    const char *path;
    if (argc < 1) return proc_error("os.chdir(path)");
    NEED_STR(args[0], "os.chdir", &path);
#ifdef _WIN32
    wchar_t *w = to_wide(path);
    int ok = w && SetCurrentDirectoryW(w);
    free(w);
#else
    int ok = chdir(path) == 0;
#endif
    if (!ok) return proc_error("os.chdir: cannot change to %s", path);
    return value_bool(1);
}

static Value env_or(const char *name, const char *fallback) {
#ifdef _WIN32
    wchar_t *wn = to_wide(name);
    wchar_t buf[2048];
    DWORD n = wn ? GetEnvironmentVariableW(wn, buf, 2048) : 0;
    free(wn);
    if (n > 0 && n < 2048) { char *s = to_utf8(buf); Value v = value_string_copy(s ? s : fallback); free(s); return v; }
#else
    const char *v = getenv(name);
    if (v && v[0]) return value_string_copy(v);
#endif
    return value_string_copy(fallback);
}

static Value os_home(int argc, Value *args) {
    (void)argc; (void)args;
#ifdef _WIN32
    return env_or("USERPROFILE", "C:\\");
#else
    return env_or("HOME", "/");
#endif
}

static Value os_temp_dir(int argc, Value *args) {
    (void)argc; (void)args;
#ifdef _WIN32
    wchar_t buf[MAX_PATH + 2];
    DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    if (n > 1 && (buf[n - 1] == L'\\' || buf[n - 1] == L'/')) buf[n - 1] = 0;
    char *s = n ? to_utf8(buf) : NULL;
    Value v = value_string_copy(s ? s : "C:\\Windows\\Temp");
    free(s);
    return v;
#else
    return env_or("TMPDIR", "/tmp");
#endif
}

static Value os_pid(int argc, Value *args) {
    (void)argc; (void)args;
#ifdef _WIN32
    return value_int((int64_t)GetCurrentProcessId());
#else
    return value_int((int64_t)getpid());
#endif
}

/* os.cpu_count(): the number of CPU cores this process can use (at least 1). */
static Value os_cpu_count(int argc, Value *args) {
    (void)argc; (void)args;
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    long n = (long)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    return value_int(n > 0 ? n : 1);
}

/* os.isatty(fd): whether 0 (stdin), 1 (stdout) or 2 (stderr) is a terminal. */
static Value os_isatty(int argc, Value *args) {
    int fd = argc > 0 && GET_TYPE(args[0]) == VAL_INT ? (int)AS_INT(args[0]) : 1;
#ifdef _WIN32
    return value_bool(_isatty(fd) != 0);
#else
    return value_bool(isatty(fd) != 0);
#endif
}

/* os.read_stdin(): everything left on standard input. */
static Value os_read_stdin(int argc, Value *args) {
    (void)argc; (void)args;
    size_t cap = 4096, n = 0;
    char *buf = glow_must(malloc(cap));
    glow_gil_release();
    for (;;) {
        if (n + 4096 > cap) { cap *= 2; buf = glow_must(realloc(buf, cap)); }
        size_t got = fread(buf + n, 1, 4096, stdin);
        n += got;
        if (got == 0) break;
    }
    glow_gil_acquire();
    Value v = value_string_copy_len(buf, n);
    free(buf);
    return v;
}

static Value write_values(FILE *f, int argc, Value *args) {
    for (int i = 0; i < argc; i++) {
        if (i) fputc(' ', f);
        if (GET_TYPE(args[i]) == VAL_STRING) fwrite(AS_STRING(args[i]), 1, rope_length(args[i]), f);
        else { char *s = value_to_new_cstring(args[i]); fputs(s ? s : "", f); free(s); }
    }
    fflush(f);
    return value_none();
}

/* os.write(values...): print without a newline. os.ewrite / os.eprint:
   the same on standard error (eprint adds the newline). */
static Value os_write(int argc, Value *args) { return write_values(stdout, argc, args); }
static Value os_ewrite(int argc, Value *args) { fflush(stdout); return write_values(stderr, argc, args); }
static Value os_eprint(int argc, Value *args) {
    fflush(stdout);
    write_values(stderr, argc, args);
    fputc('\n', stderr); fflush(stderr);
    return value_none();
}

/* ---- fs ---- */

static int path_kind(const char *p) {   /* 0 missing, 1 file, 2 directory */
#ifdef _WIN32
    wchar_t *w = to_wide(p);
    DWORD a = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    free(w);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? 2 : 1;
#else
    struct stat st;
    if (stat(p, &st) != 0) return 0;
    return S_ISDIR(st.st_mode) ? 2 : 1;
#endif
}

static Value fs_is_dir(int argc, Value *args) {
    return value_bool(argc > 0 && GET_TYPE(args[0]) == VAL_STRING &&
                      glow_check_os_text(args[0], "fs.is_dir") && path_kind(AS_STRING(args[0])) == 2);
}
static Value fs_is_file(int argc, Value *args) {
    return value_bool(argc > 0 && GET_TYPE(args[0]) == VAL_STRING &&
                      glow_check_os_text(args[0], "fs.is_file") && path_kind(AS_STRING(args[0])) == 1);
}

static FILE *fopen_utf8(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t *wp = to_wide(path), *wm = to_wide(mode);
    FILE *f = wp && wm ? _wfopen(wp, wm) : NULL;
    free(wp); free(wm);
    return f;
#else
    return fopen(path, mode);
#endif
}

/* fs.read(path): the file's bytes, exactly as stored, or none when it cannot
   be read; an error when it does not fit in memory. Like fs.write, fs.append and fs.copy it uses binary mode, so a
   file reads the same on every system and may hold any bytes. */
static Value fs_read(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_none();
    if (!glow_check_os_text(args[0], "fs.read")) return value_none();
    const char *path = AS_STRING(args[0]);
    size_t cap = 65536, n = 0, got;
    char *buf = glow_must(malloc(cap));
    /* A pipe with no writer, or a slow disk, holds up only this thread. */
    glow_gil_release();
    FILE *f = fopen_utf8(path, "rb");
    /* Read to the end instead of trusting the size: pipes and /proc files
       report 0. */
    while (f && buf && (got = fread(buf + n, 1, cap - n, f)) > 0) {
        n += got;
        if (n == cap) {
            char *bigger = realloc(buf, cap * 2);
            if (!bigger) { free(buf); buf = NULL; break; }
            buf = bigger;
            cap *= 2;
        }
    }
    int failed = !f || ferror(f);
    if (f) fclose(f);
    glow_gil_acquire();
    if (!buf) glow_no_memory();
    if (!buf || failed) { free(buf); return value_none(); }
    Value res = value_string_copy_len(buf, n);
    free(buf);
    return res;
}

/* A file that a buffer maps. */
struct MappedFile {
    size_t bytes;
#ifndef _WIN32
    dev_t dev;
    ino_t ino;
    struct MappedFile *next, **link;   /* link points at what points here */
#endif
};

#ifndef _WIN32
/* All of them, for open_new: when such a file is emptied, the program ends as
   soon as it reads the buffer. (Windows refuses to empty one.) */
static struct MappedFile *mapped_files;
static pthread_mutex_t mapped_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Whether a buffer maps the file st is about; mapped_mutex is held.
   shortcut: looks through the whole list, about 0.3 ms a write with tens of
   thousands of files mapped; use a hash table if that ever matters. */
static int is_mapped(const struct stat *st) {
    struct MappedFile *m = mapped_files;
    while (m && (m->dev != st->st_dev || m->ino != st->st_ino)) m = m->next;
    return m != NULL;
}
#endif

static const char no_room[] = "cannot map";

/* Maps the file at path into memory, private to this process: a write to the
   memory never reaches the file. NULL, with *err set, when it cannot. An empty
   file cannot be mapped: NULL, with *err and *bytes 0. */
static void *map_file(const char *path, size_t *bytes, struct MappedFile **mapped, const char **err) {
    void *data = NULL;
    struct MappedFile *m = malloc(sizeof *m);
    *bytes = 0;
    *mapped = NULL;
    *err = NULL;
    if (!m) { *err = no_room; return NULL; }
#ifdef _WIN32
    wchar_t *w = to_wide(path);
    HANDLE f = w ? CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    free(w);
    if (f == INVALID_HANDLE_VALUE) { free(m); *err = "cannot open"; return NULL; }
    LARGE_INTEGER size;
    if (GetFileType(f) != FILE_TYPE_DISK || !GetFileSizeEx(f, &size)) *err = "not a file:";
    else if ((uint64_t)size.QuadPart > SIZE_MAX / 2) *err = no_room;
    else if (size.QuadPart) {
        HANDLE h = CreateFileMappingW(f, NULL, PAGE_WRITECOPY, 0, 0, NULL);
        if (h) { data = MapViewOfFile(h, FILE_MAP_COPY, 0, 0, (size_t)size.QuadPart); CloseHandle(h); }
        if (data) *bytes = (size_t)size.QuadPart;
        else *err = no_room;
    }
    CloseHandle(f);
#else
    /* O_NONBLOCK: opening a pipe must not wait for its other end. */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) { free(m); *err = "cannot open"; return NULL; }
    struct stat st;
    /* A worker must not empty the file between here and its place in the list. */
    pthread_mutex_lock(&mapped_mutex);
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) *err = "not a file:";
    else if ((uint64_t)st.st_size > SIZE_MAX / 2) *err = no_room;
    else if (st.st_size) {
        data = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
        if (data != MAP_FAILED) {
            *bytes = (size_t)st.st_size;
            m->dev = st.st_dev;
            m->ino = st.st_ino;
            m->next = mapped_files;
            m->link = &mapped_files;
            if (m->next) m->next->link = &m->next;
            mapped_files = m;
        } else { data = NULL; *err = no_room; }
    }
    pthread_mutex_unlock(&mapped_mutex);
    close(fd);
#endif
    m->bytes = *bytes;
    if (data) *mapped = m; else free(m);
    return data;
}

void glow_unmap_file(void *data, struct MappedFile *m) {
#ifdef _WIN32
    UnmapViewOfFile(data);
#else
    pthread_mutex_lock(&mapped_mutex);
    *m->link = m->next;
    if (m->next) m->next->link = m->link;
    pthread_mutex_unlock(&mapped_mutex);
    munmap(data, m->bytes);
#endif
    free(m);
}

/* fs.mmap_buffer(path, dtype): the file's bytes as a buffer of dtype, read
   from the disk as they are used. */
static Value fs_mmap_buffer(int argc, Value *args) {
    const char *path, *err;
    if (argc < 1) return proc_error("fs.mmap_buffer(path, dtype)");
    NEED_STR(args[0], "fs.mmap_buffer", &path);
    int dtype = glow_buffer_dtype_arg(argc, args, "fs.mmap_buffer");
    if (dtype < 0) return value_none();
    size_t bytes, size = (size_t)glow_buffer_dtype_size((BufferDtype)dtype);
    struct MappedFile *mapped;
    void *data = map_file(path, &bytes, &mapped, &err);
    if (err == no_room) {
        /* The system limits how much a process may map, and buffers that are
           no longer used may still hold large files. */
        gc_full_collect();
        data = map_file(path, &bytes, &mapped, &err);
    }
    if (err) return proc_error("fs.mmap_buffer: %s %s", err, path);
    if (bytes % size) {
        glow_unmap_file(data, mapped);
        return proc_error("fs.mmap_buffer: %s has %llu bytes, which is not a whole number of %s", path, (unsigned long long)bytes, glow_buffer_dtype_name((BufferDtype)dtype));
    }
    return glow_buffer_of_mapping(data, bytes, mapped, (BufferDtype)dtype);
}

/* The bytes fs.write and fs.append store for v, a text or a buffer; NULL for
   any other value. */
static const char *file_bytes(Value v, size_t *n) {
    if (is_buffer(v)) {
        *n = (size_t)AS_BUFFER(v)->count * (size_t)glow_buffer_dtype_size(AS_BUFFER(v)->dtype);
        return AS_BUFFER(v)->data;
    }
    if (GET_TYPE(v) != VAL_STRING) return NULL;
    *n = rope_length(v);
    return AS_STRING(v);
}

static int remove_path(const char *p);

/* Opens the file at path to write it from the start. A file that a buffer maps
   is not emptied, the buffer needs its bytes: a new one is opened beside it,
   with its name in *tmp, and close_new puts that in its place. */
static FILE *open_new(const char *path, char **tmp) {
    *tmp = NULL;
#ifdef _WIN32
    FILE *f = fopen_utf8(path, "wb");
    if (f || _doserrno != ERROR_USER_MAPPED_FILE) return f;
    size_t len = strlen(path) + 40;
    if (!(*tmp = malloc(len))) return NULL;
    snprintf(*tmp, len, "%s.%lx-%llx", path, (unsigned long)GetCurrentProcessId(), (unsigned long long)(uintptr_t)*tmp);
    f = fopen_utf8(*tmp, "wbx");
#else
    /* Not fopen for a file that is there: it would empty the file before it
       can be known which one it is, and a worker may put another one there at
       any time. One that is missing cannot be mapped while the lock is held. */
    struct stat st;
    int fd;
    while ((fd = open(path, O_WRONLY | O_CLOEXEC)) < 0 && errno == ENOENT) {
        pthread_mutex_lock(&mapped_mutex);
        int missing = stat(path, &st) != 0;
        FILE *created = missing ? fopen_utf8(path, "wb") : NULL;
        pthread_mutex_unlock(&mapped_mutex);
        if (missing) return created;
    }
    if (fd < 0 || fstat(fd, &st) != 0) { if (fd >= 0) close(fd); return NULL; }
    pthread_mutex_lock(&mapped_mutex);
    int mapped = is_mapped(&st);
    int ok = mapped || !S_ISREG(st.st_mode) || ftruncate(fd, 0) == 0;
    pthread_mutex_unlock(&mapped_mutex);
    FILE *f = ok && !mapped ? fdopen(fd, "wb") : NULL;
    if (f) return f;
    close(fd);
    if (!mapped) return NULL;
    char *target = realpath(path, NULL);   /* a link stays a link */
    size_t len = target ? strlen(target) + 8 : 0;
    if (!target || !(*tmp = malloc(len))) { free(target); return NULL; }
    snprintf(*tmp, len, "%s.XXXXXX", target);
    free(target);
    fd = mkstemp(*tmp);
    if (fd >= 0) {
        /* Only root can give a file to another owner. When it cannot keep its
           group either, another group must not get that group's rights. */
        mode_t mode = st.st_mode & 0777;
        if (fchown(fd, st.st_uid, st.st_gid) != 0 && fchown(fd, (uid_t)-1, st.st_gid) != 0) mode &= ~(mode_t)070;
        f = fchmod(fd, mode) == 0 ? fdopen(fd, "wb") : NULL;
        if (!f) { close(fd); unlink(*tmp); }
    }
#endif
    if (!f) { free(*tmp); *tmp = NULL; }
    return f;
}

/* Closes a file of open_new; ok says whether all of it was written. */
static int close_new(FILE *f, const char *path, char *tmp, int ok) {
    ok = fclose(f) == 0 && ok;
    if (!tmp) return ok;
#ifdef _WIN32
    /* ReplaceFileW keeps the old file's access rules. It can fail with the old
       file already gone, and then the new one still has to get its name. */
    wchar_t *ws = to_wide(tmp), *wd = to_wide(path);
    ok = ok && ws && wd && (ReplaceFileW(wd, ws, NULL, 0, NULL, NULL) || MoveFileExW(ws, wd, 0));
    free(ws); free(wd);
#else
    char *target = realpath(path, NULL);
    ok = ok && target && rename(tmp, target) == 0;
    free(target);
#endif
    if (!ok) remove_path(tmp);
    free(tmp);
    return ok;
}

/* fs.write(path, data): replaces the file with the bytes of data, a text or a
   buffer; false when the file cannot be written. */
static Value fs_write(int argc, Value *args) {
    size_t n;
    const char *data = argc >= 2 ? file_bytes(args[1], &n) : NULL;
    if (!data || GET_TYPE(args[0]) != VAL_STRING) return value_bool(0);
    if (!glow_check_os_text(args[0], "fs.write")) return value_none();
    const char *path = AS_STRING(args[0]);
    char *tmp;
    FILE *f = open_new(path, &tmp);
    return value_bool(f && close_new(f, path, tmp, fwrite(data, 1, n, f) == n));
}

/* fs.append(path, data): adds the bytes of data, a text or a buffer, to the
   end of a file (creating it). */
static Value fs_append(int argc, Value *args) {
    const char *path;
    if (argc < 2) return proc_error("fs.append(path, data)");
    NEED_STR(args[0], "fs.append", &path);
    size_t n;
    const char *data = file_bytes(args[1], &n);
    if (!data) return proc_error("fs.append: the data must be text or a buffer");
    FILE *f = fopen_utf8(path, "ab");
    if (!f) return proc_error("fs.append: cannot open %s", path);
    /* A full disk may show only when the file is closed. */
    int ok = fwrite(data, 1, n, f) == n;
    ok = fclose(f) == 0 && ok;
    if (!ok) return proc_error("fs.append: could not write all of %s", path);
    return value_bool(1);
}

/* Whether path names the file open as f, also through a link. */
static int is_open_file(FILE *f, const char *path) {
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION a, b;
    wchar_t *w = to_wide(path);
    HANDLE h = w ? CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL) : INVALID_HANDLE_VALUE;
    free(w);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = GetFileInformationByHandle(h, &a) && GetFileInformationByHandle((HANDLE)_get_osfhandle(_fileno(f)), &b);
    CloseHandle(h);
    /* A file system without file numbers gives 0 for every file. */
    return ok && (a.nFileIndexHigh || a.nFileIndexLow) && a.nFileIndexHigh == b.nFileIndexHigh &&
           a.nFileIndexLow == b.nFileIndexLow && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber;
#else
    struct stat a, b;
    return stat(path, &a) == 0 && fstat(fileno(f), &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
}

static int copy_file(const char *src, const char *dst, char *err, size_t errsz) {
    FILE *in = fopen_utf8(src, "rb");
    if (!in) { snprintf(err, errsz, "cannot read %s", src); return 0; }
    /* Opening dst would empty the file before it is read. */
    if (is_open_file(in, dst)) { fclose(in); snprintf(err, errsz, "%s and %s are the same file", src, dst); return 0; }
    char *tmp;
    FILE *out = open_new(dst, &tmp);
    if (!out) { fclose(in); snprintf(err, errsz, "cannot write %s", dst); return 0; }
    char buf[65536];
    size_t n;
    int ok = 1;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) if (fwrite(buf, 1, n, out) != n) { ok = 0; break; }
    if (ferror(in)) ok = 0;
    fclose(in);
    ok = close_new(out, dst, tmp, ok);
    if (!ok) snprintf(err, errsz, "copying %s to %s failed", src, dst);
    return ok;
}

/* The path dst names when it is an existing directory: dst/basename(src). */
static char *into_dir(const char *src, const char *dst) {
    if (path_kind(dst) != 2) return strdup(dst);
    const char *base = src + strlen(src);
    while (base > src && base[-1] != '/' && base[-1] != '\\') base--;
    size_t n = strlen(dst) + strlen(base) + 2;
    char *p = malloc(n);
    size_t dl = strlen(dst);
    snprintf(p, n, "%s%s%s", dst, (dl && (dst[dl - 1] == '/' || dst[dl - 1] == '\\')) ? "" : "/", base);
    return p;
}

/* fs.copy(src, dst): copies a file; dst may be a directory. */
static Value fs_copy(int argc, Value *args) {
    const char *src, *dst;
    if (argc < 2) return proc_error("fs.copy(src, dst)");
    NEED_STR(args[0], "fs.copy", &src);
    NEED_STR(args[1], "fs.copy", &dst);
    if (path_kind(src) != 1) return proc_error("fs.copy: %s is not a file", src);
    char *target = into_dir(src, dst);
    char err[600];
    int ok = copy_file(src, target, err, sizeof(err));
    free(target);
    if (!ok) return proc_error("fs.copy: %s", err);
    return value_bool(1);
}

/* fs.move(src, dst): renames a file or directory, replacing a file at dst;
   dst may be an existing directory to move into. */
static Value fs_move(int argc, Value *args) {
    const char *src, *dst;
    if (argc < 2) return proc_error("fs.move(src, dst)");
    NEED_STR(args[0], "fs.move", &src);
    NEED_STR(args[1], "fs.move", &dst);
    if (!path_kind(src)) return proc_error("fs.move: %s does not exist", src);
    char *target = into_dir(src, dst);
#ifdef _WIN32
    wchar_t *ws = to_wide(src), *wd = to_wide(target);
    int ok = ws && wd && MoveFileExW(ws, wd, MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
    free(ws); free(wd);
#else
    int ok = rename(src, target) == 0;
    if (!ok && errno == EXDEV && path_kind(src) == 1) {
        char err[600];
        ok = copy_file(src, target, err, sizeof(err)) && unlink(src) == 0;
    }
#endif
    if (!ok) { Value e = proc_error("fs.move: cannot move %s to %s", src, target); free(target); return e; }
    free(target);
    return value_bool(1);
}

/* Calls fn(dir, name, is_dir, ctx) for each entry of dir except . and ..;
   returns 0 if dir cannot be listed. */
typedef int (*DirFn)(const char *dir, const char *name, int is_dir, void *ctx);
static int each_entry(const char *dir, DirFn fn, void *ctx) {
#ifdef _WIN32
    size_t n = strlen(dir);
    char *pat = malloc(n + 3);
    snprintf(pat, n + 3, "%s%s*", dir, (n && (dir[n - 1] == '/' || dir[n - 1] == '\\')) ? "" : "/");
    wchar_t *wp = to_wide(pat);
    free(pat);
    WIN32_FIND_DATAW fd;
    HANDLE h = wp ? FindFirstFileW(wp, &fd) : INVALID_HANDLE_VALUE;
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char *name = to_utf8(fd.cFileName);
        if (!name) continue;
        /* A link or junction is not followed into (it may point anywhere). */
        int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
        int stop = fn(dir, name, is_dir, ctx);
        free(name);
        if (stop) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return 1;
#else
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        size_t n = strlen(dir) + strlen(e->d_name) + 2;
        char *full = malloc(n);
        snprintf(full, n, "%s/%s", dir, e->d_name);
        struct stat st;
        int is_dir = lstat(full, &st) == 0 && S_ISDIR(st.st_mode);
        free(full);
        if (fn(dir, e->d_name, is_dir, ctx)) break;
    }
    closedir(d);
    return 1;
#endif
}

static char *join2(const char *a, const char *b) {
    size_t la = strlen(a), n = la + strlen(b) + 2;
    char *p = malloc(n);
    if (!la || !strcmp(a, ".")) snprintf(p, n, "%s", b);
    else snprintf(p, n, "%s%s%s", a, (a[la - 1] == '/' || a[la - 1] == '\\') ? "" : "/", b);
    return p;
}

#ifdef _WIN32
static int remove_entry(const char *dir, const char *name, int is_dir, void *ctx) {
    (void)is_dir;
    char *full = join2(dir, name);
    if (!remove_path(full)) *(int*)ctx = 0;
    free(full);
    return 0;
}

static int remove_path(const char *p) {
    int kind = path_kind(p);
    wchar_t *w = to_wide(p);
    DWORD a = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    int ok = 1;
    if (a == INVALID_FILE_ATTRIBUTES) { free(w); return 1; }
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(w, a & ~FILE_ATTRIBUTE_READONLY);
    if (kind == 2 && !(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
        each_entry(p, remove_entry, &ok);
        ok = RemoveDirectoryW(w) && ok;
    } else if (kind == 2) {
        ok = RemoveDirectoryW(w);      /* a junction: remove the link only */
    } else {
        ok = DeleteFileW(w);
    }
    free(w);
    return ok;
}
#else
/* Keep each parent open while walking its children. A renamed entry cannot
   redirect the walk through a new link under the same name. */
static int remove_at(int parent, const char *name) {
    if (unlinkat(parent, name, 0) == 0 || errno == ENOENT) return 1;
    if (errno != EISDIR && errno != EPERM) return 0;
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        if (errno == EACCES) return unlinkat(parent, name, AT_REMOVEDIR) == 0;
        return errno == ENOENT;
    }
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return 0; }
    int ok = 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) { if (errno) ok = 0; break; }
        const char *child = entry->d_name;
        if (!strcmp(child, ".") || !strcmp(child, "..")) continue;
        if (!remove_at(fd, child)) ok = 0;
    }
    closedir(dir);
    return ok && (unlinkat(parent, name, AT_REMOVEDIR) == 0 || errno == ENOENT);
}

static int remove_path(const char *p) {
    /* A trailing slash would force the kernel to resolve a final link. */
    char *path = strdup(p);
    if (!path) return 0;
    size_t n = strlen(path);
    while (n && path[n - 1] == '/') path[--n] = '\0';
    char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    int ok = 0;
    if (*name && strcmp(name, ".") && strcmp(name, "..")) {
        if (slash) *slash = '\0';
        int flags = O_DIRECTORY | O_CLOEXEC;
#ifdef O_PATH
        flags |= O_PATH;
#elif defined(O_SEARCH)
        flags |= O_SEARCH;
#else
        flags |= O_RDONLY;
#endif
        int parent = slash ? open(*path ? path : "/", flags) : AT_FDCWD;
        ok = (parent == AT_FDCWD || parent >= 0) ? remove_at(parent, name) : errno == ENOENT;
        if (parent >= 0) close(parent);
    }
    free(path);
    return ok;
}
#endif

/* fs.remove_all(path): deletes a file, or a directory and everything in
   it (links inside are removed, not followed). A missing path is fine. A
   filesystem root is refused. */
static Value fs_remove_all(int argc, Value *args) {
    const char *path;
    if (argc < 1) return proc_error("fs.remove_all(path)");
    NEED_STR(args[0], "fs.remove_all", &path);
    const char *p = path;
    while (*p == '/' || *p == '\\') p++;
    int is_root = !*path || !*p || !strcmp(path, ".") || !strcmp(path, "..") ||
                  (((path[0] >= 'a' && path[0] <= 'z') || (path[0] >= 'A' && path[0] <= 'Z')) && path[1] == ':' &&
                   (!path[2] || ((path[2] == '/' || path[2] == '\\') && !path[3])));
    if (is_root) return proc_error("fs.remove_all: refusing to remove \"%s\"", path);
    if (!remove_path(path)) return proc_error("fs.remove_all: could not remove all of %s", path);
    return value_bool(1);
}

static int make_dir(const char *p) {
#ifdef _WIN32
    wchar_t *w = to_wide(p);
    int ok = w && (CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
    free(w);
    return ok && path_kind(p) == 2;
#else
    return (mkdir(p, 0777) == 0 || errno == EEXIST) && path_kind(p) == 2;
#endif
}

/* Windows: the path is UTF-8, and a file may be larger than 2 GB. */
#ifdef _WIN32
typedef struct _stat64 FileStat;
#else
typedef struct stat FileStat;
#endif
static int stat_path(Value path, FileStat *st, const char *fn) {
    if (GET_TYPE(path) != VAL_STRING || !glow_check_os_text(path, fn)) return 0;
#ifdef _WIN32
    wchar_t *w = to_wide(AS_STRING(path));
    int ok = w && _wstat64(w, st) == 0;
    free(w);
    return ok;
#else
    return stat(AS_STRING(path), st) == 0;
#endif
}

static int list_entry(const char *dir, const char *name, int is_dir, void *ctx) {
    (void)dir; (void)is_dir;
    if (name[0] != '.') list_push(ctx, value_string_copy(name));
    return 0;
}

/* fs.list(dir), fs.readdir(dir): the names in dir except hidden ones, or
   none when it cannot be read. */
static Value fs_list(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_none();
    if (!glow_check_os_text(args[0], "fs.list/fs.readdir")) return value_none();
    List *l = list_new(8);
    return each_entry(AS_STRING(args[0]), list_entry, l) ? value_list(l) : value_none();
}

static Value fs_stat(int argc, Value *args) {
    FileStat st;
    if (argc < 1 || !stat_path(args[0], &st, "fs.stat")) return value_none();
    Dict *d = dict_new(4);
    dict_set(d, "size", value_int(st.st_size));
    dict_set(d, "is_dir", value_bool((st.st_mode & S_IFMT) == S_IFDIR));
    dict_set(d, "modified", value_int((int64_t)st.st_mtime));   /* seconds since 1970 */
    return value_dict(d);
}

static Value fs_exists(int argc, Value *args) {
    FileStat st;
    return value_bool(argc > 0 && stat_path(args[0], &st, "fs.exists"));
}

static Value fs_size(int argc, Value *args) {
    FileStat st;
    return value_int(argc > 0 && stat_path(args[0], &st, "fs.size") ? st.st_size : 0);
}

static Value fs_mkdir(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return value_bool(0);
    if (!glow_check_os_text(args[0], "fs.mkdir")) return value_none();
#ifdef _WIN32
    wchar_t *w = to_wide(AS_STRING(args[0]));
    int ok = w && CreateDirectoryW(w, NULL);
    free(w);
    return value_bool(ok);
#else
    return value_bool(mkdir(AS_STRING(args[0]), 0777) == 0);
#endif
}

/* fs.remove(path): deletes a file or an empty directory. */
static Value fs_remove(int argc, Value *args) {
    FileStat st;
    if (argc < 1 || !stat_path(args[0], &st, "fs.remove")) return value_bool(0);
    int is_dir = (st.st_mode & S_IFMT) == S_IFDIR;
#ifdef _WIN32
    wchar_t *w = to_wide(AS_STRING(args[0]));
    int ok = w && (is_dir ? RemoveDirectoryW(w) : DeleteFileW(w));
    free(w);
    return value_bool(ok);
#else
    return value_bool((is_dir ? rmdir(AS_STRING(args[0])) : unlink(AS_STRING(args[0]))) == 0);
#endif
}

/* fs.mkdirs(path): creates a directory and any missing parents. */
static Value fs_mkdirs(int argc, Value *args) {
    const char *path;
    if (argc < 1) return proc_error("fs.mkdirs(path)");
    NEED_STR(args[0], "fs.mkdirs", &path);
    char *buf = strdup(path);
    size_t n = strlen(buf);
    while (n > 1 && (buf[n - 1] == '/' || buf[n - 1] == '\\')) buf[--n] = '\0';
    for (char *c = buf + 1; *c; c++) {
        if (*c != '/' && *c != '\\') continue;
        if (c[-1] == ':' || c[-1] == '/' || c[-1] == '\\') continue;   /* C:\ or a doubled slash */
        char save = *c; *c = '\0';
        if (path_kind(buf) != 2) make_dir(buf);
        *c = save;
    }
    int ok = path_kind(buf) == 2 || make_dir(buf);
    free(buf);
    if (!ok) return proc_error("fs.mkdirs: cannot create %s", path);
    return value_bool(1);
}

/* Shell-style matching of one path segment: * ? [abc] [a-z] [!abc]. */
static int seg_match(const char *pat, const char *s) {
    if (*s == '.' && *pat != '.') return 0;   /* * and ? do not match a leading dot */
    const char *star = NULL, *ss = NULL;
    while (*s) {
        if (*pat == '*') { star = pat++; ss = s; continue; }
        if (*pat == '?') { pat++; s++; continue; }
        if (*pat == '[') {
            const char *q = pat + 1;
            int neg = *q == '!' || *q == '^';
            if (neg) q++;
            int hit = 0;
            while (*q && *q != ']') {
                if (q[1] == '-' && q[2] && q[2] != ']') { if ((unsigned char)*s >= (unsigned char)q[0] && (unsigned char)*s <= (unsigned char)q[2]) hit = 1; q += 3; }
                else { if (*q == *s) hit = 1; q++; }
            }
            if (*q == ']' && hit != neg) { pat = q + 1; s++; continue; }
        } else if (*pat == *s) { pat++; s++; continue; }
        if (star) { pat = star + 1; s = ++ss; continue; }
        return 0;
    }
    while (*pat == '*') pat++;
    return !*pat;
}

typedef struct { char **segs; int nseg; List *out; } GlobCtx;
static void glob_walk(GlobCtx *g, const char *dir, int seg, int show_dir);

typedef struct { GlobCtx *g; int seg; int show_dir; } GlobStep;
static int glob_entry(const char *dir, const char *name, int is_dir, void *ctx) {
    GlobStep *st = ctx;
    GlobCtx *g = st->g;
    const char *pat = g->segs[st->seg];
    if (!strcmp(pat, "**")) {
        /* ** matches zero or more directories. */
        if (name[0] == '.') return 0;
        char *full = st->show_dir ? join2(dir, name) : strdup(name);
        if (is_dir) glob_walk(g, full, st->seg, 1);
        free(full);
        return 0;
    }
    if (!seg_match(pat, name)) return 0;
    char *full = st->show_dir ? join2(dir, name) : strdup(name);
    if (st->seg == g->nseg - 1) list_push(g->out, value_string_copy(full));
    else if (is_dir) glob_walk(g, full, st->seg + 1, 1);
    free(full);
    return 0;
}

static void glob_walk(GlobCtx *g, const char *dir, int seg, int show_dir) {
    if (seg >= g->nseg) return;
    if (!strcmp(g->segs[seg], "**")) {
        glob_walk(g, dir, seg + 1, show_dir);   /* zero directories */
        GlobStep st = { g, seg, show_dir };
        each_entry(show_dir ? dir : ".", glob_entry, &st);
        return;
    }
    if (!strpbrk(g->segs[seg], "*?[")) {
        /* A literal segment: no need to list the directory. */
        char *full = show_dir ? join2(dir, g->segs[seg]) : strdup(g->segs[seg]);
        int kind = path_kind(full);
        if (kind && seg == g->nseg - 1) list_push(g->out, value_string_copy(full));
        else if (kind == 2) glob_walk(g, full, seg + 1, 1);
        free(full);
        return;
    }
    GlobStep st = { g, seg, show_dir };
    each_entry(show_dir ? dir : ".", glob_entry, &st);
}

static int cmp_values_str(const void *a, const void *b) {
    return strcmp(AS_STRING(*(const Value*)a), AS_STRING(*(const Value*)b));
}

/* fs.glob(pattern): matching paths, sorted. * ? [..] match within a name;
   ** matches any number of directories. Names starting with . are only
   matched by a pattern that starts with a dot. */
static Value fs_glob(int argc, Value *args) {
    const char *pattern;
    if (argc < 1) return proc_error("fs.glob(pattern)");
    NEED_STR(args[0], "fs.glob", &pattern);
    char *copy = strdup(pattern);
    GlobCtx g = { NULL, 0, list_new(8) };
    char *start = copy;
    const char *root = NULL;
    if (copy[0] == '/' || copy[0] == '\\') root = "/";
    g.segs = malloc(sizeof(char*) * (strlen(copy) + 1));
    for (char *c = copy; ; c++) {
        if (*c == '/' || *c == '\\' || !*c) {
            int end = !*c;
            *c = '\0';
            if (*start) g.segs[g.nseg++] = start;
            start = c + 1;
            if (end) break;
        }
    }
    if (g.nseg) {
        if (root) glob_walk(&g, root, 0, 1);
        else if (strlen(g.segs[0]) == 2 && g.segs[0][1] == ':') {
            char drive[4] = { g.segs[0][0], ':', '/', 0 };
            if (g.nseg == 1) list_push(g.out, value_string_copy(drive));
            else { GlobCtx sub = { g.segs + 1, g.nseg - 1, g.out }; glob_walk(&sub, drive, 0, 1); }
        } else glob_walk(&g, ".", 0, 0);
    }
    qsort(g.out->items, (size_t)g.out->size, sizeof(Value), cmp_values_str);
    gc_list_moved(g.out, 0);   /* sorted in place: see gc_list_moved */
    free(g.segs);
    free(copy);
    return value_list(g.out);
}

typedef struct { List *out; } WalkCtx;
static void walk_dir(WalkCtx *w, const char *dir);
static int walk_entry(const char *dir, const char *name, int is_dir, void *ctx) {
    WalkCtx *w = ctx;
    char *full = join2(dir, name);
    if (is_dir) walk_dir(w, full);
    else list_push(w->out, value_string_copy(full));
    free(full);
    return 0;
}
static void walk_dir(WalkCtx *w, const char *dir) { each_entry(dir, walk_entry, w); }

/* fs.walk(dir): every file below dir (not directories), sorted. */
static Value fs_walk(int argc, Value *args) {
    const char *dir;
    if (argc < 1) return proc_error("fs.walk(dir)");
    NEED_STR(args[0], "fs.walk", &dir);
    if (path_kind(dir) != 2) return proc_error("fs.walk: %s is not a directory", dir);
    WalkCtx w = { list_new(16) };
    walk_dir(&w, dir);
    qsort(w.out->items, (size_t)w.out->size, sizeof(Value), cmp_values_str);
    gc_list_moved(w.out, 0);   /* sorted in place: see gc_list_moved */
    return value_list(w.out);
}

/* fs.join(a, b, ...): joins with /, which works on Windows too; a part
   that is absolute starts over. */
static Value fs_join(int argc, Value *args) {
    char *acc = strdup("");
    for (int i = 0; i < argc; i++) {
        if (GET_TYPE(args[i]) != VAL_STRING) { free(acc); return proc_error("fs.join: every part must be a string"); }
        if (!glow_check_os_text(args[i], "fs.join")) { free(acc); return value_none(); }
        const char *part = AS_STRING(args[i]);
        int absolute = part[0] == '/' || part[0] == '\\' || (part[0] && part[1] == ':');
        char *next = (absolute || !acc[0]) ? strdup(part) : join2(acc, part);
        free(acc);
        acc = next;
    }
    Value v = value_string_copy(acc);
    free(acc);
    return v;
}

static const char *base_of(const char *p, size_t *len) {
    size_t n = strlen(p);
    while (n > 1 && (p[n - 1] == '/' || p[n - 1] == '\\')) n--;
    size_t i = n;
    while (i > 0 && p[i - 1] != '/' && p[i - 1] != '\\') i--;
    *len = n - i;
    return p + i;
}

static Value fs_basename(int argc, Value *args) {
    const char *p;
    if (argc < 1) return proc_error("fs.basename(path)");
    NEED_STR(args[0], "fs.basename", &p);
    size_t n;
    const char *b = base_of(p, &n);
    char *s = glow_must(malloc(n + 1)); memcpy(s, b, n); s[n] = '\0';
    Value v = value_string_copy(s); free(s);
    return v;
}

static Value fs_dirname(int argc, Value *args) {
    const char *p;
    if (argc < 1) return proc_error("fs.dirname(path)");
    NEED_STR(args[0], "fs.dirname", &p);
    size_t n;
    const char *b = base_of(p, &n);
    size_t d = (size_t)(b - p);
    while (d > 1 && (p[d - 1] == '/' || p[d - 1] == '\\') && !(d == 3 && p[1] == ':')) d--;
    if (d == 0) return value_string_copy(".");
    char *s = glow_must(malloc(d + 1)); memcpy(s, p, d); s[d] = '\0';
    Value v = value_string_copy(s); free(s);
    return v;
}

/* fs.extension(path): ".txt", or "" when there is none. */
static Value fs_extension(int argc, Value *args) {
    const char *p;
    if (argc < 1) return proc_error("fs.extension(path)");
    NEED_STR(args[0], "fs.extension", &p);
    size_t n;
    const char *b = base_of(p, &n);
    for (size_t i = n; i > 1; i--) {
        if (b[i - 1] == '.') {
            char *s = glow_must(malloc(n - i + 2)); memcpy(s, b + i - 1, n - i + 1); s[n - i + 1] = '\0';
            Value v = value_string_copy(s); free(s);
            return v;
        }
    }
    return value_string_copy("");
}

static Value fs_abspath(int argc, Value *args) {
    const char *p;
    if (argc < 1) return proc_error("fs.abspath(path)");
    NEED_STR(args[0], "fs.abspath", &p);
#ifdef _WIN32
    wchar_t *w = to_wide(p);
    wchar_t buf[32768];
    DWORD n = w ? GetFullPathNameW(w, 32768, buf, NULL) : 0;
    free(w);
    if (!n || n >= 32768) return proc_error("fs.abspath: cannot resolve %s", p);
    char *s = to_utf8(buf);
    Value v = value_string_copy(s ? s : p);
    free(s);
    return v;
#else
    char cwd[4096];
    char *j;
    if (p[0] == '/') j = strdup(p);
    else {
        if (!getcwd(cwd, sizeof(cwd))) return proc_error("fs.abspath: cannot read the current directory");
        j = join2(cwd, p);
    }
    /* Resolve . and .. and doubled slashes by name (as GetFullPathNameW
       does on Windows); links are not followed. */
    size_t n = strlen(j);
    char *out = glow_must(malloc(n + 2));
    size_t o = 0;
    for (char *seg = j; *seg; ) {
        while (*seg == '/') seg++;
        char *end = seg;
        while (*end && *end != '/') end++;
        size_t len = (size_t)(end - seg);
        if (len == 0 || (len == 1 && seg[0] == '.')) { /* skip */ }
        else if (len == 2 && seg[0] == '.' && seg[1] == '.') { while (o > 0 && out[o - 1] != '/') o--; if (o > 0) o--; }
        else { out[o++] = '/'; memcpy(out + o, seg, len); o += len; }
        seg = end;
    }
    if (o == 0) out[o++] = '/';
    out[o] = '\0';
    Value v = value_string_copy(out);
    free(out); free(j);
    return v;
#endif
}

void glow_scripting_init(void) {
    Value osv = var_get("os"), fsv = var_get("fs");
    if (GET_TYPE(osv) == VAL_DICT) {
        Dict *os = AS_DICT(osv);
        dict_set(os, "args", value_list(list_new(0)));
        dict_set(os, "script", value_none());
        dict_set(os, "setenv", native_func_new("setenv", os_setenv));
        dict_set(os, "unsetenv", native_func_new("unsetenv", os_unsetenv));
        dict_set(os, "env", native_func_new("env", os_env));
        dict_set(os, "getenv", native_func_new("getenv", os_getenv_utf8));
        dict_set(os, "cwd", native_func_new("cwd", process_cwd));
        dict_set(os, "chdir", native_func_new("chdir", os_chdir));
        dict_set(os, "home", native_func_new("home", os_home));
        dict_set(os, "temp_dir", native_func_new("temp_dir", os_temp_dir));
        dict_set(os, "pid", native_func_new("pid", os_pid));
        dict_set(os, "cpu_count", native_func_new("cpu_count", os_cpu_count));
        dict_set(os, "isatty", native_func_new("isatty", os_isatty));
        dict_set(os, "read_stdin", native_func_new("read_stdin", os_read_stdin));
        dict_set(os, "write", native_func_new("write", os_write));
        dict_set(os, "ewrite", native_func_new("ewrite", os_ewrite));
        dict_set(os, "eprint", native_func_new("eprint", os_eprint));
#if defined(_WIN32)
        dict_set(os, "platform", value_string_copy("windows"));
#elif defined(__APPLE__)
        dict_set(os, "platform", value_string_copy("macos"));
#elif defined(__linux__)
        dict_set(os, "platform", value_string_copy("linux"));
#else
        dict_set(os, "platform", value_string_copy("unix"));
#endif
    }
    if (GET_TYPE(fsv) == VAL_DICT) {
        Dict *fs = AS_DICT(fsv);
        dict_set(fs, "readdir", native_func_new("readdir", fs_list));
        dict_set(fs, "list", native_func_new("list", fs_list));
        dict_set(fs, "stat", native_func_new("stat", fs_stat));
        dict_set(fs, "exists", native_func_new("exists", fs_exists));
        dict_set(fs, "size", native_func_new("size", fs_size));
        dict_set(fs, "mkdir", native_func_new("mkdir", fs_mkdir));
        dict_set(fs, "remove", native_func_new("remove", fs_remove));
        dict_set(fs, "is_dir", native_func_new("is_dir", fs_is_dir));
        dict_set(fs, "is_file", native_func_new("is_file", fs_is_file));
        dict_set(fs, "read", native_func_new("read", fs_read));
        dict_set(fs, "mmap_buffer", native_func_new("mmap_buffer", fs_mmap_buffer));
        dict_set(fs, "write", native_func_new("write", fs_write));
        dict_set(fs, "append", native_func_new("append", fs_append));
        dict_set(fs, "copy", native_func_new("copy", fs_copy));
        dict_set(fs, "move", native_func_new("move", fs_move));
        dict_set(fs, "remove_all", native_func_new("remove_all", fs_remove_all));
        dict_set(fs, "mkdirs", native_func_new("mkdirs", fs_mkdirs));
        dict_set(fs, "glob", native_func_new("glob", fs_glob));
        dict_set(fs, "walk", native_func_new("walk", fs_walk));
        dict_set(fs, "join", native_func_new("join", fs_join));
        dict_set(fs, "basename", native_func_new("basename", fs_basename));
        dict_set(fs, "dirname", native_func_new("dirname", fs_dirname));
        dict_set(fs, "extension", native_func_new("extension", fs_extension));
        dict_set(fs, "abspath", native_func_new("abspath", fs_abspath));
    }
}

void glow_process_init(void) {
#ifndef _WIN32
    /* A program that exits while we write to it must not kill GlowLang. */
    struct sigaction sa;
    if (sigaction(SIGPIPE, NULL, &sa) == 0 && sa.sa_handler == SIG_DFL) signal(SIGPIPE, SIG_IGN);
#endif
    Dict *p = dict_new(16);
    dict_set(p, "run", native_func_new("run", process_run));
    dict_set(p, "start", native_func_new("start", process_start));
    dict_set(p, "send", native_func_new("send", process_send));
    dict_set(p, "read_line", native_func_new("read_line", process_read_line));
    dict_set(p, "read_all", native_func_new("read_all", process_read_all));
    dict_set(p, "close_input", native_func_new("close_input", process_close_input));
    dict_set(p, "wait", native_func_new("wait", process_wait));
    dict_set(p, "alive", native_func_new("alive", process_alive));
    dict_set(p, "pid", native_func_new("pid", process_pid));
    dict_set(p, "kill", native_func_new("kill", process_kill));
    dict_set(p, "close", native_func_new("close", process_close));
    dict_set(p, "find", native_func_new("find", process_find));
    dict_set(p, "cwd", native_func_new("cwd", process_cwd));
    /* The running glowlang, for starting GlowLang programs as workers. */
    char self[4096];
    dict_set(p, "executable", glow_self_exe_path(self, sizeof(self)) > 0 ? value_string_copy(self) : value_none());
    var_set("process", value_dict(p));
}
