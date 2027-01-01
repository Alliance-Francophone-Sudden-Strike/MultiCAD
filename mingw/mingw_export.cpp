/*
 * The Visual Studio build exports CADraw_Init via
 *     #pragma comment(linker, "/EXPORT:CADraw_Init=?InitializeModule@@YAPAXXZ")
 * in core/cad.cpp, which GCC ignores. Re-export it here instead. cadMulti.def
 * pins the exported name to exactly "CADraw_Init" (no leading _, no @n).
 */
extern void* InitializeModule();

extern "C" __declspec(dllexport) void* CADraw_Init(void)
{
    return InitializeModule();
}

#include "LiveZoom.h"

extern int GetZoomIndicatorExport(LiveZoom::Indicator* info);
extern int SetUiScaleExport(float scale, int logicalWidth, int logicalHeight);

extern "C" __declspec(dllexport) int GetZoomIndicator(LiveZoom::Indicator* info)
{
    return GetZoomIndicatorExport(info);
}

extern "C" __declspec(dllexport) int SetUiScale(float scale, int logicalWidth, int logicalHeight)
{
    return SetUiScaleExport(scale, logicalWidth, logicalHeight);
}

/*
 * libstdc++'s default terminate handler demangles the exception type name to
 * print it, pulling ~48KB of cp-demangle.o into the static build. A DLL loaded
 * by the game has nowhere to print it. Override with the abort the handler
 * would have reached anyway.
 */
#include <cstdlib>

namespace __gnu_cxx {
void __verbose_terminate_handler()
{
    std::abort();
}
}

/*
 * Only looked up when a smaller picture is scaled (core/ScaledPresenter.cpp). An import
 * would load Direct3D 11 into every game, next to cnc-ddraw's own renderer.
 */
#include <d3d11.h>

extern "C" HRESULT WINAPI D3D11CreateDeviceAndSwapChain(
    IDXGIAdapter* adapter, D3D_DRIVER_TYPE type, HMODULE software, UINT flags,
    const D3D_FEATURE_LEVEL* levels, UINT levelCount, UINT sdk, const DXGI_SWAP_CHAIN_DESC* desc,
    IDXGISwapChain** swapChain, ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context)
{
    static const auto create = reinterpret_cast<decltype(&D3D11CreateDeviceAndSwapChain)>(
        GetProcAddress(LoadLibraryW(L"d3d11.dll"), "D3D11CreateDeviceAndSwapChain"));
    return create ? create(adapter, type, software, flags, levels, levelCount, sdk, desc, swapChain, device,
                           level, context)
                  : E_NOTIMPL;
}
