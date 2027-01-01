/* A single-sheet export uses one owned row buffer and a fixed column schema. */
#ifdef _WIN32
#ifndef _CRT_RAND_S
#define _CRT_RAND_S
#endif
#endif
#include "glowlang.h"
#include "xlsx.h"
#include <stdlib.h>
#include <math.h>
#include <errno.h>
#ifdef _WIN32
#include <io.h>
#include <share.h>
#include <wchar.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <unistd.h>
#include <strings.h>
#include <fcntl.h>
#include <openssl/rand.h>
#endif

#ifdef _WIN32
#define strcasecmp _stricmp
#endif

#define EXCEL_MESSAGE_SIZE 192
#define EXCEL_MEMORY "excel: out of memory"
#define EXCEL_EXISTS "excel: destination already exists"

static int valid_text(const char *s, size_t n, unsigned limit) {
    for (size_t i = 0; i < n;) {
        unsigned char b = (unsigned char)s[i];
        size_t next = glow_utf8_step(s, i, n);
        if (b < 32 && b != 9 && b != 10 && b != 13) return 0;
        if (b >= 128) {
            if (next == i + 1 || b < 0xc2 || b > 0xf4) return 0;
            unsigned char a = (unsigned char)s[i + 1];
            if ((b == 0xe0 && a < 0xa0) || (b == 0xed && a >= 0xa0) ||
                (b == 0xf0 && a < 0x90) || (b == 0xf4 && a >= 0x90) ||
                (b == 0xef && a == 0xbf && (unsigned char)s[i + 2] >= 0xbe)) return 0;
        }
        unsigned units = next - i == 4 ? 2 : 1;
        if (units > limit) return 0;
        limit -= units;
        i = next;
    }
    return 1;
}

static const char *append(ExcelRow *rows, char kind, const char *s, size_t n) {
    if (rows->count == rows->capacity) {
        size_t cap = rows->capacity ? rows->capacity * 2 : 128;
        if (cap > SIZE_MAX / sizeof(ExcelCell)) return EXCEL_MEMORY;
        ExcelCell *cells = realloc(rows->cells, cap * sizeof(ExcelCell));
        if (!cells) return EXCEL_MEMORY;
        rows->cells = cells;
        rows->capacity = cap;
    }
    ExcelCell *c = &rows->cells[rows->count++];
    c->kind = kind;
    c->key_hash = 0;
    c->offset = rows->length;
    if (!s) return NULL;
    if (n >= SIZE_MAX - rows->length) return EXCEL_MEMORY;
    size_t need = rows->length + n + 1;
    if (need > rows->space) {
        size_t cap = need <= SIZE_MAX / 2 ? need * 2 : need;
        char *text = realloc(rows->text, cap);
        if (!text) return EXCEL_MEMORY;
        rows->text = text;
        rows->space = cap;
    }
    memcpy(rows->text + rows->length, s, n + 1);
    rows->length = need;
    return NULL;
}

static const char *cell(ExcelRow *rows, Value v) {
    char number[64];
    switch (GET_TYPE(v)) {
    case VAL_NONE: return append(rows, '-', NULL, 0);
    case VAL_BOOL: return append(rows, 'b', AS_BOOL(v) ? "1" : "0", 1);
    case VAL_INT:
        glow_int_to_text(AS_INT(v), number);
        break;
    case VAL_FLOAT: {
        double d = AS_FLOAT(v);
        if (!isfinite(d)) return "expected a finite number";
        format_double(number, sizeof number, d);
        if (fabs(d) >= 1e15 && trunc(d) == d)
            return append(rows, 's', number, strlen(number));
        break;
    }
    case VAL_STRING: {
        size_t n = rope_length(v);
        const char *s = AS_STRING(v);
        if (!valid_text(s, n, 32767)) return "invalid text or more than 32767 UTF-16 units";
        return append(rows, 's', s, n);
    }
    default:
        if (is_bigint(v)) {
            char *s = bigint_to_new_string(AS_BIGINT(v));
            size_t n = strlen(s);
            const char *error = n > 32767 ? "integer exceeds cell limit" :
                append(rows, n - (*s == '-') > 15 ? 's' : 'n', s, n);
            free(s);
            return error;
        }
        return "unsupported cell type";
    }
    return append(rows, 'n', number, strlen(number));
}

