/*
 * GlowLang Package Manager (gdu) v2.0
 * Production-grade dependency resolution, semantic versioning,
 * SHA-256 checksum verification, and package caching.
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#include <process.h>
#define access _access
#define mkdir(path, mode) _mkdir(path)
#define unlink _unlink
#else
#ifdef __APPLE__
#include <limits.h>
#include <mach-o/dyld.h>
#endif
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif
#include <sys/stat.h>
#include <sys/types.h>
#ifndef _WIN32
#include <dirent.h>
#endif
#include <time.h>
#include <openssl/evp.h>
#include <errno.h>

#define MAX_DEPS 256
#define MAX_NAME 128
#define MAX_VER  64
#define MAX_URL  512
#define MAX_PATH 1024
#define CACHE_DIR ".glow_pkg/.cache"

#ifdef _WIN32
#include <windows.h>
#include <wchar.h>
#undef MAX_PATH
#define MAX_PATH 1024

struct dirent {
    char d_name[1024];
    int d_type;
};
#define DT_DIR 1
#define DT_REG 2

typedef struct {
    HANDLE hFind;
    WIN32_FIND_DATAA fd;
    struct dirent entry;
    int first;
} DIR;

static DIR *opendir(const char *name) {
    DIR *dir = malloc(sizeof(DIR));
    char search_path[1024];
    snprintf(search_path, sizeof(search_path), "%s\\*", name);
    dir->hFind = FindFirstFileA(search_path, &dir->fd);
    if (dir->hFind == INVALID_HANDLE_VALUE) {
        free(dir);
        return NULL;
    }
    dir->first = 1;
    return dir;
}

static struct dirent *readdir(DIR *dir) {
    if (!dir->first) {
        if (!FindNextFileA(dir->hFind, &dir->fd)) return NULL;
    }
    dir->first = 0;
    strncpy(dir->entry.d_name, dir->fd.cFileName, 1023);
    dir->entry.d_name[1023] = '\0';
    dir->entry.d_type = (dir->fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? DT_DIR : DT_REG;
    return &dir->entry;
}

static void closedir(DIR *dir) {
    if (dir) {
        FindClose(dir->hFind);
        free(dir);
    }
}
#endif

/* ================================================================
 *  SEMANTIC VERSIONING
 * ================================================================ */
typedef struct {
    int major;
    int minor;
    int patch;
    char prerelease[64];
} SemVer;

int semver_parse(const char *str, SemVer *sv) {
    memset(sv, 0, sizeof(SemVer));
    if (!str || !*str) return -1;

    /* Skip leading 'v' or 'V' */
    if (*str == 'v' || *str == 'V') str++;

    char buf[MAX_VER];
    strncpy(buf, str, MAX_VER - 1);
    buf[MAX_VER - 1] = '\0';

    /* Check for prerelease suffix */
    char *dash = strchr(buf, '-');
    if (dash) {
        *dash = '\0';
        strncpy(sv->prerelease, dash + 1, 63);
    }

    /* Strip trailing content in parens like "(url)" */
    char *paren = strchr(buf, ' ');
    if (paren) *paren = '\0';

    int n = sscanf(buf, "%d.%d.%d", &sv->major, &sv->minor, &sv->patch);
    if (n < 1) return -1;
    return 0;
}

/* Returns -1, 0, or 1 for a < b, a == b, a > b */
int semver_compare(const SemVer *a, const SemVer *b) {
    if (a->major != b->major) return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor) return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch) return a->patch < b->patch ? -1 : 1;
    /* Pre-release versions have lower precedence */
    if (a->prerelease[0] && !b->prerelease[0]) return -1;
    if (!a->prerelease[0] && b->prerelease[0]) return 1;
    if (a->prerelease[0] && b->prerelease[0])
        return strcmp(a->prerelease, b->prerelease);
    return 0;
}

/* Check if version satisfies a constraint like "^1.2.0", "~1.2.0", ">=1.0.0", "latest" */
int semver_satisfies(const SemVer *ver, const char *constraint) {
    if (!constraint || !*constraint || strcmp(constraint, "latest") == 0 || strcmp(constraint, "*") == 0)
        return 1;

    SemVer req;
    const char *spec = constraint;
    char op = '=';

    if (spec[0] == '^') { op = '^'; spec++; }
    else if (spec[0] == '~') { op = '~'; spec++; }
    else if (spec[0] == '>' && spec[1] == '=') { op = 'G'; spec += 2; }
    else if (spec[0] == '>') { op = '>'; spec++; }
    else if (spec[0] == '<' && spec[1] == '=') { op = 'L'; spec += 2; }
    else if (spec[0] == '<') { op = '<'; spec++; }

    if (semver_parse(spec, &req) < 0) return 0;

    int cmp = semver_compare(ver, &req);

    switch (op) {
        case '=': return cmp == 0;
        case '>': return cmp > 0;
        case '<': return cmp < 0;
        case 'G': return cmp >= 0;
        case 'L': return cmp <= 0;
        case '^': /* Compatible: same major (same minor below 1.0.0), >= minor.patch */
            return ver->major == req.major && (req.major > 0 || ver->minor == req.minor) && cmp >= 0;
        case '~': /* Approximately: same major.minor, >= patch */
            return ver->major == req.major && ver->minor == req.minor && cmp >= 0;
    }
    return 0;
}

void semver_to_string(const SemVer *sv, char *buf, int bufsz) {
    if (sv->prerelease[0])
        snprintf(buf, bufsz, "%d.%d.%d-%s", sv->major, sv->minor, sv->patch, sv->prerelease);
    else
        snprintf(buf, bufsz, "%d.%d.%d", sv->major, sv->minor, sv->patch);
}

/* ================================================================
 *  SHA-256 CHECKSUMMING
 * ================================================================ */
int sha256_file(const char *path, char *hex_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);

    unsigned char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        EVP_DigestUpdate(ctx, buf, n);
    }
    fclose(f);

    unsigned char hash[32];
    unsigned int hash_len = 0;
    EVP_DigestFinal_ex(ctx, hash, &hash_len);
    EVP_MD_CTX_free(ctx);

    for (int i = 0; i < (int)hash_len; i++) {
        sprintf(hex_out + i * 2, "%02x", hash[i]);
    }
    hex_out[64] = '\0';
    return 0;
}

int sha256_string(const char *data, size_t len, char *hex_out) {
    unsigned char hash[32];
    unsigned int hash_len = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, data, len);
    EVP_DigestFinal_ex(ctx, hash, &hash_len);
    EVP_MD_CTX_free(ctx);
    for (int i = 0; i < (int)hash_len; i++) {
        sprintf(hex_out + i * 2, "%02x", hash[i]);
    }
    hex_out[64] = '\0';
    return 0;
}

/* ================================================================
 *  CHECKING NAMES, VERSIONS AND URLS
 *  They come from Glow.deps, Glow.lock and the command line, which may
 *  come from someone else's project, and they end up in file paths and in
 *  curl's arguments: a name must not reach a path separator, a version
 *  must not either, and a URL must be one argument.
 * ================================================================ */
static int valid_name(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n >= 64) return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '_' && *s != '-') return 0;
    return 1;
}

/* A version or a constraint: 1.2.0, ^1.2.0, >=1.0.0, 1.0.0-beta, latest, *. */
static int valid_version(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n >= MAX_VER) return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && !strchr(".+-_^~<>=*", *s)) return 0;
    return 1;
}

/* https, or plain http to this machine (a local registry or a test). No
   spaces, quotes or backslashes, so it stays one argument on Windows too. */
static int valid_url(const char *s) {
    if (strncmp(s, "https://", 8) == 0) {
        const char *host = s + 8;
        size_t len = strcspn(host, "/?#");
        if (!len || *host == ':' || memchr(host, '@', len)) return 0;
    } else {
        if (strncmp(s, "http://127.0.0.1", 16) && strncmp(s, "http://localhost", 16)) return 0;
        const char *end = s + 16;
        if (*end == ':') {
            end++;
            if (!isdigit((unsigned char)*end)) return 0;
            while (isdigit((unsigned char)*end)) end++;
        }
        if (*end && *end != '/') return 0;
    }
    for (; *s; s++)
        if (*s <= ' ' || *s >= 127 || *s == '"' || *s == '\\' || *s == '\'') return 0;
    return 1;
}

