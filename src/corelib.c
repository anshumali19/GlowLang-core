/* Core library: everyday built-in functions and the methods of lists,
   strings and dicts.
 *
 * Methods are found through glow_builtin_method(), which the interpreter's
 * method calls, property reads and the JIT's call helper all use, so every
 * execution path offers the same methods. A method receives its receiver in
 * args[0] and its arguments after it.
 */
#include "glowlang.h"
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "unicode_case.h"

extern int glow_value_cmp(Value a, Value b);
extern int glow_exact_int64(Value v, int64_t *out);
extern BigInt *glow_to_bigint(Value v);

/* ---- helpers ---- */

static Value raise(const char *msg) {
    pending_exception = value_string_copy(msg);
    has_exception = 1;
    return value_none();
}

static int is_num(Value v) {
    ValueType t = GET_TYPE(v);
    return t == VAL_INT || t == VAL_FLOAT || (t == VAL_OBJECT && (v & MASK_PAYLOAD) && GET_OBJ_TYPE(v) == OBJ_BIGINT);
}

static int arg_is(int argc, Value *args, int i, ValueType t) {
    return i < argc && GET_TYPE(args[i]) == t && (t != VAL_STRING || (args[i] & MASK_PAYLOAD));
}

/* Call a GlowLang function value with the given arguments. */
static Value call_value(Value fn, int argc, Value *args) {
    Value r = glow_call_value(fn, argc, args);
    if (IS_DEOPT(r)) return raise("Expected a function");
    return r;
}

static Value list_value_copy(List *src) {
    int n = src->size;
    List *l = list_new(n > 0 ? n : 1);
    if (!l->items) return value_list(l);   /* empty: no memory, and the error is raised */
    memcpy(l->items, src->items, sizeof(Value) * (size_t)n);   /* new, so young: no write barrier */
    l->size = n;
    return value_list(l);
}

/* Numbers that a double holds exactly and that < can order: not a big int, a
   boolean or NaN. */
static int plain_numbers(Value *keys, int n) {
    for (int i = 0; i < n; i++)
        if (!IS_INT(keys[i]) && (!IS_FLOAT_BITS(keys[i]) || keys[i] == CANON_NAN)) return 0;
    return 1;
}

/* Whole numbers in the order of the doubles they stand for: they compare
   faster. -0.0 and 0.0 are equal here too. */
static int64_t number_key(Value v) {
    double d = IS_INT(v) ? (double)AS_INT(v) : AS_FLOAT(v);
    int64_t bits;
    memcpy(&bits, &d, sizeof bits);
    return bits >= 0 ? bits : INT64_MIN - bits;
}

typedef struct { int64_t key; Value item; } SortPair;

/* Merges the sorted from[i..mid) and from[mid..end) into the same places of
   to. Nobody can guess which side comes next, so it is picked without a branch. */
GLOW_INLINE void merge_two(const SortPair *from, SortPair *to, int64_t i, int64_t mid, int64_t end) {
    int64_t j = mid, k = i;
    if (mid < end && from[mid].key < from[mid - 1].key) {
        /* Equal halves are merged from both ends at once, which the processor
           does side by side. Each end places half of the items, so neither
           runs out of a side. */
        int equal = end - mid == mid - i;
        int64_t a = mid - 1, b = end - 1, last = end - 1;
        while (equal ? k <= last : i < mid && j < end) {
            int64_t right = from[j].key < from[i].key;
            to[k++] = from[i + (j - i) * right];
            j += right;
            i += 1 - right;
            if (equal) {
                int64_t left = from[b].key < from[a].key;
                to[last--] = from[b + (a - b) * left];
                a -= left;
                b -= 1 - left;
            }
        }
        if (equal) return;
    }
    /* What is left of one side, or both when they are in order. */
    while (i < mid) to[k++] = from[i++];
    while (j < end) to[k++] = from[j++];
}

/* Stable merge sort of from[0..n) by key, with room for n more in to. Returns
   where the sorted pairs are. */
static SortPair *merge_pairs(SortPair *from, SortPair *to, int n) {
    enum { FEW = 64 };
    int starts[FEW + 1], runs = 1, few = n < 16 ? 0 : n / 8 < FEW ? n / 8 : FEW, down = 1;
    while (few && down < n && from[down].key < from[down - 1].key) down++;
    if (down == n) {
        for (int i = 0, j = n - 1; i < j; i++, j--) { SortPair t = from[i]; from[i] = from[j]; from[j] = t; }
        return from;
    }
    /* A list made of a few sorted runs has only those to merge. */
    starts[0] = 0;
    for (int i = 1; i < n && runs <= few; i++)
        if (from[i].key < from[i - 1].key) starts[runs++] = i;
    if (runs <= few) {
        while (runs > 1) {
            int kept = 0;
            for (int r = 0; r < runs; r += 2) {
                int mid = r + 1 < runs ? starts[r + 1] : n, end = r + 2 < runs ? starts[r + 2] : n;
                merge_two(from, to, starts[r], mid, end);
                starts[kept++] = starts[r];
            }
            runs = kept;
            SortPair *t = from; from = to; to = t;
        }
        return from;
    }
    for (int64_t width = 1; width < n; width *= 2) {
        for (int64_t i = 0; i < n; i += 2 * width) {
            int64_t mid = i + width < n ? i + width : n;
            merge_two(from, to, i, mid, mid + width < n ? mid + width : n);
        }
        SortPair *t = from; from = to; to = t;
    }
    return from;
}

/* Sorts items[0..n) by plain numbers, keys[0..n). Returns 0 when there is no
   memory for it. */
static int sort_by_numbers(Value *items, Value *keys, int n) {
    SortPair *block = malloc(sizeof(SortPair) * 2 * (size_t)n);
    if (!block) return 0;
    for (int i = 0; i < n; i++) {
        block[i].key = number_key(keys[i]);
        block[i].item = items[i];
    }
    SortPair *sorted = merge_pairs(block, block + n, n);
    for (int i = 0; i < n; i++) items[i] = sorted[i].item;
    free(block);
    return 1;
}

/* Sorts p[0..n) by the texts at their items, which all start with the same
   `same` bytes. A text's key is a number made of the next 7 bytes that are not
   the same in all of them and of how many it has, 8 for more than 7. Texts
   with one key are the same, or share those bytes and are sorted by what
   follows. The largest group goes round the loop, so the calls are few deep. */
static void sort_texts(SortPair *p, SortPair *spare, int n, const Value *texts, size_t same) {
    while (n > 1) {
        const char *first = AS_STRING(texts[p[0].item]);
        size_t common = rope_length(texts[p[0].item]);
        for (int i = 1; i < n; i++) {
            const char *s = AS_STRING(texts[p[i].item]);
            size_t len = rope_length(texts[p[i].item]), k = same;
            if (len < common) common = len;
            while (k < common && s[k] == first[k]) k++;
            common = k;
        }
        for (int i = 0; i < n; i++) {
            const unsigned char *s = (const unsigned char *)AS_STRING(texts[p[i].item]) + common;
            size_t len = rope_length(texts[p[i].item]) - common;
            uint64_t key = 0;
            for (size_t k = 0; k < 7; k++) key = key << 8 | (k < len ? s[k] : 0);
            key = key << 8 | (len < 8 ? len : 8);
            p[i].key = (int64_t)(key ^ (uint64_t)1 << 63);
        }
        SortPair *sorted = merge_pairs(p, spare, n);
        if (sorted != p) memcpy(p, sorted, sizeof(SortPair) * (size_t)n);
        same = common + 7;
        SortPair *big = p;
        int big_n = 0;
        for (int i = 0, end; i < n; i = end) {
            for (end = i + 1; end < n && p[end].key == p[i].key;) end++;
            if ((p[i].key & 0xFF) != 8) continue;
            if (end - i > n / 2) { big = p + i; big_n = end - i; }
            else sort_texts(p + i, spare, end - i, texts, same);
        }
        p = big;
        n = big_n;
    }
}

/* The first place in keys[low..high), which are in order, whose text goes after
   key, or with equal, also one that is the same. */
static int text_place(const Value *keys, int low, int high, Value key, int equal) {
    while (low < high) {
        int mid = low + (high - low) / 2;
        if (glow_value_cmp(key, keys[mid]) < equal) high = mid; else low = mid + 1;
    }
    return low;
}

/* Merges the sorted keys[start..mid) and keys[mid..end), and items with them,
   in place. Only the part where the two overlap is read and moved. */
static void merge_texts(Value *items, Value *keys, int start, int mid, int end, Value *tmp_i, Value *tmp_k) {
    int k = text_place(keys, start, mid, keys[mid], 0), left = mid - k, i = 0, j = mid;
    if (!left) return;
    end = text_place(keys, mid, end, keys[mid - 1], 1);
    memcpy(tmp_i, items + k, sizeof(Value) * (size_t)left);
    memcpy(tmp_k, keys + k, sizeof(Value) * (size_t)left);
    while (i < left) {
        int right = j < end && glow_value_cmp(keys[j], tmp_k[i]) < 0;
        items[k] = right ? items[j] : tmp_i[i];
        keys[k++] = right ? keys[j] : tmp_k[i];
        if (right) j++; else i++;
    }
}

/* Sorts items[0..n) and keys[0..n), which are texts, by the keys; both may be
   the same list. Returns 0 when there is no memory for it. */
static int sort_by_texts(Value *items, Value *keys, int n) {
    SortPair *block = malloc(sizeof(SortPair) * 2 * (size_t)n), *spare = block + n;
    if (!block) return 0;
    /* A list made of long sorted runs has only those to merge. */
    int *starts = (int *)block, runs = 1, few = n / 32;
    starts[0] = 0;
    for (int i = 1; i < n && runs <= few + 1; i++)
        if (glow_value_cmp(keys[i], keys[i - 1]) < 0) starts[runs++] = i;
    if (runs <= few + 1) {
        while (runs > 1) {
            int kept = 0;
            for (int r = 0; r < runs; r += 2) {
                if (r + 1 < runs) merge_texts(items, keys, starts[r], starts[r + 1], r + 2 < runs ? starts[r + 2] : n, (Value *)spare, (Value *)spare + n);
                starts[kept++] = starts[r];
            }
            runs = kept;
        }
        free(block);
        return 1;
    }
    for (int i = 0; i < n; i++) {
        AS_STRING(keys[i]);   /* makes a joined text flat now, which allocates */
        block[i].item = (Value)i;
    }
    sort_texts(block, spare, n, keys, 0);
    for (int i = 0; i < n; i++) { spare[i].item = items[block[i].item]; spare[i].key = (int64_t)keys[block[i].item]; }
    for (int i = 0; i < n; i++) { items[i] = spare[i].item; keys[i] = (Value)spare[i].key; }
    free(block);
    return 1;
}

/* Stable merge sort of items[0..n) by glow_value_cmp, or by key values. */
static void merge_sort(Value *items, Value *keys, Value *tmp_i, Value *tmp_k, int n) {
    if (n < 2) return;
    int mid = n / 2;
    merge_sort(items, keys, tmp_i, tmp_k, mid);
    merge_sort(items + mid, keys + mid, tmp_i, tmp_k, n - mid);
    int i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        if (glow_value_cmp(keys[j], keys[i]) < 0) { tmp_i[k] = items[j]; tmp_k[k++] = keys[j++]; }
        else { tmp_i[k] = items[i]; tmp_k[k++] = keys[i++]; }
    }
    while (i < mid) { tmp_i[k] = items[i]; tmp_k[k++] = keys[i++]; }
    while (j < n) { tmp_i[k] = items[j]; tmp_k[k++] = keys[j++]; }
    memcpy(items, tmp_i, sizeof(Value) * n);
    memcpy(keys, tmp_k, sizeof(Value) * n);
}

/* With no key function the list already holds every value to compare. */
static void merge_items(Value *items, Value *tmp, int n) {
    if (n < 2) return;
    int mid = n / 2;
    merge_items(items, tmp, mid);
    merge_items(items + mid, tmp, n - mid);
    int i = 0, j = mid, k = 0;
    while (i < mid && j < n)
        tmp[k++] = glow_value_cmp(items[j], items[i]) < 0 ? items[j++] : items[i++];
    /* A remaining right tail is already in place. */
    if (i < mid) {
        memcpy(tmp + k, items + i, sizeof(Value) * (mid - i));
        k = n;
    }
    memcpy(items, tmp, sizeof(Value) * k);
}

