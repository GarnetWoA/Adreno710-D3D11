#include "tritonCore.h"
#include "tritonHostCaps.h"
#include "tritonDxbc.h"
#include "tritonWa.h"
#include "layout_assert.h"
#include <vulkan/vulkan_core.h>
#include <tu_umd.h>
#include "surface.h"
#include "backend.h"
#include <type_traits>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

using Core = TRITON_DEVICE_CORE;
using Table = D3DWDDM2_0DDI_DEVICEFUNCS;
using Table21 = D3DWDDM2_1DDI_DEVICEFUNCS;
using Device = D3D10DDI_HDEVICE;
using Adapter = D3D10DDI_HADAPTER;
static_assert(offsetof(Table21,pfnAcquireResource)==sizeof(Table));

struct Res;
struct Dev {
    Core core;                             // first: Triton's entries see only this
    garnet_umd_runtime rt;                 // sType 0: no runtime, Turnip has its own D3DKMT device (umd_test)
    const D3DDDI_DEVICECALLBACKS *kt;
    PFNDDXGIDDI_PRESENTCB present;
    CRITICAL_SECTION lock;                 // DXGI entries come from other threads
    TRITON_WA_DEVICE wa;                   // core.pWa
    bool shared;                           // has surfaces others see: Flush must reach the kernel before it returns
};
struct Res {
    TRITON_RESOURCE_CORE core;             // first
    // What the resource stands for now; RotateResourceIdentities moves these with core.pResource.
    D3DKMT_HANDLE allocation;
    ID3D11Resource *companion;             // single-sample stand-in for a back buffer that cannot be shared itself
};
static_assert(offsetof(Dev,core)==0 && offsetof(Res,core)==0);
struct AdapterState { triton_host_caps11 caps; gg_query_out info; bool runtime; };

// ---- settings and log: environment GARNET_UMD_<NAME>, else HKLM\SOFTWARE\Garnet\Umd, value <Name> (REG_SZ)
static bool setting(const wchar_t *env, const wchar_t *value, wchar_t *out, DWORD count) noexcept {
    DWORD n=GetEnvironmentVariableW(env,out,count);
    if (n) return n<count;
    DWORD bytes=count*sizeof(wchar_t);
    return !RegGetValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\Garnet\\Umd",value,RRF_RT_REG_SZ,nullptr,out,&bytes) && *out;
}
static bool enabled(const wchar_t *env, const wchar_t *value) noexcept {
    wchar_t v[8];
    return setting(env,value,v,8) && *v!=L'0';
}
static bool disabled(const wchar_t *env, const wchar_t *value) noexcept {
    wchar_t v[8];
    return setting(env,value,v,8) && *v==L'0';
}
static const wchar_t *logPath() noexcept {
    static wchar_t path[1024];
    static const bool on=setting(L"GARNET_UMD_LOG",L"Log",path,1024);
    return on ? path : nullptr;
}
static void logLine(const char *msg) noexcept {
    const wchar_t *path=logPath();
    if (!path) return;
    DWORD keep=GetLastError();
    HANDLE file=CreateFileW(path,FILE_APPEND_DATA,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_ALWAYS,0,nullptr);
    if (file!=INVALID_HANDLE_VALUE) {
        char line[2048];
        int len=snprintf(line,sizeof(line),"%lu:%lu: %.2000s",GetCurrentProcessId(),GetCurrentThreadId(),msg);
        while (len>0 && (line[len-1]=='\n' || line[len-1]=='\r')) --len;
        line[len++]='\n';
        DWORD written;
        WriteFile(file,line,len,&written,nullptr);
        CloseHandle(file);
    }
    SetLastError(keep);
}
template<class... A> static void logf(const char *format, A... args) noexcept {
    if (!logPath()) return;
    char line[512];
    snprintf(line,sizeof(line),format,args...);
    logLine(line);
}
extern "C" void triton_log_raw(const char *line) { logLine(line); }
extern "C" int DXVK_umd_log_output(const char *line) { logLine(line); return 0; }

// Compatibility with the MIT neptune token builder.
SIZE_T tritonDxbcTokenBytes(const UINT *code) { return SIZE_T(code[1])*4; }
const TritonDxbcSig *tritonSoResolve(const TritonDxbcSig *s, UINT n, UINT stream, UINT reg,
                                    BYTE mask, BYTE *start, BYTE *count) {
    for (UINT i=0;i<n;++i) {
        if (s[i].Stream!=stream || s[i].Register!=reg || !mask || (s[i].Mask&mask)!=mask) continue;
        *start=__builtin_ctz(mask)-__builtin_ctz(s[i].Mask);
        *count=__builtin_popcount(mask);
        return s+i;
    }
    return nullptr;
}

// ---- entry guards: one thread at a time in the device, no C++ exception leaves
static Dev *dev(Device d) { return static_cast<Dev*>(d.pDrvPrivate); }
static Core *core(Device d) { return static_cast<Core*>(d.pDrvPrivate); }
static Res *res(D3D10DDI_HRESOURCE h) { return static_cast<Res*>(h.pDrvPrivate); }
// The runtime's callbacks belong to the thread that is inside a DDI call; Turnip asks before each one.
static thread_local const Dev *insideDdi;
struct Inside {
    const Dev *before;
    explicit Inside(const Dev *d) : before(std::exchange(insideDdi,d)) {}
    ~Inside() { insideDdi=before; }
    Inside(const Inside&)=delete;
};
static int inside(const garnet_umd_runtime *rt, const char *callback) {
    if (insideDdi && &insideDdi->rt==rt) return 1;
    if (callback) logf("BUG: %s from a thread outside the DDI, refused",callback);
    return 0;
}
struct Locked {
    CRITICAL_SECTION *cs;
    std::optional<Inside> in;
    explicit Locked(Dev *d) : cs(&d->lock) { EnterCriticalSection(cs); in.emplace(d); }
    ~Locked() { in.reset(); LeaveCriticalSection(cs); }
    Locked(const Locked&)=delete;
};
static void report(Device d, HRESULT hr) noexcept {
    try { core(d)->pUMCallbacks->pfnSetErrorCb(core(d)->hRTCoreLayer,hr); }
    catch (...) { logLine("SetErrorCb exception"); }
}
static const Table stubs=[] { Table t{}; tritonFillWDDM2_0DeviceFuncs(&t); return t; }();
template<auto Fn, class Signature> struct Guard;
template<auto Fn, class R, class... A> struct Guard<Fn,R(*)(Device,A...)> {
    static R call(Device d,A... args) noexcept {
        Locked hold(dev(d));
        try {
            if constexpr (std::is_member_object_pointer_v<decltype(Fn)>) return (stubs.*Fn)(d,args...);
            else return Fn(d,args...);
        } catch (...) {
            logLine("device entry exception");
            report(d,D3DDDIERR_DEVICEREMOVED);
            if constexpr (std::is_same_v<R,HRESULT>) return E_FAIL;
            else if constexpr (!std::is_void_v<R>) return R{};
        }
    }
};