static void need_name(const char *name, const char *where) {
    if (valid_name(name)) return;
    fprintf(stderr, "Error: %s: '%s' is not a package name (letters, digits, _ and - only)\n", where, name);
    exit(1);
}

static void need_version(const char *version, const char *where) {
    if (valid_version(version)) return;
    fprintf(stderr, "Error: %s: '%s' is not a version\n", where, version);
    exit(1);
}

static void need_url(const char *url, const char *where) {
    if (valid_url(url)) return;
    fprintf(stderr, "Error: %s: '%s' is not an https URL\n", where, url);
    exit(1);
}

/* The registry is the GlowLang-packages repository. GDU_REGISTRY points gdu
   at another copy of it: a mirror, or a folder given as a file:// URL. */
static const char *registry(void) {
    static char base[MAX_URL];
    const char *env = getenv("GDU_REGISTRY");
    if (!env || !env[0]) return "https://raw.githubusercontent.com/anshumali19/GlowLang-packages/main";
    if (strncmp(env, "file://", 7) != 0) need_url(env, "GDU_REGISTRY");
    snprintf(base, sizeof(base), "%s", env);
    size_t n = strlen(base);
    while (n > 0 && base[n - 1] == '/') base[--n] = '\0';
    return base;
}

/* ================================================================
 *  DEPENDENCY GRAPH
 * ================================================================ */
typedef struct {
    char name[MAX_NAME];
    char version[MAX_VER];
    char url[MAX_URL];
    char sha256[65];
    int resolved;
    int installed;
    /* Dependencies of this package */
    int dep_indices[MAX_DEPS];
    int dep_count;
} Package;

typedef struct {
    Package packages[MAX_DEPS];
    int count;
} DepGraph;

int dep_graph_find(DepGraph *g, const char *name) {
    for (int i = 0; i < g->count; i++) {
        if (strcmp(g->packages[i].name, name) == 0) return i;
    }
    return -1;
}

int dep_graph_add(DepGraph *g, const char *name, const char *version, const char *url) {
    int idx = dep_graph_find(g, name);
    if (idx >= 0) {
        /* Update version if newer */
        SemVer existing, incoming;
        if (semver_parse(g->packages[idx].version, &existing) == 0 &&
            semver_parse(version, &incoming) == 0) {
            if (semver_compare(&incoming, &existing) > 0) {
                strncpy(g->packages[idx].version, version, MAX_VER - 1);
            }
        }
        if (url && url[0]) strncpy(g->packages[idx].url, url, MAX_URL - 1);
        return idx;
    }
    if (g->count >= MAX_DEPS) {
        fprintf(stderr, "Error: Too many dependencies (max %d)\n", MAX_DEPS);
        return -1;
    }
    idx = g->count++;
    memset(&g->packages[idx], 0, sizeof(Package));
    strncpy(g->packages[idx].name, name, MAX_NAME - 1);
    strncpy(g->packages[idx].version, version[0] ? version : "1.0.0", MAX_VER - 1);
    if (url) strncpy(g->packages[idx].url, url, MAX_URL - 1);
    return idx;
}

/* Topological sort for dependency resolution order */
int topo_visit(DepGraph *g, int idx, int *visited, int *order, int *order_count) {
    if (visited[idx] == 2) return 0;  /* Already processed */
    if (visited[idx] == 1) {
        fprintf(stderr, "Error: Circular dependency detected involving '%s'\n", g->packages[idx].name);
        return -1;
    }
    visited[idx] = 1;  /* Mark as in-progress */
    Package *p = &g->packages[idx];
    for (int i = 0; i < p->dep_count; i++) {
        if (topo_visit(g, p->dep_indices[i], visited, order, order_count) < 0)
            return -1;
    }
    visited[idx] = 2;  /* Mark as done */
    order[(*order_count)++] = idx;
    return 0;
}

int dep_graph_resolve_order(DepGraph *g, int *order, int *order_count) {
    int visited[MAX_DEPS] = {0};
    *order_count = 0;
    for (int i = 0; i < g->count; i++) {
        if (visited[i] == 0) {
            if (topo_visit(g, i, visited, order, order_count) < 0) return -1;
        }
    }
    return 0;
}

/* ================================================================
 *  FILESYSTEM HELPERS
 * ================================================================ */
/* Shell quoting for the curl commands: cmd.exe on Windows has no single
   quotes and no /dev/null. */
#ifdef _WIN32
#define SHQ "\""
#define DEVNULL "NUL"
#else
#define SHQ "'"
#define DEVNULL "/dev/null"
#endif

void ensure_dir(const char *path) {
    struct stat st = {0};
    if (stat(path, &st) == -1) {
        mkdir(path, 0755);
    }
}

void ensure_pkg_dirs(void) {
    ensure_dir(".glow_pkg");
    ensure_dir(CACHE_DIR);
}

int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

long file_size(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    return st.st_size;
}

char *file_read(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t rd = fread(buf, 1, sz, f);
    buf[rd] = '\0';
    if (out_len) *out_len = rd;
    fclose(f);
    return buf;
}

/* ================================================================
 *  LOCKFILE PARSING / WRITING
 * ================================================================ */
int parse_deps_file(const char *path, DepGraph *g) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;

    char line[1024];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n\r")] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;

        char name[MAX_NAME] = {0}, version[MAX_VER] = {0}, url[MAX_URL] = {0};

        /* Parse URL in parentheses if present */
        char *paren_start = strchr(line, '(');
        char *paren_end = paren_start ? strchr(paren_start, ')') : NULL;
        if (paren_start && paren_end) {
            *paren_start = '\0';
            int url_len = (int)(paren_end - paren_start - 1);
            if (url_len > 0 && url_len < MAX_URL) {
                strncpy(url, paren_start + 1, url_len);
                url[url_len] = '\0';
            }
        }

        /* Trim trailing spaces */
        char *end = line + strlen(line) - 1;
        while (end > line && (*end == ' ' || *end == '\t')) *end-- = '\0';

        /* Parse name@version */
        char *at = strchr(line, '@');
        if (at) {
            *at = '\0';
            strncpy(name, line, MAX_NAME - 1);
            /* Version might have trailing space before URL paren */
            char *ver_start = at + 1;
            char *space = strchr(ver_start, ' ');
            if (space) *space = '\0';
            strncpy(version, ver_start, MAX_VER - 1);
        } else {
            strncpy(name, line, MAX_NAME - 1);
            strcpy(version, "latest");
        }

        /* Trim name */
        end = name + strlen(name) - 1;
        while (end > name && (*end == ' ' || *end == '\t')) *end-- = '\0';

        if (name[0]) {
            need_name(name, path);
            need_version(version, path);
            if (url[0]) need_url(url, path);
            dep_graph_add(g, name, version, url);
        }
    }
    fclose(f);
    return 0;
}

typedef struct {
    char name[MAX_NAME];
    char version[MAX_VER];
    char sha256[65];
} LockEntry;

int parse_lock_file(const char *path, LockEntry *entries, int max_entries) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;

    int count = 0;
    char line[1024];
    while (fgets(line, sizeof(line), f) && count < max_entries) {
        line[strcspn(line, "\n\r")] = '\0';
        if (line[0] == '#' || line[0] == '\0') continue;

        LockEntry *e = &entries[count];
        memset(e, 0, sizeof(LockEntry));

        /* Format: name@version sha256:HASH */
        char *at = strchr(line, '@');
        char *sha = strstr(line, "sha256:");
        if (at) {
            int name_len = (int)(at - line);
            if (name_len > 0 && name_len < MAX_NAME) {
                strncpy(e->name, line, name_len);
                e->name[name_len] = '\0';
            }
            char *ver_end = sha ? sha - 1 : line + strlen(line);
            while (ver_end > at && (*ver_end == ' ' || *ver_end == '\t')) ver_end--;
            int ver_len = (int)(ver_end - at);
            if (ver_len > 0 && ver_len < MAX_VER) {
                strncpy(e->version, at + 1, ver_len);
                e->version[ver_len] = '\0';
            }
        }
        if (sha) {
            strncpy(e->sha256, sha + 7, 64);
            e->sha256[64] = '\0';
            if (strlen(e->sha256) != 64 || strspn(e->sha256, "0123456789abcdef") != 64) {
                fprintf(stderr, "Error: %s: the checksum of '%s' is not a SHA-256 in hex\n", path, e->name);
                exit(1);
            }
        }
        if (e->name[0]) {
            need_name(e->name, path);
            need_version(e->version, path);
            count++;
        }
    }
    fclose(f);
    return count;
}