/* Fewer texts than this are sorted sooner by comparing them. */
#define SHORT_SORT 16

static int sort_comparable(Value *keys, int n) {
    /* Keys < cannot order (a number and a string) are an error, as with <;
       they used to be sorted into some order anyway. */
    for (int i = 1; i < n; i++) {
        if (!glow_values_comparable(keys[0], keys[i])) {
            char m[160];
            snprintf(m, sizeof m, "Cannot sort %s and %s together: they cannot be compared", glow_type_name(keys[0]), glow_type_name(keys[i]));
            raise(m);
            return 0;
        }
    }
    return 1;
}

/* Sort a list in place; key_fn (optional) maps each item to its sort key. */
static int sort_list(List *l, Value key_fn, int descending) {
    int n = l->size;
    if (n < 2) return 1;
    if (GET_TYPE(key_fn) == VAL_NONE) {
        if (plain_numbers(l->items, n)) {
            gc_list_moved(l, 0);
            if (!sort_by_numbers(l->items, l->items, n)) { raise("out of memory"); return 0; }
            goto sorted;
        }
        if (!sort_comparable(l->items, n)) return 0;
        if (n >= SHORT_SORT && GET_TYPE(l->items[0]) == VAL_STRING) {
            gc_list_moved(l, 0);
            if (!sort_by_texts(l->items, l->items, n)) { raise("out of memory"); return 0; }
            goto sorted;
        }
        Value *tmp = malloc(sizeof(Value) * n);
        if (!tmp) { raise("out of memory"); return 0; }
        /* Before the merge: comparing joined texts allocates, and a collection
           then must find new items wherever the merge has moved them. */
        gc_list_moved(l, 0);
        merge_items(l->items, tmp, n);
        free(tmp);
        goto sorted;
    }
    Value *keys = malloc(sizeof(Value) * n), *ti = malloc(sizeof(Value) * n), *tk = malloc(sizeof(Value) * n);
    /* Keys computed by GlowLang code are kept in a list so the collector sees them. */
    List *key_list = list_new(n);
    if (!keys || !ti || !tk || !key_list->items) {
        free(keys); free(ti); free(tk);
        glow_no_memory();
        return 0;
    }
    volatile Value key_list_v = value_list(key_list);
    for (int i = 0; i < n; i++) {
        Value k = call_value(key_fn, 1, &l->items[i]);
        /* Items the key function removed are gone: sorting would bring them back. */
        if (!has_exception && l->size < n) raise("sort(): the key function removed items from the list");
        if (has_exception) { free(keys); free(ti); free(tk); return 0; }
        list_push(key_list, k);
    }
    memcpy(keys, key_list->items, sizeof(Value) * n);
    int plain = plain_numbers(keys, n);
    if (!plain && !sort_comparable(keys, n)) {
        free(keys); free(ti); free(tk);
        return 0;
    }
    gc_list_moved(l, 0);
    int texts = n >= SHORT_SORT && GET_TYPE(keys[0]) == VAL_STRING;
    if (!(plain ? sort_by_numbers(l->items, keys, n) : texts && sort_by_texts(l->items, keys, n))) merge_sort(l->items, keys, ti, tk, n);
    (void)key_list_v;   /* volatile: read here, so the keys stay alive until now */
    free(keys); free(ti); free(tk);
sorted:
    if (descending) {
        for (int i = 0, j = n - 1; i < j; i++, j--) { Value t = l->items[i]; l->items[i] = l->items[j]; l->items[j] = t; }
    }
    return 1;
}

/* Append the text of v to a growing buffer. */
static void buf_append(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t room = *cap ? *cap : 64;
        while (*len + n + 1 > room) room *= 2;
        char *more = realloc(*buf, room);
        if (!more) { glow_no_memory(); return; }
        *buf = more; *cap = room;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
}

/* memcpy for texts that are mostly short, where its call is most of the work. */
static inline char *copy_text(char *out, const char *s, size_t n) {
    if (n > 16) memcpy(out, s, n);
    else if (n >= 8) {
        uint64_t a, b;
        memcpy(&a, s, 8); memcpy(&b, s + n - 8, 8);
        memcpy(out, &a, 8); memcpy(out + n - 8, &b, 8);
    } else if (n >= 4) {
        uint32_t a, b;
        memcpy(&a, s, 4); memcpy(&b, s + n - 4, 4);
        memcpy(out, &a, 4); memcpy(out + n - 4, &b, 4);
    } else if (n) {
        out[0] = s[0]; out[n / 2] = s[n / 2]; out[n - 1] = s[n - 1];
    }
    return out + n;
}

static Value join_values(List *l, const char *sep, size_t seplen) {
    /* All texts, the usual case: add up the lengths, then copy each once. */
    int n = l->size, k = 0;
    size_t total = 0;
    for (; k < n && GET_TYPE(l->items[k]) == VAL_STRING; k++) {
        AS_STRING(l->items[k]);   /* flattens a rope now: nothing below may allocate */
        total += rope_length(l->items[k]) + (k ? seplen : 0);
    }
    if (total > INT_MAX) return raise("join(): the text would be too long");
    if (k == n) {
        char *out;
        Value r = value_string_alloc(total, &out);
        if (!out) return r;
        for (int i = 0; i < n; i++) {
            if (i) out = copy_text(out, sep, seplen);
            out = copy_text(out, AS_STRING(l->items[i]), rope_length(l->items[i]));
        }
        return r;
    }
    char *buf = NULL; size_t len = 0, cap = 0;
    for (int i = 0; i < l->size && !has_exception; i++) {
        if (i) buf_append(&buf, &len, &cap, sep, seplen);
        Value s = value_to_string_value(l->items[i]);
        buf_append(&buf, &len, &cap, AS_STRING(s), rope_length(s));
    }
    Value r = len > INT_MAX ? raise("join(): the text would be too long") : value_string_copy_len(buf, len);
    free(buf);
    return r;
}

/* ---- global functions ---- */

Value core_abs(int argc, Value *args) {
    if (argc < 1 || !is_num(args[0])) return raise("abs() needs a number");
    Value v = args[0];
    if (GET_TYPE(v) == VAL_INT) { int64_t x = AS_INT(v); return x < 0 ? value_from_double(-(double)x) : v; }
    if (is_bigint(v)) return AS_BIGINT(v)->neg ? jit_neg_helper(v) : v;
    return value_from_double(fabs(val_to_double(v)));
}

/* min/max of the arguments, or of one list. min(list, key) / max(list, key)
   compare key(item), as sorted() does, and return the item. Values that <
   cannot order (a number and a string) raise an error, as < does; this
   used to return one of them anyway, so max(list, key) gave the list. */
static int is_callable_obj(Value m);
static Value extreme(int argc, Value *args, int want, const char *name) {
    char m[160];
    List *src = NULL;
    Value key = value_none();
    Value set_items[2];
    if (argc == 1 && is_buffer(args[0]) && AS_BUFFER(args[0])->count > 0) return glow_buffer_extreme(AS_BUFFER(args[0]), want);
    if (argc >= 1 && argc <= 2 && (is_set(args[0]) || is_buffer(args[0]))) {
        /* min / max of a set or a buffer: of its items. */
        set_items[0] = is_set(args[0]) ? glow_set_to_list(args[0]) : glow_buffer_to_list(1, args);
        if (has_exception) return value_none();
        if (argc == 2) set_items[1] = args[1];
        args = set_items;
    }
    if (argc >= 1 && GET_TYPE(args[0]) == VAL_LIST &&
        (argc == 1 || (argc == 2 && (is_callable_obj(args[1]) || GET_TYPE(args[1]) == VAL_NONE)))) {
        src = AS_LIST(args[0]);
        if (argc == 2) key = args[1];
    }
    int n = src ? src->size : argc;
    if (n == 0) { snprintf(m, sizeof(m), "%s() of an empty list", name); return raise(m); }
    Value best = src ? src->items[0] : args[0], best_key = best;
    if (GET_TYPE(key) != VAL_NONE) { best_key = call_value(key, 1, &best); if (has_exception) return value_none(); }
    for (int i = 1; i < (src ? src->size : n); i++) {
        Value v = src ? src->items[i] : args[i], k = v;
        if (GET_TYPE(key) != VAL_NONE) { k = call_value(key, 1, &v); if (has_exception) return value_none(); }
        if (!glow_values_comparable(k, best_key)) {
            snprintf(m, sizeof(m), "%s() cannot compare %s and %s", name, glow_type_name(best_key), glow_type_name(k));
            return raise(m);
        }
        if (glow_value_cmp(k, best_key) * want > 0) { best = v; best_key = k; }
    }
    return best;
}
Value core_min(int argc, Value *args) { return extreme(argc, args, -1, "min"); }
Value core_max(int argc, Value *args) { return extreme(argc, args, 1, "max"); }

static Value whole_sum(Value total, int64_t isum) {
    if (total == value_int(0) && isum >= -9007199254740992LL && isum <= 9007199254740992LL) return value_from_double((double)isum);
    return jit_int_add(total, value_bigint(bigint_from_int64(isum)));
}
static Value core_sum(int argc, Value *args) {
    Value as_list;
    if (argc >= 1 && is_set(args[0])) { as_list = glow_set_to_list(args[0]); args = &as_list; }
    else if (argc >= 1 && is_buffer(args[0])) return glow_buffer_sum(AS_BUFFER(args[0]));
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return raise("sum() needs a list");
    List *l = AS_LIST(args[0]);
    /* Whole numbers add up exactly, as with +: the small ones in isum, the
       others in total. From the first number with a fraction on, in fsum. */
    int whole = 1; int64_t isum = 0; double fsum = 0; Value total = value_int(0);
    for (int i = 0; i < l->size; i++) {
        Value v = l->items[i];
        if (!is_num(v)) return raise("sum() needs a list of numbers");
        if (whole) {
            int64_t x;
            double d;
            if (GET_TYPE(v) == VAL_INT) x = AS_INT(v);
            else if (is_bigint(v)) { total = jit_int_add(total, v); continue; }
            else if (d = val_to_double(v), d == floor(d) && fabs(d) <= 9007199254740992.0) x = (int64_t)d;
            else { whole = 0; fsum = val_to_double(whole_sum(total, isum)) + d; continue; }
            isum += x;   /* x is under 2^54, so this cannot overflow */
            if (isum > INT64_MAX / 2 || isum < INT64_MIN / 2) { total = whole_sum(total, isum); isum = 0; }
            continue;
        }
        fsum += val_to_double(v);
    }
    return whole ? whole_sum(total, isum) : value_from_double(fsum);
}

/* items.in_order(key, descending), sorted(items, key, descending): a new sorted list. */
static Value core_sorted(int argc, Value *args) {
    if (argc >= 1 && is_set(args[0])) {
        /* sorted(a_set): a list of its items. */
        Value copy = glow_set_to_list(args[0]);
        Value key = argc >= 2 ? args[1] : value_none();
        if (!sort_list(AS_LIST(copy), key, argc >= 3 && value_truthy(args[2]))) return value_none();
        return copy;
    }
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return raise("sorted() needs a list");
    Value copy = list_value_copy(AS_LIST(args[0]));
    Value key = argc >= 2 ? args[1] : value_none();
    int desc = argc >= 3 && value_truthy(args[2]);
    if (!sort_list(AS_LIST(copy), key, desc)) return value_none();
    return copy;
}

static Value core_reversed(int argc, Value *args) {
    if (argc < 1) return raise("reversed() needs a list or string");
    if (GET_TYPE(args[0]) == VAL_STRING) {
        size_t n = rope_length(args[0]);
        const char *s = AS_STRING(args[0]);
        char *out;
        Value r = value_string_alloc(n, &out);
        if (!out) return r;
        for (size_t i = 0, next; i < n; i = next) {   /* whole characters, not bytes */
            next = glow_utf8_step(s, i, n);
            memcpy(out + n - next, s + i, next - i);
        }
        return r;
    }
    if (GET_TYPE(args[0]) != VAL_LIST) return raise("reversed() needs a list or string");
    List *src = AS_LIST(args[0]);
    List *l = list_new(src->size > 0 ? src->size : 1);
    Value v = value_list(l);
    for (int i = src->size - 1; i >= 0; i--) list_push(l, src->items[i]);
    return v;
}

/* ---- random numbers: xoshiro256** (Blackman and Vigna), seeded from the
   clock and the process unless random_seed(n) asks for a repeatable
   sequence. Not for secrets: use crypto.random_bytes for those. Each
   interpreter has its own state (GlowVM.rng), so a worker's numbers do not
   depend on the program's. ---- */

