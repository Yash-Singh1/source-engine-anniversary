/* Compile shader families and disassemble D3D9 programs with D3DX9_42. Check literal
   members with D3DCompiler_47 (op 2) or the SDK's static D3DX9 (op 4) according to the VCS compiler.

   Request:  u32 op (1, 2 or 4 compile), str include_dir, str source_name, str profile,
             u32 ndefines, ndefines * (str name, str value)      str = u32 length + bytes
             or u32 op 3 (disassemble), str bytecode
   Reply:    u32 hresult, u32 length, bytes (bytecode, preprocessed text or listing), u32 length, errors */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *Name, *Definition; } MACRO;
typedef struct Buffer Buffer;
typedef struct {
    HRESULT (WINAPI *QueryInterface)(Buffer *, REFIID, void **);
    ULONG (WINAPI *AddRef)(Buffer *);
    ULONG (WINAPI *Release)(Buffer *);
    void *(WINAPI *GetBufferPointer)(Buffer *);
    DWORD (WINAPI *GetBufferSize)(Buffer *);
} BufferVtbl;
struct Buffer { const BufferVtbl *v; };

typedef struct Include Include;
typedef struct {
    HRESULT (WINAPI *Open)(Include *, int type, const char *name, const void *parent, const void **data, UINT *bytes);
    HRESULT (WINAPI *Close)(Include *, const void *data);
} IncludeVtbl;
struct Include { const IncludeVtbl *v; };

typedef HRESULT (WINAPI *CompileFn)(const char *, UINT, const char *, const MACRO *, Include *, const char *, const char *,
                                    DWORD, DWORD, Buffer **, Buffer **);
typedef HRESULT (WINAPI *DisassembleFn)(const DWORD *, BOOL, const char *, Buffer **);
typedef HRESULT (WINAPI *D3DXCompileFn)(const char *, UINT, const MACRO *, Include *, const char *, const char *,
                                      DWORD, Buffer **, Buffer **, void **);

extern HRESULT WINAPI D3DXCompileShader(const char *, UINT, const MACRO *, Include *, const char *, const char *,
                                        DWORD, Buffer **, Buffer **, void **);

static char g_dir[MAX_PATH];

static char *read_file(const char *path, UINT *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *p = malloc(n + 1);
    if (fread(p, 1, n, f) != (size_t)n) { fclose(f); free(p); return NULL; }
    fclose(f);
    p[n] = 0;
    *size = (UINT)n;
    return p;
}

static HRESULT WINAPI inc_open(Include *self, int type, const char *name, const void *parent, const void **data, UINT *bytes)
{
    char path[MAX_PATH * 2];
    snprintf(path, sizeof path, "%s\\%s", g_dir, name);
    char *p = read_file(path, bytes);
    if (!p) return E_FAIL;
    *data = p;
    return S_OK;
}

static HRESULT WINAPI inc_close(Include *self, const void *data)
{
    free((void *)data);
    return S_OK;
}

static const IncludeVtbl inc_vtbl = { inc_open, inc_close };
static Include g_include = { &inc_vtbl };

static HANDLE g_in, g_out;

static int read_all(void *dst, DWORD n)
{
    char *p = dst;
    while (n) {
        DWORD got = 0;
        if (!ReadFile(g_in, p, n, &got, NULL) || !got) return 0;
        p += got;
        n -= got;
    }
    return 1;
}

static void write_all(const void *src, DWORD n)
{
    const char *p = src;
    while (n) {
        DWORD put = 0;
        if (!WriteFile(g_out, p, n, &put, NULL) || !put) ExitProcess(1);
        p += put;
        n -= put;
    }
}

static int read_u32(DWORD *v) { return read_all(v, 4); }

static char *read_str(void)
{
    DWORD n;
    if (!read_u32(&n)) return NULL;
    char *s = malloc(n + 1);
    if (n && !read_all(s, n)) return NULL;
    s[n] = 0;
    return s;
}

static void write_u32(DWORD v) { write_all(&v, 4); }

static void write_buffer(Buffer *b)
{
    if (!b) { write_u32(0); return; }
    DWORD n = b->v->GetBufferSize(b);
    write_u32(n);
    write_all(b->v->GetBufferPointer(b), n);
    b->v->Release(b);
}

int main(int argc, char **argv)
{
    g_in = GetStdHandle(STD_INPUT_HANDLE);
    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    HMODULE d3dx = LoadLibraryA(argc > 1 ? argv[1] : "d3dx9_42.dll");
    if (!d3dx) { fprintf(stderr, "cannot load d3dx\n"); return 1; }
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    CompileFn compile = (CompileFn)GetProcAddress(compiler, "D3DCompile");
    D3DXCompileFn family = (D3DXCompileFn)GetProcAddress(d3dx, "D3DXCompileShader");
    D3DXCompileFn legacy = D3DXCompileShader;
    DisassembleFn disassemble = (DisassembleFn)GetProcAddress(d3dx, "D3DXDisassembleShader");
    if (!family || !compile || !legacy || !disassemble) { fprintf(stderr, "missing exports\n"); return 1; }
    for (;;) {
        DWORD op, count;
        if (!read_u32(&op)) break;
        if (op == 3) {
            char *code = read_str();
            Buffer *listing = NULL;
            if (!code) break;
            write_u32((DWORD)disassemble((const DWORD *)code, FALSE, NULL, &listing));
            write_buffer(listing);
            write_u32(0);
            free(code);
            continue;
        }
        char *dir = read_str(), *source = read_str(), *profile = read_str();
        if (!profile || !read_u32(&count)) break;
        MACRO *macros = calloc(count + 1, sizeof *macros);
        for (DWORD i = 0; i < count; i++) {
            macros[i].Name = read_str();
            macros[i].Definition = read_str();
        }
        snprintf(g_dir, sizeof g_dir, "%s", dir);
        char path[MAX_PATH * 2];
        snprintf(path, sizeof path, "%s\\%s", dir, source);
        UINT size = 0;
        char *text = read_file(path, &size);
        Buffer *out = NULL, *errors = NULL;
        HRESULT hr = E_FAIL;
        if (text) {
            if (op == 2)
                hr = compile(text, size, NULL, macros, &g_include, "main", profile, 0, 0, &out, &errors);
            else
                hr = (op == 4 ? legacy : family)(text, size, macros, &g_include, "main", profile, 0, &out, &errors, NULL);
        }
        write_u32((DWORD)hr);
        write_buffer(out);
        write_buffer(errors);
        for (DWORD i = 0; i < count; i++) { free((void *)macros[i].Name); free((void *)macros[i].Definition); }
        free(macros); free(text); free(dir); free(source); free(profile);
    }
    return 0;
}