void write_lock_file(const char *path, DepGraph *g) {
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "Error: Could not write lockfile '%s'\n", path);
        return;
    }

    time_t now = time(NULL);
    char timebuf[64];
    strftime(timebuf, sizeof(timebuf), "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));

    fprintf(f, "# GlowLang Dependency Lock File\n");
    fprintf(f, "# Generated: %s\n", timebuf);
    fprintf(f, "# DO NOT EDIT — run 'gdu resolve' to regenerate\n\n");

    for (int i = 0; i < g->count; i++) {
        Package *p = &g->packages[i];
        if (p->sha256[0]) {
            fprintf(f, "%s@%s sha256:%s\n", p->name, p->version, p->sha256);
        } else {
            fprintf(f, "%s@%s\n", p->name, p->version);
        }
    }
    fclose(f);
}

/* ================================================================
 *  PACKAGE OPERATIONS
 * ================================================================ */
static int copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return -1; }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) { fclose(in); fclose(out); return -1; }
    }
    fclose(in);
    fclose(out);
    return 0;
}

/* Runs curl without a shell, so nothing in url or path can start a command. */
/* Runs argv[0] without a shell, from PATH when it is a bare name. Returns 0
   when it exits with 0; on Windows, otherwise its exit code or -1. */
static int run_tool(char *const argv[]) {
#ifdef _WIN32
    /* Given a bare name, _spawnvp tries the current folder before PATH, so a
       project could bring its own curl.exe. Look on PATH only. */
    char found[MAX_PATH];
    const char *exe = argv[0], *path = getenv("PATH");
    if (!strpbrk(exe, "\\/")) {
        DWORD len = path ? SearchPathA(path, exe, ".exe", sizeof(found), found, NULL) : 0;
        if (len == 0 || len >= sizeof(found)) { errno = ENOENT; return -1; }
        exe = found;
    }
    /* _spawnvp joins the arguments with spaces, so each one is quoted the
       way the C runtime splits a command line back up: a path with a space
       stays one argument. */
    int n = 0, code;
    while (argv[n]) n++;
    char **quoted = malloc((n + 1) * sizeof(char *));
    if (!quoted) return -1;
    for (n = 0; argv[n]; n++) {
        const char *a = argv[n];
        char *q = malloc(strlen(a) * 2 + 3), *o = q;
        if (!q) { while (n > 0) free(quoted[--n]); free(quoted); return -1; }
        *o++ = '"';
        for (const char *c = a; ; c++) {
            size_t slashes = 0;
            while (*c == '\\') { slashes++; c++; }
            if (!*c || *c == '"') {
                for (size_t k = 0; k < slashes * 2; k++) *o++ = '\\';
                if (!*c) break;
                *o++ = '\\';
                *o++ = '"';
            } else {
                for (size_t k = 0; k < slashes; k++) *o++ = '\\';
                *o++ = *c;
            }
        }
        *o++ = '"';
        *o = '\0';
        quoted[n] = q;
    }
    quoted[n] = NULL;
    code = (int)_spawnvp(_P_WAIT, exe, (const char *const *)quoted);
    while (n > 0) free(quoted[--n]);
    free(quoted);
    return code;
#else
    pid_t pid;
    int status;
    if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) != 0) return -1;
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
#endif
}

/* A release can redirect to a storage host. The local HTTP exception
   applies only to the address we checked, not to a redirect target. */
static int download_within(const char *url, const char *path, const char *max_seconds) {
    char *argv[] = {"curl", "-sfL", "--proto-redir", "=https", "--max-time",
                    (char *)max_seconds, "-o", (char *)path, (char *)url, NULL};
    return run_tool(argv);
}

static int download(const char *url, const char *path) {
    return download_within(url, path, "30");
}

/* The checksum Glow.lock records for name, or "" (no lock, or no line). */
static void locked_hash(const char *name, char *out) {
    static LockEntry locks[MAX_DEPS];
    int n = parse_lock_file("Glow.lock", locks, MAX_DEPS);
    out[0] = '\0';
    for (int i = 0; i < n; i++)
        if (strcmp(locks[i].name, name) == 0) { strcpy(out, locks[i].sha256); return; }
}

/* Downloads the registry's index.txt: one line per package,
   name<TAB>version<TAB>description, made from the packages' package.json
   files by the registry's scripts/make_index.glow. NULL when it cannot. */
static FILE *open_index(void) {
    const char *path = CACHE_DIR "/index.txt";
    char url[MAX_URL];
    snprintf(url, sizeof(url), "%s/index.txt", registry());
    ensure_pkg_dirs();
    unlink(path);
    FILE *f = download(url, path) == 0 ? fopen(path, "r") : NULL;
    if (!f) fprintf(stderr, "Error: could not download the package index from %s\n", url);
    return f;
}

/* Splits one line of index.txt in place. Returns 0 for a line that is not
   a valid name, version and description. */
static int index_fields(char *line, char **ver, char **desc) {
    line[strcspn(line, "\r\n")] = '\0';
    char *v = strchr(line, '\t');
    if (!v) return 0;
    *v++ = '\0';
    char *d = strchr(v, '\t');
    if (!d) return 0;
    *d++ = '\0';
    if (!valid_name(line) || !valid_version(v)) return 0;
    *ver = v;
    *desc = d;
    return 1;
}

/* The registry holds one version of each package. Returns 0 when that
   version matches the constraint, and says why not otherwise. */
static int registry_has(const char *name, const char *constraint) {
    if (strcmp(constraint, "latest") == 0 || strcmp(constraint, "*") == 0) return 0;
    FILE *f = open_index();
    if (!f) return 1;
    char line[1024], have[MAX_VER] = "";
    char *ver, *desc;
    while (fgets(line, sizeof(line), f))
        if (index_fields(line, &ver, &desc) && strcmp(line, name) == 0) { snprintf(have, sizeof(have), "%s", ver); break; }
    fclose(f);
    unlink(CACHE_DIR "/index.txt");
    SemVer sv;
    if (!have[0]) {
        fprintf(stderr, "  Error: '%s' is not in the registry's index.\n", name);
        return 1;
    }
    if (semver_parse(have, &sv) < 0 || !semver_satisfies(&sv, constraint)) {
        fprintf(stderr, "  Error: the registry has %s %s, which does not match %s.\n", name, have, constraint);
        return 1;
    }
    return 0;
}

/* Releases and the registry come with SHA256SUMS and SHA256SUMS.sig, an
   Ed25519 signature of it made with the private half of this key: by
   release.yml for a release, and by the registry's sign workflow on every
   push to its main branch. gdu uses a download only when the signature and
   the download's hash both match. GDU_RELEASES and GDU_PUBLIC_KEY point
   gdu at another copy and its key: a mirror, or a folder given as a file://
   URL, as the tests do. */
#define RELEASE_KEY "d60651e88d89eedc504ca15f94bd4a786f1a99a6ccc90bb22ce9d96b46e53fc3"

static const char *releases(void) {
    static char base[MAX_URL];
    const char *env = getenv("GDU_RELEASES");
    if (!env || !env[0]) return "https://github.com/anshumali19/GlowLang-packages/releases/latest/download";
    if (strncmp(env, "file://", 7) != 0) need_url(env, "GDU_RELEASES");
    snprintf(base, sizeof(base), "%s", env);
    size_t n = strlen(base);
    while (n > 0 && base[n - 1] == '/') base[--n] = '\0';
    return base;
}