static uint64_t splitmix64(uint64_t *x) {
    uint64_t z = (*x += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

static void rng_seed(uint64_t seed) {
    for (int i = 0; i < 4; i++) glow_vm->rng[i] = splitmix64(&seed);
    glow_vm->rng_seeded = 1;
}

static uint64_t rng_next(void) {
    if (!glow_vm->rng_seeded) {
        struct timespec ts;
        timespec_get(&ts, TIME_UTC);
        rng_seed((uint64_t)ts.tv_sec * 1000000007ULL ^ (uint64_t)ts.tv_nsec ^ (uint64_t)(uintptr_t)&ts);
    }
    uint64_t *s = glow_vm->rng;
    uint64_t r = s[1] * 5;
    r = ((r << 7) | (r >> 57)) * 9;
    uint64_t t = s[1] << 17;
    s[2] ^= s[0]; s[3] ^= s[1]; s[1] ^= s[2]; s[0] ^= s[3];
    s[2] ^= t;
    s[3] = (s[3] << 45) | (s[3] >> 19);
    return r;
}

/* random(): a float in [0, 1). */
static Value core_random(int argc, Value *args) {
    (void)argc; (void)args;
    return value_float((double)(rng_next() >> 11) * (1.0 / 9007199254740992.0));
}

/* random_int(lo, hi): a whole number from lo to hi, both included. */
static Value core_random_int(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[0]) != VAL_INT || GET_TYPE(args[1]) != VAL_INT) return raise("random_int(lo, hi) needs two whole numbers");
    int64_t lo = AS_INT(args[0]), hi = AS_INT(args[1]);
    if (hi < lo) return raise("random_int(lo, hi): hi is smaller than lo");
    uint64_t span = (uint64_t)(hi - lo) + 1;
    /* Rejection sampling, so every value is equally likely. */
    uint64_t limit = UINT64_MAX - UINT64_MAX % span, x;
    do x = rng_next(); while (x >= limit);
    return value_int(lo + (int64_t)(x % span));
}

/* random_seed(n): restart the sequence, so a program can repeat its run. */
static Value core_random_seed(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT) return raise("random_seed(n) needs a whole number");
    rng_seed((uint64_t)AS_INT(args[0]));
    return value_none();
}

/* chr(code): the character with that Unicode code point, as UTF-8 text
   (chr(27) is the escape character terminals use for colors). */
Value core_chr(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_INT) return raise("chr() needs a whole number");
    int64_t c = AS_INT(args[0]);
    if (c < 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return raise("chr(): not a Unicode code point");
    char b[5] = { 0 };
    if (c < 0x80) b[0] = (char)c;
    else if (c < 0x800) { b[0] = (char)(0xC0 | (c >> 6)); b[1] = (char)(0x80 | (c & 0x3F)); }
    else if (c < 0x10000) { b[0] = (char)(0xE0 | (c >> 12)); b[1] = (char)(0x80 | ((c >> 6) & 0x3F)); b[2] = (char)(0x80 | (c & 0x3F)); }
    else { b[0] = (char)(0xF0 | (c >> 18)); b[1] = (char)(0x80 | ((c >> 12) & 0x3F)); b[2] = (char)(0x80 | ((c >> 6) & 0x3F)); b[3] = (char)(0x80 | (c & 0x3F)); }
    if (c == 0) return value_string_copy("");   /* text cannot hold a NUL */
    return value_char(b, strlen(b));
}

/* ord(text): the code point of the first character of text (UTF-8). */
Value core_ord(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_STRING) return raise("ord() needs a string");
    const unsigned char *s = (const unsigned char*)AS_STRING(args[0]);
    if (rope_length(args[0]) == 0) return raise("an empty string has no character code");
    int n = s[0] < 0x80 ? 1 : (s[0] >> 5) == 6 ? 2 : (s[0] >> 4) == 14 ? 3 : (s[0] >> 3) == 30 ? 4 : 0;
    if (!n) return value_int(s[0]);
    int64_t c = n == 1 ? s[0] : n == 2 ? (s[0] & 0x1F) : n == 3 ? (s[0] & 0x0F) : (s[0] & 0x07);
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) return value_int(s[0]);   /* not valid UTF-8: the byte */
        c = (c << 6) | (s[i] & 0x3F);
    }
    return value_int(c);
}

Value core_float(int argc, Value *args) {
    if (argc < 1) return value_float(0.0);
    Value v = args[0];
    if (is_num(v)) return value_float(val_to_double(v));
    if (GET_TYPE(v) == VAL_BOOL) return value_float(AS_BOOL(v) ? 1.0 : 0.0);
    if (GET_TYPE(v) == VAL_STRING) {
        const char *s = AS_STRING(v);
        char *end;
        double d = strtod(s, &end);
        while (*end && isspace((unsigned char)*end)) end++;
        if (end == s || *end) { char m[160]; snprintf(m, sizeof(m), "Cannot convert \"%.100s\" to a number", s); return raise(m); }
        return value_float(d);
    }
    return raise("float() needs a number or a string");
}

static Value core_bool(int argc, Value *args) {
    return value_bool(argc >= 1 && value_truthy(args[0]));
}

/* ---- string methods ---- */

/* upper()/lower(): Unicode case mapping (src/unicode_case.h, generated
   from the Unicode database), including mappings to several characters
   such as German sharp s to "SS". Pure ASCII text, the common case,
   needs no decoding. */
size_t glow_utf8_put(char *out, int32_t c) {
    if (c < 0x80) { out[0] = (char)c; return 1; }
    if (c < 0x800) { out[0] = (char)(0xC0 | (c >> 6)); out[1] = (char)(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) { out[0] = (char)(0xE0 | (c >> 12)); out[1] = (char)(0x80 | ((c >> 6) & 0x3F)); out[2] = (char)(0x80 | (c & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (c >> 18)); out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F)); out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* For ASCII bytes the additions cannot carry between bytes. The top
   bit differs exactly inside the letter range. Flip bit 5 there. */
static inline uint64_t ascii_case_mask(uint64_t w, uint64_t start, uint64_t end) {
    return ((w + start) & ~(w + end) & 0x8080808080808080ULL) >> 2;
}

static GLOW_NOINLINE Value unicode_case_text(const unsigned char *src, size_t n, int upper,
                                             uint64_t start, uint64_t end) {
    unsigned char lo = upper ? 'a' : 'A', hi = upper ? 'z' : 'Z';
    const uint64_t high = 0x8080808080808080ULL;
    /* A character's mapping is at most three characters of four bytes. */
    char local[256];
    size_t capacity = n * 3 + 16;
    char *buf = capacity <= sizeof(local) ? local : malloc(capacity);
    if (!buf) return raise("out of memory");
    size_t len = 0;
    for (size_t i = 0; i < n; ) {
        unsigned char c = src[i];
        if (c < 0x80) {
            if (n - i >= 8) {
                uint64_t w;
                memcpy(&w, src + i, 8);
                if (!(w & high)) {
                    w ^= ascii_case_mask(w, start, end);
                    memcpy(buf + len, &w, 8);
                    i += 8;
                    len += 8;
                    continue;
                }
            }
            buf[len++] = (char)(c >= lo && c <= hi ? c ^ 0x20 : c);
            i++;
            continue;
        }
        size_t next = glow_utf8_step((const char*)src, i, n);
        if (next == i + 1) { buf[len++] = (char)c; i++; continue; }   /* not UTF-8: kept as is */
        int32_t cp = c >= 0xF0 ? (c & 0x07) : c >= 0xE0 ? (c & 0x0F) : (c & 0x1F);
        for (size_t k = i + 1; k < next; k++) cp = (cp << 6) | (src[k] & 0x3F);
        const char *multi;
        int32_t m = unicode_case_map(upper, cp, &multi);
        if (multi) { size_t ml = strlen(multi); memcpy(buf + len, multi, ml); len += ml; }
        else len += glow_utf8_put(buf + len, m);
        i = next;
    }
    Value r = value_string_copy_len(buf, len);
    if (buf != local) free(buf);
    return r;
}

static Value str_case(Value s, int upper) {
    size_t n = rope_length(s);
    const unsigned char *src = (const unsigned char*)AS_STRING(s);
    unsigned char lo = upper ? 'a' : 'A', hi = upper ? 'z' : 'Z';
    size_t i = 0;
    const uint64_t ones = 0x0101010101010101ULL;
    const uint64_t high = ones * 0x80;
    const uint64_t start = ones * (0x80 - lo), end = ones * (0x80 - hi - 1);

    /* Test two words at a time. Any high byte sends the whole string
       through Unicode mapping, even if no ASCII letter changes. */
    uint64_t change = 0;
    for (; i + 16 <= n; i += 16) {
        uint64_t words[2];
        memcpy(words, src + i, 16);
        if ((words[0] | words[1]) & high) return unicode_case_text(src, n, upper, start, end);
        for (int k = 0; k < 2; k++) {
            change |= ascii_case_mask(words[k], start, end);
        }
    }
    uint64_t last = 0;
    if (i + 8 <= n) {
        memcpy(&last, src + i, 8);
        if (last & high) return unicode_case_text(src, n, upper, start, end);
        uint64_t mask = ascii_case_mask(last, start, end);
        change |= mask;
        last ^= mask;
        i += 8;
    }
    int changed = change != 0;
    for (; i < n; i++) {
        unsigned char c = src[i];
        if (c >= 0x80) return unicode_case_text(src, n, upper, start, end);
        changed |= c >= lo && c <= hi;
    }
    if (!changed) {
        if (n) glow_str_mark_ascii(s);
        return s;
    }
    char *out;
    Value r = value_string_alloc(n, &out);
    if (!out) return r;
    src = (const unsigned char*)AS_STRING(s);
    i = 0;
    for (; i + 16 <= n; i += 16) {
        uint64_t words[2];
        memcpy(words, src + i, 16);
        for (int k = 0; k < 2; k++) {
            uint64_t w = words[k];
            words[k] ^= ascii_case_mask(w, start, end);
        }
        memcpy(out + i, words, 16);
    }
    if (i + 8 <= n) {
        memcpy(out + i, &last, 8);
        i += 8;
    }
    for (; i < n; i++) {
        unsigned char c = src[i];
        out[i] = (char)(c >= lo && c <= hi ? c ^ 0x20 : c);
    }
    glow_str_mark_ascii(r);
    return r;
}
/* text.byte_len(): the size in bytes (UTF-8), for protocols and files;
   len(text) counts characters. */
static Value s_byte_len(int argc, Value *args) { (void)argc; return value_int((int64_t)rope_length(args[0])); }
/* text.bytes(): its UTF-8 bytes as a list of numbers 0-255. */
static Value s_bytes(int argc, Value *args) {
    (void)argc;
    size_t n = rope_length(args[0]);
    List *l = list_new((int)n);
    const unsigned char *p = (const unsigned char*)AS_STRING(args[0]);
    for (size_t i = 0; i < n; i++) list_push(l, value_int(p[i]));
    return value_list(l);
}
static Value s_upper(int argc, Value *args) { (void)argc; return str_case(args[0], 1); }
static Value s_lower(int argc, Value *args) { (void)argc; return str_case(args[0], 0); }

/* What isspace() says in the C locale, without its call for each character. */
static inline int is_space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

static Value trim_impl(Value s, int left, int right) {
    const char *p = AS_STRING(s);
    size_t n = rope_length(s), a = 0, b = n;
    if (left) while (a < b && is_space(p[a])) a++;
    if (right) while (b > a && is_space(p[b - 1])) b--;
    if (b - a == n && n) return s;   /* a text never changes */
    char *out;
    Value r = value_string_alloc(b - a, &out);
    if (!out) return r;
    memcpy(out, AS_STRING(s) + a, b - a);
    return r;
}
/* trim(chars): remove any of the characters in chars (whole UTF-8
   characters) from the ends, instead of whitespace. */
static int char_in_set(const char *p, size_t clen, const char *set, size_t setlen) {
    for (size_t i = 0; i < setlen; ) {
        size_t n = 1;
        while (i + n < setlen && ((unsigned char)set[i + n] & 0xC0) == 0x80) n++;
        if (n == clen && memcmp(set + i, p, n) == 0) return 1;
        i += n;
    }
    return 0;
}
static Value trim_chars(Value s, Value chars, int left, int right) {
    if (GET_TYPE(chars) != VAL_STRING) return raise("trim(chars): chars must be text");
    const char *p = AS_STRING(s), *set = (chars & MASK_PAYLOAD) ? AS_STRING(chars) : "";
    size_t n = rope_length(s), setlen = rope_length(chars), a = 0, b = n;
    while (left && a < b) {
        size_t c = 1;
        while (a + c < b && ((unsigned char)p[a + c] & 0xC0) == 0x80) c++;
        if (!char_in_set(p + a, c, set, setlen)) break;
        a += c;
    }
    while (right && b > a) {
        size_t c = 1;
        while (b - c > a && ((unsigned char)p[b - c] & 0xC0) == 0x80) c++;
        if (!char_in_set(p + b - c, c, set, setlen)) break;
        b -= c;
    }
    char *out;
    Value r = value_string_alloc(b - a, &out);
    if (!out) return r;
    memcpy(out, p + a, b - a);
    return r;
}
static Value s_trim(int argc, Value *args) { return argc > 1 && GET_TYPE(args[1]) != VAL_NONE ? trim_chars(args[0], args[1], 1, 1) : trim_impl(args[0], 1, 1); }
static Value s_trim_start(int argc, Value *args) { return argc > 1 && GET_TYPE(args[1]) != VAL_NONE ? trim_chars(args[0], args[1], 1, 0) : trim_impl(args[0], 1, 0); }
static Value s_trim_end(int argc, Value *args) { return argc > 1 && GET_TYPE(args[1]) != VAL_NONE ? trim_chars(args[0], args[1], 0, 1) : trim_impl(args[0], 0, 1); }

static Value s_starts_with(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING)) return raise("starts_with() needs a string");
    if (argc > 3) return raise("starts_with() takes a string and a start position");
    size_t n = rope_length(args[0]), m = rope_length(args[1]), from = 0;
    if (argc > 2 && GET_TYPE(args[2]) != VAL_NONE) {
        if (GET_TYPE(args[2]) != VAL_INT) return raise("starts_with() start must be a whole number");
        int64_t start = AS_INT(args[2]), len = glow_str_len(args[0]);
        if (start > len) return value_bool(0);
        if (start < 0) start = start + len > 0 ? start + len : 0;
        from = glow_str_byte_offset(args[0], start);
    }
    return value_bool(m <= n - from && memcmp(AS_STRING(args[0]) + from, AS_STRING(args[1]), m) == 0);
}
static Value s_ends_with(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING)) return raise("ends_with() needs a string");
    if (argc > 2) return raise("ends_with() takes one string");
    size_t n = rope_length(args[0]), m = rope_length(args[1]);
    return value_bool(m <= n && memcmp(AS_STRING(args[0]) + (n - m), AS_STRING(args[1]), m) == 0);
}

