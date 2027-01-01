/*
 * shaderc.c - compiles an HLSL file to the header that fxc /Fh would write.
 *   wine shaderc.exe in.hlsl vs_4_0|ps_4_0 variable out.h
 * The Visual Studio build runs fxc; `make shaders` runs this under Wine and its
 * output is committed in mingw/shaders, so a plain build needs no compiler.
 */
#include <windows.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv)
{
    if (argc != 5)
        return 2;

    FILE* in = fopen(argv[1], "rb");
    if (!in)
        return 2;
    static char source[65536];
    const size_t size = fread(source, 1, sizeof(source), in);
    fclose(in);

    ID3DBlob *code = NULL, *errors = NULL;
    const HRESULT hr = D3DCompile(source, size, argv[1], NULL, NULL, "main", argv[2],
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (errors)
        fprintf(stderr, "%s\n", (const char*)errors->lpVtbl->GetBufferPointer(errors));
    if (FAILED(hr))
    {
        fprintf(stderr, "%s: 0x%08lx\n", argv[1], (unsigned long)hr);
        return 1;
    }

    FILE* out = fopen(argv[4], "wb");
    if (!out)
        return 2;
    const unsigned char* bytes = code->lpVtbl->GetBufferPointer(code);
    const size_t count = code->lpVtbl->GetBufferSize(code);
    fprintf(out, "// Made by mingw/shaderc.c (make shaders). Do not edit.\nconst BYTE %s[] =\n{", argv[3]);
    for (size_t i = 0; i < count; ++i)
        fprintf(out, "%s%3u,", i % 16 ? " " : "\n    ", bytes[i]);
    fprintf(out, "\n};\n");
    fclose(out);
    return 0;
}