static int hex_decode(const char *hex, unsigned char *out, size_t n) {
    if (strlen(hex) != n * 2) return -1;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)hex[2 * i]) || !isxdigit((unsigned char)hex[2 * i + 1])) return -1;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (unsigned char)v;
    }
    return 0;
}

/* 0 when sig is the release key's Ed25519 signature of msg. */
static int release_signature_ok(const char *msg, size_t len, const char *sig, size_t sig_len) {
    const char *key_hex = getenv("GDU_PUBLIC_KEY");
    unsigned char key[32];
    if (!key_hex || !key_hex[0]) key_hex = RELEASE_KEY;
    if (sig_len != 64 || hex_decode(key_hex, key, sizeof(key)) != 0) return -1;
    EVP_PKEY *pk = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, key, sizeof(key));
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    int ok = pk && ctx && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, pk) == 1 &&
             EVP_DigestVerify(ctx, (const unsigned char *)sig, 64, (const unsigned char *)msg, len) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(pk);
    return ok ? 0 : -1;
}

/* The hash SHA256SUMS (sha256sum's format) gives for name, into out. */
static int sums_hash(const char *sums, const char *name, char *out) {
    size_t n = strlen(name);
    for (const char *line = sums; *line; ) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        if (len == 64 + 2 + n && line[64] == ' ' && (line[65] == ' ' || line[65] == '*') &&
            memcmp(line + 66, name, n) == 0 && strspn(line, "0123456789abcdef") >= 64) {
            memcpy(out, line, 64);
            out[64] = '\0';
            return 0;
        }
        if (!end) break;
        line = end + 1;
    }
    return -1;
}

/* Downloads base/SHA256SUMS and its signature into dir and returns the
   text of SHA256SUMS once the signature checks (the caller frees it), or
   NULL with the reason in *why. */
static char *signed_sums(const char *base, const char *dir, const char **why) {
    char url[MAX_URL + 64], sums_path[MAX_PATH + 32], sig_path[MAX_PATH + 32];
    snprintf(sums_path, sizeof(sums_path), "%s/SHA256SUMS", dir);
    snprintf(sig_path, sizeof(sig_path), "%s/SHA256SUMS.sig", dir);
    *why = NULL;
    snprintf(url, sizeof(url), "%s/SHA256SUMS", base);
    if (download_within(url, sums_path, "60") != 0) *why = "could not download SHA256SUMS";
    snprintf(url, sizeof(url), "%s/SHA256SUMS.sig", base);
    if (!*why && download_within(url, sig_path, "60") != 0) *why = "could not download SHA256SUMS.sig, its signature";
    size_t sums_len = 0, sig_len = 0;
    char *sums = *why ? NULL : file_read(sums_path, &sums_len);
    char *sig = *why ? NULL : file_read(sig_path, &sig_len);
    if (!*why && (!sums || !sig)) *why = "could not read SHA256SUMS or its signature";
    if (!*why && release_signature_ok(sums, sums_len, sig, sig_len) != 0)
        *why = "SHA256SUMS is not signed by the GlowLang release key";
    free(sig);
    unlink(sums_path);
    unlink(sig_path);
    if (*why) { free(sums); return NULL; }
    return sums;
}

/* Installs name into .glow_pkg/name.glow, from the cache, url, the lib/
   folder or the registry, in that order. When Glow.lock has a checksum for
   it, a file that does not match is refused: it never reaches .glow_pkg/,
   and a cached or downloaded copy is deleted. Returns 0 on success. */
int install_package(const char *name, const char *version, const char *url) {
    need_name(name, "install");
    need_version(version, "install");
    if (url && url[0]) need_url(url, "install");
    ensure_pkg_dirs(); /* works without `gdu init` */
    char pkg_path[MAX_PATH], cache_path[MAX_PATH], lib_path[MAX_PATH];
    const char *tmp_path = CACHE_DIR "/download.tmp";
    snprintf(pkg_path, sizeof(pkg_path), ".glow_pkg/%s.glow", name);
    snprintf(cache_path, sizeof(cache_path), CACHE_DIR "/%s_%s.glow", name, version);
    snprintf(lib_path, sizeof(lib_path), "lib/%s.glow", name);

    const char *src = NULL;
    unlink(tmp_path);
    if (file_exists(cache_path)) {
        printf("  Using cached: %s@%s\n", name, version);
        src = cache_path;
    } else if (url && url[0]) {
        printf("  Downloading %s from %s...\n", name, url);
        if (download(url, tmp_path) == 0 && file_size(tmp_path) > 0) src = tmp_path;
    }
    if (!src && file_exists(lib_path)) {
        printf("  Linking from standard library: %s\n", name);
        src = lib_path;
    }
    if (!src) {
        /* shortcut: the registry keeps one file per package, not one per
           version, so Glow.lock's checksum is what pins the content. */
        char reg_url[MAX_URL + MAX_PATH], entry[MAX_PATH], signed_hash[65], got_hash[65];
        const char *why = NULL;
        if (registry_has(name, version) != 0) return 1;
        printf("  Fetching %s@%s from the registry...\n", name, version);
        snprintf(entry, sizeof(entry), "packages/%s/%s.glow", name, name);
        char *sums = signed_sums(registry(), CACHE_DIR, &why);
        if (!why && sums_hash(sums, entry, signed_hash) != 0) why = "it is not in the registry's SHA256SUMS";
        free(sums);
        snprintf(reg_url, sizeof(reg_url), "%s/%s", registry(), entry);
        if (!why && (download(reg_url, tmp_path) != 0 || file_size(tmp_path) <= 0)) why = "the download failed";
        if (!why && (sha256_file(tmp_path, got_hash) != 0 || strcmp(got_hash, signed_hash) != 0))
            why = "it does not match the registry's signed SHA256SUMS (if the registry changed in the last\n"
                  "  few minutes, try again: GitHub may still serve the old list)";
        if (why) {
            unlink(tmp_path);
            fprintf(stderr, "  Error: %s was not installed: %s.\n", name, why);
            return 1;
        }
        src = tmp_path;
    }
    if (!src) {
        unlink(tmp_path);
        fprintf(stderr, "  Error: Package '%s' (version %s) not found in standard library or remote registry.\n", name, version);
        return 1;
    }

    char want[65], got[65];
    locked_hash(name, want);
    if (want[0] && (sha256_file(src, got) != 0 || strcmp(got, want) != 0)) {
        fprintf(stderr, "  Error: %s does not match Glow.lock, so it was not installed.\n"
                        "    Expected: sha256:%s\n    Got:      sha256:%s\n"
                        "  If the change is expected, check the new file, delete its line in Glow.lock,\n"
                        "  run 'gdu install' and then 'gdu resolve'.\n", name, want, got);
        if (src != lib_path) unlink(src);
        return 1;
    }
    if (copy_file(src, pkg_path) != 0) {
        fprintf(stderr, "  Error: could not write %s\n", pkg_path);
        return 1;
    }
    if (src == tmp_path) {
        unlink(cache_path);
        if (rename(tmp_path, cache_path) != 0) unlink(tmp_path);
    }
    return 0;
}

/* ================================================================
 *  TOOLCHAIN INSTALLER
 * ================================================================ */
/* Downloads the release archive for this platform into dir and checks it.
   Returns 0 with the archive's path in path, or prints why and returns 1
   with nothing left behind. */
static int fetch_release(const char *dir, const char *asset, char *path, size_t path_size) {
    char url[MAX_URL + 64], want[65], got[65];
    const char *why = NULL;
    snprintf(path, path_size, "%s/%s", dir, asset);
    snprintf(url, sizeof(url), "%s/%s", releases(), asset);
    printf("Downloading %s...\n", url);
    char *sums = NULL;
    if (download_within(url, path, "600") != 0) why = "the download failed (the release may be missing it)";
    else sums = signed_sums(releases(), dir, &why);
    if (!why && sums_hash(sums, asset, want) != 0) why = "SHA256SUMS has no line for this download";
    if (!why && (sha256_file(path, got) != 0 || strcmp(got, want) != 0))
        why = "the download does not match its checksum in SHA256SUMS";
    free(sums);
    if (why) {
        unlink(path);
        fprintf(stderr, "\033[31mNot installed:\033[0m %s.\n", why);
        return 1;
    }
    printf("Checked: %s matches the signed SHA256SUMS.\n", asset);
    return 0;
}