/* The first occurrence of needle (m > 0 bytes) in [p, end), or NULL. */
const char *glow_find_bytes(const char *p, const char *end, const char *needle, size_t m) {
    while ((size_t)(end - p) >= m) {
        p = memchr(p, needle[0], (size_t)(end - p) - m + 1);
        if (!p) return NULL;
        if (m == 1 || memcmp(p, needle, m) == 0) return p;
        p++;
    }
    return NULL;
}

/* One byte for another, from its first place on: the length stays, so nothing
   has to be counted. */
static GLOW_NOINLINE Value replace_byte(Value *args, size_t first) {
    char from = AS_STRING(args[1])[0], to = AS_STRING(args[2])[0];
    size_t n = rope_length(args[0]), i = first;
    char *out;
    Value r = value_string_alloc(n, &out);
    if (!out) return r;
    const char *s = AS_STRING(args[0]);
    memcpy(out, s, first);
    /* Eight bytes at a time: a byte of same is 0 where the text has from, and
       its place in hit becomes 0x80, then 0xFF. After 32 without a hit,
       memchr finds the next one sooner. */
    const uint64_t ones = 0x0101010101010101ULL, low = ones * 0x7F;
    const uint64_t find = ones * (unsigned char)from, change = ones * (unsigned char)(from ^ to);
    while (i + 32 <= n) {
        uint64_t any = 0;
        for (int k = 0; k < 4; k++, i += 8) {
            uint64_t w;
            memcpy(&w, s + i, 8);
            uint64_t same = w ^ find;
            uint64_t hit = ~(((same & low) + low) | same | low);
            any |= hit;
            w ^= ((hit << 1) - (hit >> 7)) & change;
            memcpy(out + i, &w, 8);
        }
        if (!any) {
            const char *next = memchr(s + i, (unsigned char)from, n - i);
            size_t gap = next ? (size_t)(next - s) - i : n - i;
            memcpy(out + i, s + i, gap);
            i += gap;
        }
    }
    for (; i < n; i++) out[i] = s[i] == from ? to : s[i];
    return r;
}

/* Replace the text at first and every later place. */
static GLOW_NOINLINE Value replace_text(Value *args, size_t first) {
    const char *s = AS_STRING(args[0]), *from = AS_STRING(args[1]);
    size_t n = rope_length(args[0]), fl = rope_length(args[1]), tl = rope_length(args[2]);
    /* Find every place first, so the result is allocated once at its final
       size. */
    int few[64], *at = few;
    size_t hits = 0, room = 64;
    for (const char *p = s + first, *end = s + n; p; p = glow_find_bytes(p + fl, end, from, fl)) {
        if (hits == room) {
            int *more = malloc(sizeof(int) * room * 2);
            if (more) memcpy(more, at, sizeof(int) * room);
            if (at != few) free(at);
            if (!more) return raise("out of memory");
            at = more;
            room *= 2;
        }
        at[hits++] = (int)(p - s);
    }
    size_t size = n - hits * fl + hits * tl;
    if (size > INT_MAX) {
        if (at != few) free(at);
        return raise("replace(): the text would be too long");
    }
    char *out;
    Value r = value_string_alloc(size, &out);
    if (!out) { if (at != few) free(at); return r; }
    s = AS_STRING(args[0]);
    const char *to = AS_STRING(args[2]);
    const char *p = s, *end = s + n;
    for (size_t h = 0; h < hits; h++) {
        const char *hit = s + at[h];
        memcpy(out, p, (size_t)(hit - p)); out += hit - p;
        memcpy(out, to, tl); out += tl;
        p = hit + fl;
    }
    memcpy(out, p, (size_t)(end - p));
    if (at != few) free(at);
    return r;
}

/* text.replace(old, new): every occurrence. */
static Value s_replace(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING) || !arg_is(argc, args, 2, VAL_STRING)) return raise("replace() needs two strings");
    const char *s = AS_STRING(args[0]);
    size_t n = rope_length(args[0]), fl = rope_length(args[1]);
    if (fl == 0 || fl > n) return args[0];
    const char *hit = glow_find_bytes(s, s + n, AS_STRING(args[1]), fl);
    if (!hit) return args[0];
    size_t first = (size_t)(hit - s);
    return fl == 1 && rope_length(args[2]) == 1 ? replace_byte(args, first) : replace_text(args, first);
}

/* After a hit, count short blocks until a gap makes memchr cheaper.
   The fixed bound lets the compiler compare several bytes at once. */
static size_t count_after_hit(const char *s, size_t n, char byte) {
    size_t count = 1;
    while (n >= 32) {
        unsigned char matches = 0;
        for (int i = 0; i < 32; i++) matches += s[i] == byte;
        count += matches;
        s += 32;
        n -= 32;
        if (!matches) {
            const char *hit = memchr(s, (unsigned char)byte, n);
            if (!hit) return count;
            n -= (size_t)(hit - s) + 1;
            s = hit + 1;
            count++;
        }
    }
    for (size_t i = 0; i < n; i++) count += s[i] == byte;
    return count;
}

static Value s_count(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING)) return raise("count() needs a string");
    const char *s = AS_STRING(args[0]); size_t n = rope_length(args[0]);
    const char *sub = AS_STRING(args[1]); size_t m = rope_length(args[1]);
    if (m == 0 || m > n) return value_from_double(0);
    /* Jump to the first candidate. Stop here on a miss for any length. */
    unsigned char first = (unsigned char)sub[0];
    const char *hit = memchr(s, first, n - m + 1);
    if (!hit) return value_from_double(0);
    if (m == 1) {
        size_t left = n - (size_t)(hit - s) - 1;
        return value_from_double((double)count_after_hit(hit + 1, left, sub[0]));
    }
    int64_t c = 0;
    do {
        size_t i = (size_t)(hit - s);
        int match = m == 2 ? hit[1] == sub[1] : memcmp(hit, sub, m) == 0;
        if (match) { c++; i += m; } else i++;
        if (i > n - m) break;
        hit = memchr(s + i, first, n - m + 1 - i);
    } while (hit);
    return value_from_double((double)c);
}

/* separator.join(list) */
static Value s_join(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[1]) != VAL_LIST) return raise("join() needs a list");
    return join_values(AS_LIST(args[1]), AS_STRING(args[0]), rope_length(args[0]));
}

static Value s_lines(int argc, Value *args) {
    (void)argc;
    Value nl = value_string_copy("\n");
    Value split_args[2] = { args[0], nl };
    Value parts = native_str_split(2, split_args);
    List *l = AS_LIST(parts);
    for (int i = 0; i < l->size; i++) {
        Value p = l->items[i];
        size_t n = rope_length(p);
        if (n && AS_STRING(p)[n - 1] == '\r') {
            l->items[i] = value_string_copy_len(AS_STRING(p), n - 1);   /* allocates: l may be old by now */
            gc_write_barrier_list(l, i);
        }
    }
    if (l->size > 0 && rope_length(l->items[l->size - 1]) == 0) l->size--;
    return parts;
}

static Value s_is_number(int argc, Value *args) {
    (void)argc;
    const char *s = AS_STRING(args[0]);
    char *end;
    strtod(s, &end);
    while (*end && isspace((unsigned char)*end)) end++;
    return value_bool(end != s && *end == '\0');
}

/* ---- list methods ---- */

static Value l_insert(int argc, Value *args) {
    if (argc < 3 || GET_TYPE(args[1]) != VAL_INT) return raise("insert() needs an index and a value");
    List *l = AS_LIST(args[0]);
    int64_t i = AS_INT(args[1]);
    if (i < 0) i += l->size;
    if (i < 0) i = 0;
    if (i > l->size) i = l->size;
    list_push(l, value_none());
    if (has_exception) return value_none();
    memmove(&l->items[i + 1], &l->items[i], sizeof(Value) * (size_t)(l->size - 1 - i));
    l->items[i] = args[2];
    gc_write_barrier_list(l, (int)i);   /* items from i on moved up one */
    return value_none();
}

/* Remove the first item equal to v; true when one was removed. */
static Value l_remove(int argc, Value *args) {
    if (argc < 2) return raise("remove() needs a value");
    List *l = AS_LIST(args[0]);
    int i = list_find(l, args[1]);
    if (i < 0) return value_bool(0);
    memmove(&l->items[i], &l->items[i + 1], sizeof(Value) * (size_t)(l->size - 1 - i));
    l->size--;
    gc_list_moved(l, i);
    return value_bool(1);
}

