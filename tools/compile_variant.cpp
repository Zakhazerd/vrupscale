// Compiles variants of the DLL's compute shaders that are not in src/gen/shaders.bin, for the test harness:
// a permutation of src/permutations.h with more defines (ORACLE=3, say), each into <out dir>/<NAME>.cso. The
// harness hands those to the DLL in place of the built-in shader (VrUpscaleDebugShader; tools/ab/oracle.sh).
//   compile_variant.exe <shader dir> <ffx dir> <out dir> NAME[+DEF=VALUE[;DEF=VALUE...]] ...
// Same compiler and options as tools/compile_shaders.cpp (d3dcompiler_47.dll, cs_5_0).
#include <windows.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include "permutations.h"

struct Entry { const char *name, *file, *defs; };
static const Entry kEntries[] = {
#define X_ENTRY(name, file, defs) { #name, file, defs },
    VU_SHADER_LIST(X_ENTRY)
#undef X_ENTRY
};

static std::string g_dirs[2];

static bool ReadFile(const std::string &path, std::string &out)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    out.resize(n);
    bool ok = fread(&out[0], 1, n, f) == (size_t)n;
    fclose(f);
    return ok;
}

struct Inc : ID3DInclude {
    std::vector<std::string *> open;
    HRESULT STDMETHODCALLTYPE Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID *data, UINT *bytes) override
    {
        for (auto &d : g_dirs) {
            std::string *s = new std::string();
            if (ReadFile(d + "/" + name, *s)) {
                *data = s->data();
                *bytes = (UINT)s->size();
                open.push_back(s);
                return S_OK;
            }
            delete s;
        }
        return E_FAIL;
    }
    HRESULT STDMETHODCALLTYPE Close(LPCVOID p) override
    {
        for (size_t i = 0; i < open.size(); ++i)
            if (open[i]->data() == p) { delete open[i]; open.erase(open.begin() + i); break; }
        return S_OK;
    }
};

int main(int argc, char **argv)
{
    if (argc < 5) {
        fprintf(stderr, "usage: %s <shader dir> <ffx dir> <out dir> NAME[+DEF=VALUE;...] ...\n", argv[0]);
        return 2;
    }
    g_dirs[0] = argv[1];
    g_dirs[1] = argv[2];
    HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
    auto compile = m ? (pD3DCompile)GetProcAddress(m, "D3DCompile") : nullptr;
    if (!compile) {
        fprintf(stderr, "d3dcompiler_47.dll not found\n");
        return 2;
    }
    int fails = 0;
    for (int a = 4; a < argc; ++a) {
        std::string spec = argv[a], extra;
        const size_t plus = spec.find('+');
        if (plus != std::string::npos) { extra = spec.substr(plus + 1); spec.resize(plus); }
        const Entry *e = nullptr;
        for (const Entry &k : kEntries)
            if (spec == k.name) e = &k;
        if (!e) {
            fprintf(stderr, "no permutation named %s in src/permutations.h\n", spec.c_str());
            return 2;
        }
        std::string src;
        if (!ReadFile(g_dirs[0] + "/" + e->file, src)) {
            fprintf(stderr, "cannot read %s\n", e->file);
            return 2;
        }
        // "A=1;B=2" -> macro list: the permutation's own, then the extra ones
        std::string defs = std::string(e->defs) + (extra.empty() ? "" : ";" + extra);
        std::vector<std::string> names, values;
        for (size_t i = 0; i < defs.size();) {
            size_t j = defs.find(';', i);
            if (j == std::string::npos) j = defs.size();
            const std::string p = defs.substr(i, j - i);
            const size_t eq = p.find('=');
            if (!p.empty()) {
                names.push_back(p.substr(0, eq));
                values.push_back(eq == std::string::npos ? "1" : p.substr(eq + 1));
            }
            i = j + 1;
        }
        std::vector<D3D_SHADER_MACRO> macros;
        for (size_t k = 0; k < names.size(); ++k) macros.push_back({ names[k].c_str(), values[k].c_str() });
        macros.push_back({ nullptr, nullptr });

        Inc inc;
        ID3DBlob *code = nullptr, *err = nullptr;
        HRESULT hr = compile(src.data(), src.size(), e->file, macros.data(), &inc, "main", "cs_5_0",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
        if (err) {
            if (err->GetBufferSize() > 1 && (FAILED(hr) || getenv("VARIANT_WARNINGS")))
                fprintf(stderr, "%s:\n%.*s\n", e->name, (int)err->GetBufferSize(), (const char *)err->GetBufferPointer());
            err->Release();
        }
        if (FAILED(hr) || !code) {
            fprintf(stderr, "FAILED %s (0x%08lx)\n", e->name, (unsigned long)hr);
            ++fails;
            continue;
        }
        const std::string path = std::string(argv[3]) + "/" + e->name + ".cso";
        FILE *f = fopen(path.c_str(), "wb");
        if (!f) {
            fprintf(stderr, "cannot write %s\n", path.c_str());
            return 2;
        }
        fwrite(code->GetBufferPointer(), 1, code->GetBufferSize(), f);
        fclose(f);
        printf("%-16s %6zu B  (%s)\n", e->name, (size_t)code->GetBufferSize(), defs.c_str());
        code->Release();
    }
    return fails ? 1 : 0;
}