/* Copy only the current row while holding the GIL. Record columns are
   fixed at the start even if the first dictionary changes afterwards. */
static const char *read_row(ExcelRow *out, Value input, const ExcelRow *header,
                            unsigned number, char *message) {
    int records = header != NULL;
    if (GET_TYPE(input) != (records ? VAL_DICT : VAL_LIST))
        return "excel: expected only rows or only records";
    Dict *d = records ? AS_DICT(input) : NULL;
    int width = records ? (int)header->count : AS_LIST(input)->size;
    if (width > 16384) return "excel: too many columns";
    int matched = 0;
    out->count = out->length = 0;
    for (int j = 0; j < width; j++) {
        Value v;
        if (records) {
            const ExcelCell *key = &header->cells[j];
            size_t end = j + 1 < width ? header->cells[j + 1].offset : header->length;
            int k = dict_get_idx_h(d, header->text + key->offset, end - key->offset - 1, key->key_hash);
            if (k >= 0) matched++;
            v = k < 0 ? value_none() : d->values[k];
        } else v = AS_LIST(input)->items[j];
        const char *err = cell(out, v);
        if (err) {
            if (strncmp(err, "excel:", 6) == 0) return err;
            snprintf(message, EXCEL_MESSAGE_SIZE, "excel: row %u column %d: %s", number, j + 1, err);
            return message;
        }
    }
    if (records && matched != d->size) return "excel: record has an unknown column";
    return NULL;
}

/* The argument list stays rooted in the calling frame. Always fetch items
   again after taking the lock, since list growth can relocate the array. */
static const char *stream_sheet(FILE *file, List *list, int count, const ExcelRow *header,
                                const char *sheet, char *message) {
    ExcelRow row = {0};
    XlsxZip zip;
    xlsx_open_sheet(&zip, file, sheet);
    unsigned number = 1;
    if (header) xlsx_write_row(&zip, header, number++);
    for (int i = 0; i < count && !zip.error; i++) {
        glow_gil_acquire();
        const char *err = list->size != count ? "excel: row count changed during export" :
            read_row(&row, list->items[i], header, number, message);
        glow_gil_release();
        if (err) {
            zip.error = err;
            break;
        }
        xlsx_write_row(&zip, &row, number++);
    }
    free(row.cells);
    free(row.text);
    return zip.error ? zip.error : xlsx_close_sheet(&zip);
}

/* Publish only a fully closed archive. The staging file is an exclusive
   sibling of the destination, never in a fallback temporary directory. */
static const char *save(const char *path, List *list, int count, const ExcelRow *header,
                        const char *sheet, char *message) {
    const char *error = "excel: could not create workbook";
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!n) return "excel: invalid path";
    wchar_t *dest = malloc((size_t)n * sizeof(wchar_t));
    if (!dest) return EXCEL_MEMORY;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, dest, n);
    const wchar_t *sep = wcsrchr(dest, L'\\');
    if (!sep) { free(dest); return "excel: invalid path"; }
    size_t dir = (size_t)(sep + 1 - dest);
    wchar_t *temp = malloc((dir + 38) * sizeof(wchar_t));
    if (!temp) { free(dest); return EXCEL_MEMORY; }
    memcpy(temp, dest, dir * sizeof(wchar_t));
    /* Match mkstemp's exclusive creation. Only a name collision warrants
       generating another name. Never open an existing file for writing. */
    int fd = -1;
    for (int i = 0; i < 8; i++) {
        unsigned a, b, c, d;
        if (rand_s(&a) || rand_s(&b) || rand_s(&c) || rand_s(&d)) break;
        if (swprintf(temp + dir, 38, L".%08x%08x%08x%08x.tmp", a, b, c, d) < 0) break;
        int status = _wsopen_s(&fd, temp, _O_CREAT | _O_EXCL | _O_BINARY | _O_WRONLY | _O_NOINHERIT,
                               _SH_DENYRW, _S_IREAD | _S_IWRITE);
        if (status != EEXIST) break;
    }
    if (fd < 0) { free(dest); free(temp); return error; }
    FILE *file = _fdopen(fd, "wb");
    if (!file) _close(fd);