// ---- kernel side
// Turnip hears from the kernel; DXVK also from a failed submit or wait.
static bool lost(Dev *d) { return (d->rt.state && d->rt.lost(d->rt.state)) || FAILED(d->core.pDev->GetDeviceRemovedReason()); }
// The frame is on the kernel context when this returns. What is queued on the same context next, a present or the release of a
// token, runs after it, so nobody waits for the GPU here.
static HRESULT submit(Dev *d) {
    try { if (!lost(d)) backendSubmit(d->core.pCtx); }
    catch (...) { logLine("submit exception"); return D3DDDIERR_DEVICEREMOVED; } // a Destroy call must still free the allocation
    return lost(d) ? D3DDDIERR_DEVICEREMOVED : S_OK;
}
static void deallocate(Dev *d, D3D10DDI_HRTRESOURCE rt) {
    D3DDDICB_DEALLOCATE a{};
    a.hResource=rt.handle; // everything the runtime resource holds
    HRESULT hr=d->kt->pfnDeallocateCb(d->core.hRTDevice.handle,&a);
    if (FAILED(hr)) logf("Deallocate %08lx",hr);
}
static HRESULT allocate(Dev *d, D3D10DDI_HRTRESOURCE rt, gw_surface *s, const DXGI_DDI_PRIMARY_DESC *primary, D3DKMT_HANDLE *out) {
    D3DDDI_ALLOCATIONINFO2 info{};
    info.pPrivateDriverData=s;
    info.PrivateDriverDataSize=sizeof(*s);
    if (primary) {
        info.Flags.Primary=1; info.VidPnSourceId=primary->VidPnSourceId;
        s->rotation=primary->ModeDesc.Rotation; // the kernel driver tells Windows (DescribeAllocation)
        logf("primary flags %x mode %ux%u rotation %u",primary->Flags,primary->ModeDesc.Width,primary->ModeDesc.Height,unsigned(primary->ModeDesc.Rotation));
    }
    D3DDDICB_ALLOCATE a{};
    a.hResource=rt.handle;
    a.NumAllocations=1;
    a.pAllocationInfo2=&info;
    HRESULT hr=d->kt->pfnAllocateCb(d->core.hRTDevice.handle,&a);
    *out=info.hAllocation;
    return FAILED(hr) ? hr : *out ? S_OK : E_FAIL;
}

// ---- resources
constexpr UINT unsupportedMisc=D3D10_DDI_RESOURCE_MISC_REMOTE|D3DWDDM1_3DDI_RESOURCE_MISC_CROSS_ADAPTER|D3DWDDM1_3DDI_RESOURCE_MISC_TILED|
    D3DWDDM1_3DDI_RESOURCE_MISC_TILE_POOL|D3DWDDM2_0DDI_RESOURCE_MISC_HW_PROTECTED;