#ifdef _WIN32
/* Adds bin to the user's PATH in the registry (HKCU\Environment), the value
   Windows builds new programs' PATH from. Only the user part is read and
   written, it keeps its type (an unexpanded %VAR% stays one), there is no
   length limit, and a folder already listed is not added twice. Programs
   that are running are told the environment changed. Returns 0 on success. */
static int add_to_user_path(const char *bin) {
    wchar_t wbin[MAX_PATH];
    if (!MultiByteToWideChar(CP_UTF8, 0, bin, -1, wbin, MAX_PATH)) return 1;
    for (wchar_t *c = wbin; *c; c++) if (*c == L'/') *c = L'\\';
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Environment", 0, NULL, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &key, NULL) != ERROR_SUCCESS) return 1;
    DWORD type = REG_EXPAND_SZ, size = 0;
    LONG got = RegQueryValueExW(key, L"Path", NULL, &type, NULL, &size);
    if (got != ERROR_SUCCESS && got != ERROR_FILE_NOT_FOUND) { RegCloseKey(key); return 1; }
    if (got == ERROR_FILE_NOT_FOUND) { type = REG_EXPAND_SZ; size = 0; }
    if (type != REG_SZ && type != REG_EXPAND_SZ) { RegCloseKey(key); return 1; }
    size_t old_len = size / sizeof(wchar_t), bin_len = wcslen(wbin);
    wchar_t *path = calloc(old_len + bin_len + 2, sizeof(wchar_t));
    if (!path) { RegCloseKey(key); return 1; }
    if (size && RegQueryValueExW(key, L"Path", NULL, NULL, (BYTE *)path, &size) != ERROR_SUCCESS) {
        free(path); RegCloseKey(key); return 1;
    }
    path[old_len] = 0;
    old_len = wcslen(path);
    int present = 0;
    for (wchar_t *entry = path; *entry && !present;) {
        wchar_t *end = wcschr(entry, L';');
        size_t n = end ? (size_t)(end - entry) : wcslen(entry);
        wchar_t raw[MAX_PATH], expanded[MAX_PATH];
        if (n && n < MAX_PATH) {
            wmemcpy(raw, entry, n);
            raw[n] = 0;
            DWORD m = ExpandEnvironmentStringsW(raw, expanded, MAX_PATH);
            if (m && m <= MAX_PATH) {
                size_t e = wcslen(expanded);
                while (e > 3 && expanded[e - 1] == L'\\') expanded[--e] = 0;
                present = _wcsicmp(expanded, wbin) == 0;
            }
        }
        if (!end) break;
        entry = end + 1;
    }
    LONG set = ERROR_SUCCESS;
    if (!present) {
        if (old_len && path[old_len - 1] != L';') path[old_len++] = L';';
        wcscpy(path + old_len, wbin);
        set = RegSetValueExW(key, L"Path", 0, type, (const BYTE *)path, (DWORD)((wcslen(path) + 1) * sizeof(wchar_t)));
    }
    free(path);
    RegCloseKey(key);
    if (set != ERROR_SUCCESS) return 1;
    if (!present)
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 5000, NULL);
    return 0;
}
#else
/* Adds the line that puts ~/.glowlang/bin on PATH to a shell's startup
   file, unless the file already has it. Returns 0 on success. */
static int add_path_line(const char *home, const char *rc) {
    static const char line[] = "export PATH=\"$HOME/.glowlang/bin:$PATH\"";
    char file[MAX_PATH + 16];
    if (snprintf(file, sizeof(file), "%s/%s", home, rc) >= (int)sizeof(file)) return 1;
    size_t len = 0;
    char *text = file_read(file, &len);
    int present = text && strstr(text, line) != NULL;
    free(text);
    if (present) return 0;
    FILE *f = fopen(file, "a");
    if (!f) return 1;
    fprintf(f, "\n# GlowLang\n%s\n", line);
    return fclose(f) == 0 ? 0 : 1;
}
#endif

static int install_glowlang_toolchain(int modify_path) {
    printf("\033[36m[GlowLang Installer]\033[0m Starting installation of the GlowLang Toolchain...\n");
#ifdef _WIN32
    const char *home = getenv("USERPROFILE"), *asset = "glowlang-windows-x64.zip";
#else
    const char *home = getenv("HOME");
#if defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    const char *asset = "glowlang-macos-arm64.tar.gz";
#elif defined(__APPLE__)
    const char *asset = "glowlang-macos-x64.tar.gz";
#else
    const char *asset = "glowlang-linux-x64.tar.gz";
#endif
#endif
    if (!home || !home[0]) {
        fprintf(stderr, "Error: no home folder to install into.\n");
        return 1;
    }
    char dir[MAX_PATH], bin[MAX_PATH + 8], archive[MAX_PATH + 64];
    if (snprintf(dir, sizeof(dir), "%s/.glowlang", home) >= (int)sizeof(dir)) {
        fprintf(stderr, "Error: the home folder's path is too long.\n");
        return 1;
    }
    snprintf(bin, sizeof(bin), "%s/bin", dir);
    ensure_dir(dir);
    ensure_dir(bin);
    if (fetch_release(dir, asset, archive, sizeof(archive)) != 0) return 1;
    /* tar reads .tar.gz everywhere and .zip on Windows 10 and later. */
    char *tar_argv[] = {"tar", "-xf", archive, "-C", bin, NULL};
    int extracted = run_tool(tar_argv) == 0;
    unlink(archive);
    if (!extracted) {
        printf("\033[31mInstallation failed:\033[0m could not unpack %s into %s.\n", asset, bin);
        return 1;
    }
    printf("\033[32mInstallation complete!\033[0m\n");
    if (!modify_path) {
        printf("PATH was left as it is: add %s to it yourself.\n", bin);
        return 0;
    }
    printf("Configuring PATH...\n");
#ifdef _WIN32
    if (add_to_user_path(bin) != 0) {
        printf("Could not change your PATH: add %s to it yourself.\n", bin);
        return 0;
    }
    printf("\033[32m%s is on your PATH.\033[0m\n", bin);
    printf("Please restart your terminal to start using `glowlang`.\n");
#else
    int bash_ok = add_path_line(home, ".bashrc") == 0;
    int zsh_ok = add_path_line(home, ".zshrc") == 0;
    if (bash_ok || zsh_ok) {
        printf("\033[32mAdded to PATH in%s%s!\033[0m\n", bash_ok ? " ~/.bashrc" : "", zsh_ok ? " ~/.zshrc" : "");
        printf("Please run \033[33msource ~/.bashrc\033[0m or restart your terminal to start using `glowlang`.\n");
    } else {
        printf("Could not change ~/.bashrc or ~/.zshrc: add ~/.glowlang/bin to PATH yourself.\n");
    }
#endif
    return 0;
}

/* ================================================================
 *  CLI COMMANDS
 * ================================================================ */
void print_help(void) {
    printf("GlowLang Package Manager (gdu) v2.0\n");
    printf("Usage: gdu <command> [args]\n\n");
    printf("Commands:\n");
    printf("  init                      Initialize a new GlowLang project\n");
    printf("  add <pkg> [version]       Add a dependency\n");
    printf("  add --url <url>           Add a dependency from a URL\n");
    printf("  remove <pkg>              Remove a dependency\n");
    printf("  install [pkg[@ver]]       Install a package or all dependencies\n");
    printf("  install glowlang          Install the latest GlowLang release, checking its\n");
    printf("                            signed SHA256SUMS (--no-modify-path: leave PATH alone)\n");
    printf("  resolve                   Resolve versions and generate Glow.lock\n");
    printf("  verify [pkg]              Verify package integrity via SHA-256\n");
    printf("  list                      List installed packages\n");
    printf("  search <query>            Search the registry's index of packages\n");
    printf("  publish <pkg> <version>   Prepare a package for a pull request to the registry\n");
    printf("  cache clean               Clear the package cache\n");
    printf("  cache list                List cached packages\n");
    printf("  info <pkg>                Show package information\n");
    printf("  run <file>                Run a GlowLang script\n");
    printf("  outdated                  Check for outdated dependencies\n");
    printf("  --version                 Show gdu version\n");
    printf("  help                      Show this help message\n");
}