#else
    const char *sep = strrchr(path, '/');
    if (!sep) return "excel: invalid path";
    size_t dir = (size_t)(sep + 1 - path);
    char *temp = malloc(dir + 24);
    if (!temp) return EXCEL_MEMORY;
    memcpy(temp, path, dir);
    /* Not mkstemp: its files are for their owner only. This gives the
       workbook the user's default permissions, as fs.write does, but
       never lets everybody change it, whatever the umask. */
    int fd = -1;
    for (int i = 0; i < 8; i++) {
        unsigned r[2];
        if (RAND_bytes((unsigned char*)r, sizeof r) != 1) break;
        snprintf(temp + dir, 24, ".xlsx.%08x%08x", r[0], r[1]);
        fd = open(temp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0664);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) { free(temp); return error; }
    FILE *file = fdopen(fd, "wb");
    if (!file) close(fd);
#endif
    if (file) {
        error = stream_sheet(file, list, count, header, sheet, message);
        if (fclose(file) && !error) error = "excel: could not finish workbook";
    }
#ifdef _WIN32
    if (!error && !MoveFileW(temp, dest)) {
        DWORD code = GetLastError();
        error = code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS ?
            EXCEL_EXISTS : "excel: could not publish workbook";
    }
    int cleanup_failed = error && !DeleteFileW(temp);
    free(dest);
#else
    int moved = 0;
    if (!error && link(temp, path)) {
        /* USB sticks and some network folders have no hard links. Take the
           name with a new empty file there, so that an existing one is still
           never replaced, and move the workbook over it. */
        int fresh = errno == EEXIST ? -1 : open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0664);
        if (fresh >= 0) {
            close(fresh);
            moved = rename(temp, path) == 0;
            if (!moved) unlink(path);
        }
        if (!moved) error = fresh < 0 && errno == EEXIST ? EXCEL_EXISTS : "excel: could not publish workbook";
    }
    int cleanup_failed = !moved && unlink(temp) != 0;
#endif
    if (cleanup_failed) {
        /* A row error can already be in message. Append without copying
           from and to the same buffer. The generated name is ASCII. */
        if (error != message)
            snprintf(message, EXCEL_MESSAGE_SIZE, "%s", error ? error : "excel: workbook saved");
        size_t used = strlen(message);
#ifdef _WIN32
        snprintf(message + used, EXCEL_MESSAGE_SIZE - used, ". Could not remove %ls", temp + dir);
#else
        snprintf(message + used, EXCEL_MESSAGE_SIZE - used, ". Could not remove %s", temp + dir);
#endif
        error = message;
    }
    free(temp);
    return error;
}

static Value excel_error(const char *s) {
    pending_exception = value_string_copy(s);
    has_exception = 1;
    return value_none();
}

