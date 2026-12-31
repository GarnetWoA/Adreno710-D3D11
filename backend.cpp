#include "dxgi_factory.h"
#include <d3d11_4.h>
#include <string>
#include "d3d11_context_imm.h"
#include "d3d11_texture.h"
#include <tu_umd.h>
#include "backend.h"

// Keep both modules resident while DXVK workers can still execute.
static HMODULE loadIcd() {
    HMODULE self;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&loadIcd), &self)) return nullptr;
    std::wstring path(32768, 0);
    DWORD n = GetModuleFileNameW(self, path.data(), path.size());
    if (!n || n >= path.size()) return nullptr;
    path.resize(path.rfind(L'\\')+1);
    if (path.empty()) return nullptr;
    path += L"libvulkan_freedreno.dll";
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}

HRESULT backend(garnet_umd_runtime *rt, ID3D11Device5 **dev, ID3D11DeviceContext4 **ctx) {
    using namespace dxvk;
    static HMODULE icd = loadIcd();
    if (!icd) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    DxvkInstanceImportInfo args{};
    args.loaderProc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(icd,"vk_icdGetInstanceProcAddr"));
    if (!args.loaderProc) return E_NOINTERFACE;
    args.umd = rt;
    Com<IDXGIFactory> factory = new DxgiFactory(args, 0);
    Com<IDXGIAdapter> adapter;
    HRESULT hr = factory->EnumAdapters(0,&adapter);
    if (FAILED(hr)) return hr;
    Com<ID3D11Device> device;
    Com<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL levels[]{D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0};
    hr = D3D11CreateDevice(adapter.ptr(),D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,levels,2,
                           D3D11_SDK_VERSION,&device,nullptr,&context);
    if (FAILED(hr)) return hr;
    Com<ID3D11Device5> d;
    hr = device->QueryInterface(__uuidof(ID3D11Device5),reinterpret_cast<void**>(&d));
    if (FAILED(hr)) return hr;
    hr = context->QueryInterface(__uuidof(ID3D11DeviceContext4),reinterpret_cast<void**>(ctx));
    if (SUCCEEDED(hr)) { *dev=d.ptr(); (*dev)->AddRef(); }
    return hr;
}

void backendSubmit(ID3D11DeviceContext4 *ctx) {
    static_cast<dxvk::D3D11ImmediateContext*>(ctx)->ExecuteFlush(dxvk::GpuFlushType::ExplicitFlush, nullptr, true);
}

BackendSurface::BackendSurface(unsigned allocation, unsigned pitch, unsigned long long bytes, bool opened, bool primary) {
    static_assert(sizeof(dxvk::D3D11UmdSurface) <= sizeof(m_data));
    dxvk::t_umdSurface = new (m_data) dxvk::D3D11UmdSurface{allocation, pitch, bytes, opened, primary};
}
BackendSurface::~BackendSurface() { dxvk::t_umdSurface = nullptr; }
