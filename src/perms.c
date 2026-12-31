/* Module permissions.

   use "report.glow" with ["read:data/", "net:api.example.com", "env:KEY"]

   limits what report.glow, and everything it imports, can reach: the files
   under data/, connections to api.example.com, and the variable KEY. A
   module loaded without `with` has no limits of its own (but keeps those of
   a limited module that imports it).

   Every compiled body (Bytecode) records the limits of the module it was
   compiled in. A native function that reaches outside the program carries a
   GlowPermRule, and glow_call_native asks glow_perm_allowed before calling
   it. That walks the call stack: every limited frame on it, and the limits
   a spawned thread took from its spawner, must allow the action. So a
   limited module cannot get around its limits by calling a helper of the
   main program, and a callback it is given runs with its limits too.

   Nothing runs until the first `use ... with`: glow_perms_active is 0 and
   glow_call_native skips the check. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* O_PATH, for Landlock rules */
#endif
#include "glowlang.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#define strcasecmp _stricmp
#else
#include <strings.h>
#include <unistd.h>
#endif

int glow_perms_active = 0;
THREAD_LOCAL const GlowPerms *glow_compiling_perms = NULL;
THREAD_LOCAL const GlowPerms **glow_thread_perms = NULL;
THREAD_LOCAL int glow_thread_perms_count = 0;

#define PERM_PATH 4096

/* How a rule reads its argument. */
enum { PT_NONE, PT_PATH, PT_URL, PT_HOST, PT_DICT_HOST, PT_NAME, PT_DB };

static const char *kind_names[] = {"", "read", "write", "net", "listen", "env", "run", "ffi"};
static const char *kind_verbs[] = {"", "read", "write to", "connect to", "listen for connections",
                                   "read the environment variable", "start programs or workers", "load C code"};

static int is_str(Value v) { return GET_TYPE(v) == VAL_STRING && (v & MASK_PAYLOAD); }

static int is_sep(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

/* The absolute form of path in out (PERM_PATH bytes). On POSIX the part
   that exists has its symlinks resolved, so a link inside an allowed folder
   that points outside it is judged by where it points. Returns 0 when the
   path cannot be worked out, such as ".." after a part that does not exist. */
static int resolve_path(const char *path, char *out) {
    if (!path[0]) return 0;
#ifdef _WIN32
    /* shortcut: _fullpath does not follow symlinks or junctions, so on
       Windows a link inside an allowed folder is judged by its own path. */
    if (!_fullpath(out, path, PERM_PATH)) return 0;
    for (char *c = out; *c; c++) if (*c == '/') *c = '\\';
    return 1;
#else
    char abs[PERM_PATH], head[PERM_PATH];
    if (path[0] == '/') {
        if (strlen(path) >= sizeof(abs)) return 0;
        strcpy(abs, path);
    } else {
        char cwd[PERM_PATH];
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        if ((size_t)snprintf(abs, sizeof(abs), "%s/%s", cwd, path) >= sizeof(abs)) return 0;
    }
    /* The longest leading part that exists goes through realpath. */
    size_t end = strlen(abs);
    for (;;) {
        memcpy(head, abs, end); head[end] = '\0';
        if (end == 0) strcpy(head, "/");
        if (realpath(head, out)) break;
        if (end == 0) return 0;
        while (end > 0 && abs[end - 1] != '/') end--;
        if (end > 0) end--;
    }
    /* The rest does not exist yet (a file about to be written). */
    for (const char *t = abs + end; *t; ) {
        while (*t == '/') t++;
        if (!*t) break;
        const char *e = t;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - t);
        if (len == 2 && t[0] == '.' && t[1] == '.') return 0;
        if (!(len == 1 && t[0] == '.')) {
            size_t o = strlen(out);
            if (o + len + 2 > PERM_PATH) return 0;
            if (!(o == 1 && out[0] == '/')) out[o++] = '/';
            memcpy(out + o, t, len); out[o + len] = '\0';
        }
        t = e;
    }
    return 1;
#endif
}

/* Is target the folder grant or inside it? */
static int path_under(const char *target, const char *grant) {
    size_t g = strlen(grant);
#ifdef _WIN32
    if (_strnicmp(target, grant, g) != 0) return 0;
#else
    if (strncmp(target, grant, g) != 0) return 0;
#endif
    if (g > 0 && is_sep(grant[g - 1])) return 1;
    return target[g] == '\0' || is_sep(target[g]);
}