SIZE_T APIENTRY tritonCalcPrivateResourceSize(Device,const D3D11DDIARG_CREATERESOURCE*) { return sizeof(Res); }
SIZE_T APIENTRY tritonCalcPrivateOpenedResourceSize(Device,const D3D10DDIARG_OPENRESOURCE*) { return sizeof(Res); }
// Kernel driver: primaries are 87/88 and exactly as large as the screen (dp_surface_ok).
static HRESULT createShared(Dev *d,const D3D11DDIARG_CREATERESOURCE *a,Res *r,D3D10DDI_HRTRESOURCE rt) {
    const bool sharedFlag=a->MiscFlags&D3D10_DDI_RESOURCE_MISC_SHARED;
    if (!d->kt || a->ResourceDimension!=D3D10DDIRESOURCE_TEXTURE2D || a->Usage==D3D10_DDI_USAGE_STAGING) return DXGI_ERROR_UNSUPPORTED;
    const bool simple=a->MipLevels==1 && a->ArraySize==1 && a->SampleDesc.Count==1;
    if (!simple && (sharedFlag || a->pPrimaryDesc)) return DXGI_ERROR_UNSUPPORTED;
    gw_surface s;
    if (!gs_describe(&s,r->core.Width,r->core.Height,a->Format,a->pPrimaryDesc!=nullptr)) return DXGI_ERROR_UNSUPPORTED;
    HRESULT hr=allocate(d,rt,&s,a->pPrimaryDesc,&r->allocation);
    if (FAILED(hr) && a->pPrimaryDesc && (a->pPrimaryDesc->Flags&DXGI_DDI_PRIMARY_OPTIONAL)) {
        // Another size or format than the screen: the runtime copies instead of flipping when told so.
        logf("optional primary refused: %08lx",hr);
        a->pPrimaryDesc->DriverFlags|=DXGI_DDI_PRIMARY_DRIVER_FLAG_NO_SCANOUT;
        s.flags&=~GW_PRIMARY; s.rotation=0;
        hr=allocate(d,rt,&s,nullptr,&r->allocation);
    }
    if (FAILED(hr)) return hr;
    // The runtime's allocation does the sharing, DXVK sees a plain texture. Whoever opens it samples it.
    auto plain=*a;
    plain.MiscFlags=0;
    plain.BindFlags=(a->BindFlags|D3D10_DDI_BIND_RENDER_TARGET|D3D10_DDI_BIND_SHADER_RESOURCE)&~D3D10_DDI_BIND_PRESENT;
    plain.pPrimaryDesc=nullptr;
    if (simple) {
        BackendSurface scope(r->allocation,s.pitch,s.bytes,false,s.flags&GW_PRIMARY);
        hr=tritonResourceCreateHost(&d->core,&r->core,&plain,0,0);
    } else {
        // Blt-model back buffer with samples, mips or slices: it keeps its storage and a stand-in is presented.
        auto own=*a;
        own.BindFlags&=~D3D10_DDI_BIND_PRESENT;
        hr=tritonResourceCreateHost(&d->core,&r->core,&own,0,0);
        if (SUCCEEDED(hr)) {
            D3D11_TEXTURE2D_DESC t{s.width,s.height,1,1,a->Format,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,0,0};
            ID3D11Texture2D *tex=nullptr;
            BackendSurface scope(r->allocation,s.pitch,s.bytes,false,false);
            hr=d->core.pDev->CreateTexture2D(&t,nullptr,&tex);
            r->companion=reinterpret_cast<ID3D11Resource*>(tex);
        }
    }
    if (SUCCEEDED(hr)) d->shared=true;
    return hr;
}
static void swapStorage(Res *x, Res *y) {
    std::swap(x->core.pResource,y->core.pResource);
    std::swap(x->allocation,y->allocation);
    std::swap(x->companion,y->companion);
}
static HRESULT newViews(Dev *d, Res *r) { return tritonResourceRecreateViews(&d->core,&r->core); }
static void rebind(Dev *d) { // the runtime binds the new views again
    auto cb=d->core.pUMCallbacks;
    auto rt=d->core.hRTCoreLayer;
    const UINT srvs=D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT;
    cb->pfnStateVsSrvCb(rt,0,srvs); cb->pfnStateGsSrvCb(rt,0,srvs); cb->pfnStatePsSrvCb(rt,0,srvs);
    cb->pfnStateHsSrvCb(rt,0,srvs); cb->pfnStateDsSrvCb(rt,0,srvs); cb->pfnStateCsSrvCb(rt,0,srvs);
    cb->pfnStateCsUavCb(rt,0,D3D11_1_UAV_SLOT_COUNT);
    cb->pfnStateOmRenderTargetsCb(rt);
}
// The runtime rotates its kernel allocations with the buffers (OBSERVED on 26200): what it frees with r is what r stands for now.
static void dropResource(Dev *d, Res *r) {
    if (auto p=std::exchange(r->core.pResource,nullptr)) p->Release();
    if (auto p=std::exchange(r->companion,nullptr)) p->Release();
    if (!r->allocation) return;
    // DXVK drops its reference when the GPU is done, on another thread: take the allocation away from it first.
    submit(d);
    logf("detach h=%x",r->allocation);
    if (d->rt.state) d->rt.detach(d->rt.state,r->allocation);
    deallocate(d,r->core.hRTResource);
    r->allocation=0;
}
void APIENTRY tritonCreateResource(Device h,const D3D11DDIARG_CREATERESOURCE *a,D3D10DDI_HRESOURCE hr_,D3D10DDI_HRTRESOURCE rt) {
    Dev *d=dev(h);
    Res *r=res(hr_);
    *r={};
    tritonResourceCoreInit(&r->core,a,rt);
    HRESULT hr;
    if (a->MiscFlags&unsupportedMisc) hr=DXGI_ERROR_UNSUPPORTED;
    else if (a->pPrimaryDesc || (a->BindFlags&D3D10_DDI_BIND_PRESENT) || (a->MiscFlags&D3D10_DDI_RESOURCE_MISC_SHARED)) {
        hr=createShared(d,a,r,rt);
        logf("CreateResource %ux%u dim %u fmt %u bind %x misc %x usage %u samples %u mips %u primary %d alloc %x: %08lx",r->core.Width,r->core.Height,
             unsigned(a->ResourceDimension),unsigned(a->Format),a->BindFlags,a->MiscFlags,a->Usage,a->SampleDesc.Count,a->MipLevels,
             a->pPrimaryDesc!=nullptr,r->allocation,hr);
    } else hr=tritonResourceCreateHost(&d->core,&r->core,a,0,0);
    if (FAILED(hr)) {
        dropResource(d,r); // the runtime does not call DestroyResource after a failed create
        if (!(a->MiscFlags&D3D10_DDI_RESOURCE_MISC_SHARED) && !a->pPrimaryDesc)
            logf("CreateResource failed: dim %u fmt %u bind %x misc %x usage %u: %08lx",unsigned(a->ResourceDimension),unsigned(a->Format),a->BindFlags,a->MiscFlags,a->Usage,hr);
        tritonSetCreateErrorIn(&d->core,lost(d)?D3DDDIERR_DEVICEREMOVED:hr,"CreateResource");
    }
}
void APIENTRY tritonOpenResource(Device h,const D3D10DDIARG_OPENRESOURCE *a,D3D10DDI_HRESOURCE hr_,D3D10DDI_HRTRESOURCE rt) {
    Dev *d=dev(h);
    Res *r=res(hr_);
    *r={};
    gw_surface s{};
    HRESULT hr=DXGI_ERROR_UNSUPPORTED;
    if (d->kt && a && a->NumAllocations==1 && a->pOpenAllocationInfo2 && a->pOpenAllocationInfo2->hAllocation &&
        gs_valid(a->pOpenAllocationInfo2->pPrivateDriverData,a->pOpenAllocationInfo2->PrivateDriverDataSize,&s)) {
        D3D11_TEXTURE2D_DESC t{s.width,s.height,1,1,DXGI_FORMAT(s.format),{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,0,0};
        tritonResourceCoreInitOpened(&r->core,&t,rt);
        r->allocation=a->pOpenAllocationInfo2->hAllocation;
        BackendSurface scope(r->allocation,s.pitch,s.bytes,true,s.flags&GW_PRIMARY);
        ID3D11Texture2D *tex=nullptr;
        hr=d->core.pDev->CreateTexture2D(&t,nullptr,&tex);
        r->core.pResource=reinterpret_cast<ID3D11Resource*>(tex);
    }
    logf("OpenResource allocs %u private %u: %ux%u pitch %u fmt %u flags %x bytes %llu: %08lx",a?a->NumAllocations:0,
         a&&a->pOpenAllocationInfo2?a->pOpenAllocationInfo2->PrivateDriverDataSize:0,s.width,s.height,s.pitch,s.format,s.flags,(unsigned long long)s.bytes,hr);
    if (FAILED(hr)) {
        // The runtime opened the allocation and closes it itself after a failed open.
        if (r->allocation && d->rt.state)
            d->rt.detach(d->rt.state,r->allocation);
        tritonSetCreateErrorIn(&d->core,lost(d)?D3DDDIERR_DEVICEREMOVED:hr,"OpenResource");
        return;
    }
    d->shared=true;
}
void APIENTRY tritonDestroyResource(Device h,D3D10DDI_HRESOURCE hr) {
    tritonForgetWritten(core(h),&res(hr)->core);
    dropResource(dev(h),res(hr));
}
BOOL APIENTRY tritonFlush_WDDM2_0(Device h,UINT,UINT) {
    Dev *d=dev(h);
    if (!d->shared && !lost(d)) d->core.pCtx->Flush();
    else if (FAILED(submit(d))) report(h,D3DDDIERR_DEVICEREMOVED);
    return TRUE;
}
// DDI 2.1: the runtime no longer flushes around shared surfaces; keyed mutexes and shared fences arrive as tokens.
void APIENTRY tritonAcquireResource(Device h,D3D10DDI_HRESOURCE,HANDLE token) {
    Dev *d=dev(h);
    if (!token || !d->rt.state || !d->kt->pfnAcquireResourceCb) return;
    // What was recorded before did not wait for the other device, which may be waiting for it.
    if (FAILED(submit(d))) { report(h,D3DDDIERR_DEVICEREMOVED); return; }
    D3DDDICB_SYNCTOKEN a{token,1,&d->rt.context};
    HRESULT hr;
    hr=d->kt->pfnAcquireResourceCb(d->core.hRTDevice.handle,&a);
    if (FAILED(hr)) logf("AcquireResourceCb %08lx",hr);
}
void APIENTRY tritonReleaseResource(Device h,D3D10DDI_HRESOURCE,HANDLE token) {
    Dev *d=dev(h);
    if (!d->rt.state) return;
    if (FAILED(submit(d))) report(h,D3DDDIERR_DEVICEREMOVED); // the token goes back even so: others wait for it
    if (!token || !d->kt->pfnReleaseResourceCb) return;
    D3DDDICB_SYNCTOKEN a{token,1,&d->rt.context};
    HRESULT hr;
    hr=d->kt->pfnReleaseResourceCb(d->core.hRTDevice.handle,&a);
    if (FAILED(hr)) logf("ReleaseResourceCb %08lx",hr);
}

// ---- DXGI. The order of work in rotate and blt follows Triton's winsys/tritonDxgi.c (MIT, see NOTICES).
static void amortize(Dev *d) { // lets the runtime run its deferred Destroy calls, on this thread
    if (auto cb=d->core.pUMCallbacks->pfnPerformAmortizedProcessingCb) cb(d->core.hRTCoreLayer);
}
template<class T> static Res *surface(T h) { return reinterpret_cast<Res*>(h); }
// Several surfaces: only the last one goes to PresentCb (DXGI_DDI_ARG_PRESENT1); the others only need their work on the context first.
static HRESULT presentCommon(Dev *d, const DXGI_DDI_ARG_PRESENTSURFACE *list, UINT count, Res *dst, void *cookie) {
    // Success means exactly one PresentCb. Everything it cannot take is refused before any work.
    if (!d->rt.state || !d->present) return DXGI_ERROR_UNSUPPORTED;
    for (UINT i=0;i<count;i++) {
        Res *s=surface(list[i].hSurface);
        if (!s || !s->core.pResource) return E_INVALIDARG;
        if (!s->allocation || (dst && !dst->allocation)) {
            logf("Present refused: %s has no allocation",s->allocation?"destination":"source");
            return DXGI_ERROR_INVALID_CALL;
        }
    }
    Res *src=surface(list[count-1].hSurface);
    for (UINT i=0;i<count;i++) {
        Res *src=surface(list[i].hSurface);
        if (!src->companion) continue;
        if (src->core.SampleDesc.Count>1)
            d->core.pCtx->ResolveSubresource(src->companion,0,src->core.pResource,0,src->core.Format);
        else d->core.pCtx->CopySubresourceRegion(src->companion,0,0,0,0,src->core.pResource,0,nullptr);
    }
    HRESULT hr=submit(d);
    if (FAILED(hr)) return hr;
    DXGIDDICB_PRESENT a{};
    a.hSrcAllocation=src->allocation;
    a.hDstAllocation=dst?dst->allocation:0;
    a.pDXGIContext=cookie;
    a.hContext=d->rt.context;
    hr=d->present(d->core.hRTDevice.handle,&a);
    static LONG total;
    LONG n=InterlockedIncrement(&total);
    if (FAILED(hr) || n<=16 || !(n&1023)) logf("Present #%ld src %x dst %x: %08lx",n,a.hSrcAllocation,a.hDstAllocation,hr);
    amortize(d);
    return hr;
}
// Shared surfaces and back buffers have one subresource; of a companion's original only the first is presented.
static HRESULT presentable(UINT src, UINT dst, UINT flags) {
    DXGI_DDI_PRESENT_FLAGS stereo{};
    stereo.PreferRight=stereo.TemporaryMono=1;
    if (!src && !dst && !(flags&stereo.Value)) return S_OK;
    logf("Present refused: subresource %u -> %u flags %x",src,dst,flags);
    return DXGI_ERROR_UNSUPPORTED;
}
static HRESULT dxPresent(Dev *d,DXGI_DDI_ARG_PRESENT *a) {
    HRESULT hr=presentable(a->SrcSubResourceIndex,a->DstSubResourceIndex,a->Flags.Value);
    const DXGI_DDI_ARG_PRESENTSURFACE one{a->hSurfaceToPresent,0};
    return FAILED(hr) ? hr : presentCommon(d,&one,1,surface(a->hDstResource),a->pDXGIContext);
}
static HRESULT dxPresent1(Dev *d,DXGI_DDI_ARG_PRESENT1 *a) {
    if (!a->SurfacesToPresent || !a->phSurfacesToPresent) return E_INVALIDARG;
    for (UINT i=0;i<a->SurfacesToPresent;i++) {
        HRESULT hr=presentable(a->phSurfacesToPresent[i].SubResourceIndex,a->DstSubResourceIndex,a->Flags.Value);
        if (FAILED(hr)) return hr;
    }
    return presentCommon(d,a->phSurfacesToPresent,a->SurfacesToPresent,surface(a->hDstResource),a->pDXGIContext);
}
static HRESULT dxGamma(Dev*,DXGI_DDI_ARG_GET_GAMMA_CONTROL_CAPS *a) {
    if (!a->pGammaCapabilities) return E_INVALIDARG;
    auto c=a->pGammaCapabilities;
    c->ScaleAndOffsetSupported=FALSE; c->MaxConvertedValue=1; c->MinConvertedValue=0; c->NumGammaControlPoints=0;
    return S_OK;
}
static HRESULT dxSetDisplayMode(Dev *d,DXGI_DDI_ARG_SETDISPLAYMODE *a) {
    Res *r=surface(a->hResource);
    if (!r || !r->allocation || !d->kt) return E_INVALIDARG;
    HRESULT hr=submit(d);
    if (FAILED(hr)) return hr;
    D3DDDICB_SETDISPLAYMODE m{};
    m.hPrimaryAllocation=r->allocation;
    hr=d->kt->pfnSetDisplayModeCb(d->core.hRTDevice.handle,&m);
    logf("SetDisplayMode %x: %08lx",r->allocation,hr);
    return hr;
}
static HRESULT dxPriority(Dev*,DXGI_DDI_ARG_SETRESOURCEPRIORITY*) { return S_OK; }
static HRESULT dxResidency(Dev*,DXGI_DDI_ARG_QUERYRESOURCERESIDENCY *a) { // every allocation is made resident when created and stays so
    if (!a->pStatus) return E_INVALIDARG;
    for (SIZE_T i=0;i<a->Resources;i++) a->pStatus[i]=DXGI_DDI_RESIDENCY_FULLY_RESIDENT;
    return S_OK;
}
static HRESULT dxRotate(Dev *d,DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES *a) {
    const UINT n=a->Resources;
    if (n<2 || !a->pResources) return S_OK;
    for (UINT i=0;i<n;i++) {
        Res *r=surface(a->pResources[i]);
        if (!r || !r->core.pResource) { logf("RotateResourceIdentities: buffer %u has no storage",i); return E_INVALIDARG; }
    }
    for (UINT i=0;i+1<n;i++) swapStorage(surface(a->pResources[i]),surface(a->pResources[i+1])); // 0 <- 1 <- 2 ... <- 0
    HRESULT hr=S_OK;
    for (UINT i=0;i<n;i++) {
        HRESULT v=newViews(d,surface(a->pResources[i]));
        if (FAILED(v)) hr=v;
    }
    rebind(d);
    if (FAILED(hr)) logf("RotateResourceIdentities %08lx",hr);
    return hr;
}
static void extent(const Res *r, UINT sub, UINT *w, UINT *h) {
    const UINT mip=sub%(r->core.MipLevels?r->core.MipLevels:1);
    *w=r->core.Width>>mip?r->core.Width>>mip:1;
    *h=r->core.Height>>mip?r->core.Height>>mip:1;
}
static HRESULT bltDone(Dev *d, bool present) {
    HRESULT hr=submit(d);
    if (present) amortize(d);
    return hr;
}
static HRESULT blt(Dev *d, Res *dst, UINT dstSub, RECT to, Res *src, UINT srcSub, RECT from, DXGI_DDI_ARG_BLT_FLAGS flags, DXGI_DDI_MODE_ROTATION rotate) {
    if (!dst || !src || !dst->core.pResource || !src->core.pResource) return E_INVALIDARG;
    if (flags.Resolve) {
        d->core.pCtx->ResolveSubresource(dst->core.pResource,dstSub,src->core.pResource,srcSub,dst->core.Format);
        return bltDone(d,flags.Present);
    }
    UINT sw,sh,dw,dh;
    extent(src,srcSub,&sw,&sh);
    extent(dst,dstSub,&dw,&dh);
    auto clamp=[](RECT &r,UINT w,UINT h) {
        r.left=std::max<LONG>(r.left,0); r.top=std::max<LONG>(r.top,0); r.right=std::min(r.right,LONG(w)); r.bottom=std::min(r.bottom,LONG(h));
        return r.left<r.right && r.top<r.bottom;
    };
    const RECT wanted=to;
    if (!clamp(from,sw,sh)) return E_INVALIDARG;
    const bool turned=rotate==DXGI_DDI_MODE_ROTATION_ROTATE90 || rotate==DXGI_DDI_MODE_ROTATION_ROTATE180 || rotate==DXGI_DDI_MODE_ROTATION_ROTATE270;
    if (!clamp(to,dw,dh)) {
        if (wanted.left<wanted.right && wanted.top<wanted.bottom) return bltDone(d,flags.Present); // outside
        // No rectangle: at the given corner in the source's size, or everything when it has to be drawn.
        if (turned || flags.Stretch || flags.Convert || src->core.Format!=dst->core.Format) to={0,0,LONG(dw),LONG(dh)};
        else {
            to={wanted.left,wanted.top,wanted.left+from.right-from.left,wanted.top+from.bottom-from.top};
            if (!clamp(to,dw,dh)) return E_INVALIDARG;
            from.right=from.left+to.right-to.left; from.bottom=from.top+to.bottom-to.top;
        }
    }
    const bool same=to.right-to.left==from.right-from.left && to.bottom-to.top==from.bottom-from.top;
    if (turned || !same || src->core.Format!=dst->core.Format) {
        if (src->core.SampleDesc.Count>1 || dst->core.SampleDesc.Count>1) { logLine("Blt: stretched multisampled surface"); return DXGI_ERROR_UNSUPPORTED; }
        // Shared surfaces are created with views of their sRGB twin.
        HRESULT hr=triton_blt_stretch(&d->core,&dst->core,dstSub,&to,&src->core,srcSub,&from,rotate,dst->allocation?TRITON_BLT_DST_MUTABLE:0);
        if (FAILED(hr)) { logf("Blt %u -> %u: %08lx",unsigned(src->core.Format),unsigned(dst->core.Format),hr); return hr; }
    } else {
        D3D11_BOX box{UINT(from.left),UINT(from.top),0,UINT(from.right),UINT(from.bottom),1};
        d->core.pCtx->CopySubresourceRegion(dst->core.pResource,dstSub,to.left,to.top,0,src->core.pResource,srcSub,&box);
    }
    return bltDone(d,flags.Present);
}
static HRESULT dxBlt(Dev *d,DXGI_DDI_ARG_BLT *a) {
    Res *src=surface(a->hSrcResource);
    if (!src) return E_INVALIDARG;
    UINT w,h;
    extent(src,a->SrcSubresource,&w,&h);
    return blt(d,surface(a->hDstResource),a->DstSubresource,{LONG(a->DstLeft),LONG(a->DstTop),LONG(a->DstRight),LONG(a->DstBottom)},
               src,a->SrcSubresource,{0,0,LONG(w),LONG(h)},a->Flags,a->Rotate);
}
static HRESULT dxBlt1(Dev *d,DXGI_DDI_ARG_BLT1 *a) {
    return blt(d,surface(a->hDstResource),a->DstSubresource,{LONG(a->DstLeft),LONG(a->DstTop),LONG(a->DstRight),LONG(a->DstBottom)},
               surface(a->hSrcResource),a->SrcSubresource,{LONG(a->SrcLeft),LONG(a->SrcTop),LONG(a->SrcRight),LONG(a->SrcBottom)},a->Flags,a->Rotate);
}
static HRESULT dxResolveShared(Dev *d,DXGI_DDI_ARG_RESOLVESHAREDRESOURCE*) { return submit(d); } // one storage for all: nothing to copy
static HRESULT dxOffer(Dev*,DXGI_DDI_ARG_OFFERRESOURCES*) { return S_OK; } // a hint; nothing is ever discarded
static HRESULT dxReclaim(Dev*,DXGI_DDI_ARG_RECLAIMRESOURCES *a) {
    if (a->pDiscarded) for (UINT i=0;i<a->Resources;i++) a->pDiscarded[i]=FALSE;
    return S_OK;
}
static HRESULT dxOffer1(Dev*,DXGI_DDI_ARG_OFFERRESOURCES1*) { return S_OK; }
static HRESULT dxReclaim1(Dev*,DXGI_DDI_ARG_RECLAIMRESOURCES1 *a) {
    if (a->pResults) for (UINT i=0;i<a->Resources;i++) a->pResults[i]=D3DDDI_RECLAIM_RESULT_OK;
    return S_OK;
}
static HRESULT dxDuration(Dev*,DXGI_DDI_ARG_CHECKPRESENTDURATIONSUPPORT *a) { a->ClosestSmallerDuration=a->ClosestLargerDuration=0; return S_OK; }
static HRESULT dxTrim(Dev*,DXGI_DDI_ARG_TRIMRESIDENCYSET*) { return S_OK; }
static HRESULT dxOverlayColor(Dev*,DXGI_DDI_ARG_CHECKMULTIPLANEOVERLAYCOLORSPACESUPPORT *a) { a->Supported=FALSE; return S_OK; }

template<auto Fn, class Signature> struct Dx;
template<auto Fn, class A> struct Dx<Fn,HRESULT(*)(Dev*,A*)> {
    static HRESULT APIENTRY call(A *a) noexcept {
        if (!a || !a->hDevice) return E_INVALIDARG;
        Dev *d=reinterpret_cast<Dev*>(a->hDevice);
        Locked hold(d);
        try { return Fn(d,a); }
        catch (...) { logLine("DXGI entry exception"); return D3DDDIERR_DEVICEREMOVED; }
    }
};
template<auto Fn> constexpr auto dx=&Dx<Fn,decltype(Fn)>::call;
// Overlay entries stay NULL: that is how the runtime learns there are none.
template<class T> static void fillDxgi(T *t) {
    *t={};
    t->pfnPresent=dx<dxPresent>; t->pfnGetGammaCaps=dx<dxGamma>; t->pfnSetDisplayMode=dx<dxSetDisplayMode>;
    t->pfnSetResourcePriority=dx<dxPriority>; t->pfnQueryResourceResidency=dx<dxResidency>;
    t->pfnRotateResourceIdentities=dx<dxRotate>; t->pfnBlt=dx<dxBlt>; t->pfnResolveSharedResource=dx<dxResolveShared>;
    t->pfnBlt1=dx<dxBlt1>; t->pfnReclaimResources=dx<dxReclaim>; t->pfnPresent1=dx<dxPresent1>;
    t->pfnCheckPresentDurationSupport=dx<dxDuration>; t->pfnTrimResidencySet=dx<dxTrim>;
    t->pfnCheckMultiplaneOverlayColorSpaceSupport=dx<dxOverlayColor>;
    if constexpr (std::is_same_v<T,DXGI1_5_DDI_BASE_FUNCTIONS>) { t->pfnOfferResources1=dx<dxOffer1>; t->pfnReclaimResources1=dx<dxReclaim1>; }
    else t->pfnOfferResources=dx<dxOffer>;
}

// ---- device
static void destroyDevice(Dev *d) noexcept {
    Inside in(d);
    try {
        Core *c=&d->core;
        if (c->pBlitVS) c->pBlitVS->Release();
        if (c->pBlitPS) c->pBlitPS->Release();
        if (c->pBlitSampler) c->pBlitSampler->Release();
        if (c->pBlitCB) c->pBlitCB->Release();
        if (c->pSigScratch) HeapFree(GetProcessHeap(),0,c->pSigScratch);
        if (c->pCtx) {
            try { c->pCtx->ClearState(); c->pCtx->Flush(); }
            catch (...) { logLine("DestroyDevice: device lost"); }
            c->pCtx->Release();
        }
        if (c->pDev) c->pDev->Release();
    } catch (...) { logLine("DestroyDevice exception"); }
    // Turnip clears state with the instance. Otherwise something still holds DXVK: the callbacks die with this call, so stop using them.
    if (d->rt.state) { logLine("DestroyDevice: DXVK instance still referenced"); d->rt.shutdown(d->rt.state); }
    DeleteCriticalSection(&d->lock);
}
void APIENTRY tritonDestroyDevice(Device h) { logLine("DestroyDevice"); destroyDevice(dev(h)); }
static bool offer21() noexcept { static const bool on=enabled(L"GARNET_UMD_DDI21",L"Ddi21"); return on; }
static HRESULT versions(Adapter,UINT *n,UINT64 *v) noexcept {
    if (!n) return E_INVALIDARG;
    const UINT64 have[]{D3DWDDM2_0_DDI_SUPPORTED,D3DWDDM2_1_DDI_SUPPORTED};
    const UINT count=offer21()?2:1;
    logf("GetSupportedVersions room %u offered %u",v?*n:0,count);
    if (!v) { *n=count; return S_OK; }
    if (*n>count) *n=count;
    memcpy(v,have,*n*sizeof(*v));
    return S_OK;
}
static bool known(UINT interface_) {
    return interface_==D3DWDDM2_0_DDI_INTERFACE_VERSION || (offer21() && interface_==D3DWDDM2_1_DDI_INTERFACE_VERSION);
}
static SIZE_T deviceSize(Adapter,const D3D10DDIARG_CALCPRIVATEDEVICESIZE *a) noexcept {
    if (!a) return 0;
    logf("CalcPrivateDeviceSize interface %08x version %08x flags %x",a->Interface,a->Version,a->Flags);
    return known(a->Interface)?sizeof(Dev):0;
}
static HRESULT create(Adapter ad,D3D10DDIARG_CREATEDEVICE *a) noexcept {
    if (!a || !a->hDrvDevice.pDrvPrivate || !a->pWDDM2_0DeviceFuncs || !a->p11UMCallbacks || !a->p11UMCallbacks->pfnSetErrorCb) return E_INVALIDARG;
    logf("CreateDevice interface %08x version %08x flags %x callbacks %d",a->Interface,a->Version,a->Flags,a->pKTCallbacks!=nullptr);
    if (!known(a->Interface)) return E_NOINTERFACE;
    Dev *d=dev(a->hDrvDevice);
    *d={};
    InitializeCriticalSection(&d->lock);
    Inside in(d);
    HRESULT hr=E_FAIL;
    try {
        Core *c=&d->core;
        c->hRTDevice=a->hRTDevice; c->uIfVersion=a->Interface;
        // The runtime does not tell the type of vertex inputs: Triton calls them float, wrong for integers. Take it from the layout.
        static const bool raw=disabled(L"GARNET_UMD_INTINPUT",L"IntInput");
        triton_wa_init(&d->wa.cfg,raw?0:TRITON_WA_TYPE_VS_INPUT_FROM_VERTEX_FORMAT);
        c->pWa=&d->wa;
        c->hRTCoreLayer=a->hRTCoreLayer; c->pUMCallbacks=a->p11UMCallbacks;
        auto state=static_cast<const AdapterState*>(ad.pDrvPrivate);
        if (state->runtime && a->pKTCallbacks && a->hRTDevice.handle) {
            d->kt=a->pKTCallbacks;
            if (a->DXGIBaseDDI.pDXGIBaseCallbacks) d->present=a->DXGIBaseDDI.pDXGIBaseCallbacks->pfnPresentCb;
            d->rt.sType=GARNET_STYPE_RUNTIME;
            d->rt.version=GARNET_UMD_VERSION;
            d->rt.device=a->hRTDevice.handle;
            d->rt.callbacks=a->pKTCallbacks;
            d->rt.inside=inside;
            if (logPath()) d->rt.trace=[](uint64_t marker,const char *op,uint32_t handle,uint64_t va,uint64_t size,uint64_t ticket) {
                logf("VA %llx %s h=%x va=%llx bytes=%llx ticket=%llx",(unsigned long long)marker,op,handle,
                     (unsigned long long)va,(unsigned long long)size,(unsigned long long)ticket);
            };
            else d->rt.trace=nullptr;
            d->rt.info=state->info;
        }
        hr=backend(d->kt?&d->rt:nullptr,&c->pDev,&c->pCtx);
        if (SUCCEEDED(hr) && d->kt && !d->rt.state) { logLine("Turnip did not take the runtime: DLL without runtime mode"); hr=E_FAIL; }
        if (SUCCEEDED(hr)) {
            auto t=a->pWDDM2_0DeviceFuncs;
#include "tables.inc"
            const bool v21=a->Interface==D3DWDDM2_1_DDI_INTERFACE_VERSION;
            if (v21) {
                auto t1=a->pWDDM2_1DeviceFuncs;
                t1->pfnAcquireResource=Guard<tritonAcquireResource,decltype(t1->pfnAcquireResource)>::call;
                t1->pfnReleaseResource=Guard<tritonReleaseResource,decltype(t1->pfnReleaseResource)>::call;
            }
            if (a->DXGIBaseDDI.pDXGIDDIBaseFunctions5) {
                if (v21) fillDxgi(reinterpret_cast<DXGI1_5_DDI_BASE_FUNCTIONS*>(a->DXGIBaseDDI.pDXGIDDIBaseFunctions5));
                else fillDxgi(a->DXGIBaseDDI.pDXGIDDIBaseFunctions5);
            }
            logf("CreateDevice PASS (%s)",d->kt?"runtime callbacks":"own D3DKMT device");
            return S_OK;
        }
    } catch (...) { logLine("CreateDevice exception"); hr=E_FAIL; }
    logf("CreateDevice %08lx",hr);
    destroyDevice(d);
    return hr;
}

// For umd_rt_test: a callback from a thread that is in no DDI call must be refused. 0: refused.
extern "C" __declspec(dllexport) int GarnetUmdTryCallback(void *device) noexcept {
    Dev *d=static_cast<Dev*>(device);
    return d->rt.state ? d->rt.try_callback(d->rt.state) : -1;
}

// ---- adapter
static HRESULT caps(Adapter h,const D3D10_2DDIARG_GETCAPS *a) noexcept try {
    if (!a || !a->pData || !a->DataSize || !h.pDrvPrivate) return E_INVALIDARG;
    // Bound translated writes even for an older caller's shorter structure.
    alignas(16) BYTE data[512]{};
    auto local=*a; local.pData=data; local.DataSize=sizeof(data);
    HRESULT hr=tritonGetCaps(nullptr,&static_cast<AdapterState*>(h.pDrvPrivate)->caps,&local);
    if (a->Type==D3D11DDICAPS_THREADING) {
        // Not needed: callbacks only happen on the thread inside a DDI call, and every entry takes the device lock.
        static const bool free=enabled(L"GARNET_UMD_FREETHREADED",L"FreeThreaded");
        if (free) reinterpret_cast<D3D11DDI_THREADING_CAPS*>(data)->Caps|=D3D11DDICAPS_FREETHREADED;
    }
    memset(a->pData,0,a->DataSize);
    memcpy(a->pData,data,a->DataSize<sizeof(data)?a->DataSize:sizeof(data));
    UINT first[2]; memcpy(first,data,sizeof(first));
    logf("GetCaps %u size %u: %08lx data %08x %08x",unsigned(a->Type),a->DataSize,hr,first[0],first[1]);
    return hr;
} catch (...) { logLine("GetCaps exception"); return E_FAIL; }
static HRESULT closeAdapter(Adapter a) noexcept { delete static_cast<AdapterState*>(a.pDrvPrivate); return S_OK; }

static HRESULT probe(garnet_umd_runtime *rt, triton_host_caps11 *out) {
    ID3D11Device5 *dev; ID3D11DeviceContext4 *ctx;
    HRESULT hr=backend(rt,&dev,&ctx);
    if (FAILED(hr)) return hr;
    tritonHostCaps11FromDevice(out,dev);
    // 11_1 promises a forced sample count, which DXVK on Turnip ignores: Direct2D icons come out nearly transparent.
    static const bool cap=!disabled(L"GARNET_UMD_CAP110",L"Cap110");
    if (cap && out->featureLevel>D3D_FEATURE_LEVEL_11_0) out->featureLevel=D3D_FEATURE_LEVEL_11_0;
    ctx->Release(); dev->Release();
    if (rt && rt->state) rt->shutdown(rt->state);
    return S_OK;
}
extern "C" __declspec(dllexport) HRESULT APIENTRY OpenAdapter10_2(D3D10DDIARG_OPENADAPTER *a) noexcept try {
    if (!a || !a->pAdapterFuncs_2) return E_INVALIDARG;
    logf("OpenAdapter10_2 interface %08x version %08x callbacks %d",a->Interface,a->Version,a->pAdapterCallbacks!=nullptr);
    a->hAdapter.pDrvPrivate=nullptr;
    auto state=std::make_unique<AdapterState>();
    HRESULT hr;
    if (a->pAdapterCallbacks && a->pAdapterCallbacks->pfnQueryAdapterInfoCb) {
        D3DDDICB_QUERYADAPTERINFO q{&state->info,sizeof(state->info)};
        hr=a->pAdapterCallbacks->pfnQueryAdapterInfoCb(a->hRTAdapter.handle,&q);
        if (FAILED(hr)) { logf("QueryAdapterInfoCb %08lx",hr); return hr; }
        state->runtime=true;
        // The caps depend only on the chip: ask DXVK once per process, on a Turnip without kernel.
        static std::mutex once;
        static std::optional<triton_host_caps11> cached;
        std::lock_guard hold(once);
        if (!cached) {
            garnet_umd_runtime rt{};
            rt.sType=GARNET_STYPE_RUNTIME; rt.version=GARNET_UMD_VERSION; rt.info=state->info;
            triton_host_caps11 found{};
            hr=probe(&rt,&found);
            if (FAILED(hr)) { logf("caps probe %08lx",hr); return hr; }
            cached=found;
        }
        state->caps=*cached;
    } else {
        hr=probe(nullptr,&state->caps);
        if (FAILED(hr)) { logf("adapter probe %08lx",hr); return hr; }
    }
    a->hAdapter.pDrvPrivate=state.release();
    *a->pAdapterFuncs_2={deviceSize,create,closeAdapter,versions,caps};
    logLine("OpenAdapter10_2 PASS");
    return S_OK;
} catch (...) { logLine("OpenAdapter exception"); return E_FAIL; }
