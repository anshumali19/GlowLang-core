#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* C has no built-in dictionary: a small open-addressing table with copied
   string keys stands in for one. */
typedef struct {
    char *key;
    long long value;
} Slot;

static Slot *slots;
static size_t cap = 1 << 19;

static uint64_t hash(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) h = (h ^ (unsigned char)*s++) * 1099511628211ULL;
    return h;
}

static Slot *find(const char *key) {
    size_t i = hash(key) & (cap - 1);
    while (slots[i].key && strcmp(slots[i].key, key) != 0) i = (i + 1) & (cap - 1);
    return &slots[i];
}

int main(void) {
    size_t len = 0, size = 16;
    long long *l = malloc(size * sizeof *l);
    for (long long i = 0; i < 1000000; i++) {
        if (len == size) l = realloc(l, (size *= 2) * sizeof *l);
        l[len++] = i * 2;
    }
    long long s = 0;
    for (size_t k = 0; k < len; k++) s += l[k];

    slots = calloc(cap, sizeof *slots);
    char key[32];
    for (long long i = 0; i < 200000; i++) {
        snprintf(key, sizeof key, "k%lld", i);
        Slot *slot = find(key);
        if (!slot->key) slot->key = strdup(key);
        slot->value = i;
    }
    int hits = 0;
    for (long long i = 0; i < 200000; i++) {
        snprintf(key, sizeof key, "k%lld", i);
        Slot *slot = find(key);
        if (slot->key && slot->value == i) hits++;
    }
    printf("%lld\n%d\n", s, hits);
    return 0;
}