/* The host of a URL, lower case: "https://user@API.x.com:443/p" -> "api.x.com". */
static int url_host(const char *url, char *out, size_t n) {
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *end = p + strcspn(p, "/?#");
    for (const char *q = end; q > p; q--)
        if (q[-1] == '@') { p = q; break; }
    const char *e;
    if (*p == '[') {
        p++;
        e = memchr(p, ']', (size_t)(end - p));
        if (!e) return 0;
    } else {
        e = memchr(p, ':', (size_t)(end - p));
        if (!e) e = end;
    }
    size_t len = (size_t)(e - p);
    if (len == 0 || len >= n) return 0;
    for (size_t i = 0; i < len; i++) out[i] = (char)tolower((unsigned char)p[i]);
    out[len] = '\0';
    return 1;
}

/* The file a database name opens. SQLite can be built to read a name that
   starts with "file:" as a URL, which is not the path it looks like. */
static int resolve_db(const char *name, char *out) {
    return strncmp(name, "file:", 5) != 0 && resolve_path(name, out);
}

static int grants(const GlowPerms *p, int kind, const char *target) {
    for (int i = 0; i < p->count; i++) {
        if (p->kinds[i] != kind) continue;
        const char *a = p->args[i];
        if (!a) return 1;
        if (!target) continue;
        if (kind == PERM_READ || kind == PERM_WRITE) {
            if (path_under(target, a)) return 1;
        } else if (strcasecmp(target, a) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The limits in force for code at this point, top frame first: each
   distinct limited body on the call stack, then the thread's own. */
static int stack_perms(const GlowPerms **out, int max) {
    int n = 0;
    const GlowPerms *last = NULL;
    for (int i = call_stack_ptr - 1; i >= 0; i--) {
        FuncEntry *fe = call_stack[i].fe;
        const GlowPerms *p = fe && fe->body ? fe->body->perms : NULL;
        if (!p || p == last) continue;
        last = p;
        int seen = 0;
        for (int k = 0; k < n; k++) if (out[k] == p) { seen = 1; break; }
        if (!seen) {
            if (n == max) return -1;
            out[n++] = p;
        }
    }
    for (int i = 0; i < glow_thread_perms_count; i++) {
        int seen = 0;
        for (int k = 0; k < n; k++) if (out[k] == glow_thread_perms[i]) { seen = 1; break; }
        if (!seen) {
            if (n == max) return -1;
            out[n++] = glow_thread_perms[i];
        }
    }
    return n;
}

static int deny(const char *module, int kind, const char *what);

/* The limits a spawned thread takes from its spawner. When they cannot be
   copied, *count is -1 and the exception is set: the thread must not start
   without them. */
const GlowPerms **glow_perms_on_stack(int *count) {
    const GlowPerms *buf[256];
    int n = stack_perms(buf, 256);
    *count = 0;
    if (n == 0) return NULL;
    const GlowPerms **out = n > 0 ? malloc(sizeof(*out) * (size_t)n) : NULL;
    if (!out) {
        *count = -1;
        deny("code with this many limited modules on the call stack", PERM_RUN, NULL);
        return NULL;
    }
    memcpy(out, buf, sizeof(*out) * (size_t)n);
    *count = n;
    return out;
}

static int deny(const char *module, int kind, const char *what) {
    char msg[PERM_PATH + 256];
    if (what && what[0])
        snprintf(msg, sizeof(msg), "permission denied: %s may not %s %s", module, kind_verbs[kind], what);
    else
        snprintf(msg, sizeof(msg), "permission denied: %s may not %s", module, kind_verbs[kind]);
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return 0;
}

int glow_perm_allowed(const GlowPermRule *rule, const char *fn, int argc, Value *args) {
    const GlowPerms *limits[256];
    if (call_stack_ptr >= MAX_CALL_STACK)
        return deny("code this deep in the call stack", rule->kind[0], NULL);
    int n = stack_perms(limits, 256);
    if (n == 0) return 1;
    if (n < 0) return deny("code with this many limited modules on the call stack", rule->kind[0], NULL);

    /* A copy or move must check both names before resolving either path.
       SQLite checks the same name for read and write. */
    if (rule->target == PT_PATH || rule->target == PT_NAME || rule->target == PT_DB) {
        for (int k = 0; k < 2 && rule->kind[k]; k++) {
            int ai = rule->arg[k];
            if (k && ai == rule->arg[0]) continue;
            if (ai >= 0 && ai < argc && !glow_check_os_text(args[ai], fn)) return 0;
        }
    }
    for (int k = 0; k < 2 && rule->kind[k]; k++) {
        int kind = rule->kind[k], ai = rule->arg[k];
        char buf[PERM_PATH];
        const char *target = NULL;   /* what the call reaches; NULL when the kind has none */
        const char *shown = NULL;    /* how the error names it */
        if (ai >= 0) {
            Value v = ai < argc ? args[ai] : value_none();
            const char *s = NULL;
            if (rule->target == PT_DICT_HOST) {
                Value h = GET_TYPE(v) == VAL_DICT ? dict_get(AS_DICT(v), "host") : value_none();
                s = is_str(h) ? rope_flatten(h) : "";
            } else {
                s = is_str(v) ? rope_flatten(v) : "";
            }
            if (rule->target == PT_DB && strcmp(s, ":memory:") == 0) continue;
            shown = s;
            buf[0] = '\0';
            if (rule->target == PT_PATH) {
                if (!resolve_path(s, buf)) buf[0] = '\0';
            } else if (rule->target == PT_DB) {
                if (!resolve_db(s, buf)) buf[0] = '\0';
            } else if (rule->target == PT_URL) {
                if (!url_host(s, buf, sizeof(buf))) buf[0] = '\0';
            } else {
                snprintf(buf, sizeof(buf), "%s", s);
            }
            target = buf;
        }
        for (int i = 0; i < n; i++)
            for (const GlowPerms *p = limits[i]; p; p = p->parent)
                if (!grants(p, kind, target))
                    return deny(p->module, kind, shown);
    }
    return 1;
}

/* May the running code reach what (a database file for PERM_READ and
   PERM_WRITE, a host for PERM_NET)? For C code that learns what
   it is asked to reach only halfway: it sets no exception. what NULL is a
   target nobody could work out, which no limited code may reach. */
int glow_perm_reaches(int kind, const char *what) {
    if (!glow_perms_active) return 1;
    const GlowPerms *limits[256];
    int n = call_stack_ptr < MAX_CALL_STACK ? stack_perms(limits, 256) : -1;
    if (n <= 0) return n == 0;
    if (!what) return 0;
    char file[PERM_PATH];
    if (kind != PERM_NET) {
        if (!resolve_db(what, file)) return 0;
        what = file;
    }
    for (int i = 0; i < n; i++)
        for (const GlowPerms *p = limits[i]; p; p = p->parent)
            if (!grants(p, kind, what)) return 0;
    return 1;
}

/* Builds the limits of `use path with list`. On a bad entry it sets the
   pending exception and returns NULL. */
/* The limits named by entries ("read:data/", "net:x.com", "run", ...) for
   module, inside parent's. On a bad entry it returns NULL and writes
   "'ENTRY' is not a permission (...)" to err. */
const GlowPerms *glow_perms_parse(const char *const *entries, int n, const char *module,
                                  const GlowPerms *parent, char *err, size_t errsz) {
    GlowPerms *p = calloc(1, sizeof(GlowPerms));
    p->kinds = calloc((size_t)n + 1, 1);
    p->args = calloc((size_t)n + 1, sizeof(char *));
    p->parent = parent;
    p->module = strdup(module);
    for (int i = 0; i < n; i++) {
        const char *s = entries[i];
        const char *colon = s ? strchr(s, ':') : NULL;
        size_t klen = s ? (colon ? (size_t)(colon - s) : strlen(s)) : 0;
        const char *arg = colon ? colon + 1 : NULL;
        int kind = PERM_NONE;
        for (int k = PERM_READ; k <= PERM_FFI; k++)
            if (s && strlen(kind_names[k]) == klen && strncmp(s, kind_names[k], klen) == 0) kind = k;
        int needs_arg = kind == PERM_READ || kind == PERM_WRITE || kind == PERM_NET || kind == PERM_ENV;
        char buf[PERM_PATH];
        const char *stored = NULL;
        int ok = kind != PERM_NONE && (needs_arg ? arg && arg[0] : !arg);
        if (ok && needs_arg) {
            if (kind == PERM_READ || kind == PERM_WRITE) {
                ok = resolve_path(arg, buf);
                stored = buf;
            } else if (strcmp(arg, "*") != 0) {
                size_t len = strlen(arg);
                if (len >= sizeof(buf)) ok = 0;
                for (size_t c = 0; ok && c <= len; c++) buf[c] = (char)(kind == PERM_NET ? tolower((unsigned char)arg[c]) : arg[c]);
                stored = buf;
            }
        }
        if (!ok) {
            snprintf(err, errsz, "'%s' is not a permission "
                     "(read:PATH, write:PATH, net:HOST, env:NAME, listen, run or ffi)", s ? s : "?");
            for (int k = 0; k < p->count; k++) free((char *)p->args[k]);
            free(p->kinds); free(p->args); free((char *)p->module); free(p);
            return NULL;
        }
        p->kinds[p->count] = (unsigned char)kind;
        p->args[p->count] = stored ? strdup(stored) : NULL;
        p->count++;
    }
    glow_perms_active = 1;
    return p;
}

const GlowPerms *glow_perms_from_list(Value list, const char *module, const GlowPerms *parent) {
    char msg[512], err[400];
    if (GET_TYPE(list) != VAL_LIST) {
        snprintf(msg, sizeof(msg), "use \"%s\" with: expected a list of permissions", module);
        pending_exception = value_string_copy(msg); has_exception = 1;
        return NULL;
    }
    List *l = AS_LIST(list);
    const char **entries = calloc((size_t)l->size + 1, sizeof(char *));
    for (int i = 0; i < (int)l->size; i++) {
        if (is_str(l->items[i]) && !glow_check_os_text(l->items[i], "use with permission")) {
            free(entries);
            return NULL;
        }
        entries[i] = is_str(l->items[i]) ? rope_flatten(l->items[i]) : NULL;
    }
    const GlowPerms *p = glow_perms_parse(entries, (int)l->size, module, parent, err, sizeof(err));
    free(entries);
    if (!p) {
        snprintf(msg, sizeof(msg), "use \"%s\" with: %s", module, err);
        pending_exception = value_string_copy(msg); has_exception = 1;
    }
    return p;
}

/* ---- the whole program, held by the OS ----

   glowlang run --allow ENTRY ... gives the program the limits a module gets
   from a `with` list, and on Linux also asks the kernel (Landlock) to hold
   the process to them. The kernel's limits cover what GlowLang's own checks
   cannot: C code, ffi, and the programs the program starts, which inherit
   them. Landlock limits files by folder and TCP by port, not by host, so:

   read:P   reading files and listing folders under P
   write:P  creating, changing, renaming and removing under P
   net:H    TCP connections to any port (GlowLang checks the host)
   listen   binding TCP ports
   run      starting programs from the system folders and GlowLang itself
   env, ffi GlowLang's checks (and the seccomp rules below)

   The process may also always read what running needs: the system folders
   (/usr, /lib, /bin, /etc/ssl, the resolver and time zone files), the
   program's folder, the standard library and .glow_pkg.

   A seccomp filter adds two limits that hold even without Landlock: without
   run, execve and execveat fail; without ffi and without run, mapping a file
   as code fails, which is how dlopen loads a library. The second rule is
   left off with run, because started programs inherit the filter and must
   load their own libraries. */
#ifdef __linux__
#include <fcntl.h>
#include <stdint.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

/* Landlock's ABI, written out so the build does not depend on the kernel
   headers of the machine it runs on. */
#define LL_EXECUTE     (1ULL << 0)
#define LL_WRITE_FILE  (1ULL << 1)
#define LL_READ_FILE   (1ULL << 2)
#define LL_READ_DIR    (1ULL << 3)
#define LL_REMOVE_DIR  (1ULL << 4)
#define LL_REMOVE_FILE (1ULL << 5)
#define LL_MAKE_DIR    (1ULL << 7)
#define LL_MAKE_REG    (1ULL << 8)
#define LL_MAKE_SYM    (1ULL << 12)
#define LL_REFER       (1ULL << 13)   /* ABI 2 */
#define LL_TRUNCATE    (1ULL << 14)   /* ABI 3 */
#define LL_IOCTL_DEV   (1ULL << 15)   /* ABI 5 */
#define LL_NET_BIND    (1ULL << 0)    /* ABI 4 */
#define LL_NET_CONNECT (1ULL << 1)
#define LL_SCOPE_UNIX  (1ULL << 0)    /* ABI 6 */
#define LL_SCOPE_SIGNAL (1ULL << 1)
#define LL_READ  (LL_READ_FILE | LL_READ_DIR)
#define LL_WRITE (LL_WRITE_FILE | LL_REMOVE_DIR | LL_REMOVE_FILE | LL_MAKE_DIR | LL_MAKE_REG | \
                  LL_MAKE_SYM | LL_REFER | LL_TRUNCATE)
#define LL_ON_FILES (LL_EXECUTE | LL_WRITE_FILE | LL_READ_FILE | LL_TRUNCATE | LL_IOCTL_DEV)

struct ll_ruleset { uint64_t fs, net, scoped; };
struct ll_beneath { uint64_t allowed; int32_t fd; } __attribute__((packed));

/* Lets the process have rights (those the ruleset handles) under path.
   A path that does not exist is skipped. */
static int ll_allow(int ruleset, const char *path, uint64_t rights, uint64_t handled) {
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) == 0 && !S_ISDIR(st.st_mode)) rights &= LL_ON_FILES;
    struct ll_beneath b = { rights & handled, fd };
    int rc = b.allowed ? (int)syscall(445 /* landlock_add_rule */, ruleset, 1 /* path beneath */, &b, 0) : 0;
    close(fd);
    return rc == 0;
}

