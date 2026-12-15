/*
 * fuzz_net.c: the network protocol readers, fed through real sockets.
 *
 * Each input picks a target with its first byte; the rest is what the other
 * side of the connection sends:
 *   0  a request read by http.read (a socketpair)
 *   1  WebSocket frames from a client, after a valid upgrade (ws_native.accept,
 *      then ws_native.recv)
 *   2  a WebSocket upgrade request (ws_native.accept)
 *   3  a response to http.request (a server thread on 127.0.0.1)
 *   4  WebSocket frames from a server, after a valid handshake
 *      (ws_native.connect, then ws_native.recv)
 *   5  a WebSocket handshake response (ws_native.connect)
 *
 * Needs socketpair and pthreads, so not Windows. AddressSanitizer reports any
 * memory error with its backtrace.
 *
 * Standalone mode (default, `make fuzz-net`):
 *   FUZZ_SEED=0x1234 FUZZ_ITERS=1000 ./bin/fuzz_net
 * libFuzzer mode (`clang -fsanitize=fuzzer,address -DGLOW_LIBFUZZER ...`):
 *   implements LLVMFuzzerTestOneInput(data, size).
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <openssl/sha.h>
#include <openssl/evp.h>
#include "../../src/glowlang.h"

#define N_TARGETS 6

static NativeFuncPtr f_http_read, f_http_request, f_ws_accept, f_ws_connect, f_ws_recv, f_ws_close;
static int listen_fd = -1;
static int listen_port = 0;
static char base_url[64], ws_url[64];

static NativeFuncPtr lookup_mod_fn(const char *mod_name, const char *fn_name) {
    Value m = var_get(mod_name);
    if (GET_TYPE(m) != VAL_DICT) return NULL;
    Value f = dict_get(AS_DICT(m), fn_name);
    if (GET_TYPE(f) == VAL_OBJECT && (f & MASK_PAYLOAD) && GET_OBJ_TYPE(f) == OBJ_NATIVE_FUNC)
        return AS_NATIVE_FUNC(f)->func;
    return NULL;
}

static void clear_exc(void) {
    has_exception = 0;
    runtime_error_thrown = 0;
    pending_exception = 0;
    free(exception_stack_trace);
    exception_stack_trace = NULL;
}

static int init_targets(void) {
    static int ready = 0;
    if (ready) return 1;
    signal(SIGPIPE, SIG_IGN);
    glow_gil_acquire();
    glow_quiet_errors = 1;
    intern_table_init();
    var_table_init();
    func_table_init();
    vm_stack_init();
    std_init();
    f_http_read = lookup_mod_fn("http", "read");
    f_http_request = lookup_mod_fn("http", "request");
    f_ws_accept = lookup_mod_fn("ws_native", "accept");
    f_ws_connect = lookup_mod_fn("ws_native", "connect");
    f_ws_recv = lookup_mod_fn("ws_native", "recv");
    f_ws_close = lookup_mod_fn("ws_native", "close");
    if (!f_http_read || !f_http_request || !f_ws_accept || !f_ws_connect || !f_ws_recv || !f_ws_close) return 0;

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    if (listen_fd < 0 || bind(listen_fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(listen_fd, 8) != 0 ||
        getsockname(listen_fd, (struct sockaddr*)&a, &al) != 0) return 0;
    listen_port = ntohs(a.sin_port);
    snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%d/", listen_port);
    snprintf(ws_url, sizeof(ws_url), "ws://127.0.0.1:%d/", listen_port);
    ready = 1;
    return 1;
}

static void send_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n > 0) {
        ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        c += w; n -= (size_t)w;
    }
}

/* The other side of a client connection: one accepted connection that gets
   `data` as the reply, after a valid WebSocket handshake when ws is set. */
typedef struct { const uint8_t *data; size_t n; int ws; } Reply;

