/* glowlang run --allow read:bin/ on Linux: the seccomp filter must refuse
   to load a library and to start a program. bin/ is readable, so Landlock
   lets dlopen open the library and only seccomp's mmap rule can stop it;
   execv must fail with seccomp's EPERM, not Landlock's EACCES. Run from the
   repository folder after make (bin/libffi_testlib.so must exist). */
#include <stdio.h>
#ifdef __linux__
#include <dlfcn.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include "glowlang.h"

int main(void) {
    const char *allow[] = {"read:bin/"};
    char err[600];
    const GlowPerms *p = glow_perms_parse(allow, 1, "sandbox_test", NULL, err, sizeof(err));
    if (!p || glow_perms_enforce_os(p, "tests/embed/sandbox_test.c", err, sizeof(err)) < 0) {
        fprintf(stderr, "FAIL: --allow not applied: %s\n", err);
        return 1;
    }
    if (dlopen("bin/libffi_testlib.so", RTLD_NOW)) {
        fprintf(stderr, "FAIL: a library loaded without ffi or run\n");
        return 1;
    }
    const char *why = dlerror();
    if (!why || !strstr(why, "failed to map segment")) {
        fprintf(stderr, "FAIL: dlopen failed for another reason: %s\n", why ? why : "none");
        return 1;
    }
    char *argv[] = {"true", NULL};
    execv("/bin/true", argv);
    if (errno != EPERM) {
        fprintf(stderr, "FAIL: execv gave errno %d, want EPERM\n", errno);
        return 1;
    }
    printf("sandbox_test: library and program refused\n");
    return 0;
}
#else
int main(void) { return 0; }   /* seccomp is Linux only */
#endif