#include <stddef.h>
#include <sys/mman.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>

/* Installs the seccomp filter described above; NO_NEW_PRIVS must be set.
   JIT code is anonymous memory, so the map rule leaves it alone. A refused
   call fails with EPERM (Landlock's refusals give EACCES). */
static int seccomp_limit(int run, int ffi) {
#if defined(__x86_64__)
    const uint32_t arch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    const uint32_t arch = AUDIT_ARCH_AARCH64;
#else
    const uint32_t arch = 0;   /* shortcut: no filter on other CPUs; add their AUDIT_ARCH when one is built */
#endif
    if (!arch || run) return 1;
    /* With ffi the map rule compares with -1, which is no call. */
    uint32_t mmap_nr = ffi ? (uint32_t)-1 : __NR_mmap;
    /* Jumps count instructions after the next one. args[] are 64-bit; on
       little-endian their low half, which holds the bits tested, comes first. */
    struct sock_filter f[] = {
        /* 0 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        /* 1 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, arch, 0, 10),
        /* 2 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        /* 3 */ BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000 /* x32 calls */, 8, 0),
        /* 4 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_execve, 7, 0),
        /* 5 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_execveat, 6, 0),
        /* 6 */ BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, mmap_nr, 0, 4),
        /* 7 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2])),
        /* 8 */ BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 0, 2),
        /* 9 */ BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[3])),
        /* 10 */ BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, MAP_ANONYMOUS, 0, 1),
        /* 11 */ BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        /* 12 */ BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
    };
    struct sock_fprog prog = { (unsigned short)(sizeof(f) / sizeof(*f)), f };
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0) == 0;
}
#endif