static Value excel_write(int argc, Value *args) {
    if (argc < 2 || argc > 3 || GET_TYPE(args[0]) != VAL_STRING ||
        (argc == 3 && GET_TYPE(args[2]) != VAL_STRING))
        return excel_error("excel: expected path, data and optional sheet name");
    if (GET_TYPE(args[1]) != VAL_LIST)
        return excel_error("excel: expected a list of rows or records");
    const char *path = AS_STRING(args[0]);
    size_t n = rope_length(args[0]);
    if (!n || !valid_text(path, n, UINT32_MAX)) return excel_error("excel: invalid path");
    const char *name = argc == 3 ? AS_STRING(args[2]) : "Sheet1";
    size_t len = argc == 3 ? rope_length(args[2]) : 6;
    if (!len || !valid_text(name, len, 31) || strcasecmp(name, "History") == 0 ||
        strpbrk(name, "[]:*?/\\\r\n\t") ||
        name[0] == '\'' || name[len - 1] == '\'')
        return excel_error("excel: invalid worksheet name");
    char sheet[128];
    memcpy(sheet, name, len + 1);
    /* Resolve relative paths before another thread can call os.chdir. */
#ifdef _WIN32
    int units = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    wchar_t *wide = units ? malloc((size_t)units * sizeof(wchar_t)) : NULL;
    if (!wide) return excel_error("excel: invalid or too long path");
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wide, units);
    wchar_t *full = _wfullpath(NULL, wide, 0);
    free(wide);
    if (!full) return excel_error("excel: invalid path");
    int bytes = WideCharToMultiByte(CP_UTF8, 0, full, -1, NULL, 0, NULL, NULL);
    char *dest = bytes ? malloc((size_t)bytes) : NULL;
    if (dest) WideCharToMultiByte(CP_UTF8, 0, full, -1, dest, bytes, NULL, NULL);
    free(full);
    if (!dest) return excel_error(EXCEL_MEMORY);
    if (strchr(dest + (dest[1] == ':' ? 2 : 0), ':')) {
        free(dest);
        return excel_error("excel: invalid path");
    }
#else
    char *cwd = path[0] == '/' ? NULL : getcwd(NULL, 0);
    if (path[0] != '/' && !cwd) return excel_error("excel: cannot resolve output directory");
    size_t prefix = cwd ? strlen(cwd) + 1 : 0;
    char *dest = malloc(prefix + n + 1);
    if (cwd && dest) sprintf(dest, "%s/", cwd);
    free(cwd);
    if (!dest) return excel_error(EXCEL_MEMORY);
    memcpy(dest + prefix, path, n + 1);
#endif
    if (!glow_perm_reaches(PERM_WRITE, dest)) {
        free(dest);
        return excel_error("excel: permission denied for output file");
    }
    /* A grant for a single file doesn't permit creating a sibling. */
    char *base = dest;
    for (char *p = dest; *p; p++) {
        if (*p == '/'
#ifdef _WIN32
            || *p == '\\'
#endif
        ) base = p + 1;
    }
    char first = *base;
    *base = 0;
    int allowed = glow_perm_reaches(PERM_WRITE, base == dest ? "." : dest);
    *base = first;
    if (!allowed || !first) {
        free(dest);
        return excel_error(!allowed ? "excel: permission denied for output directory" : "excel: invalid path");
    }
    List *list = AS_LIST(args[1]);
    int count = list->size;
    Dict *first_record = count && GET_TYPE(list->items[0]) == VAL_DICT ? AS_DICT(list->items[0]) : NULL;
    ExcelRow header = {0};
    char message[EXCEL_MESSAGE_SIZE];
    const char *error = NULL;
    if (count > 1048576 - (first_record != NULL)) error = "excel: too many rows";
    else if (first_record) {
        if (!first_record->size) error = "excel: first record has no columns";
        if (first_record->size > 16384) error = "excel: too many columns";
        for (int j = 0; !error && j < first_record->used; j++) {
            Value key = first_record->keys[j];
            if (GET_TYPE(key) == VAL_NONE) continue;
            error = cell(&header, key);
            if (!error) header.cells[header.count - 1].key_hash = glow_string_key_hash(key);
            else if (strncmp(error, "excel:", 6) != 0) error = "excel: invalid column name";
        }
    }
    if (!error) {
        glow_gil_release();
        error = save(dest, list, count, header.count ? &header : NULL, sheet, message);
        glow_gil_acquire();
    }
    free(header.cells);
    free(header.text);
    free(dest);
    return error ? excel_error(error) : value_none();
}

void glow_excel_init(void) {
    Dict *module = dict_new(1);
    dict_set(module, "write", native_func_new("write", excel_write));
    var_set("excel", value_dict(module));
}
