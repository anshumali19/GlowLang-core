#ifndef GLOW_XLSX_H
#define GLOW_XLSX_H
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

/* Offsets stay valid when the reusable row's text storage grows. */
typedef struct {
    char kind;
    uint32_t key_hash;  /* Only the header is used for dictionary lookup. */
    size_t offset;
} ExcelCell;

typedef struct {
    ExcelCell *cells;
    size_t count, capacity;
    char *text;
    size_t length, space;
} ExcelRow;

typedef struct {
    const char *name;
    uint32_t offset, crc, size;
} XlsxPart;

typedef struct {
    FILE *file;
    XlsxPart parts[5];
    unsigned count;
    uint32_t position, table[256];
    const char *error;
} XlsxZip;

void xlsx_begin(XlsxZip *z, const char *name);
void xlsx_put(XlsxZip *z, const char *text, size_t n);
void xlsx_end(XlsxZip *z);
void xlsx_finish(XlsxZip *z);
void xlsx_open_sheet(XlsxZip *z, FILE *file, const char *sheet);
void xlsx_write_row(XlsxZip *z, const ExcelRow *row, unsigned number);
const char *xlsx_close_sheet(XlsxZip *z);
#endif