/* The folder of path, with a trailing separator ("" for a bare name). */
static void dir_of(const char *path, char *out, size_t n) {
    snprintf(out, n, "%s", path);
    char *end = out + strlen(out);
    while (end > out && !is_sep(end[-1])) end--;
    *end = '\0';
}

int glow_perms_enforce_os(const GlowPerms *p, const char *script, char *err, size_t errsz) {
    for (int i = 0; i < p->count; i++) {
        if (p->kinds[i] != PERM_READ && p->kinds[i] != PERM_WRITE) continue;
        /* Windows' stat fails for a folder written with a trailing separator. */
        char path[PERM_PATH];
        snprintf(path, sizeof(path), "%s", p->args[i]);
        size_t n = strlen(path);
        while (n > 1 && is_sep(path[n - 1]) && path[n - 2] != ':') path[--n] = '\0';
        struct stat st;
        if (stat(path, &st) != 0) {
            snprintf(err, errsz, "%s does not exist (a folder or file given to --allow must exist)", p->args[i]);
            return -1;
        }
    }
#ifdef __linux__
    int net = 0, listen = 0, run = 0, ffi = 0;
    for (int i = 0; i < p->count; i++) {
        net |= p->kinds[i] == PERM_NET;
        listen |= p->kinds[i] == PERM_LISTEN;
        run |= p->kinds[i] == PERM_RUN;
        ffi |= p->kinds[i] == PERM_FFI;
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 || !seccomp_limit(run, ffi)) {
        snprintf(err, errsz, "the kernel refused the seccomp filter (%s)", strerror(errno));
        return -1;
    }
    long abi = syscall(444 /* landlock_create_ruleset */, NULL, 0, 1 /* version */);
    if (abi < 1) return 0;
    struct ll_ruleset attr = {0, 0, 0};
    attr.fs = LL_EXECUTE | LL_WRITE_FILE | LL_READ_FILE | LL_READ_DIR | LL_REMOVE_DIR | LL_REMOVE_FILE |
              (1ULL << 6) | LL_MAKE_DIR | LL_MAKE_REG | (1ULL << 9) | (1ULL << 10) | (1ULL << 11) | LL_MAKE_SYM;
    if (abi >= 2) attr.fs |= LL_REFER;
    if (abi >= 3) attr.fs |= LL_TRUNCATE;
    if (abi >= 5) attr.fs |= LL_IOCTL_DEV;
    if (abi >= 4) attr.net = (net ? 0 : LL_NET_CONNECT) | (listen ? 0 : LL_NET_BIND);
    if (abi >= 6) attr.scoped = LL_SCOPE_UNIX | LL_SCOPE_SIGNAL;
    int rs = (int)syscall(444, &attr, sizeof(attr), 0);
    if (rs < 0) {
        snprintf(err, errsz, "the kernel refused the Landlock rules (%s)", strerror(errno));
        return -1;
    }
    int ok = 1;
    for (int i = 0; i < p->count; i++) {
        if (p->kinds[i] == PERM_READ) ok &= ll_allow(rs, p->args[i], LL_READ, attr.fs);
        if (p->kinds[i] == PERM_WRITE) ok &= ll_allow(rs, p->args[i], LL_WRITE, attr.fs);
    }
    static const char *const system_dirs[] = {"/usr", "/lib", "/lib32", "/lib64", "/bin", "/sbin"};
    static const char *const system_files[] = {"/etc/ld.so.cache", "/etc/localtime", "/etc/ssl", "/etc/pki",
        "/etc/ca-certificates", "/etc/resolv.conf", "/etc/hosts", "/etc/nsswitch.conf", "/etc/gai.conf",
        "/etc/host.conf", "/etc/services", "/etc/protocols", "/sys/devices/system/cpu", "/proc/self"};
    for (size_t i = 0; i < sizeof(system_dirs) / sizeof(*system_dirs); i++)
        ll_allow(rs, system_dirs[i], LL_READ | (run ? LL_EXECUTE : 0), attr.fs);
    for (size_t i = 0; i < sizeof(system_files) / sizeof(*system_files); i++)
        ll_allow(rs, system_files[i], LL_READ, attr.fs);
    ll_allow(rs, "/dev/null", LL_READ_FILE | LL_WRITE_FILE, attr.fs);
    ll_allow(rs, "/dev/urandom", LL_READ_FILE, attr.fs);
    /* Where `use` finds modules: the program's folder, .glow_pkg and lib/ in
       the current folder, and the standard library next to glowlang. */
    char dir[PERM_PATH], exe[PERM_PATH], buf[PERM_PATH + 16];
    if (resolve_path(script, buf)) { dir_of(buf, dir, sizeof(dir)); ll_allow(rs, dir, LL_READ, attr.fs); }
    ll_allow(rs, ".glow_pkg", LL_READ, attr.fs);
    ll_allow(rs, "lib", LL_READ, attr.fs);
    glow_self_exe_path(exe, sizeof(exe));
    if (exe[0]) {
        ll_allow(rs, exe, LL_READ_FILE | (run ? LL_EXECUTE : 0), attr.fs);
        dir_of(exe, dir, sizeof(dir));
        snprintf(buf, sizeof(buf), "%slib", dir);
        ll_allow(rs, buf, LL_READ, attr.fs);
        snprintf(buf, sizeof(buf), "%s../lib", dir);
        ll_allow(rs, buf, LL_READ, attr.fs);
    }
    if (!ok || syscall(446 /* landlock_restrict_self */, rs, 0) != 0) {
        snprintf(err, errsz, "the kernel refused the Landlock rules (%s)", strerror(errno));
        close(rs);
        return -1;
    }
    close(rs);
    return 1;
#else
    (void)script;
    return 0;
#endif
}