/* Position of the first item equal to v, or -1. */
static Value l_index(int argc, Value *args) {
    if (argc < 2) return raise("index() needs a value");
    return value_from_double((double)list_find(AS_LIST(args[0]), args[1]));
}
static Value l_count(int argc, Value *args) {
    if (argc < 2) return raise("count() needs a value");
    List *l = AS_LIST(args[0]);
    int n = 0;
    for (int i = 0; i < l->size; i++) n += val_eq(l->items[i], args[1]);
    return value_int(n);
}
static Value l_contains(int argc, Value *args) {
    if (argc < 2) return raise("contains() needs a value");
    return value_bool(list_find(AS_LIST(args[0]), args[1]) >= 0);
}
static Value l_join(int argc, Value *args) {
    int has_sep = arg_is(argc, args, 1, VAL_STRING);
    return join_values(AS_LIST(args[0]), has_sep ? AS_STRING(args[1]) : "", has_sep ? rope_length(args[1]) : 0);
}
/* list.sort(key, descending): sorts in place, returns the list. */
static Value l_sort(int argc, Value *args) {
    Value key = argc >= 2 ? args[1] : value_none();
    int desc = argc >= 3 && value_truthy(args[2]);
    if (!sort_list(AS_LIST(args[0]), key, desc)) return value_none();
    return args[0];
}
static Value l_reverse(int argc, Value *args) {
    (void)argc;
    List *l = AS_LIST(args[0]);
    for (int i = 0, j = l->size - 1; i < j; i++, j--) { Value t = l->items[i]; l->items[i] = l->items[j]; l->items[j] = t; }
    gc_list_moved(l, 0);
    return args[0];
}
static Value l_extend(int argc, Value *args) {
    if (argc < 2 || GET_TYPE(args[1]) != VAL_LIST) return raise("extend() needs a list");
    List *l = AS_LIST(args[0]), *src = AS_LIST(args[1]);
    int n = src->size;
    if (!list_reserve(l, (size_t)l->size + (size_t)n)) return value_none();
    for (int i = 0; i < n; i++) list_push(l, src->items[i]);   /* list_push runs the barrier */
    return args[0];
}
static Value l_copy(int argc, Value *args) { (void)argc; return list_value_copy(AS_LIST(args[0])); }
static Value l_clear(int argc, Value *args) { (void)argc; AS_LIST(args[0])->size = 0; return args[0]; }
static Value l_first(int argc, Value *args) {
    (void)argc; List *l = AS_LIST(args[0]);
    return l->size ? l->items[0] : raise("first() of an empty list");
}
static Value l_last(int argc, Value *args) {
    (void)argc; List *l = AS_LIST(args[0]);
    return l->size ? l->items[l->size - 1] : raise("last() of an empty list");
}
static Value l_is_empty(int argc, Value *args) { (void)argc; return value_bool(AS_LIST(args[0])->size == 0); }

/* list.map(fn), list.filter(fn), list.each(fn), list.reduce(fn, start) */
static Value l_map(int argc, Value *args) {
    if (argc < 2) return raise("map() needs a function");
    List *src = AS_LIST(args[0]);
    List *out = list_new(src->size > 0 ? src->size : 1);
    Value out_v = value_list(out);
    if (!out->items) return out_v;
    for (int i = 0; i < src->size; i++) {
        Value r = call_value(args[1], 1, &src->items[i]);
        if (has_exception) return value_none();
        list_push(out, r);
    }
    return out_v;
}
static Value l_filter(int argc, Value *args) {
    if (argc < 2) return raise("filter() needs a function");
    List *src = AS_LIST(args[0]);
    List *out = list_new(4);
    Value out_v = value_list(out);
    for (int i = 0; i < src->size; i++) {
        Value item = src->items[i];
        Value r = call_value(args[1], 1, &item);
        if (has_exception) return value_none();
        if (value_truthy(r)) list_push(out, item);
        if (has_exception) return value_none();
    }
    return out_v;
}
static Value l_each(int argc, Value *args) {
    if (argc < 2) return raise("each() needs a function");
    List *src = AS_LIST(args[0]);
    for (int i = 0; i < src->size; i++) {
        call_value(args[1], 1, &src->items[i]);
        if (has_exception) return value_none();
    }
    return args[0];
}
static Value l_reduce(int argc, Value *args) {
    if (argc < 2) return raise("reduce() needs a function");
    List *src = AS_LIST(args[0]);
    int i = 0;
    Value acc;
    if (argc >= 3) acc = args[2];
    else if (src->size) acc = src->items[i++];
    else return raise("reduce() of an empty list with no start value");
    for (; i < src->size; i++) {
        Value pair[2] = { acc, src->items[i] };
        acc = call_value(args[1], 2, pair);
        if (has_exception) return value_none();
    }
    return acc;
}

/* ---- dict methods ---- */

/* dict.get(key, default) */
static Value d_get(int argc, Value *args) {
    if (argc < 2) return raise("get() needs a key");
    Dict *d = AS_DICT(args[0]);
    int i = dict_get_idx_v(d, args[1]);
    if (i >= 0) return d->values[i];
    return argc >= 3 ? args[2] : value_none();
}
/* dict.get_or_add(key, value): the value under key, stored first when the
   key is missing. */
static Value d_get_or_add(int argc, Value *args) {
    if (argc < 2) return raise("get_or_add() needs a key");
    Dict *d = AS_DICT(args[0]);
    int i = dict_get_idx_v(d, args[1]);
    if (i >= 0) return d->values[i];
    if (has_exception) return value_none();   /* not a key */
    Value v = argc >= 3 ? args[2] : value_none();
    glow_dict_store(d, args[1], v);
    return v;
}
static Value d_items(int argc, Value *args) {
    extern Value glow_native_pairs(int argc, Value *args);
    (void)argc;
    return glow_native_pairs(1, args);
}
static Value d_copy(int argc, Value *args) {
    (void)argc;
    return value_dict(dict_copied(AS_DICT(args[0])));
}
static Value d_is_empty(int argc, Value *args) { (void)argc; return value_bool(AS_DICT(args[0])->size == 0); }

/* ---- sets ---- */

/* The hash of x as an item of a set, 0 for a value a set cannot hold (a list,
   dict or set, which can change). Equal values get the same hash: 1, 1.0 and a
   big int of the same value. */
static int set_hash(Value x, uint32_t *hash) {
    int64_t n;
    int t = GET_TYPE(x);
    if (t == VAL_STRING) { *hash = glow_string_key_hash(x); return 1; }
    if (glow_exact_int64(x, &n)) { *hash = glow_key_hash((const char*)&n, sizeof n); return 1; }
    if (t == VAL_FLOAT && isfinite(AS_FLOAT(x)) && AS_FLOAT(x) == floor(AS_FLOAT(x))) x = value_bigint(glow_to_bigint(x));
    if (is_bigint(x)) {
        BigInt *b = AS_BIGINT(x);
        *hash = glow_key_hash((const char*)b->limbs, (size_t)b->nlimbs * sizeof *b->limbs);
        return 1;
    }
    if (t == VAL_LIST || t == VAL_DICT || is_set(x) || (t == VAL_OBJECT && !(x & MASK_PAYLOAD))) return 0;
    *hash = glow_key_hash((const char*)&x, sizeof x);   /* a fraction, true/false, none; objects: one per object, as == does */
    return 1;
}
/* Are two values with the same hash the same item? Unlike with ==, true is not
   1 and nan is nan. */
static int set_same(Value a, Value b) {
    if (a == b) return 1;
    int t = GET_TYPE(a), u = GET_TYPE(b);
    if (t == VAL_STRING && u == VAL_STRING) {
        size_t n = rope_length(a);
        return n == rope_length(b) && (!n || memcmp(AS_STRING(a), AS_STRING(b), n) == 0);
    }
    if (a == CANON_NAN || b == CANON_NAN) return 0;
    return (t == VAL_INT || t == VAL_FLOAT || is_bigint(a)) && (u == VAL_INT || u == VAL_FLOAT || is_bigint(b)) && glow_value_cmp(a, b) == 0;
}
/* The slot of the index that holds x, or -1. */
static int set_find(const GlowSet *s, Value x, uint32_t hash) {
    if (!s->size) return -1;
    uint32_t mask = (uint32_t)s->capacity * 2 - 1;
    for (uint32_t i = hash & mask; s->index[i] != DICT_EMPTY; i = (i + 1) & mask) {
        int32_t e = s->index[i];
        if (e >= 0 && s->entries[e].hash == hash && set_same(s->entries[e].item, x)) return (int)i;
    }
    return -1;
}
/* A new block for s with room for capacity items and those of from, s itself or
   any set while s is empty: without the removed ones, in the same order.
   0, with an error raised and s as it was, without memory for it (see list_grow). */
static int set_fill(GlowSet *s, const GlowSet *from, int capacity) {
    if (has_exception) return 0;
    size_t bytes = (size_t)capacity * (sizeof(SetEntry) + 2 * sizeof(int32_t));
    SetEntry *entries = malloc(bytes);
    if (!entries && gc_make_room()) entries = malloc(bytes);
    if (!entries) { glow_no_memory(); return 0; }
    int32_t *index = (int32_t*)(entries + capacity);
    memset(index, 0xff, (size_t)capacity * 2 * sizeof(int32_t));   /* DICT_EMPTY */
    uint32_t mask = (uint32_t)capacity * 2 - 1;
    int n = 0;
    for (int e = 0; (e = glow_set_next(from, e)) >= 0; e++) {
        uint32_t i = from->entries[e].hash & mask;
        while (index[i] >= 0) i = (i + 1) & mask;
        index[i] = n;
        entries[n++] = from->entries[e];
    }
    free(s->entries);
    s->entries = entries; s->index = index;
    s->size = s->used = n; s->capacity = capacity;
    gc_note_external_storage(&s->obj);
    glow_heap->allocated += bytes;   /* so that a loop that makes many starts a collection */
    return 1;
}
/* Adds x, which s does not have. */
static void set_append(GlowSet *s, Value x, uint32_t hash) {
    if (s->used == s->capacity && !set_fill(s, s, s->capacity ? s->capacity << (s->size >= s->capacity / 2) : 8)) return;
    gc_write_barrier(&s->obj, x);
    uint32_t mask = (uint32_t)s->capacity * 2 - 1, i = hash & mask;
    while (s->index[i] >= 0) i = (i + 1) & mask;
    s->index[i] = s->used;
    s->entries[s->used++] = (SetEntry){ x, hash, 1 };
    s->size++;
}
static void set_insert(GlowSet *s, Value x, uint32_t hash) {
    if (set_find(s, x, hash) < 0) set_append(s, x, hash);
}
/* Adds the items of from. */
static void set_join(GlowSet *s, const GlowSet *from) {
    if (!from->size) return;
    if (!s->used) {
        int capacity = 8;
        while (capacity < from->size) capacity *= 2;
        set_fill(s, from, capacity);
        return;
    }
    for (int i = 0; (i = glow_set_next(from, i)) >= 0; i++) set_insert(s, from->entries[i].item, from->entries[i].hash);
}

Value glow_set_new(void) {
    GlowSet *s = (GlowSet*)gc_alloc(sizeof(GlowSet), OBJ_SET);
    s->size = s->used = s->capacity = 0;
    s->entries = NULL; s->index = NULL;
    return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)s);
}
int glow_set_add(Value s, Value x) {
    uint32_t hash;
    if (!set_hash(x, &hash)) {
        char msg[160];
        snprintf(msg, sizeof msg, "A set cannot hold a %s (a value that can change); use numbers, text, true/false, none or objects", glow_type_name(x));
        raise(msg);
        return 0;
    }
    set_insert(AS_SET(s), x, hash);
    return !has_exception;
}
int glow_set_has(Value s, Value x) {
    uint32_t hash;
    return set_hash(x, &hash) && set_find(AS_SET(s), x, hash) >= 0;
}
static int set_remove(Value v, Value x) {
    GlowSet *s = AS_SET(v);
    uint32_t hash;
    int i = set_hash(x, &hash) ? set_find(s, x, hash) : -1;
    if (i < 0) return 0;
    s->entries[s->index[i]] = (SetEntry){ value_none(), 0, 0 };
    s->index[i] = DICT_REMOVED;
    s->size--;
    return 1;
}
int glow_set_size(Value s) { return AS_SET(s)->size; }

/* The items, in the order they were added. */
Value glow_set_to_list(Value v) {
    GlowSet *s = AS_SET(v);
    List *l = list_new(s->size > 0 ? s->size : 1);
    Value lv = value_list(l);
    for (int i = 0; (i = glow_set_next(s, i)) >= 0; i++) list_push(l, s->entries[i].item);
    return lv;
}
int glow_set_eq(Value a, Value b) {
    GlowSet *s = AS_SET(a), *u = AS_SET(b);
    if (s->size != u->size) return 0;
    for (int i = 0; (i = glow_set_next(s, i)) >= 0; i++)
        if (set_find(u, s->entries[i].item, s->entries[i].hash) < 0) return 0;
    return 1;
}
/* a | b, a & b, a - b, a ^ b: a new set, items in a's order, then b's. */
Value glow_set_op(Value a, Value b, char op) {
    Value out = glow_set_new();
    GlowSet *s = AS_SET(a), *u = AS_SET(b), *o = AS_SET(out);
    if (op == '|') { set_join(o, s); set_join(o, u); return out; }
    for (int i = 0; (i = glow_set_next(s, i)) >= 0; i++) {
        SetEntry e = s->entries[i];
        if ((set_find(u, e.item, e.hash) >= 0) == (op == '&')) set_append(o, e.item, e.hash);
    }
    if (op == '^') {
        for (int i = 0; (i = glow_set_next(u, i)) >= 0; i++) {
            SetEntry e = u->entries[i];
            if (set_find(s, e.item, e.hash) < 0) set_append(o, e.item, e.hash);
        }
    }
    return out;
}

