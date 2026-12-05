// Independent client for an unchanged, caller-supplied libcurl framework.
// Public ABI constants: curl 8.0.1 include/curl/curl.h. Certificate and
// hostname verification remain enabled; no account or credentials are used.
#include <dlfcn.h>
#include <stdio.h>
#include <stddef.h>
static void* symbol(void* lib, const char* prefix, const char* name) {
    char full[128]; snprintf(full, sizeof full, "%s%s", prefix, name);
    return dlsym(lib, full);
}
static size_t discard(char* data, size_t size, size_t count, void* context) {
    (void)data; (void)context; return size * count;
}
int main(int argc, char** argv) {
    if (argc < 3 || argc > 4) return 2;
    setbuf(stdout, NULL);
    void* lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!lib) { printf("dlopen: %s\n", dlerror()); return 3; }
    const char* prefix = argc == 4 ? argv[3] : "";
    int (*init)(long) = symbol(lib, prefix, "curl_global_init");
    void* (*easy)(void) = symbol(lib, prefix, "curl_easy_init");
    int (*option)(void*, int, ...) = symbol(lib, prefix, "curl_easy_setopt");
    int (*perform)(void*) = symbol(lib, prefix, "curl_easy_perform");
    void (*cleanup)(void*) = symbol(lib, prefix, "curl_easy_cleanup");
    const char* (*error_text)(int) = symbol(lib, prefix, "curl_easy_strerror");
    if (!init || !easy || !option || !perform || !cleanup || !error_text) { puts("missing curl exports"); return 4; }
    int result = init(3L);
    if (result) { printf("global init %d\n", result); return 5; }
    void* handle = easy(); if (!handle) return 6;
    char error[256] = {0};
    if (option(handle, 10002, argv[2]) || option(handle, 10010, error) ||
        option(handle, 20011, discard) || option(handle, 41, 1L) || option(handle, 13, 20L)) return 7;
    result = perform(handle);
    printf("TLS result %d: %s; %s\n", result, error_text(result), error);
    cleanup(handle);
    if (!result) puts("verified HTTPS transfer with certificate verification enabled");
    return result ? 1 : 0;
}