static void *serve_one(void *arg) {
    Reply *r = arg;
    struct pollfd pf = { listen_fd, POLLIN, 0 };
    if (poll(&pf, 1, 5000) != 1) return NULL;
    int c = accept(listen_fd, NULL, NULL);
    if (c < 0) return NULL;
    struct timeval tv = { 2, 0 };
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char req[8192];
    size_t n = 0;
    while (n < sizeof(req) - 1) {
        ssize_t g = recv(c, req + n, sizeof(req) - 1 - n, 0);
        if (g <= 0) break;
        n += (size_t)g;
        req[n] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    req[n] = '\0';
    if (r->ws) {
        const char *k = strcasestr(req, "Sec-WebSocket-Key:");
        char key[128] = "";
        if (k) {
            k += 18;
            while (*k == ' ') k++;
            size_t kl = strcspn(k, "\r\n");
            if (kl >= sizeof(key) - 40) kl = 0;
            memcpy(key, k, kl);
            key[kl] = '\0';
        }
        strcat(key, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
        unsigned char sha[SHA_DIGEST_LENGTH];
        SHA1((const unsigned char*)key, strlen(key), sha);
        char acc[64];
        EVP_EncodeBlock((unsigned char*)acc, sha, SHA_DIGEST_LENGTH);
        char head[256];
        int hl = snprintf(head, sizeof(head), "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                          "Connection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n", acc);
        send_all(c, head, (size_t)hl);
    }
    send_all(c, r->data, r->n);
    shutdown(c, SHUT_WR);
    char sink[4096];
    while (recv(c, sink, sizeof(sink), 0) > 0) {}
    close(c);
    return NULL;
}

/* Reads up to 32 messages from a WebSocket connection, then closes it. */
static void drain_ws(Value id) {
    for (int i = 0; i < 32; i++) {
        Value a[2] = { id, value_float(0.2) };
        Value m = f_ws_recv(2, a);
        if (has_exception || GET_TYPE(m) == VAL_NONE) break;
        if (GET_TYPE(m) == VAL_DICT) {
            Value t = dict_get(AS_DICT(m), "type");
            if (GET_TYPE(t) == VAL_STRING && strcmp(AS_STRING(t), "close") == 0) break;
        }
    }
    clear_exc();
    (void)f_ws_close(1, &id);
    clear_exc();
}

static const char upgrade_request[] =
    "GET /chat HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";

static void run_server_side(int target, const uint8_t *data, size_t size) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return;
    int ours = sv[0], peer = sv[1];
    if (target == 0) {
        send_all(peer, data, size);
        shutdown(peer, SHUT_WR);
        Value a[3] = { value_int(ours), value_int(1), value_int(1 << 20) };
        (void)f_http_read(3, a);
        clear_exc();
        close(ours);
    } else {
        Value a[2] = { value_int(ours), target == 1 ? value_string_copy(upgrade_request)
                                                    : value_string_copy_len((const char*)data, size) };
        Value id = f_ws_accept(2, a);
        if (has_exception || GET_TYPE(id) != VAL_INT) {
            clear_exc();
            close(ours);        /* a refused upgrade leaves the socket to the caller */
        } else {
            if (target == 1) send_all(peer, data, size);
            shutdown(peer, SHUT_WR);
            drain_ws(id);       /* the connection owns the socket now */
        }
    }
    close(peer);
}

static void run_client_side(int target, const uint8_t *data, size_t size) {
    Reply r = { data, size, target == 4 };
    pthread_t th;
    if (pthread_create(&th, NULL, serve_one, &r) != 0) return;
    Dict *o = dict_new(2);
    dict_set(o, "timeout", value_int(2));
    if (target == 3) {
        dict_set(o, "follow_redirects", value_bool(0));
        Value a[3] = { value_string_copy("GET"), value_string_copy(base_url), value_dict(o) };
        (void)f_http_request(3, a);
        clear_exc();
    } else {
        Value a[2] = { value_string_copy(ws_url), value_dict(o) };
        Value id = f_ws_connect(2, a);
        if (has_exception || GET_TYPE(id) != VAL_INT) clear_exc();
        else drain_ws(id);
    }
    pthread_join(th, NULL);
}

static void exercise_one_buffer(const uint8_t *data, size_t size) {
    if (size == 0) return;
    int target = data[0] % N_TARGETS;
    if (target <= 2) run_server_side(target, data + 1, size - 1);
    else run_client_side(target, data + 1, size - 1);
}

#ifdef GLOW_LIBFUZZER
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static size_t calls = 0;
    if (!init_targets()) abort();
    if (size > 8192) return 0;
    exercise_one_buffer(data, size);
    if ((++calls & 255) == 0) gc_full_collect();
    return 0;
}
#else
static uint32_t rng_state = 0xC0FFEE42u;
static uint32_t next_u32(void) {
    uint32_t x = rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x ? x : 1u;
    return rng_state;
}

/* A seed with its target byte in front. */
static void run_seed(int target, const char *text, size_t n) {
    uint8_t buf[512];
    if (n + 1 > sizeof(buf)) return;
    buf[0] = (uint8_t)target;
    memcpy(buf + 1, text, n);
    exercise_one_buffer(buf, n + 1);
}
#define SEED(t, s) run_seed((t), (s), sizeof(s) - 1)

int main(void) {
    const char *seed_env = getenv("FUZZ_SEED");
    const char *iters_env = getenv("FUZZ_ITERS");
    if (seed_env && *seed_env) rng_state = (uint32_t)strtoul(seed_env, NULL, 0);
    if (rng_state == 0) rng_state = 0xC0FFEE42u;
    int iters = (iters_env && *iters_env) ? atoi(iters_env) : 600;
    if (iters < 1) iters = 1;

    printf("=== GlowLang Network Fuzzer (seed=0x%08x, iters=%d) ===\n", rng_state, iters);
    if (!init_targets()) {
        fprintf(stderr, "FAIL: missing native functions or no loopback socket for fuzz_net\n");
        return 1;
    }

    /* Requests for http.read */
    SEED(0, "GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    SEED(0, "POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello");
    SEED(0, "POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n");
    SEED(0, "POST / HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n");
    SEED(0, "POST / HTTP/1.1\r\ncontent-length:3\r\nContent-Length: 9\r\n\r\nab");
    SEED(0, "hello\n");
    /* WebSocket frames from a client: text, masked; ping; close; 64-bit length */
    SEED(1, "\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58");
    SEED(1, "\x89\x80\x00\x00\x00\x00");
    SEED(1, "\x88\x82\x00\x00\x00\x00\x03\xe8");
    SEED(1, "\x82\xff\x7f\xff\xff\xff\xff\xff\xff\xff\x00\x00\x00\x00");
    SEED(1, "\x01\x81\x00\x00\x00\x00" "a" "\x80\x81\x00\x00\x00\x00" "b");
    /* Upgrade requests */
    SEED(2, "GET / HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: x\r\n\r\n");
    SEED(2, "GET / HTTP/1.1\r\nSec-WebSocket-Key:\r\nSec-WebSocket-Version: 13\r\n\r\n");
    /* Responses to http.request */
    SEED(3, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    SEED(3, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n");
    SEED(3, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nfffffff\r\nx\r\n");
    /* A size near 2^64 once wrapped the bounds check in http_dechunk (#308). */
    SEED(3, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\nx\r\n");
    SEED(3, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n-1\r\nx\r\n");
    SEED(3, "HTTP/1.1 301 Moved\r\nLocation: http://127.0.0.1:1/\r\n\r\n");
    SEED(3, "HTTP/1.1\r\n\r\n");
    /* Frames from a server, unmasked */
    SEED(4, "\x81\x05hello");
    SEED(4, "\x88\x02\x03\xe8");
    /* Handshake responses */
    SEED(5, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n\r\n");
    SEED(5, "HTTP/1.1 400 Bad Request\r\n\r\n");

    static const char *alphabet = "HTTP/1.1 200GETOK\r\n:Content-Length;Transfer-Encoding chunked0123456789abcdefxX-\x81\x82\x88\x89\x8a\x00\x7e\x7f\xff";
    size_t alen = strlen(alphabet) + 1;    /* the NUL byte too */
    uint8_t buf[512];
    for (int iter = 0; iter < iters; iter++) {
        size_t len = 1 + next_u32() % (sizeof(buf) - 1);
        for (size_t j = 0; j < len; j++) {
            uint32_t r = next_u32();
            buf[j] = ((r & 7) == 0) ? (uint8_t)(r >> 8) : (uint8_t)alphabet[(r >> 8) % alen];
        }
        exercise_one_buffer(buf, len);
        if ((iter & 63) == 0) gc_full_collect();
    }

    std_cleanup();
    vm_stack_cleanup();
    printf("--- Network Fuzzing Passed (0 crashes) ---\n");
    return 0;
}
#endif
