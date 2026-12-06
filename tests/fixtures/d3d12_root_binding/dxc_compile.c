// Minimal HLSL -> DXIL driver over a libdxcompiler (IDxcCompiler3::Compile), only to regenerate
// the fixtures next to it; not part of the build. COM slots per dxcapi.h: IDxcCompiler3 Compile = 3;
// IDxcResult GetStatus = 3, GetOutput = 7; IDxcBlob GetBufferPointer = 3, GetBufferSize = 4.
// WCHAR is 32-bit outside Windows. Objects are leaked (one-shot tool).
// Usage: dxc_compile <libdxcompiler> <file.hlsl> <entry> <profile> <out.dxil>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } Guid;
typedef struct { const void* ptr; size_t size; uint32_t encoding; } DxcBuffer;
static const Guid kClsidCompiler = {0x73e22d93, 0xe6ce, 0x47f3, {0xb5, 0xbf, 0xf0, 0x66, 0x4f, 0x39, 0xc1, 0xb0}};
static const Guid kIidCompiler3 = {0x228b4687, 0x5a6a, 0x4730, {0x90, 0x0c, 0x97, 0x02, 0xb2, 0x20, 0x3f, 0x54}};
static const Guid kIidResult = {0x58346cda, 0xdde7, 0x4497, {0x94, 0x61, 0x6f, 0x87, 0xaf, 0x5e, 0x06, 0x59}};
static const Guid kIidBlob = {0x8ba5fb08, 0x5195, 0x40e2, {0xac, 0x58, 0x0d, 0x98, 0x9c, 0x3a, 0x01, 0x02}};

static void* Slot(void* obj, int i) { return (*(void***)obj)[i]; }

static uint32_t* Wide(const char* s) {
    size_t n = strlen(s);
    uint32_t* w = calloc(n + 1, sizeof(uint32_t));
    for (size_t i = 0; i < n; ++i) w[i] = (unsigned char)s[i];
    return w;
}

static int Blob(void* res, uint32_t kind, const uint8_t** p, size_t* n) {
    void* b = NULL;
    int (*get)(void*, uint32_t, const Guid*, void**, void**) = (int (*)(void*, uint32_t, const Guid*, void**, void**))Slot(res, 7);
    if (get(res, kind, &kIidBlob, &b, NULL) != 0 || !b) return 0;
    *p = ((const uint8_t* (*)(void*))Slot(b, 3))(b);
    *n = ((size_t (*)(void*))Slot(b, 4))(b);
    return 1;
}

int main(int argc, char** argv) {
    if (argc != 6) {
        fprintf(stderr, "usage: %s lib hlsl entry profile out\n", argv[0]);
        return 2;
    }
    void* h = dlopen(argv[1], RTLD_NOW);
    if (!h) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    int (*create)(const Guid*, const Guid*, void**) = (int (*)(const Guid*, const Guid*, void**))dlsym(h, "DxcCreateInstance");
    void* comp = NULL;
    if (!create || create(&kClsidCompiler, &kIidCompiler3, &comp) != 0) {
        fprintf(stderr, "DxcCreateInstance failed\n");
        return 1;
    }
    FILE* f = fopen(argv[2], "rb");
    if (!f) return 1;
    static char src[1 << 16];
    size_t len = fread(src, 1, sizeof(src), f);
    fclose(f);
    // -Vd: the converter does not need a validated (signed) container.
    const char* args[] = {"-T", argv[4], "-E", argv[3], "-Vd", "-O3", "-Qstrip_debug", "-Qstrip_reflect"};
    const int nargs = (int)(sizeof(args) / sizeof(args[0]));
    const uint32_t* wargs[8];
    for (int i = 0; i < nargs; ++i) wargs[i] = Wide(args[i]);
    DxcBuffer buf = {src, len, 65001};
    void* res = NULL;
    int (*compile)(void*, const DxcBuffer*, const uint32_t**, uint32_t, void*, const Guid*, void**) =
        (int (*)(void*, const DxcBuffer*, const uint32_t**, uint32_t, void*, const Guid*, void**))Slot(comp, 3);
    if (compile(comp, &buf, wargs, (uint32_t)nargs, NULL, &kIidResult, &res) != 0 || !res) {
        fprintf(stderr, "Compile failed\n");
        return 1;
    }
    int status = 0;
    ((int (*)(void*, int*))Slot(res, 3))(res, &status);
    const uint8_t* p;
    size_t n;
    if (status < 0) {
        if (Blob(res, 2, &p, &n)) fprintf(stderr, "%.*s\n", (int)n, (const char*)p);
        return 1;
    }
    if (!Blob(res, 1, &p, &n)) {
        fprintf(stderr, "no object output\n");
        return 1;
    }
    FILE* o = fopen(argv[5], "wb");
    if (!o || fwrite(p, 1, n, o) != n) return 1;
    fclose(o);
    printf("%s: %zu bytes\n", argv[5], n);
    return 0;
}