/* Items from a list, a string (its characters), a set or a dict (its keys). */
static int set_add_all(Value s, Value src) {
    if (GET_TYPE(src) == VAL_LIST) {
        List *l = AS_LIST(src);
        for (int i = 0; i < l->size; i++) if (!glow_set_add(s, l->items[i])) return 0;
        return 1;
    }
    if (GET_TYPE(src) == VAL_STRING) {
        const char *p = (src & MASK_PAYLOAD) ? AS_STRING(src) : "";
        size_t len = (src & MASK_PAYLOAD) ? rope_length(src) : 0;
        for (size_t k = 0; k < len; ) {
            size_t next = glow_utf8_step(p, k, len);
            if (!glow_set_add(s, value_char(p + k, next - k))) return 0;
            k = next;
        }
        return 1;
    }
    if (is_set(src)) { set_join(AS_SET(s), AS_SET(src)); return !has_exception; }
    if (GET_TYPE(src) == VAL_DICT) {
        Value a[1] = { src };
        return set_add_all(s, native_dict_keys(1, a));
    }
    char msg[120];
    snprintf(msg, sizeof msg, "set() needs a list, string, set or dict, not a %s", glow_type_name(src));
    raise(msg);
    return 0;
}
/* set() or set(items) */
static Value core_set(int argc, Value *args) {
    Value s = glow_set_new();
    if (argc >= 1 && GET_TYPE(args[0]) != VAL_NONE && !set_add_all(s, args[0])) return value_none();
    return s;
}
/* {a, b, ...items}: the parser makes __glow_set_from(list). */
static Value core_set_from(int argc, Value *args) {
    Value s = glow_set_new();
    if (argc >= 1 && !set_add_all(s, args[0])) return value_none();
    return s;
}
/* {k: v for each x in xs}: the parser makes __glow_dict_from_pairs([[k, v], ...]). */
static Value core_dict_from_pairs(int argc, Value *args) {
    if (argc < 1 || GET_TYPE(args[0]) != VAL_LIST) return raise("dict comprehension: bad call");
    List *l = AS_LIST(args[0]);
    Value out = value_dict(dict_new(l->size > 4 ? l->size * 2 : 8));
    for (int i = 0; i < l->size; i++) {
        if (GET_TYPE(l->items[i]) != VAL_LIST || AS_LIST(l->items[i])->size != 2) return raise("dict comprehension: bad call");
        List *pair = AS_LIST(l->items[i]);
        if (!glow_dict_store(AS_DICT(out), pair->items[0], pair->items[1])) return value_none();
    }
    return out;
}

static Value set_m_add(int argc, Value *args) {
    for (int i = 1; i < argc; i++) if (!glow_set_add(args[0], args[i])) return value_none();
    return value_none();
}
static Value set_m_remove(int argc, Value *args) {
    if (argc < 2) return raise("remove() needs an item");
    if (!set_remove(args[0], args[1])) {
        char *t = value_to_new_cstring(args[1]);
        char msg[200];
        snprintf(msg, sizeof msg, "remove(): %.120s is not in the set", t);
        free(t);
        return raise(msg);
    }
    return value_none();
}
/* add_all(items, ...): items as set() takes them */
static Value set_m_add_all(int argc, Value *args) {
    for (int i = 1; i < argc; i++) if (!set_add_all(args[0], args[i])) break;
    return value_none();
}
static Value set_m_discard(int argc, Value *args) { if (argc >= 2) set_remove(args[0], args[1]); return value_none(); }
static Value set_m_has(int argc, Value *args) { return value_bool(argc >= 2 && glow_set_has(args[0], args[1])); }
/* The set given to a method, made from a list and the like if need be; none
   with an error raised when it cannot be. */
static Value set_other(int argc, Value *args, const char *name) {
    if (argc < 2) { char msg[80]; snprintf(msg, sizeof msg, "%s() needs another set", name); return raise(msg); }
    if (is_set(args[1])) return args[1];
    Value other = glow_set_new();
    return set_add_all(other, args[1]) ? other : value_none();
}
static Value set_binary(int argc, Value *args, char op, const char *name) {
    Value other = set_other(argc, args, name);
    return is_set(other) ? glow_set_op(args[0], other, op) : other;
}
static Value set_m_union(int argc, Value *args) { return set_binary(argc, args, '|', "union"); }
static Value set_m_intersection(int argc, Value *args) { return set_binary(argc, args, '&', "intersection"); }
static Value set_m_difference(int argc, Value *args) { return set_binary(argc, args, '-', "difference"); }
static Value set_m_symmetric(int argc, Value *args) { return set_binary(argc, args, '^', "symmetric_difference"); }
static Value set_m_is_subset(int argc, Value *args) {
    Value other = set_other(argc, args, "is_subset");
    return is_set(other) ? value_bool(glow_set_size(glow_set_op(args[0], other, '-')) == 0) : other;
}
static Value set_m_is_superset(int argc, Value *args) {
    Value other = set_other(argc, args, "is_superset");
    return is_set(other) ? value_bool(glow_set_size(glow_set_op(other, args[0], '-')) == 0) : other;
}
static Value set_m_is_disjoint(int argc, Value *args) {
    Value other = set_other(argc, args, "is_disjoint");
    return is_set(other) ? value_bool(glow_set_size(glow_set_op(args[0], other, '&')) == 0) : other;
}
static Value set_m_copy(int argc, Value *args) {
    (void)argc;
    Value out = glow_set_new();
    set_join(AS_SET(out), AS_SET(args[0]));
    return out;
}
static Value set_m_clear(int argc, Value *args) {
    (void)argc;
    GlowSet *s = AS_SET(args[0]);
    free(s->entries);
    s->entries = NULL; s->index = NULL;
    s->size = s->used = s->capacity = 0;
    return value_none();
}
static Value set_m_to_list(int argc, Value *args) { (void)argc; return glow_set_to_list(args[0]); }
static Value set_m_len(int argc, Value *args) { (void)argc; return value_int(glow_set_size(args[0])); }
static Value set_m_is_empty(int argc, Value *args) { (void)argc; return value_bool(glow_set_size(args[0]) == 0); }

/* ---- method table ---- */

/* ---- pad_start / pad_end, remove_prefix / remove_suffix, capitalize /
   title. Widths count characters (code points), not bytes. */
static Value pad_impl(int argc, Value *args, int at_start, const char *name) {
    char msg[96];
    if (argc < 2 || !IS_INT(args[1])) { snprintf(msg, sizeof msg, "%s(width, fill) needs a whole-number width", name); return raise(msg); }
    const char *fill = " ";
    size_t fl = 1;
    if (argc > 2 && GET_TYPE(args[2]) != VAL_NONE) {
        if (GET_TYPE(args[2]) != VAL_STRING || glow_str_len(args[2]) != 1) {
            snprintf(msg, sizeof msg, "%s(width, fill): fill must be one character", name);
            return raise(msg);
        }
        fill = AS_STRING(args[2]);
        fl = rope_length(args[2]);
    }
    const char *s = AS_STRING(args[0]);
    size_t n = rope_length(args[0]);
    int64_t width = AS_INT(args[1]), have = glow_str_len(args[0]);
    if (width <= have) return args[0];
    if (width > 100000000) return raise("pad: the width is too large");
    size_t add = (size_t)(width - have);
    char *out;
    Value r = value_string_alloc(n + add * fl, &out);
    if (!out) return r;
    char *o = out;
    if (!at_start) { memcpy(o, s, n); o += n; }
    for (size_t i = 0; i < add; i++) { memcpy(o, fill, fl); o += fl; }
    if (at_start) memcpy(o, s, n);
    return r;
}
static Value s_pad_start(int argc, Value *args) { return pad_impl(argc, args, 1, "pad_start"); }
static Value s_pad_end(int argc, Value *args) { return pad_impl(argc, args, 0, "pad_end"); }

/* text.find_last(x): the position (in characters) of the last x, or -1. */
static Value s_find_last(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING)) return raise("find_last() needs a string");
    const char *s = AS_STRING(args[0]), *x = AS_STRING(args[1]);
    size_t n = rope_length(args[0]), m = rope_length(args[1]);
    if (m > n) return value_int(-1);
    for (size_t i = n - m + 1; i-- > 0; )
        if (memcmp(s + i, x, m) == 0) return value_int(glow_str_char_index(args[0], i));
    return value_int(-1);
}
/* text.cut_at(sep): [before, sep, after] at the first sep, or
   [text, "", ""] without one. */
static Value s_cut_at(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING) || rope_length(args[1]) == 0) return raise("cut_at() needs a separator that is not empty");
    List *l = list_new(3);
    Value r = value_list(l);
    int64_t at = glow_text_find(args[0], args[1], 0);
    if (at < 0) {
        list_push(l, args[0]);
        list_push(l, value_string_copy(""));
        list_push(l, value_string_copy(""));
        return r;
    }
    size_t end = (size_t)at + rope_length(args[1]);
    list_push(l, value_string_copy_len(AS_STRING(args[0]), (size_t)at));
    list_push(l, args[1]);
    list_push(l, value_string_copy_len(AS_STRING(args[0]) + end, rope_length(args[0]) - end));
    return r;
}
static Value s_remove_prefix(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING)) return raise("remove_prefix() needs a string");
    size_t n = rope_length(args[0]), m = rope_length(args[1]);
    if (m == 0 || m > n || memcmp(AS_STRING(args[0]), AS_STRING(args[1]), m) != 0) return args[0];
    char *out;
    Value r = value_string_alloc(n - m, &out);
    if (!out) return r;
    memcpy(out, AS_STRING(args[0]) + m, n - m);
    return r;
}
static Value s_remove_suffix(int argc, Value *args) {
    if (!arg_is(argc, args, 1, VAL_STRING)) return raise("remove_suffix() needs a string");
    size_t n = rope_length(args[0]), m = rope_length(args[1]);
    if (m == 0 || m > n || memcmp(AS_STRING(args[0]) + (n - m), AS_STRING(args[1]), m) != 0) return args[0];
    char *out;
    Value r = value_string_alloc(n - m, &out);
    if (!out) return r;
    memcpy(out, AS_STRING(args[0]), n - m);
    return r;
}

/* Each character upper- or lower-cased by str_case (full Unicode tables):
   upper when it starts a word (title) or the text (capitalize), lower
   otherwise. A word starts at the start of the text or after a space or
   punctuation; letters, digits, ' and everything outside ASCII belong to
   words. */
static Value recase_words(Value s, int every_word) {
    const char *p = AS_STRING(s);
    size_t n = rope_length(s), cap = n * 3 + 16, len = 0;
    char *buf = malloc(cap);
    if (!buf) return raise("out of memory");
    int start = 1;
    for (size_t i = 0; i < n; ) {
        size_t cl = 1;
        while (i + cl < n && ((unsigned char)p[i + cl] & 0xC0) == 0x80) cl++;
        unsigned char c = (unsigned char)p[i];
        int word_char = c >= 0x80 || isalnum(c) || c == '\'';
        char *one;
        Value ch = value_string_alloc(cl, &one);
        memcpy(one, p + i, cl);
        Value done = str_case(ch, word_char && start);
        size_t dl = rope_length(done);
        if (len + dl + 1 > cap) { cap = (len + dl) * 2 + 16; char *nb = realloc(buf, cap); if (!nb) { free(buf); return raise("out of memory"); } buf = nb; }
        memcpy(buf + len, AS_STRING(done), dl);
        len += dl;
        if (word_char) start = 0;
        else if (every_word) start = 1;
        i += cl;
    }
    char *out;
    Value r = value_string_alloc(len, &out);
    if (!out) { free(buf); return r; }
    memcpy(out, buf, len);
    free(buf);
    return r;
}
static Value s_capitalize(int argc, Value *args) { (void)argc; return recase_words(args[0], 0); }
static Value s_title(int argc, Value *args) { (void)argc; return recase_words(args[0], 1); }

/* is_digit / is_alpha / is_alnum / is_space: true when the text is not
   empty and every character is of that kind. Digits and spaces are ASCII.
   shortcut: a non-ASCII character is a letter when it has an upper and a
   lower case form, so letters of scripts without case (Chinese, Arabic) are
   not; use a Unicode table if someone needs them. */