void cmd_init(void) {
    if (file_exists("Glow.deps")) {
        printf("Project already initialized (Glow.deps exists).\n");
        return;
    }
    FILE *f = fopen("Glow.deps", "w");
    if (f) {
        time_t now = time(NULL);
        char timebuf[64];
        strftime(timebuf, sizeof(timebuf), "%Y-%m-%d", gmtime(&now));
        fprintf(f, "# GlowLang Dependencies\n");
        fprintf(f, "# Created: %s\n", timebuf);
        fprintf(f, "# Format: package_name@version (optional_url)\n");
        fprintf(f, "# Version constraints: ^1.0.0, ~1.0.0, >=1.0.0, latest\n\n");
        fclose(f);
        printf("Initialized GlowLang project.\n");
        printf("  Created: Glow.deps\n");
        printf("  Created: .glow_pkg/\n");
        printf("\nAdd dependencies with: gdu add <package>\n");
    } else {
        fprintf(stderr, "Error: Could not create Glow.deps\n");
    }
}

void cmd_add(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: gdu add <pkg> [version]\n");
        printf("       gdu add --url <url>\n");
        return;
    }

    char name[MAX_NAME] = {0};
    char version[MAX_VER] = "latest";
    char url[MAX_URL] = {0};

    if (strcmp(argv[2], "--url") == 0) {
        if (argc < 4) { printf("Usage: gdu add --url <url>\n"); return; }
        strncpy(url, argv[3], MAX_URL - 1);
        need_url(url, "add");
        /* Extract name from URL */
        const char *slash = strrchr(url, '/');
        if (slash) {
            strncpy(name, slash + 1, MAX_NAME - 1);
            char *dot = strchr(name, '.');
            if (dot) *dot = '\0';
        } else {
            strncpy(name, "unknown", MAX_NAME - 1);
        }
    } else {
        strncpy(name, argv[2], MAX_NAME - 1);
        if (argc >= 4) strncpy(version, argv[3], MAX_VER - 1);
    }
    need_name(name, "add");
    need_version(version, "add");

    /* Check if already in deps */
    DepGraph g = {0};
    if (parse_deps_file("Glow.deps", &g) == 0) {
        int idx = dep_graph_find(&g, name);
        if (idx >= 0) {
            printf("Package '%s' already in dependencies.\n", name);
            printf("  Current version: %s\n", g.packages[idx].version);
            if (strcmp(version, "latest") != 0 && strcmp(version, g.packages[idx].version) != 0) {
                printf("  Updating to: %s\n", version);
            } else {
                return;
            }
        }
    }

    FILE *f = fopen("Glow.deps", "a");
    if (f) {
        if (url[0]) {
            fprintf(f, "%s@%s (%s)\n", name, version, url);
        } else {
            fprintf(f, "%s@%s\n", name, version);
        }
        fclose(f);
    }

    printf("Added dependency: %s@%s\n", name, version);
    printf("Run 'gdu install' to install, or 'gdu resolve' to lock versions.\n");
}

void cmd_remove(int argc, char **argv) {
    if (argc < 3) { printf("Usage: gdu remove <pkg>\n"); return; }
    const char *pkg = argv[2];
    need_name(pkg, "remove");

    /* Rewrite Glow.deps without the package */
    FILE *fin = fopen("Glow.deps", "r");
    if (!fin) { printf("No Glow.deps found.\n"); return; }

    FILE *fout = fopen("Glow.deps.tmp", "w");
    if (!fout) { fclose(fin); return; }

    char line[1024];
    int found = 0;
    while (fgets(line, sizeof(line), fin)) {
        /* Check if line starts with pkg name */
        if (strncmp(line, pkg, strlen(pkg)) == 0 &&
            (line[strlen(pkg)] == '@' || line[strlen(pkg)] == ' ' || line[strlen(pkg)] == '\n')) {
            found = 1;
            continue;
        }
        fputs(line, fout);
    }
    fclose(fin);
    fclose(fout);

    if (found) {
        rename("Glow.deps.tmp", "Glow.deps");
        /* Remove installed package */
        char pkg_path[MAX_PATH];
        snprintf(pkg_path, sizeof(pkg_path), ".glow_pkg/%s.glow", pkg);
        if (file_exists(pkg_path)) unlink(pkg_path);
        printf("Removed dependency: %s\n", pkg);
    } else {
        unlink("Glow.deps.tmp");
        printf("Package '%s' not found in dependencies.\n", pkg);
    }
}

int cmd_install(int argc, char **argv) {
    if (argc >= 3) {
        /* Intercept toolchain installation */
        if (strcmp(argv[2], "glowlang") == 0)
            return install_glowlang_toolchain(!(argc >= 4 && strcmp(argv[3], "--no-modify-path") == 0));

        /* Install a specific package */
        char name[MAX_NAME] = {0};
        char version[MAX_VER] = "latest";

        strncpy(name, argv[2], MAX_NAME - 1);
        char *at = strchr(name, '@');
        if (at) {
            *at = '\0';
            strncpy(version, at + 1, MAX_VER - 1);
        }

        printf("Installing %s@%s...\n", name, version);
        if (install_package(name, version, NULL) != 0) return 1;

        /* Add to deps if not present */
        DepGraph g = {0};
        parse_deps_file("Glow.deps", &g);
        if (dep_graph_find(&g, name) < 0) {
            FILE *f = fopen("Glow.deps", "a");
            if (f) { fprintf(f, "%s@%s\n", name, version); fclose(f); }
        }
        printf("Installed: %s@%s\n", name, version);
        return 0;
    } else {
        /* Install all dependencies from Glow.deps */
        DepGraph g = {0};
        if (parse_deps_file("Glow.deps", &g) < 0) {
            printf("No Glow.deps found. Run 'gdu init' first.\n");
            return 1;
        }
        if (g.count == 0) {
            printf("No dependencies to install.\n");
            return 0;
        }

        /* Check lockfile for pinned versions */
        LockEntry locks[MAX_DEPS];
        int lock_count = parse_lock_file("Glow.lock", locks, MAX_DEPS);

        printf("Installing %d dependencies...\n", g.count);

        /* Resolve installation order */
        int order[MAX_DEPS], order_count = 0;
        if (dep_graph_resolve_order(&g, order, &order_count) < 0) {
            fprintf(stderr, "Error: Could not resolve dependency order.\n");
            return 1;
        }

        int installed = 0, failed = 0;
        for (int i = 0; i < order_count; i++) {
            Package *p = &g.packages[order[i]];

            /* Use locked version if available */
            const char *use_version = p->version;
            for (int j = 0; j < lock_count; j++) {
                if (strcmp(locks[j].name, p->name) == 0) {
                    use_version = locks[j].version;
                    break;
                }
            }

            if (install_package(p->name, use_version, p->url) == 0) installed++;
            else failed++;
        }
        printf("\n%d packages installed.\n", installed);
        if (failed) {
            fprintf(stderr, "%d failed.\n", failed);
            return 1;
        }
        return 0;
    }
}

void cmd_resolve(void) {
    printf("Resolving dependencies...\n");
    DepGraph g = {0};
    if (parse_deps_file("Glow.deps", &g) < 0) {
        printf("No Glow.deps found.\n");
        return;
    }
    if (g.count == 0) {
        printf("No dependencies to resolve.\n");
        return;
    }

    /* Resolve versions — pin "latest" to 1.0.0 */
    for (int i = 0; i < g.count; i++) {
        Package *p = &g.packages[i];
        if (strcmp(p->version, "latest") == 0 || strcmp(p->version, "*") == 0) {
            strcpy(p->version, "1.0.0");
        }
        /* Strip constraint prefixes for the lock */
        if (p->version[0] == '^' || p->version[0] == '~') {
            memmove(p->version, p->version + 1, strlen(p->version));
        }
    }

    /* Check installation order */
    int order[MAX_DEPS], order_count = 0;
    if (dep_graph_resolve_order(&g, order, &order_count) < 0) {
        fprintf(stderr, "Error: Dependency resolution failed.\n");
        return;
    }

    /* Compute checksums for installed packages */
    for (int i = 0; i < g.count; i++) {
        Package *p = &g.packages[i];
        char pkg_path[MAX_PATH];
        snprintf(pkg_path, sizeof(pkg_path), ".glow_pkg/%s.glow", p->name);
        if (file_exists(pkg_path)) {
            sha256_file(pkg_path, p->sha256);
            printf("  Resolved: %s@%s (sha256:%s...)\n", p->name, p->version,
                   p->sha256);
        } else {
            printf("  Resolved: %s@%s (not installed)\n", p->name, p->version);
        }
        p->resolved = 1;
    }

    write_lock_file("Glow.lock", &g);
    printf("\nGlow.lock written with %d entries.\n", g.count);
}