/* ---- which natives need what ---- */

#define RULE1(k, a, t)          {{k, PERM_NONE}, {a, -1}, t}
static const GlowPermRule r_read0   = RULE1(PERM_READ, 0, PT_PATH);
static const GlowPermRule r_write0  = RULE1(PERM_WRITE, 0, PT_PATH);
static const GlowPermRule r_copy    = {{PERM_READ, PERM_WRITE}, {0, 1}, PT_PATH};
static const GlowPermRule r_move    = {{PERM_WRITE, PERM_WRITE}, {0, 1}, PT_PATH};
static const GlowPermRule r_db      = {{PERM_READ, PERM_WRITE}, {0, 0}, PT_DB};
static const GlowPermRule r_url0    = RULE1(PERM_NET, 0, PT_URL);
static const GlowPermRule r_url1    = RULE1(PERM_NET, 1, PT_URL);
static const GlowPermRule r_host0   = RULE1(PERM_NET, 0, PT_HOST);
static const GlowPermRule r_pg      = RULE1(PERM_NET, 0, PT_DICT_HOST);
static const GlowPermRule r_listen  = RULE1(PERM_LISTEN, -1, PT_NONE);
static const GlowPermRule r_env0    = RULE1(PERM_ENV, 0, PT_NAME);
static const GlowPermRule r_run     = RULE1(PERM_RUN, -1, PT_NONE);
static const GlowPermRule r_ffi     = RULE1(PERM_FFI, -1, PT_NONE);