enum { CH_DIGIT = 1, CH_ALPHA = 2, CH_SPACE = 4 };
static Value char_kinds(Value s, int kinds) {
    const char *p = AS_STRING(s);
    size_t n = rope_length(s);
    if (n == 0) return value_bool(0);
    for (size_t i = 0; i < n; ) {
        unsigned char c = (unsigned char)p[i];
        size_t cl = 1;
        while (i + cl < n && ((unsigned char)p[i + cl] & 0xC0) == 0x80) cl++;
        int ok;
        if (c < 0x80) {
            ok = ((kinds & CH_DIGIT) && isdigit(c)) || ((kinds & CH_ALPHA) && isalpha(c)) ||
                 ((kinds & CH_SPACE) && isspace(c));
        } else if (kinds & CH_ALPHA) {
            /* Each result is compared before the next allocation, so nothing
               needs to stay alive across a collection. */
            ok = 0;
            for (int upper = 0; upper < 2 && !ok; upper++) {
                char *one;
                Value ch = value_string_alloc(cl, &one);
                memcpy(one, p + i, cl);
                Value r = str_case(ch, upper);
                ok = rope_length(r) != cl || memcmp(AS_STRING(r), p + i, cl) != 0;
            }
        } else {
            ok = 0;
        }
        if (!ok) return value_bool(0);
        i += cl;
    }
    return value_bool(1);
}
static Value s_is_digit(int argc, Value *args) { (void)argc; return char_kinds(args[0], CH_DIGIT); }
static Value s_is_alpha(int argc, Value *args) { (void)argc; return char_kinds(args[0], CH_ALPHA); }
static Value s_is_alnum(int argc, Value *args) { (void)argc; return char_kinds(args[0], CH_ALPHA | CH_DIGIT); }
static Value s_is_space(int argc, Value *args) { (void)argc; return char_kinds(args[0], CH_SPACE); }

static Value s_is_utf8(int argc, Value *args) { (void)argc; return value_bool(glow_utf8_ok((const unsigned char*)AS_STRING(args[0]), rope_length(args[0]))); }

/* ---- locks: threads.lock() ----
   The held flag and owner live behind a mutex that is held only for a few
   instructions or while waiting on a condition, so waits can time out on
   every platform (Windows SRW locks have no timed lock) and the lock knows
   which thread holds it. A thread lets go of the GIL before it waits for a
   lock or a notify, and never waits for the GIL while it holds `m`, so a
   lock and the GIL cannot deadlock. */

Value glow_lock_new(int argc, Value *args) {
    (void)argc; (void)args;
    GlowLock *l = gc_alloc(sizeof(GlowLock), OBJ_LOCK);
#ifdef _WIN32
    InitializeSRWLock(&l->m);
    InitializeConditionVariable(&l->freed);
    InitializeConditionVariable(&l->notified);
#else
    pthread_mutex_init(&l->m, NULL);
    pthread_cond_init(&l->freed, NULL);
    pthread_cond_init(&l->notified, NULL);
#endif
    l->owner = NULL;
    return make_value(VAL_OBJECT, (uint64_t)(uintptr_t)l);
}

void glow_lock_destroy(GlowLock *l) {
#ifndef _WIN32
    pthread_mutex_destroy(&l->m);
    pthread_cond_destroy(&l->freed);
    pthread_cond_destroy(&l->notified);
#else
    (void)l;   /* SRW locks and condition variables own nothing */
#endif
}

#define AS_LOCK(v) ((GlowLock*)(uintptr_t)((v) & MASK_PAYLOAD))

/* The deadline (glow_monotonic_s) for an optional timeout in milliseconds
   at args[i]; -1 when there is none, so the wait has no end. */
static double lock_deadline(int argc, Value *args, int i) {
    if (argc <= i || GET_TYPE(args[i]) == VAL_NONE) return -1;
    double ms = val_to_double(args[i]);
    return glow_monotonic_s() + (ms > 0 ? ms : 0) / 1000.0;
}

/* Wait on c (l->m held) once; false when the wait timed out, as the wait
   itself reports. The clock can't tell: Windows ends timed waits on its
   system timer tick, so one may time out a few ms before the deadline. */
static int lock_wait_once(GlowLock *l, pthread_cond_t *c, double deadline) {
    if (deadline < 0) { pthread_cond_wait(c, &l->m); return 1; }
    double left = deadline - glow_monotonic_s();
    if (left <= 0) return 0;
    return !glow_cond_timed_wait(c, &l->m, (long)(left * 1000.0) + 1);
}

/* lock.acquire(timeout_ms = none): true once this thread holds the lock,
   false if timeout_ms passed first (0 only tries). */
Value glow_lock_acquire(int argc, Value *args) {
    GlowLock *l = AS_LOCK(args[0]);
    double deadline = lock_deadline(argc, args, 1);
    int only_try = deadline >= 0 && val_to_double(args[1]) <= 0;
    void *me = &glow_thread_ctx;
    pthread_mutex_lock(&l->m);
    if (l->owner == me) {
        pthread_mutex_unlock(&l->m);
        return raise("lock.acquire: this thread already holds the lock");
    }
    int waited = l->owner && !only_try;
    if (waited) {
        glow_gil_release();
        /* A timed wait that ends early just waits again for the rest. */
        while (l->owner && (deadline < 0 || glow_monotonic_s() < deadline))
            lock_wait_once(l, &l->freed, deadline);
    }
    int got = l->owner == NULL;
    if (got) l->owner = me;
    pthread_mutex_unlock(&l->m);
    if (waited) glow_gil_acquire();
    return value_bool(got);
}

/* Fails with "<fn>: this thread does not hold the lock" unless it does;
   returns with l->m held when it does. */
static int lock_held_here(GlowLock *l, const char *fn) {
    pthread_mutex_lock(&l->m);
    if (l->owner == &glow_thread_ctx) return 1;
    pthread_mutex_unlock(&l->m);
    char msg[96];
    snprintf(msg, sizeof msg, "%s: this thread does not hold the lock", fn);
    raise(msg);
    return 0;
}

Value glow_lock_release(int argc, Value *args) {
    (void)argc;
    GlowLock *l = AS_LOCK(args[0]);
    if (!lock_held_here(l, "lock.release")) return value_none();
    l->owner = NULL;
    pthread_cond_signal(&l->freed);
    pthread_mutex_unlock(&l->m);
    return value_none();
}

/* lock.wait(timeout_ms = none): let go of the lock until another thread
   calls notify() or notify_all() (or the time runs out), then take it again.
   False when the time ran out. A wait can also end with no notify, so
   callers check what they wait for in a loop. */
static Value lock_m_wait(int argc, Value *args) {
    GlowLock *l = AS_LOCK(args[0]);
    double deadline = lock_deadline(argc, args, 1);
    if (!lock_held_here(l, "lock.wait")) return value_none();
    l->owner = NULL;
    pthread_cond_signal(&l->freed);
    glow_gil_release();
    int in_time = lock_wait_once(l, &l->notified, deadline);
    while (l->owner) pthread_cond_wait(&l->freed, &l->m);
    l->owner = &glow_thread_ctx;
    pthread_mutex_unlock(&l->m);
    glow_gil_acquire();
    return value_bool(in_time);
}

static Value lock_m_notify(int argc, Value *args) {
    (void)argc;
    GlowLock *l = AS_LOCK(args[0]);
    if (!lock_held_here(l, "lock.notify")) return value_none();
    pthread_cond_signal(&l->notified);
    pthread_mutex_unlock(&l->m);
    return value_none();
}

static Value lock_m_notify_all(int argc, Value *args) {
    (void)argc;
    GlowLock *l = AS_LOCK(args[0]);
    if (!lock_held_here(l, "lock.notify_all")) return value_none();
    pthread_cond_broadcast(&l->notified);
    pthread_mutex_unlock(&l->m);
    return value_none();
}

static Value lock_m_locked(int argc, Value *args) {
    (void)argc;
    GlowLock *l = AS_LOCK(args[0]);
    pthread_mutex_lock(&l->m);
    int held = l->owner != NULL;
    pthread_mutex_unlock(&l->m);
    return value_bool(held);
}

typedef struct { const char *name; NativeFuncPtr fn; } MethodEntry;
Value native_enumerate(int argc, Value *args);
Value native_zip(int argc, Value *args);

static const MethodEntry string_methods[] = {
    {"numbered", native_enumerate}, {"backwards", core_reversed}, {"code", core_ord},
    {"upper", s_upper}, {"lower", s_lower}, {"trim", s_trim}, {"strip", s_trim},
    {"trim_start", s_trim_start}, {"trim_end", s_trim_end},
    {"starts_with", s_starts_with}, {"ends_with", s_ends_with}, {"replace", s_replace},
    {"count", s_count}, {"join", s_join}, {"lines", s_lines}, {"is_number", s_is_number},
    {"contains", native_str_contains}, {"find", native_str_find}, {"find_last", s_find_last}, {"rfind", s_find_last},
    {"cut_at", s_cut_at}, {"partition", s_cut_at}, {"slice", native_str_slice},
    {"split", native_str_split}, {"len", native_len}, {"byte_len", s_byte_len}, {"bytes", s_bytes},
    {"pad_start", s_pad_start}, {"pad_end", s_pad_end}, {"remove_prefix", s_remove_prefix}, {"remove_suffix", s_remove_suffix},
    {"capitalize", s_capitalize}, {"title", s_title}, {"is_digit", s_is_digit}, {"is_alpha", s_is_alpha},
    {"is_alnum", s_is_alnum}, {"is_space", s_is_space}, {"is_utf8", s_is_utf8},
    /* Python's names, where they mean exactly the same */
    {"startswith", s_starts_with}, {"endswith", s_ends_with}, {"lstrip", s_trim_start}, {"rstrip", s_trim_end},
    {"rjust", s_pad_start}, {"ljust", s_pad_end}, {"removeprefix", s_remove_prefix}, {"removesuffix", s_remove_suffix},
    {"isspace", s_is_space}, {NULL, NULL}
};
static const MethodEntry list_methods[] = {
    {"numbered", native_enumerate}, {"pair_up", native_zip}, {"in_order", core_sorted}, {"backwards", core_reversed},
    {"push", native_list_append}, {"append", native_list_append}, {"add", native_list_append},
    {"pop", native_list_pop}, {"len", native_list_len},
    {"insert", l_insert}, {"remove", l_remove}, {"index", l_index}, {"contains", l_contains}, {"count", l_count},
    {"join", l_join}, {"sort", l_sort}, {"reverse", l_reverse}, {"extend", l_extend},
    {"copy", l_copy}, {"clear", l_clear}, {"first", l_first}, {"last", l_last},
    {"is_empty", l_is_empty}, {"map", l_map}, {"filter", l_filter}, {"each", l_each},
    {"reduce", l_reduce}, {NULL, NULL}
};
static const MethodEntry set_methods[] = {
    {"in_order", core_sorted},
    {"add", set_m_add}, {"add_all", set_m_add_all}, {"update", set_m_add_all}, {"remove", set_m_remove}, {"discard", set_m_discard},
    {"has", set_m_has}, {"contains", set_m_has}, {"union", set_m_union},
    {"intersection", set_m_intersection}, {"difference", set_m_difference},
    {"symmetric_difference", set_m_symmetric}, {"is_subset", set_m_is_subset},
    {"is_superset", set_m_is_superset}, {"is_disjoint", set_m_is_disjoint},
    {"copy", set_m_copy}, {"clear", set_m_clear}, {"to_list", set_m_to_list},
    {"len", set_m_len}, {"is_empty", set_m_is_empty},
    {"issubset", set_m_is_subset}, {"issuperset", set_m_is_superset}, {"isdisjoint", set_m_is_disjoint}, {NULL, NULL}
};
static const MethodEntry lock_methods[] = {
    {"acquire", glow_lock_acquire}, {"release", glow_lock_release}, {"wait", lock_m_wait},
    {"notify", lock_m_notify}, {"notify_all", lock_m_notify_all}, {"locked", lock_m_locked},
    {NULL, NULL}
};
static const MethodEntry tcp_methods[] = {
    {"start_tls", glow_tcp_start_tls},
    {"send", glow_tcp_send}, {"recv", glow_tcp_recv}, {"close", glow_tcp_close}, {NULL, NULL}
};
static const MethodEntry buffer_methods[] = {
    {"slice", glow_buffer_slice}, {"to_list", glow_buffer_to_list},
    {"fill", glow_buffer_fill}, {"copy_from", glow_buffer_copy_from}, {NULL, NULL}
};
static const MethodEntry dict_methods[] = {
    {"has", native_dict_has}, {"keys", native_dict_keys}, {"values", native_dict_values},
    {"remove", native_dict_remove}, {"merge", native_dict_merge}, {"len", native_len},
    {"get", d_get}, {"get_or_add", d_get_or_add}, {"setdefault", d_get_or_add}, {"items", d_items}, {"copy", d_copy}, {"is_empty", d_is_empty}, {NULL, NULL}
};

