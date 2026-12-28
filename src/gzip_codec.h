/* The runtime and the standalone fuzzer use the same gzip stream loop. */
#ifndef GLOW_GZIP_CODEC_H
#define GLOW_GZIP_CODEC_H
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <zlib.h>

/* A negative level selects decompression. The caller owns *out even on failure. */
static const char *gzip_codec(unsigned char *input, size_t length, int level,
                              size_t limit, unsigned char **out, size_t *used) {
    z_stream z = {0};
    gz_header header = {0};
    int pack = level >= 0;
    int rc = pack ? deflateInit2(&z, level, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY)
                  : inflateInit2(&z, 15 + 16);
    if (rc != Z_OK) return "cannot initialize zlib";
    const char *error = NULL;
    size_t capacity = 0;
    if (pack) {
        header.os = 255;  /* No platform, file name or timestamp in the output. */
        if (deflateSetHeader(&z, &header) != Z_OK) error = "cannot set gzip header";
    }
    while (!error) {
        if (!z.avail_in && length) {
            z.avail_in = (uInt)(length > 65536 ? 65536 : length);
            z.next_in = input;
            input += z.avail_in;
            length -= z.avail_in;
        }
        if (*used == capacity && capacity < limit) {
            size_t grow = capacity ? capacity : 4096;
            if (grow > limit - capacity) grow = limit - capacity;
            unsigned char *next = realloc(*out, capacity + grow);
            if (!next) { error = "out of memory"; break; }
            *out = next;
            capacity += grow;
        }
        /* At the cap, still let inflate consume a trailer or another empty member. */
        unsigned char probe;
        size_t room = capacity - *used;
        uInt n = room ? (uInt)(room > 65536 ? 65536 : room) : 1;
        z.next_out = room ? *out + *used : &probe;
        z.avail_out = n;
        rc = pack ? deflate(&z, length ? Z_NO_FLUSH : Z_FINISH) : inflate(&z, Z_NO_FLUSH);
        if (n - z.avail_out > room) {
            error = pack ? "packed data is too large" : "output exceeds the size limit";
            break;
        }
        *used += n - z.avail_out;
        if (rc == Z_STREAM_END) {
            /* zlib has verified this member's CRC and uncompressed length. */
            if (pack || (!length && !z.avail_in)) break;
            if (inflateReset(&z) != Z_OK) error = "cannot reset gzip stream";
        } else if (rc != Z_OK) {
            error = rc == Z_MEM_ERROR ? "out of memory" :
                    pack ? "compression failed" : "invalid or incomplete gzip data";
        }
    }
    if (pack) deflateEnd(&z);
    else inflateEnd(&z);
    return error;
}
#endif
