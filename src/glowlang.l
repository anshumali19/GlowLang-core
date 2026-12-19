%{
#include "glowlang.h"
#include "glowlang.tab.h"
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* String interning: identifiers and dict keys map to one canonical char* so
   dicts can compare keys by pointer. Open addressing with the hash stored per
   slot; the table doubles at 50% load, so lookups stay O(1) however many
   distinct keys a program creates. Each interpreter has its own table
   (GlowVM.interns): its collector sweeps the keys only its dicts use, and
   its threads reach the table only while they hold its GIL. */
/* Every interned string carries a header: its hash (so dicts never hash a
   key twice) and two flags. Strings interned by the lexer, the compiler or
   any other C code are permanent: code and caches hold on to those
   pointers. Strings that only ever became dict keys at run time (JSON
   keys, d[k] = v with computed k) are "dynamic": a full collection marks
   the keys of every live dict (intern_mark) and then frees the dynamic
   strings nobody marked (intern_sweep), so a program that builds and drops
   dicts with millions of distinct keys no longer keeps every key forever.
   Interning a dynamic string again from C makes it permanent. */
typedef struct { uint32_t hash; uint8_t dynamic; uint8_t marked; uint16_t pad; } InternHeader;
#define INTERN_HEADER(s) ((InternHeader*)((char*)(s) - sizeof(InternHeader)))

/* Dynamic strings come from free lists by size (8-byte steps up to
   INTERN_POOL_MAX bytes, carved from 64 KB pages); a swept string goes back
   on its list for the next key of that size. Cheaper than malloc/free per
   key, and memory stays bounded by the most keys alive at once. */
#define INTERN_POOL_PAGE 65536

static size_t intern_pool_size(size_t n) { return (n + 7) & ~(size_t)7; }

static void *intern_pool_alloc(GlowInterns *t, size_t n) {
    n = intern_pool_size(n);
    if (n > INTERN_POOL_MAX) return malloc(n);
    void **slot = &t->pool_free[n / 8];
    if (*slot) { void *p = *slot; *slot = *(void**)p; return p; }
    if (!t->pool_cur || t->pool_cur + n > t->pool_end) {
        void **page = malloc(INTERN_POOL_PAGE);
        if (!page) return NULL;
        *page = t->pool_pages;
        t->pool_pages = page;
        t->pool_cur = (char*)(page + 1);
        t->pool_end = (char*)page + INTERN_POOL_PAGE;
    }
    void *p = t->pool_cur;
    t->pool_cur += n;
    return p;
}

static void intern_pool_release(GlowInterns *t, void *p, size_t n) {
    n = intern_pool_size(n);
    if (n > INTERN_POOL_MAX) { free(p); return; }
    *(void**)p = t->pool_free[n / 8];
    t->pool_free[n / 8] = p;
}

static char *intern_new_string(GlowInterns *t, const char *s, uint32_t h, int dynamic) {
    size_t len = strlen(s) + 1;
    InternHeader *hdr = dynamic ? intern_pool_alloc(t, sizeof(InternHeader) + len)
                                : arena_alloc(sizeof(InternHeader) + len);
    if (!hdr) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    if (dynamic) t->dynamic_bytes += intern_pool_size(sizeof(InternHeader) + len);
    hdr->hash = h; hdr->dynamic = (uint8_t)dynamic; hdr->marked = 0; hdr->pad = 0;
    char *str = (char*)(hdr + 1);
    memcpy(str, s, len);
    return str;
}

/* FNV-1a; the same hash that hash_string() in stdlib.c produces, so dict
   callers can reuse it instead of hashing twice. */
static uint32_t intern_hash(const char *s) {
    uint32_t h = 2166136261u;
    for (int i = 0; s[i]; i++) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h;
}

static void intern_rehash(GlowInterns *t, uint32_t new_cap) {
    InternSlot *ns = calloc(new_cap, sizeof(InternSlot));
    if (!ns) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    glow_advise_huge_pages(ns, (size_t)new_cap * sizeof(InternSlot));
    uint32_t mask = new_cap - 1;
    for (uint32_t i = 0; i < t->cap; i++) {
        if (!t->slots[i].str) continue;
        uint32_t j = t->slots[i].hash & mask;
        while (ns[j].str) j = (j + 1) & mask;
        ns[j] = t->slots[i];
    }
    free(t->slots);
    t->slots = ns;
    t->cap = new_cap;
}

static void intern_grow(GlowInterns *t) { intern_rehash(t, t->cap ? t->cap * 2 : 4096); }

/* mode 0: find only; 1: intern permanently; 2: intern as a dict key. */
static const char *intern_lookup(const char *s, uint32_t h, int mode) {
    GlowInterns *t = &glow_vm->interns;
    if (!t->slots) intern_grow(t);
    if (mode && (t->count + 1) * 2 > t->cap) intern_grow(t);
    uint32_t mask = t->cap - 1;
    uint32_t i = h & mask;
    while (t->slots[i].str) {
        if (t->slots[i].hash == h && strcmp(t->slots[i].str, s) == 0) {
            InternHeader *hdr = INTERN_HEADER(t->slots[i].str);
            if (mode == 1 && hdr->dynamic) {
                hdr->dynamic = 0;
                t->dynamic_bytes -= intern_pool_size(sizeof(InternHeader) + strlen(t->slots[i].str) + 1);
            }
            return t->slots[i].str;
        }
        i = (i + 1) & mask;
    }
    if (!mode) return NULL;
    char *dup = intern_new_string(t, s, h, mode == 2);
    t->slots[i].str = dup;
    t->slots[i].hash = h;
    t->count++;
    return dup;
}

const char *intern_string(const char *s) {
    return intern_lookup(s, intern_hash(s), 1);
}

/* Intern a dict key (collectable once no live dict uses it) and return
   its hash. */
const char *intern_string_hash(const char *s, uint32_t *out_hash) {
    uint32_t h = intern_hash(s);
    *out_hash = h;
    return intern_lookup(s, h, 2);
}

/* Look a string up without interning it: NULL means no dict can contain it
   as a key, so lookups of missing keys never grow the table. */
const char *intern_string_find(const char *s, uint32_t *out_hash) {
    uint32_t h = intern_hash(s);
    *out_hash = h;
    return intern_lookup(s, h, 0);
}

/* The hash of a string returned by one of the functions above. */
uint32_t intern_cached_hash(const char *interned) {
    return INTERN_HEADER(interned)->hash;
}

/* A dict key in no table: s with the header an interned string has,
   written into mem (intern_key_size(s) bytes, 4-byte aligned, owned by the
   caller). A dict built with such keys (dict_set_key) can be handed to
   another interpreter, which puts them in its own table (dict_intern_keys)
   before anything else reads the dict. */
size_t intern_key_size(const char *s) {
    return sizeof(InternHeader) + strlen(s) + 1;
}

const char *intern_key_place(void *mem, const char *s) {
    InternHeader *hdr = mem;
    hdr->hash = intern_hash(s); hdr->dynamic = 1; hdr->marked = 0; hdr->pad = 0;
    char *str = (char*)(hdr + 1);
    memcpy(str, s, strlen(s) + 1);
    return str;
}

/* Counted by the collector: only a full collection frees these keys, so
   they decide when one is due, like the heap's own footprint. */
size_t intern_dynamic_bytes(void) {
    return glow_vm->interns.dynamic_bytes;
}

/* A live dict still uses this key (called during a full collection). */
void intern_mark(const char *interned) {
    INTERN_HEADER(interned)->marked = 1;
}

/* After a full collection: free the dynamic strings no live dict marked,
   clear the marks, and rebuild the table without them. */
void intern_sweep(void) {
    GlowInterns *t = &glow_vm->interns;
    if (!t->slots) return;
    uint32_t live = 0, freed = 0;
    for (uint32_t i = 0; i < t->cap; i++) {
        const char *str = t->slots[i].str;
        if (!str) continue;
        InternHeader *hdr = INTERN_HEADER(str);
        if (hdr->dynamic && !hdr->marked) {
            t->dynamic_bytes -= intern_pool_size(sizeof(InternHeader) + strlen(str) + 1);
            intern_pool_release(t, hdr, sizeof(InternHeader) + strlen(str) + 1);
            t->slots[i].str = NULL;
            freed++;
        } else {
            hdr->marked = 0;
            live++;
        }
    }
    t->count = live;
    if (!freed) return;
    /* Rebuild (deleting in place would break the probe chains), shrinking
       when most of the table is now empty. */
    uint32_t cap = 4096;
    while (cap < live * 4) cap *= 2;
    if (cap > t->cap) cap = t->cap;
    intern_rehash(t, cap);
}

void intern_cleanup(void) {
    /* Permanent strings live in the arena (freed by arena_free_all);
       dynamic ones in the pool pages, or malloc'd when larger. */
    GlowInterns *t = &glow_vm->interns;
    for (uint32_t i = 0; i < t->cap; i++) {
        const char *str = t->slots[i].str;
        size_t n = str ? sizeof(InternHeader) + strlen(str) + 1 : 0;
        if (str && INTERN_HEADER(str)->dynamic && intern_pool_size(n) > INTERN_POOL_MAX) free(INTERN_HEADER(str));
    }
    while (t->pool_pages) {
        void *next = *(void**)t->pool_pages;
        free(t->pool_pages);
        t->pool_pages = next;
    }
    free(t->slots);
    *t = (GlowInterns){0};
}

void intern_table_init(void) {
    if (!glow_vm->interns.slots) intern_grow(&glow_vm->interns);
}

int line_num = 1;
/* Open (, [ and { not yet closed: newlines inside them do not end the
   statement, so literals and calls can span lines. Reset by the parser. */
int lexer_bracket_depth = 0;
/* Whether the next token starts a statement (the line's first token, outside
   brackets). match, case and enum are keywords only there, on a line that
   ends with a colon, so programs that use them as names keep working:
   `let match = re.match(p, s)`, `if match:`. Whitespace and comments leave
   the flag as it was; every other token clears it (YY_USER_ACTION runs
   before each rule). */
int lexer_at_stmt_start = 1;
static int lexer_prev_start = 1;
/* A lambda whose body is a block (`lambda(x):` at the end of a line, then
   statements, then `end`) may sit inside brackets: xs.map(lambda(x): ... end).
   Its body must see newlines, so when the `:` that ends such a header ends
   the line, the bracket depth is saved and set to 0; the parser restores it
   (lexer_block_pop) just before the lambda's `end`, when the lexer has read
   nothing after that `end`. lambda_wait is the bracket depth at the latest
   `lambda` keyword (-1 when none is open), and lambda_header_tok the token
   number of the `)` that closed its parameters. */
static int lambda_wait = -1;
static long lexer_tok = 0, lambda_header_tok = -1;
static int block_saved[256];
static int block_count = 0;
void lexer_block_pop(void) {
    if (block_count > 0) lexer_bracket_depth = block_saved[--block_count];
}
/* Inside the header of a `with` statement (from `with` to its `:` or the
   end of the line, outside brackets): only there is `as` a keyword, so
   variables and fields named as keep working. */
static int lexer_with_header = 0;
/* `use "m.glow" with [...]`: the next "with" is the permission list's. */
static int lexer_use_with = 0;
/* Declared types: `func f(n as int) gives int:`.
   func_header_depth is the bracket depth of the latest `func` whose header
   has not reached its `:` (-1 when none); id_tok and rparen_tok are the
   numbers of the latest name and `)`. `as` is a keyword right after a
   parameter name or after `let name`, and `gives` right after a function's
   `)`, so variables named as or gives keep working. let_tok is the number
   of the latest `let`. */
static int func_header_depth = -1;
static long id_tok = -1, rparen_tok = -1, let_tok = -1;
/* A lambda's `gives type` sits between its `)` and `:`: the type's name
   takes the place of the `)` there (see lambda_header_tok). */
static int lambda_gives = 0;
void lexer_block_reset(void) { block_count = 0; lambda_wait = -1; lambda_header_tok = -1; lexer_with_header = 0; lexer_use_with = 0;
                               func_header_depth = -1; lambda_gives = 0; }
static int lex_as(void) {
    if (lexer_with_header && lexer_bracket_depth == 0) return 1;
    if (id_tok != lexer_tok - 1) return 0;
    return let_tok == lexer_tok - 2 || (func_header_depth >= 0 && lexer_bracket_depth == func_header_depth + 1) ||
           (lambda_wait >= 0 && lexer_bracket_depth == lambda_wait + 1);
}
static int lex_gives(void) {
    return rparen_tok == lexer_tok - 1 &&
           ((func_header_depth >= 0 && lexer_bracket_depth == func_header_depth) || lambda_header_tok == lexer_tok - 1);
}
#define YY_USER_ACTION { lexer_prev_start = lexer_at_stmt_start; lexer_at_stmt_start = 0; lexer_tok++; }
static int lex_identifier(void) {
    yylval.str_val = (const char *)intern_string(yytext);
    id_tok = lexer_tok;
    if (lambda_gives) { lambda_header_tok = lexer_tok; lambda_gives = 0; }
    return ID;
}
%}