static NativeFuncPtr find_method(const MethodEntry *t, const char *name) {
    for (; t->name; t++) if (strcmp(t->name, name) == 0) return t->fn;
    return NULL;
}

/* The built-in method `name` of v, or NULL. For a dict, a callable stored
   under that key (module functions such as fs.remove) takes precedence. */
NativeFuncPtr glow_builtin_method(Value v, const char *name) {
    if (!name) return NULL;
    switch (GET_TYPE(v)) {
        case VAL_STRING: return (v & MASK_PAYLOAD) ? find_method(string_methods, name) : NULL;
        case VAL_LIST: return find_method(list_methods, name);
        case VAL_DICT: {
            Value m = dict_get(AS_DICT(v), name);
            if (GET_TYPE(m) == VAL_OBJECT && (m & MASK_PAYLOAD)) {
                ObjType ot = GET_OBJ_TYPE(m);
                if (ot == OBJ_NATIVE_FUNC || ot == OBJ_CLOSURE || ot == OBJ_BOUND_METHOD || ot == OBJ_CLASS) return NULL;
            }
            return find_method(dict_methods, name);
        }
        default:
            if (is_set(v)) return find_method(set_methods, name);
            if (is_tcp(v)) return find_method(tcp_methods, name);
            if (is_buffer(v)) return find_method(buffer_methods, name);
            return is_lock(v) ? find_method(lock_methods, name) : NULL;
    }
}

const char *glow_suggest_method(Value v, const char *name) {
    const MethodEntry *t = NULL;
    switch (GET_TYPE(v)) {
        case VAL_STRING: t = string_methods; break;
        case VAL_LIST: t = list_methods; break;
        case VAL_DICT: t = dict_methods; break;
        default: t = is_set(v) ? set_methods : is_lock(v) ? lock_methods : is_tcp(v) ? tcp_methods : is_buffer(v) ? buffer_methods : NULL; break;
    }
    if (!t || !name) return NULL;
    const char *cands[160];
    int n = 0;
    for (; t->name && n < 64; t++) cands[n++] = t->name;
    /* A dict's own keys too: module functions such as fs.remove. */
    if (GET_TYPE(v) == VAL_DICT) {
        Value keys = native_dict_keys(1, &v);
        List *kl = AS_LIST(keys);
        for (int i = 0; i < kl->size && n < 160; i++)
            if (GET_TYPE(kl->items[i]) == VAL_STRING) cands[n++] = AS_STRING(kl->items[i]);
        return glow_closest(name, cands, n);   /* keys stay alive: keys is not freed before this */
    }
    return glow_closest(name, cands, n);
}

/* glow_builtin_method with a cache in the calling instruction (pc may be
   NULL). cache[2] holds the built-in found for a string, list or dict
   receiver; the name is fixed per instruction, so the receiver kind is the
   whole key: METHOD_KIND of a string, list or dict, an address below for the
   other kinds. Compiled code reads it too (jit_call_builtin_method). cache[3] holds a dict and the entry number where `name` was
   found (a module function such as math.sqrt); it is reused while that
   entry still holds `name`. The compiler interns method names, so
   comparing key pointers is enough, and a stale dict address can only ever
   match an entry for the same name.
   A callable dict member wins over a built-in of the same name (fs.remove,
   os.exit) and is returned in *member (and NULL); so is a
   non-callable member when there is no built-in by that name. */
static const char kind_set, kind_lock, kind_tcp, kind_buffer;

static int is_callable_obj(Value m) {
    if (GET_TYPE(m) != VAL_OBJECT || !(m & MASK_PAYLOAD)) return 0;
    ObjType ot = GET_OBJ_TYPE(m);
    return ot == OBJ_NATIVE_FUNC || ot == OBJ_CLOSURE || ot == OBJ_BOUND_METHOD || ot == OBJ_CLASS;
}

static NativeFuncPtr cached_find(Instruction *pc, const void *kind, const MethodEntry *t, const char *name) {
    if (pc && pc->cache[2].key == kind) return (NativeFuncPtr)pc->cache[2].val;
    NativeFuncPtr fn = find_method(t, name);
    if (fn && pc) { pc->cache[2].key = (void*)kind; pc->cache[2].val = (intptr_t)fn; }
    return fn;
}

/* Is name a built-in method of some value (a string, list, dict, set, lock,
   tcp connection, buffer or generator)? Those take no name = value arguments (see resolve_named_call
   in compiler.c). The names glow_get_property adds are included. */
int glow_is_builtin_method_name(const char *name) {
    static const char *extra[] = { "type", "close", "has", "keys", "values", "remove", "merge", "contains", "find", "slice", "split", NULL };
    if (find_method(string_methods, name) || find_method(list_methods, name) ||
        find_method(set_methods, name) || find_method(dict_methods, name) ||
        find_method(lock_methods, name) || find_method(tcp_methods, name) ||
        find_method(buffer_methods, name)) return 1;
    for (int i = 0; extra[i]; i++) if (strcmp(extra[i], name) == 0) return 1;
    return 0;
}

NativeFuncPtr glow_method_lookup(Value v, const char *name, Instruction *pc, Value *member) {
    *member = value_none();
    if (!name) return NULL;
    switch (GET_TYPE(v)) {
        case VAL_STRING: return (v & MASK_PAYLOAD) ? cached_find(pc, METHOD_KIND(v), string_methods, name) : NULL;
        case VAL_LIST: return cached_find(pc, METHOD_KIND(v), list_methods, name);
        case VAL_DICT: {
            Dict *d = AS_DICT(v);
            intptr_t e = pc ? pc->cache[3].val - 1 : -1;
            if (!(pc && pc->cache[3].key == (void*)d && e >= 0 && e < d->capacity &&
                  GET_TYPE(d->keys[e]) == VAL_STRING &&
                  strcmp(DICT_KEY_TEXT(d->keys[e]), name) == 0 && strlen(name) == rope_length(d->keys[e]))) {
                /* The dict's own entries come before its methods, so every
                   d.get(...) looks for a "get" in d: the call keeps its hash. */
                size_t len = strlen(name);
                uint32_t h = pc && pc->cache[1].key == name ? (uint32_t)pc->cache[1].val : glow_key_hash(name, len);
                if (pc) { pc->cache[1].key = (void*)name; pc->cache[1].val = (intptr_t)h; }
                e = dict_get_idx_h(d, name, len, h);
                if (e >= 0 && pc) { pc->cache[3].key = (void*)d; pc->cache[3].val = e + 1; }
            }
            if (e >= 0 && is_callable_obj(d->values[e])) { *member = d->values[e]; return NULL; }
            NativeFuncPtr fn = cached_find(pc, METHOD_KIND(v), dict_methods, name);
            if (!fn && e >= 0) *member = d->values[e];
            return fn;
        }
        default:
            if (glow_is_generator(v)) return strcmp(name, "close") == 0 ? glow_native_gen_close : NULL;
            if (is_set(v)) return cached_find(pc, &kind_set, set_methods, name);
            if (is_tcp(v)) return cached_find(pc, &kind_tcp, tcp_methods, name);
            if (is_buffer(v)) return cached_find(pc, &kind_buffer, buffer_methods, name);
            return is_lock(v) ? cached_find(pc, &kind_lock, lock_methods, name) : NULL;
    }
}

/* ---- math ---- */

Value math_exp(int argc, Value *args) { return argc && is_num(args[0]) ? value_from_double(exp(val_to_double(args[0]))) : raise("exp() needs a number"); }
Value math_log(int argc, Value *args) {
    if (!argc || !is_num(args[0])) return raise("log() needs a number");
    double x = val_to_double(args[0]);
    if (x <= 0) return raise("log() of a number that is not positive");
    if (argc >= 2 && is_num(args[1])) return value_from_double(log(x) / log(val_to_double(args[1])));
    return value_from_double(log(x));
}
static Value m_log10(int argc, Value *args) {
    if (!argc || !is_num(args[0]) || val_to_double(args[0]) <= 0) return raise("log10() needs a positive number");
    return value_from_double(log10(val_to_double(args[0])));
}
Value math_tan(int argc, Value *args) { return argc && is_num(args[0]) ? value_from_double(tan(val_to_double(args[0]))) : raise("tan() needs a number"); }
static Value m_asin(int argc, Value *args) { return argc && is_num(args[0]) ? value_from_double(asin(val_to_double(args[0]))) : raise("asin() needs a number"); }
static Value m_acos(int argc, Value *args) { return argc && is_num(args[0]) ? value_from_double(acos(val_to_double(args[0]))) : raise("acos() needs a number"); }
static Value m_atan(int argc, Value *args) { return argc && is_num(args[0]) ? value_from_double(atan(val_to_double(args[0]))) : raise("atan() needs a number"); }
static Value m_atan2(int argc, Value *args) {
    return argc >= 2 && is_num(args[0]) && is_num(args[1]) ? value_from_double(atan2(val_to_double(args[0]), val_to_double(args[1]))) : raise("atan2() needs two numbers");
}
static Value m_hypot(int argc, Value *args) {
    return argc >= 2 && is_num(args[0]) && is_num(args[1]) ? value_from_double(hypot(val_to_double(args[0]), val_to_double(args[1]))) : raise("hypot() needs two numbers");
}

/* Register the global functions and extend the math/os/debug modules. */
void glow_corelib_init(void) {
    var_set("abs", native_func_new("abs", core_abs));
    var_set("min", native_func_new("min", core_min));
    var_set("max", native_func_new("max", core_max));
    var_set("sum", native_func_new("sum", core_sum));
    var_set("sorted", native_func_new("sorted", core_sorted));
    var_set("set", native_func_new("set", core_set));
    var_set("__glow_set_from", native_func_new("__glow_set_from", core_set_from));
    var_set("__glow_dict_from_pairs", native_func_new("__glow_dict_from_pairs", core_dict_from_pairs));
    var_set("reversed", native_func_new("reversed", core_reversed));
    var_set("float", native_func_new("float", core_float));
    var_set("chr", native_func_new("chr", core_chr));
    var_set("random", native_func_new("random", core_random));
    var_set("random_int", native_func_new("random_int", core_random_int));
    var_set("random_seed", native_func_new("random_seed", core_random_seed));
    var_set("ord", native_func_new("ord", core_ord));
    var_set("bool", native_func_new("bool", core_bool));

    Value math = var_get("math");
    if (GET_TYPE(math) == VAL_DICT) {
        Dict *m = AS_DICT(math);
        dict_set(m, "exp", native_func_new("exp", math_exp));
        dict_set(m, "log", native_func_new("log", math_log));
        dict_set(m, "log10", native_func_new("log10", m_log10));
        dict_set(m, "tan", native_func_new("tan", math_tan));
        dict_set(m, "asin", native_func_new("asin", m_asin));
        dict_set(m, "acos", native_func_new("acos", m_acos));
        dict_set(m, "atan", native_func_new("atan", m_atan));
        dict_set(m, "atan2", native_func_new("atan2", m_atan2));
        dict_set(m, "hypot", native_func_new("hypot", m_hypot));
        dict_set(m, "random", native_func_new("random", core_random));
        dict_set(m, "abs", native_func_new("abs", core_abs));
        dict_set(m, "min", native_func_new("min", core_min));
        dict_set(m, "max", native_func_new("max", core_max));
        dict_set(m, "pi", value_float(3.14159265358979323846));
        dict_set(m, "e", value_float(2.71828182845904523536));
        dict_set(m, "inf", value_float(INFINITY));
    }
    /* os.env is set up with the scripting functions in process.c. */
    Value debug = var_get("debug");
    Value assert_fn = var_get("assert");
    if (GET_TYPE(debug) == VAL_DICT && GET_TYPE(assert_fn) != VAL_NONE) dict_set(AS_DICT(debug), "assert", assert_fn);
}