void cmd_verify(int argc, char **argv) {
    LockEntry locks[MAX_DEPS];
    int lock_count = parse_lock_file("Glow.lock", locks, MAX_DEPS);
    if (lock_count == 0) {
        printf("No Glow.lock found. Run 'gdu resolve' first.\n");
        return;
    }

    const char *target = (argc >= 3) ? argv[2] : NULL;
    int verified = 0, failed = 0, skipped = 0;

    for (int i = 0; i < lock_count; i++) {
        LockEntry *e = &locks[i];
        if (target && strcmp(e->name, target) != 0) continue;

        char pkg_path[MAX_PATH];
        if (snprintf(pkg_path, sizeof(pkg_path), ".glow_pkg/%s.glow", e->name) >= (int)sizeof(pkg_path)) {
            printf("  ✗ %s: name too long\n", e->name);
            failed++;
            continue;
        }

        if (!file_exists(pkg_path)) {
            printf("  ⚠ %s: NOT INSTALLED\n", e->name);
            skipped++;
            continue;
        }

        if (!e->sha256[0]) {
            printf("  ⚠ %s: No checksum in lockfile\n", e->name);
            skipped++;
            continue;
        }

        char actual_hash[65];
        sha256_file(pkg_path, actual_hash);

        if (strcmp(actual_hash, e->sha256) == 0) {
            printf("  ✓ %s@%s: Integrity OK\n", e->name, e->version);
            verified++;
        } else {
            printf("  ✗ %s@%s: CHECKSUM MISMATCH!\n", e->name, e->version);
            printf("    Expected: %s\n", e->sha256);
            printf("    Actual:   %s\n", actual_hash);
            failed++;
        }
    }

    printf("\nVerification: %d OK, %d FAILED, %d SKIPPED\n", verified, failed, skipped);
    if (failed > 0) {
        printf("\nWARNING: Some packages have been tampered with!\n");
        printf("Run 'gdu install' to reinstall from clean sources.\n");
    }
}

void cmd_list(void) {
    printf("Installed packages (.glow_pkg/):\n\n");

    /* Read lockfile for version info */
    LockEntry locks[MAX_DEPS];
    int lock_count = parse_lock_file("Glow.lock", locks, MAX_DEPS);

    DIR *dir = opendir(".glow_pkg");
    if (!dir) {
        printf("  (none)\n");
        return;
    }

    int count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type == DT_DIR) continue;
        char *dot = strrchr(entry->d_name, '.');
        if (!dot || strcmp(dot, ".glow") != 0) continue;

        char name[MAX_NAME];
        strncpy(name, entry->d_name, MAX_NAME - 1);
        char *ext = strrchr(name, '.');
        if (ext) *ext = '\0';

        /* Skip cache directory entries */
        if (strcmp(name, ".cache") == 0) continue;

        /* Find version in lockfile */
        const char *version = "unknown";
        for (int i = 0; i < lock_count; i++) {
            if (strcmp(locks[i].name, name) == 0) {
                version = locks[i].version;
                break;
            }
        }

        char pkg_path[MAX_PATH];
        snprintf(pkg_path, sizeof(pkg_path), ".glow_pkg/%s", entry->d_name);
        long sz = file_size(pkg_path);

        printf("  %-20s v%-10s %ld bytes\n", name, version, sz);
        count++;
    }
    closedir(dir);

    if (count == 0) printf("  (none)\n");
    else printf("\n%d packages installed.\n", count);
}

static int contains_nocase(const char *text, const char *word) {
    size_t n = strlen(word);
    for (; *text; text++) {
        size_t i = 0;
        while (i < n && tolower((unsigned char)text[i]) == tolower((unsigned char)word[i])) i++;
        if (i == n) return 1;
    }
    return n == 0;
}

/* Searches the registry's index.txt. */
int cmd_search(int argc, char **argv) {
    if (argc < 3) { printf("Usage: gdu search <query>\n"); return 1; }
    const char *query = argv[2];
    char line[1024], *ver, *desc;
    FILE *f = open_index();
    if (!f) return 1;
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!index_fields(line, &ver, &desc)) continue;
        /* The index comes from the network: no control characters reach the terminal. */
        for (char *c = desc; *c; c++)
            if ((unsigned char)*c < ' ' || *c == 127) *c = ' ';
        if (!contains_nocase(line, query) && !contains_nocase(desc, query)) continue;
        printf("  %-16s %-8s %s\n", line, ver, desc);
        found++;
    }
    fclose(f);
    unlink(CACHE_DIR "/index.txt");
    if (found == 0) printf("No packages match '%s'.\n", query);
    else printf("\n%d found. Install with: gdu install <package>\n", found);
    return 0;
}

/* Packages are published by a pull request to the registry repository.
   This checks the package and writes the folder that pull request adds;
   it uploads nothing. */
int cmd_publish(int argc, char **argv) {
    if (argc < 4) {
        printf("Usage: gdu publish <pkg> <version>\n");
        return 1;
    }
    const char *pkg = argv[2];
    const char *ver = argv[3];
    need_name(pkg, "publish");
    SemVer sv;
    if (semver_parse(ver, &sv) < 0) {
        fprintf(stderr, "Error: '%s' is not a version: use MAJOR.MINOR.PATCH, such as 1.2.3\n", ver);
        return 1;
    }
    char ver_str[MAX_VER];
    semver_to_string(&sv, ver_str, sizeof(ver_str));

    char src[MAX_PATH];
    snprintf(src, sizeof(src), "%s.glow", pkg);
    if (!file_exists(src)) snprintf(src, sizeof(src), "lib/%s.glow", pkg);
    if (!file_exists(src)) {
        fprintf(stderr, "Error: neither %s.glow nor lib/%s.glow exists here.\n", pkg, pkg);
        return 1;
    }

    char dir[MAX_PATH], dst[MAX_PATH], json_path[MAX_PATH], hash[65];
    snprintf(dir, sizeof(dir), "publish/packages/%s", pkg);
    ensure_dir("publish");
    ensure_dir("publish/packages");
    ensure_dir(dir);
    if (snprintf(dst, sizeof(dst), "%s/%s.glow", dir, pkg) >= (int)sizeof(dst) ||
        snprintf(json_path, sizeof(json_path), "%s/package.json", dir) >= (int)sizeof(json_path)) {
        fprintf(stderr, "Error: the package name %s is too long.\n", pkg);
        return 1;
    }
    if (copy_file(src, dst) != 0 || sha256_file(dst, hash) != 0) {
        fprintf(stderr, "Error: could not write %s\n", dst);
        return 1;
    }
    /* An existing package.json keeps the author and description written in it. */
    int kept = file_exists(json_path);
    if (!kept) {
        FILE *f = fopen(json_path, "w");
        if (!f) { fprintf(stderr, "Error: could not write %s\n", json_path); return 1; }
        fprintf(f, "{\n  \"name\": \"%s\",\n  \"version\": \"%s\",\n  \"author\": \"\",\n"
                   "  \"repo\": \"https://github.com/anshumali19/GlowLang-packages\",\n"
                   "  \"entry\": \"%s.glow\",\n  \"description\": \"\",\n"
                   "  \"license\": \"Apache-2.0\"\n}\n",
                pkg, ver_str, pkg);
        fclose(f);
    }

    printf("Prepared %s for %s v%s:\n", dir, pkg, ver_str);
    printf("  %s.glow  sha256:%s\n", pkg, hash);
    printf("  package.json%s\n", kept ? " (kept: check its version)" : "");
    printf("\nNothing was uploaded. To publish:\n");
    printf("  1. Fill in author and description in %s.\n", json_path);
    printf("  2. Copy %s into packages/ in your fork of\n", dir);
    printf("     https://github.com/anshumali19/GlowLang-packages\n");
    printf("  3. Run 'glowlang scripts/make_index.glow' there and open a pull request.\n");
    printf("Once it is merged: gdu install %s\n", pkg);
    return 0;
}

