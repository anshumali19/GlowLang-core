#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    char **parts = malloc(200000 * sizeof *parts);
    char buf[32];
    for (int i = 0; i < 200000; i++) {
        snprintf(buf, sizeof buf, "item%d", i);
        parts[i] = strdup(buf);
    }
    size_t total = 0;
    for (int i = 0; i < 200000; i++) total += strlen(parts[i]);

    /* Like split in the other languages: each field becomes its own string. */
    const char *csv = "a,b,c,d,e,f,g,h";
    long n = 0;
    for (int i = 0; i < 50000; i++) {
        char *fields[16];
        int count = 0;
        const char *start = csv;
        for (const char *p = csv;; p++) {
            if (*p == ',' || *p == '\0') {
                size_t len = (size_t)(p - start);
                fields[count] = malloc(len + 1);
                memcpy(fields[count], start, len);
                fields[count][len] = '\0';
                count++;
                if (*p == '\0') break;
                start = p + 1;
            }
        }
        n += count;
        for (int k = 0; k < count; k++) free(fields[k]);
    }
    printf("%zu\n%ld\n", total, n);
    return 0;
}
