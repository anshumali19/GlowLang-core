/* ZIP method 0 with data descriptors. Each XML part is written once,
   without a seek or a separate temporary copy of the worksheet. */
#include "xlsx.h"
#include <string.h>

static void bytes(XlsxZip *z, const void *data, size_t n) {
    if (z->error) return;
    if (n >= UINT32_MAX - z->position)
        z->error = "excel: workbook exceeds the ZIP32 limit";
    else if (fwrite(data, 1, n, z->file) != n)
        z->error = "excel: could not write workbook";
    else
        z->position += (uint32_t)n;
}

static void put16(XlsxZip *z, uint32_t n) {
    unsigned char b[2] = {(unsigned char)n, (unsigned char)(n >> 8)};
    bytes(z, b, 2);
}

static void put32(XlsxZip *z, uint32_t n) {
    put16(z, n);
    put16(z, n >> 16);
}

static void sizes(XlsxZip *z, const XlsxPart *p) {
    put32(z, p->crc);
    put32(z, p->size);
    put32(z, p->size);
}

static void header(XlsxZip *z, XlsxPart *p, int central) {
    put32(z, central ? 0x02014b50 : 0x04034b50);
    if (central) put16(z, 20);
    put16(z, 20);
    put16(z, 8);       /* CRC and sizes follow the data. */
    put16(z, 0);
    put16(z, 0);
    put16(z, 33);      /* 1980-01-01 for reproducible files. */
    sizes(z, p);
    put16(z, (uint32_t)strlen(p->name));
    put16(z, 0);
    if (central) {
        put16(z, 0);
        put16(z, 0);
        put16(z, 0);
        put32(z, 0);
        put32(z, p->offset);
    }
    bytes(z, p->name, strlen(p->name));
}

void xlsx_begin(XlsxZip *z, const char *name) {
    if (z->count == sizeof z->parts / sizeof z->parts[0]) {
        z->error = "excel: too many workbook parts";
        return;
    }
    if (!z->count) {
        for (unsigned i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int j = 0; j < 8; j++)
                c = (c >> 1) ^ ((c & 1) ? 0xedb88320u : 0);
            z->table[i] = c;
        }
    }
    XlsxPart *p = &z->parts[z->count++];
    p->name = name;
    p->offset = z->position;
    header(z, p, 0);
    p->crc = UINT32_MAX;
}

void xlsx_put(XlsxZip *z, const char *text, size_t n) {
    bytes(z, text, n);
    if (z->error) return;
    XlsxPart *p = &z->parts[z->count - 1];
    uint32_t c = p->crc;
    for (size_t i = 0; i < n; i++)
        c = z->table[(c ^ (unsigned char)text[i]) & 255] ^ (c >> 8);
    p->crc = c;
    p->size += (uint32_t)n;
}

void xlsx_end(XlsxZip *z) {
    XlsxPart *p = &z->parts[z->count - 1];
    p->crc ^= UINT32_MAX;
    put32(z, 0x08074b50);
    sizes(z, p);
}

void xlsx_finish(XlsxZip *z) {
    uint32_t start = z->position;
    for (unsigned i = 0; i < z->count; i++) header(z, &z->parts[i], 1);
    uint32_t size = z->position - start;
    put32(z, 0x06054b50);
    put32(z, 0);
    put16(z, z->count);
    put16(z, z->count);
    put32(z, size);
    put32(z, start);
    put16(z, 0);
}
