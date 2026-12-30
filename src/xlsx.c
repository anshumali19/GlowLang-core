#include "xlsx.h"
#include <string.h>
#include <ctype.h>

#define REL "http://schemas.openxmlformats.org/officeDocument/2006/relationships"
#define RELS "http://schemas.openxmlformats.org/package/2006/relationships"
#define MAIN "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
#define MIME "application/vnd.openxmlformats-officedocument.spreadsheetml."

static void put(XlsxZip *z, const char *s) {
    xlsx_put(z, s, strlen(s));
}

static void escaped(XlsxZip *z, const char *s) {
    const char *start = s;
    for (; *s; s++) {
        const char *replace = NULL;
        switch (*s) {
        case '&': replace = "&amp;"; break;
        case '<': replace = "&lt;"; break;
        case '>': replace = "&gt;"; break;
        case '"': replace = "&quot;"; break;
        case '\r': replace = "&#13;"; break;
        case '\n': replace = "&#10;"; break;
        case '\t': replace = "&#9;"; break;
        case '_':
            /* Preserve literal SpreadsheetML escape sequences as text. */
            if ((s[1] == 'x' || s[1] == 'X') && isxdigit((unsigned char)s[2])
                && isxdigit((unsigned char)s[3]) && isxdigit((unsigned char)s[4])
                && isxdigit((unsigned char)s[5]) && s[6] == '_')
                replace = "_x005F_";
            break;
        }
        if (replace) {
            xlsx_put(z, start, (size_t)(s - start));
            put(z, replace);
            start = s + 1;
        }
    }
    xlsx_put(z, start, (size_t)(s - start));
}

void xlsx_write_row(XlsxZip *z, const ExcelRow *data, unsigned row) {
    char tag[64];
    snprintf(tag, sizeof tag, "<row r=\"%u\">", row);
    put(z, tag);
    for (size_t i = 0; i < data->count && !z->error; i++) {
        ExcelCell c = data->cells[i];
        unsigned col = (unsigned)i + 1;
        if (c.kind == '-') continue;
        char letters[4] = {0};
        unsigned pos = 3;
        for (unsigned n = col; n; n = (n - 1) / 26)
            letters[--pos] = (char)('A' + (n - 1) % 26);
        const char *type = c.kind == 's' ? "inlineStr" : c.kind == 'b' ? "b" : "n";
        snprintf(tag, sizeof tag, "<c r=\"%s%u\" t=\"%s\">", letters + pos, row, type);
        put(z, tag);
        if (c.kind == 's') {
            put(z, "<is><t xml:space=\"preserve\">");
            escaped(z, data->text + c.offset);
            put(z, "</t></is></c>");
        } else {
            put(z, "<v>");
            put(z, data->text + c.offset);
            put(z, "</v></c>");
        }
    }
    put(z, "</row>");
}

void xlsx_open_sheet(XlsxZip *z, FILE *file, const char *sheet) {
    memset(z, 0, sizeof *z);
    z->file = file;
    xlsx_begin(z, "[Content_Types].xml");
    put(z, "<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\">"
        "<Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/>"
        "<Default Extension=\"xml\" ContentType=\"application/xml\"/>"
        "<Override PartName=\"/xl/workbook.xml\" ContentType=\"" MIME "sheet.main+xml\"/>"
        "<Override PartName=\"/xl/worksheets/sheet1.xml\" ContentType=\"" MIME "worksheet+xml\"/>"
        "</Types>");
    xlsx_end(z);
    xlsx_begin(z, "_rels/.rels");
    put(z, "<Relationships xmlns=\"" RELS "\"><Relationship Id=\"rId1\" Type=\"" REL
        "/officeDocument\" Target=\"xl/workbook.xml\"/></Relationships>");
    xlsx_end(z);
    xlsx_begin(z, "xl/workbook.xml");
    put(z, "<workbook xmlns=\"" MAIN "\" xmlns:r=\"" REL "\"><sheets><sheet name=\"");
    escaped(z, sheet);
    put(z, "\" sheetId=\"1\" r:id=\"rId1\"/></sheets></workbook>");
    xlsx_end(z);
    xlsx_begin(z, "xl/_rels/workbook.xml.rels");
    put(z, "<Relationships xmlns=\"" RELS "\"><Relationship Id=\"rId1\" Type=\"" REL
        "/worksheet\" Target=\"worksheets/sheet1.xml\"/></Relationships>");
    xlsx_end(z);
    xlsx_begin(z, "xl/worksheets/sheet1.xml");
    put(z, "<worksheet xmlns=\"" MAIN "\"><sheetData>");
}

const char *xlsx_close_sheet(XlsxZip *z) {
    put(z, "</sheetData></worksheet>");
    xlsx_end(z);
    xlsx_finish(z);
    return z->error;
}
