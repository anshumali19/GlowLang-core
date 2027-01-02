%{
#include "glowlang.h"
#include "glowlang.tab.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#ifdef _MSC_VER
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

/* String interning: the program's names and literals map to one canonical
   char*, kept for good (code and caches hold on to the pointers). Open
   addressing with the hash stored per slot; the table doubles at 50% load.
   Each interpreter has its own table (GlowVM.interns), which its threads
   reach only while they hold its GIL. Dict keys are string objects, so
   run-time text never enters the table. */
static char *intern_new_string(const char *s) {
    size_t len = strlen(s) + 1;
    char *str = arena_alloc(len);
    if (!str) { fprintf(stderr, "Fatal: out of memory\n"); abort(); }
    memcpy(str, s, len);
    return str;
}

/* The dict-key hash (glow_key_hash in stdlib.c), so a name's hash is the
   one a dict key with its text has. */
static uint32_t intern_hash(const char *s) {
    return glow_key_hash(s, strlen(s));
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

/* The slot holding the len bytes at s (hash h), or the empty one where it
   would go. */
static uint32_t intern_slot(GlowInterns *t, const char *s, size_t len, uint32_t h) {
    uint32_t mask = t->cap - 1;
    uint32_t i = h & mask;
    while (t->slots[i].str && !(t->slots[i].hash == h && strlen(t->slots[i].str) == len && memcmp(t->slots[i].str, s, len) == 0)) i = (i + 1) & mask;
    return i;
}

/* s, interned for good (names, literals: text the program itself has). */
const char *intern_string(const char *s) {
    GlowInterns *t = &glow_vm->interns;
    if (!t->slots || (t->count + 1) * 2 > t->cap) intern_grow(t);
    uint32_t h = intern_hash(s);
    uint32_t i = intern_slot(t, s, strlen(s), h);
    if (!t->slots[i].str) {
        t->slots[i].str = intern_new_string(s);
        t->slots[i].hash = h;
        t->count++;
    }
    return t->slots[i].str;
}

/* The interned string with the len bytes at s (hash h), or NULL: run-time text
   is never added, so the table only holds the program's own names. */
const char *intern_find(const char *s, size_t len, uint32_t h) {
    GlowInterns *t = &glow_vm->interns;
    if (!t->slots) return NULL;
    return t->slots[intern_slot(t, s, len, h)].str;
}

void intern_cleanup(void) {
    /* The strings live in the arena (freed by arena_free_all). */
    GlowInterns *t = &glow_vm->interns;
    free(t->slots);
    *t = (GlowInterns){0};
}

void intern_table_init(void) {
    glow_key_hash_init();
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
                               func_header_depth = -1; lambda_gives = 0; BEGIN(0); }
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
/* Whether the rest of the line, after a word that starts a statement, is a
   block header (`case 1, 2:`) and not a value that goes on below it
   (`case = {"a":`, `case = lambda(x):`): brackets closed, no lambda or func
   outside them, and a `:` at the end. The rule that asks has matched the
   whole line, so it is in the buffer; yytext[yyleng] is the blank after the
   word, which flex holds as a zero byte. */
static int lex_block_header(void) {
    if (!lexer_prev_start) return 0;
    int depth = 0;
    char last = 0;
    for (const char *p = yytext + yyleng + 1; *p && *p != '\n' && *p != '#'; p++) {
        char c = *p;
        if (c == '"' || c == '\'') {
            while (*++p && *p != '\n' && *p != c) if (*p == '\\' && p[1]) p++;
            if (*p != c) return 0;
        } else if (isalpha((unsigned char)c) || c == '_') {
            const char *w = p;
            while (isalnum((unsigned char)p[1]) || p[1] == '_') p++;
            size_t n = (size_t)(p - w) + 1;
            if (depth == 0 && ((n == 4 && memcmp(w, "func", 4) == 0) || (n == 6 && memcmp(w, "lambda", 6) == 0))) return 0;
        } else if (strchr("([{", c)) depth++;
        else if (strchr(")]}", c)) depth--;
        if (!isspace((unsigned char)c)) last = c;
    }
    return depth == 0 && last == ':';
}
static int lex_identifier(void) {
    yylval.str_val = (const char *)intern_string(yytext);
    id_tok = lexer_tok;
    if (lambda_gives) { lambda_header_tok = lexer_tok; lambda_gives = 0; }
    return ID;
}
%}

%option noinput nounput nounistd noyywrap
 /* After a `.`, `?.`, func or action: the next word is a name, also when it
    is a keyword elsewhere (`mail.from`, `xs.each(f)`, `action print():`). */
%x COMMENT NAME

%%

"match"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n  { return lex_block_header() ? MATCH : lex_identifier(); }
"choose"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n { return lex_block_header() ? MATCH : lex_identifier(); }
"case"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n   { return lex_block_header() ? CASE : lex_identifier(); }
"option"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n { return lex_block_header() ? CASE : lex_identifier(); }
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
 /* GlowLang's own spellings of while, return, yield, lambda, with, try and
    finally. Each is a form no program could use before: two names side by
    side, `func` without a name, or a word before a `:` that ends the line.
    So variables and functions named loop, give, hand, using, attempt or
    always keep working. */
"loop"/[ \t]+"when"[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n { return lex_block_header() ? LOOP : lex_identifier(); }
"give"[ \t]+"back"/[^A-Za-z0-9_]          { return RETURN; }
"hand"[ \t]+"out"/[^A-Za-z0-9_]           { return YIELD; }
"func"/[ \t]*"("                         { lambda_wait = lexer_bracket_depth; return LAMBDA; }
"using"/[ \t]+[^\n]*":"[ \t\r]*("#"[^\n]*)?\n { if (!lex_block_header()) return lex_identifier();
                         lexer_with_header = 1; return WITH; }
"attempt"/[ \t]*":"[ \t\r]*("#"[^\n]*)?\n { return lexer_prev_start ? TRY : lex_identifier(); }
"always"/[ \t]*":"[ \t\r]*("#"[^\n]*)?\n  { return lexer_prev_start ? FINALLY : lex_identifier(); }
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
"func"                 { func_header_depth = lexer_bracket_depth; BEGIN(NAME); return FUNC; }
"action"               { func_header_depth = lexer_bracket_depth; BEGIN(NAME); return FUNC; }
"can"                  { func_header_depth = lexer_bracket_depth; BEGIN(NAME); return FUNC; }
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
"use"/[ \t]+\"[^"\n]*\"[ \t]+"with"[ \t]*"["  { lexer_use_with = 1; yylval.int_val = line_num; return USE; }
"use"                  { yylval.int_val = line_num; return USE; }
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
"?."                   { BEGIN(NAME); return QDOT; }
"."                    { BEGIN(NAME); return '.'; }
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

<INITIAL,NAME>[a-zA-Z_][a-zA-Z0-9_]* { BEGIN(INITIAL); return lex_identifier(); }

<INITIAL,NAME>\n        { line_num++; if (lexer_bracket_depth == 0) { lexer_at_stmt_start = 1; lexer_with_header = 0; func_header_depth = -1; return NEWLINE; } }
<INITIAL,NAME>[ \t\r]+  { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }
 /* The UTF-8 byte order mark that Notepad and PowerShell 5 put at the start
    of files: skip it like whitespace (outside strings) wherever it appears,
    so files from every entry point (run, import, eval) read the same. */
"\xEF\xBB\xBF"         { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }

<INITIAL,NAME>"#"[^\n]* { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }

"/*"                   { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; BEGIN(COMMENT); }
<COMMENT>"*/"          { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; BEGIN(INITIAL); }
<COMMENT>\n            { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; line_num++; }
<COMMENT>.             { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; }

<NAME>.                { lexer_at_stmt_start = lexer_prev_start; lexer_tok--; yyless(0); BEGIN(INITIAL); }   /* not a name after all */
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

/* Parses the program in f and closes f. The file is read whole first: flex
   reads 8 KB at a time and scans a long text or comment again after each
   read, which takes the square of its length. */
int glow_parse_file(FILE *f) {
    size_t len = 0, cap = 65536, n;
    char *text = glow_must(malloc(cap));
    while ((n = fread(text + len, 1, cap - len, f)) > 0) {
        len += n;
        if (len == cap) text = glow_must(realloc(text, cap *= 2));
    }
    fclose(f);
    YY_BUFFER_STATE b = yy_scan_bytes(text, len);
    free(text);
    int failed = yyparse();
    yy_delete_buffer(b);
    return failed;
}