%option noinput nounput nounistd noyywrap
%x COMMENT

%%

"match"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n  { return lexer_prev_start ? MATCH : lex_identifier(); }
"case"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n   { return lexer_prev_start ? CASE : lex_identifier(); }
"enum"/[ \t]+[A-Za-z_][A-Za-z0-9_]*[ \t]*":"  { return lexer_prev_start ? ENUM : lex_identifier(); }
"show"                 { return SHOW; }
"print"                { return SHOW; }
"write"                { return WRITE; }
"when"                 { return WHEN; }
"if"                   { return WHEN; }
"eif"                  { return EIF; }
"otherwise"            { return OTHERWISE; }
"else"                 { return OTHERWISE; }
"while"                { return WHILE; }
"until"                { return UNTIL; }
"repeat"               { return REPEAT; }
"times"                { return TIMES_KW; }
"for"                  { return FOR; }
"every"                { return FOR; }
"each"                 { return EACH; }
"in"                   { return IN_KW; }
"is"                   { return IS; }
"is not"               { return IS_NOT; }
"from"                 { return FROM; }
"to"                   { return TO; }
"func"                 { func_header_depth = lexer_bracket_depth; return FUNC; }
"action"               { func_header_depth = lexer_bracket_depth; return FUNC; }
"can"                  { func_header_depth = lexer_bracket_depth; return FUNC; }
"lambda"               { lambda_wait = lexer_bracket_depth; return LAMBDA; }
 /* yield is a keyword only where a statement starts, so a variable or
    field named yield keeps working. */