int cmd_cache(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: gdu cache <clean|list>\n");
        return 0;
    }

    if (strcmp(argv[2], "clean") == 0) {
        DIR *dir = opendir(CACHE_DIR);
        int failed = 0;
        struct dirent *entry;
        while (dir && (entry = readdir(dir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
            char full_path[MAX_PATH];
            snprintf(full_path, sizeof(full_path), "%s/%s", CACHE_DIR, entry->d_name);
            if (unlink(full_path) != 0) {
                fprintf(stderr, "Error: could not delete %s: %s\n", full_path, strerror(errno));
                failed = 1;
            }
        }
        if (dir) closedir(dir);
        if (failed) return 1;
        printf("Package cache cleared.\n");
    } else if (strcmp(argv[2], "list") == 0) {
        printf("Cached packages (%s/):\n\n", CACHE_DIR);
        DIR *dir = opendir(CACHE_DIR);
        if (!dir) { printf("  (none)\n"); return 0; }
        int count = 0;
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (entry->d_name[0] == '.') continue;
            char full_path[MAX_PATH];
            snprintf(full_path, sizeof(full_path), "%s/%s", CACHE_DIR, entry->d_name);
            printf("  %-30s %ld bytes\n", entry->d_name, file_size(full_path));
            count++;
        }
        closedir(dir);
        if (count == 0) printf("  (none)\n");
        else printf("\n%d cached packages.\n", count);
    } else {
        printf("Unknown cache command: %s\n", argv[2]);
    }
    return 0;
}

void cmd_info(int argc, char **argv) {
    if (argc < 3) { printf("Usage: gdu info <pkg>\n"); return; }
    const char *pkg = argv[2];
    need_name(pkg, "info");

    char pkg_path[MAX_PATH];
    snprintf(pkg_path, sizeof(pkg_path), ".glow_pkg/%s.glow", pkg);

    printf("Package: %s\n", pkg);

    /* Check lockfile for version */
    LockEntry locks[MAX_DEPS];
    int lock_count = parse_lock_file("Glow.lock", locks, MAX_DEPS);
    for (int i = 0; i < lock_count; i++) {
        if (strcmp(locks[i].name, pkg) == 0) {
            printf("  Version:  %s\n", locks[i].version);
            if (locks[i].sha256[0])
                printf("  SHA-256:  %s\n", locks[i].sha256);
            break;
        }
    }

    if (file_exists(pkg_path)) {
        printf("  Status:   Installed\n");
        printf("  Size:     %ld bytes\n", file_size(pkg_path));
        printf("  Path:     %s\n", pkg_path);

        /* Current checksum */
        char hash[65];
        sha256_file(pkg_path, hash);
        printf("  Checksum: %s\n", hash);
    } else {
        printf("  Status:   Not installed\n");
    }
}

void cmd_outdated(void) {
    DepGraph g = {0};
    if (parse_deps_file("Glow.deps", &g) < 0) {
        printf("No Glow.deps found.\n");
        return;
    }

    LockEntry locks[MAX_DEPS];
    int lock_count = parse_lock_file("Glow.lock", locks, MAX_DEPS);

    printf("Checking for outdated dependencies...\n\n");
    printf("  %-16s %-12s %-12s\n", "Package", "Current", "Wanted");
    printf("  %-16s %-12s %-12s\n", "-------", "-------", "------");

    int outdated = 0;
    for (int i = 0; i < g.count; i++) {
        Package *p = &g.packages[i];

        /* Find locked version */
        const char *locked = "unknown";
        for (int j = 0; j < lock_count; j++) {
            if (strcmp(locks[j].name, p->name) == 0) {
                locked = locks[j].version;
                break;
            }
        }

        SemVer sv_locked, sv_wanted;
        if (semver_parse(locked, &sv_locked) == 0 && semver_parse(p->version, &sv_wanted) == 0) {
            if (semver_compare(&sv_wanted, &sv_locked) > 0) {
                printf("  %-16s %-12s %-12s  ← update available\n", p->name, locked, p->version);
                outdated++;
            }
        }
    }

    if (outdated == 0) printf("\n  All dependencies are up to date.\n");
    else printf("\n%d packages have updates available.\n", outdated);
}

/* gdu run <file> [arguments]: "glowlang run" with the same words. */
static int cmd_run(int argc, char **argv) {
    if (argc < 3) { printf("Usage: gdu run <file>\n"); return 1; }
    char exe[MAX_PATH] = "";
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, exe, sizeof(exe));
    if (n == 0 || n >= sizeof(exe)) exe[0] = '\0';
    char *slash = strrchr(exe, '\\');
#else
    /* From the system, as argv[0] is whatever the caller made it. */
#ifdef __APPLE__
    char raw[PATH_MAX], real[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) == 0 && realpath(raw, real)) snprintf(exe, sizeof(exe), "%s", real);
#else
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe));
    if (n <= 0 || n >= (ssize_t)sizeof(exe)) n = 0;
    exe[n] = '\0';
#endif
    char *slash = strrchr(exe, '/');
#endif
    /* glowlang is installed next to gdu; when that place is unknown, PATH has it. */
    char *name = slash ? slash + 1 : exe;
    snprintf(name, sizeof(exe) - (name - exe), "glowlang");
    argv[0] = exe;
#ifdef _WIN32
    errno = 0;                      /* the program itself may exit with -1 */
    int code = run_tool(argv);
    if (code != -1 || errno == 0) return code;
#else
    execvp(exe, argv);
#endif
    fprintf(stderr, "Error: could not start %s: %s\n", exe, strerror(errno));
    return 1;
}

/* ================================================================
 *  MAIN
 * ================================================================ */
int main(int argc, char **argv) {
    if (argc < 2) {
        print_help();
        return 1;
    }

    ensure_pkg_dirs();

    const char *cmd = argv[1];

    if (strcmp(cmd, "init") == 0)                               cmd_init();
    else if (strcmp(cmd, "add") == 0)                            cmd_add(argc, argv);
    else if (strcmp(cmd, "remove") == 0 || strcmp(cmd, "rm") == 0) cmd_remove(argc, argv);
    else if (strcmp(cmd, "install") == 0 || strcmp(cmd, "i") == 0) return cmd_install(argc, argv);
    else if (strcmp(cmd, "resolve") == 0 || strcmp(cmd, "lock") == 0) cmd_resolve();
    else if (strcmp(cmd, "verify") == 0)                         cmd_verify(argc, argv);
    else if (strcmp(cmd, "list") == 0 || strcmp(cmd, "ls") == 0)  cmd_list();
    else if (strcmp(cmd, "search") == 0 || strcmp(cmd, "s") == 0) return cmd_search(argc, argv);
    else if (strcmp(cmd, "publish") == 0 || strcmp(cmd, "pub") == 0) return cmd_publish(argc, argv);
    else if (strcmp(cmd, "cache") == 0)                          return cmd_cache(argc, argv);
    else if (strcmp(cmd, "info") == 0)                           cmd_info(argc, argv);
    else if (strcmp(cmd, "outdated") == 0)                       cmd_outdated();
    else if (strcmp(cmd, "run") == 0)                            return cmd_run(argc, argv);
    else if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-v") == 0)
        printf("gdu v2.0.0 (GlowLang Package Manager)\n");
    else if (strcmp(cmd, "help") == 0 || strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0)
        print_help();
    else {
        fprintf(stderr, "Unknown command: %s\n", cmd);
        fprintf(stderr, "Run 'gdu help' for usage.\n");
        return 1;
    }

    return 0;
}