typedef struct { const char *module, *name; const GlowPermRule *rule; } PermTag;

/* module NULL: a global function. name NULL: every function of the module. */
static const PermTag perm_tags[] = {
    {"fs", "read", &r_read0}, {"fs", "readdir", &r_read0}, {"fs", "list", &r_read0},
    {"fs", "exists", &r_read0}, {"fs", "is_dir", &r_read0}, {"fs", "is_file", &r_read0},
    {"fs", "size", &r_read0}, {"fs", "stat", &r_read0}, {"fs", "glob", &r_read0},
    {"fs", "walk", &r_read0}, {"fs", "watch", &r_read0}, {"fs", "mmap_buffer", &r_read0},
    {"excel", "write", &r_write0},
    {"fs", "write", &r_write0}, {"fs", "append", &r_write0}, {"fs", "mkdir", &r_write0},
    {"fs", "mkdirs", &r_write0}, {"fs", "remove", &r_write0}, {"fs", "remove_all", &r_write0},
    {"fs", "copy", &r_copy}, {"fs", "move", &r_move},
    {"os", "chdir", &r_read0},
    {"os", "getenv", &r_env0}, {"os", "setenv", &r_env0}, {"os", "unsetenv", &r_env0},
    {"os", "env", &r_env0},   /* without a name, only env:* allows it */
    {"os", "system", &r_run},
    {"sqlite", "open", &r_db},
    {"http", "request", &r_url1}, {"http", "listen", &r_listen},
    {"net", "listen", &r_listen}, {"ssl", "listen", &r_listen},
    {"ws_native", "connect", &r_url0},
    {"redis", "connect", &r_host0}, {"tcp", "connect", &r_host0}, {"tcp", "tls", &r_host0}, {"pg", "connect", &r_pg},
    {"process", "run", &r_run}, {"process", "start", &r_run},
    {NULL, "__glow_worker_take", &r_run}, {NULL, "__glow_worker_call", &r_run},
    {NULL, "__glow_worker_give", &r_run}, {NULL, "__glow_buffers_claim", &r_run}, {NULL, "__glow_buffers_release", &r_run},
    {"ffi", NULL, &r_ffi},
};

static void tag(Value v, const GlowPermRule *rule) {
    if (GET_TYPE(v) == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_NATIVE_FUNC)
        AS_NATIVE_FUNC(v)->perm = rule;
}

void glow_perms_tag_builtins(void) {
    for (size_t i = 0; i < sizeof(perm_tags) / sizeof(perm_tags[0]); i++) {
        const PermTag *t = &perm_tags[i];
        if (!t->module) { tag(var_get(t->name), t->rule); continue; }
        Value m = var_get(t->module);
        if (GET_TYPE(m) != VAL_DICT) continue;
        Dict *d = AS_DICT(m);
        if (t->name) { tag(dict_get(d, t->name), t->rule); continue; }
        for (int k = 0; k < d->capacity; k++)
            if (GET_TYPE(d->keys[k]) != VAL_NONE) tag(d->values[k], t->rule);
    }
}