"yield"                { return lexer_prev_start ? YIELD : lex_identifier(); }
 /* with is a keyword only where a statement starts; as only in its header. */
"with"                 { if (lexer_use_with) { lexer_use_with = 0; return WITH; }
                         if (lexer_prev_start) { lexer_with_header = 1; return WITH; } return lex_identifier(); }
"as"                   { return lex_as() ? AS : lex_identifier(); }
"gives"                { if (!lex_gives()) return lex_identifier();
                         if (lambda_header_tok == lexer_tok - 1) lambda_gives = 1;
                         return GIVES; }
"let"                  { let_tok = lexer_tok; return LET; }
"return"               { return RETURN; }
"true"                 { return TRUE_KW; }
"false"                { return FALSE_KW; }
"and"                  { return AND_OP; }
"or"                   { return OR_OP; }
"not"                  { return NOT_OP; }
"stop"                 { return STOP; }
"break"                { return STOP; }
"skip"                 { return SKIP; }
"continue"             { return SKIP; }
"try"                  { return TRY; }
"catch"                { return CATCH; }
"finally"              { return FINALLY; }
"throw"                { return THROW; }
"import"               { return IMPORT; }
"class"                { return CLASS; }
"blueprint"            { return CLASS; }
"Blueprint"            { return CLASS; }
"trait"                { return TRAIT; }
"extends"              { return EXTENDS; }
"use"/[ \t]+\"[^"\n]*\"[ \t]+"with"[ \t]*"["  { lexer_use_with = 1; return USE; }
"use"                  { return USE; }
"spawn"                { return SPAWN; }
"whenever"             { return WHENEVER; }
"end"                  { return END; }

"+="                   { return PLUS_ASSIGN; }
"-="                   { return MINUS_ASSIGN; }
"*="                   { return MUL_ASSIGN; }
"//="                  { return FLOORDIV_ASSIGN; }
"/="                   { return DIV_ASSIGN; }
"%="                   { return MOD_ASSIGN; }
"&="                   { return BITAND_ASSIGN; }
"|="                   { return BITOR_ASSIGN; }
"^="                   { return BITXOR_ASSIGN; }
"<<="                  { return SHL_ASSIGN; }
">>="                  { return SHR_ASSIGN; }
"<<"                   { return SHL; }
">>"                   { return SHR; }
"&"                    { return BITAND; }
"|"                    { return BITOR; }
"^"                    { return BITXOR; }
"~"                    { return BITNOT; }

"=="                   { return EQ; }
"!="                   { return NEQ; }
"<="                   { return LTE; }
">="                   { return GTE; }
"**"                   { return POW; }

":"/[ \t\r]*("#"[^\n]*)?\n  {
                         /* The `:` right after a lambda's parameters, at the
                            end of the line: its body is a block. */
                         if (lambda_header_tok == lexer_tok - 1 && block_count < 256) {
                             block_saved[block_count++] = lexer_bracket_depth;
                             lexer_bracket_depth = 0;
                         }
                         lambda_header_tok = -1;
                         if (lexer_bracket_depth == 0) lexer_with_header = 0;
                         if (func_header_depth == lexer_bracket_depth) func_header_depth = -1;
                         return COLON; }
":"                    { if (lexer_bracket_depth == 0) lexer_with_header = 0;
                         if (func_header_depth == lexer_bracket_depth) func_header_depth = -1;
                         return COLON; }
"->"                   { if (lambda_header_tok == lexer_tok - 1) lambda_gives = 1; return ARROW; }
"..."                  { return ELLIPSIS; }
"@"                    { return AT; }
"??="                  { return NULLISH_ASSIGN; }
"??"                   { return NULLISH; }
"?."/"["               { return QDOT_INDEX; }   /* a?.[i] and a?.[i:j]: the [ is read next */
"?."                   { return QDOT; }
"."                    { return '.'; }
"<"                    { return LT; }
">"                    { return GT; }
"+"                    { return PLUS; }
"-"                    { return MINUS; }
"*"                    { return MUL; }
"//"                   { return FLOORDIV; }
"/"                    { return DIV; }
"%"                    { return MOD; }
"="                    { return ASSIGN; }
"["                    { lexer_bracket_depth++; return '['; }
"]"                    { if (lexer_bracket_depth > 0) lexer_bracket_depth--; return ']'; }
"{"                    { lexer_bracket_depth++; return '{'; }
"}"                    { if (lexer_bracket_depth > 0) lexer_bracket_depth--; return '}'; }
","                    { return COMMA; }
"("                    { lexer_bracket_depth++; return '('; }
")"                    { if (lexer_bracket_depth > 0) lexer_bracket_depth--;
                         if (lambda_wait == lexer_bracket_depth) { lambda_header_tok = lexer_tok; lambda_wait = -1; }
                         rparen_tok = lexer_tok;
                         return ')'; }

0[xX][0-9a-fA-F]+(_[0-9a-fA-F]+)* {
    /* Hex 0xff, binary 0b1010, octal 0o17; _ may separate digits. */
    yylval.str_val = glow_radix_literal(yytext);
    return INT_LIT;
}
0[bB][01]+(_[01]+)* {
    yylval.str_val = glow_radix_literal(yytext);
    return INT_LIT;
}
0[oO][0-7]+(_[0-7]+)* {
    yylval.str_val = glow_radix_literal(yytext);
    return INT_LIT;
}

[0-9]+(_[0-9]+)*(\.[0-9]+(_[0-9]+)*)?[eE][+-]?[0-9]+(_[0-9]+)* {
    /* Scientific notation: 1e15, 2.5e-3 (and 1_000e3) */
    yylval.float_val = atof(glow_strip_underscores(yytext));
    return FLOAT_LIT;
}

[0-9]+(_[0-9]+)*\.[0-9]+(_[0-9]+)* {
    yylval.float_val = atof(glow_strip_underscores(yytext));
    return FLOAT_LIT;
}

[0-9]+(_[0-9]+)* {
    /* 1_000_000: _ between digits is ignored. */
    yylval.str_val = intern_string(glow_strip_underscores(yytext));
    return INT_LIT;
}

[0-9]+(_[0-9]+)*\.[0-9][0-9a-zA-Z_]* {
    /* The same for a fractional part: 1.5_, 2.0x */
    glow_bad_literal(yytext);
    return BAD_TOKEN;
}

[0-9][0-9a-zA-Z_]* {
    /* A number run into letters or underscores that is none of the forms
       above (0b2, 0x, 1_, 1__0, 12abc): one clear error, not "1" and a
       name. Valid literals tie or win on length and come first. */
    glow_bad_literal(yytext);
    return BAD_TOKEN;
}

\"\"\"[^\"]*\"\"\" {
    /* Simple triple-quoted string. Count its newlines, so errors further
       down the file report the right line. */
    for (int i = 0; i < yyleng; i++) if (yytext[i] == '\n') line_num++;
    int len = yyleng - 6;
    char *out = malloc(len + 1);
    strncpy(out, yytext + 3, len);
    out[len] = '\0';
    yylval.str_val = intern_string(out);
    free(out);
    return STRING;
}

