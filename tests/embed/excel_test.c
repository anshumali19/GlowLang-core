/* Linux linker wrappers let the test control the interval between rows and
   fail staging cleanup without changing the writer or relying on timing. */
#include "glowlang.h"
#include "xlsx.h"
#include <errno.h>
#include <semaphore.h>
#include <stdlib.h>
#include <unistd.h>

static sem_t first_row;
static int resize_rows, deny_cleanup;
static char staging[256];

static GlowValue wait_for_row(int argc, const GlowValue *argv) {
    (void)argc;
    (void)argv;
    glow_gil_release();
    int rc;
    do { rc = sem_wait(&first_row); } while (rc && errno == EINTR);
    glow_gil_acquire();
    return rc ? glow_embed_raise("sem_wait failed") : glow_val_none();
}

void __real_xlsx_write_row(XlsxZip *, const ExcelRow *, unsigned);
void __wrap_xlsx_write_row(XlsxZip *zip, const ExcelRow *row, unsigned number) {
    __real_xlsx_write_row(zip, row, number);
    if (resize_rows && number == 1) {
        sem_post(&first_row);
        glow_gil_acquire();
        glow_threads_join_all();
        glow_gil_release();
    }
}

int __real_unlink(const char *);
int __wrap_unlink(const char *path) {
    if (!deny_cleanup || !strstr(path, "/.xlsx.")) return __real_unlink(path);
    snprintf(staging, sizeof staging, "%s", path);
    errno = EACCES;
    return -1;
}

static int check(const char *source, const char *expected, const char *dest, int published) {
    staging[0] = 0;
    int rc = glow_embed_eval(source, "<excel>", NULL);
    const char *error = glow_embed_last_error();
    int ok = rc && error && strstr(error, expected) && (access(dest, F_OK) == 0) == published;
    if (deny_cleanup) {
        const char *base = strrchr(staging, '/');
        if (!base || !error || !strstr(error, base + 1)) ok = 0;
        if (base && __real_unlink(staging)) ok = 0;
    }
    if (unlink(dest) && errno != ENOENT) ok = 0;
    if (!ok) fprintf(stderr, "Expected %s, got %s\n", expected, error ? error : "success");
    return ok;
}

int main(void) {
    char dir[] = "/tmp/glow-excel-XXXXXX", dest[128];
    if (sem_init(&first_row, 0, 0) || !mkdtemp(dir)) return 1;
    snprintf(dest, sizeof dest, "%s/report.xlsx", dir);
    glow_embed_init();
    glow_embed_set_global("dest", glow_val_string(dest));
    glow_embed_register_fn("wait_for_row", wait_for_row);
    resize_rows = 1;
    int ok = check("let rows = [[1], [2]]\n"
                   "func grow():\n    wait_for_row()\n    rows.push([3])\nend\n"
                   "spawn grow()\nexcel.write(dest, rows)\n",
                   "excel: row count changed during export", dest, 0);
    /* Release the worker even if the export failed before writing a row. */
    sem_post(&first_row);
    glow_threads_join_all();
    resize_rows = 0;
    deny_cleanup = 1;
    ok &= check("excel.write(dest, [[1], [[]]])\n",
                "excel: row 2 column 1: unsupported cell type. Could not remove ", dest, 0);
    ok &= check("excel.write(dest, [[1]])\n",
                "excel: workbook saved. Could not remove ", dest, 1);
    glow_embed_cleanup();
    sem_destroy(&first_row);
    if (rmdir(dir) || !ok) return 1;
    puts("Excel row count and staging cleanup verified");
    return 0;
}
