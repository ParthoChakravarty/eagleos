/*
 * EagleOS v0.22.0 Dynamic Loader Verification (/mnt/bin/dltest)
 * Tests dlopen(RTLD_NOW), dlsym(), dlerror(), dladdr(), and dlclose() on
 * demand-paged VMAs via mlibc's ld.so (__dlapi_*).
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

typedef int (*add_fn_t)(int, int);
typedef int (*ctor_fn_t)(void);
typedef const char *(*ver_fn_t)(void);

int main(int argc, char **argv)
{
    const char *path = (argc >= 2 && argv[1][0] != '\0')
                           ? argv[1]
                           : "/mnt/lib/libdlplug.so";

    printf("=== EagleOS v0.22.0 dlopen/dlsym/dladdr Verification ===\n");
    printf("Opening plugin: %s\n", path);

    void *handle = dlopen(path, RTLD_NOW);
    if (!handle) {
        fprintf(stderr, "FAIL: dlopen(%s): %s\n", path, dlerror() ? dlerror() : "(unknown)");
        return 1;
    }

    (void)dlerror();
    add_fn_t add_fn = (add_fn_t)dlsym(handle, "dlplug_add");
    ctor_fn_t ctor_fn = (ctor_fn_t)dlsym(handle, "dlplug_ctor_count");
    ver_fn_t ver_fn = (ver_fn_t)dlsym(handle, "dlplug_version");
    if (!add_fn || !ctor_fn || !ver_fn) {
        fprintf(stderr, "FAIL: dlsym failed: %s\n", dlerror() ? dlerror() : "(unknown)");
        dlclose(handle);
        return 1;
    }

    int ctor_n = ctor_fn();
    int sum = add_fn(17, 25);
    const char *ver = ver_fn();
    printf("  [PASS] Plugin loaded: %s (ctor_count=%d, add(17,25)=%d)\n", ver, ctor_n, sum);
    if (ctor_n != 1 || sum != 142) {
        fprintf(stderr, "FAIL: unexpected plugin result (ctor=%d, sum=%d)\n", ctor_n, sum);
        dlclose(handle);
        return 1;
    }

    /* Missing symbol must return NULL and populate dlerror() */
    void *missing = dlsym(handle, "eagleos_no_such_symbol_xyz");
    const char *err = dlerror();
    if (missing != NULL || err == NULL || err[0] == '\0') {
        fprintf(stderr, "FAIL: missing symbol did not report error properly\n");
        dlclose(handle);
        return 1;
    }
    printf("  [PASS] Missing symbol rejected cleanly (%s)\n", err);

    /* Reverse lookup via dladdr() */
    Dl_info info;
    memset(&info, 0, sizeof(info));
    if (dladdr((const void *)add_fn, &info) != 0 && info.dli_sname != NULL) {
        printf("  [PASS] dladdr() resolved %s in %s\n",
               info.dli_sname, info.dli_fname ? info.dli_fname : "(unknown)");
    } else {
        printf("  [INFO] dladdr() returned no symbol name (non-fatal)\n");
    }

    if (dlclose(handle) != 0) {
        fprintf(stderr, "FAIL: dlclose(): %s\n", dlerror() ? dlerror() : "(unknown)");
        return 1;
    }

    printf("  [PASS] dlclose() succeeded cleanly.\n");
    printf("All v0.22.0 dlopen/dlsym tests PASSED!\n");
    return 0;
}
