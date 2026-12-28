/* Mutate a pair of members, including the second trailer and member boundary. */
#include "../../src/gzip_codec.h"
#include <stdio.h>
#include <time.h>

int main(int argc, char **argv) {
    static const unsigned char member[] = {
        31, 139, 8, 0, 0, 0, 0, 0, 2, 255, 115, 100, 248, 15, 0, 104, 209, 27, 163, 3, 0, 0, 0
    };
    unsigned char data[2 * sizeof member + 16];
    time_t until = time(NULL) + (argc == 2 ? atoi(argv[1]) : 600);
    unsigned long runs = 0, pairs = 0, rejected = 0;
    srand(17);
    do {
        size_t pair = 2 * sizeof member, len = pair, used = 0;
        unsigned char *out = NULL;
        memcpy(data, member, sizeof member);
        memcpy(data + sizeof member, member, sizeof member);
        if (runs % 16 == 1) data[len - 8] ^= 1;
        else if (runs % 16 > 1) {
            if (rand() % 2) len = rand() % (sizeof data + 1);
            if (len > pair) memset(data + pair, 0, len - pair);
            int changes = 1 + rand() % 8;
            while (len && changes--) data[rand() % len] ^= 1 + rand() % 255;
        }
        const char *error = gzip_codec(data, len, -1, 4096, &out, &used);
        if (used > 4096) abort();
        if (runs % 16 == 0) {
            if (error || used != 6 || memcmp(out, "A\0\xff" "A\0\xff", 6)) abort();
            pairs++;
        } else if (runs % 16 == 1) {
            if (!error || used != 6) abort();
            rejected++;
        }
        free(out);
        runs++;
    } while (time(NULL) <= until);
    printf("%lu inputs, %lu complete pairs, %lu bad second CRCs rejected\n", runs, pairs, rejected);
    return 0;
}