f\"([^"\\]|\\.)*\" {
    /* Simple f-string for now */
    char *out = strdup(yytext + 2);
    out[strlen(out)-1] = '\0';
    yylval.str_val = intern_string(out);
    free(out);
    return FSTRING;
}

\"([^"\\]|\\.)*\" |
'([^'\\\n]|\\.)*' {
    /* Double- or single-quoted; single quotes make JSON easy to write. */
    char *raw = strdup(yytext + 1);
    raw[strlen(raw) - 1] = '\0';
    char *out = malloc(strlen(raw) + 1);
    char *p = out, *r = raw;
    while (*r) {
        if (*r == '\\' && *(r + 1)) {
            r++;
            switch (*r) {
                case '"':  *p++ = '"';  break;
                case '\'': *p++ = '\''; break;
                case '\\': *p++ = '\\'; break;
                case 'n':  *p++ = '\n'; break;
                case 't':  *p++ = '\t'; break;
                case 'r':  *p++ = '\r'; break;
                default:   *p++ = '\\'; *p++ = *r; break;
            }
            r++;
        } else {
            *p++ = *r++;
        }
    }
    *p = '\0';
    yylval.str_val = intern_string(out);
    free(raw);
    free(out);
    return STRING;
}

[a-zA-Z_][a-zA-Z0-9_]* { return lex_identifier(); }

\n                     { line_num++; if (lexer_bracket_depth == 0) { lexer_at_stmt_start = 1; lexer_with_header = 0; func_header_depth = -1; return NEWLINE; } }
[ \t\r]+               { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }
 /* The UTF-8 byte order mark that Notepad and PowerShell 5 put at the start
    of files: skip it like whitespace (outside strings) wherever it appears,
    so files from every entry point (run, import, eval) read the same. */
"\xEF\xBB\xBF"         { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }

"#"[^\n]*              { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }

"/*"                   { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; BEGIN(COMMENT); }
<COMMENT>"*/"          { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; BEGIN(INITIAL); }
<COMMENT>\n            { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; line_num++; }
<COMMENT>.             { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }

.                      { glow_bad_char((unsigned char)*yytext); return BAD_TOKEN; }

%%



void lexer_cleanup(void) {
    #ifdef YY_CURRENT_BUFFER
    if (YY_CURRENT_BUFFER) {
        yy_delete_buffer(YY_CURRENT_BUFFER);
    }
    #endif
    yylex_destroy();
}

YY_BUFFER_STATE get_current_buffer(void) {
    #ifdef YY_CURRENT_BUFFER
    return YY_CURRENT_BUFFER;
    #else
    return NULL;
    #endif
}
