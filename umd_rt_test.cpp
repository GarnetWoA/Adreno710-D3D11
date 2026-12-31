/* Runtime mode without the runtime: loads the driver directly and plays d3d11.dll, with the kernel callbacks implemented over
 * D3DKMT thunks. Needs no registration. Usage: umd_rt_test.exe [private]   private: stop before the shared surfaces (GGW2). */
#include "test_common.h"
#include <atomic>
#include <thread>
#include <vector>

static std::atomic<int> allocs, vas, contexts, syncs, queues, submits, signals, offThread, presents, primaries;
struct RtDevice { D3DKMT_HANDLE device, adapter, paging; };
struct RtResource { D3DKMT_HANDLE resource, allocation, share; };
static thread_local bool inDdi; // the thread that calls the driver
static D3DKMT_HANDLE presented;

static HRESULT hres(NTSTATUS s, const char *what) {
    if (s==0x103) return E_PENDING; // STATUS_PENDING
    if (s>=0) return S_OK;
    fprintf(stderr,"%s: status %08lx\n",what,s);
    return s==NTSTATUS(0xc00002b6) ? D3DDDIERR_DEVICEREMOVED : s==NTSTATUS(0xc0000017) ? E_OUTOFMEMORY : HRESULT(s|FACILITY_NT_BIT);
}
static RtDevice *rd(HANDLE h) { CHECK(h); if (!inDdi) offThread++; return static_cast<RtDevice*>(h); } // checked at the end
static D3DKMT_HANDLE small(HANDLE h) { return D3DKMT_HANDLE(reinterpret_cast<ULONG_PTR>(h)); }

static HRESULT APIENTRY queryCb(HANDLE h, const D3DDDICB_QUERYADAPTERINFO *a) {
    D3DKMT_QUERYADAPTERINFO q{};
    q.hAdapter=small(h); q.Type=KMTQAITYPE_UMDRIVERPRIVATE; q.pPrivateDriverData=a->pPrivateDriverData; q.PrivateDriverDataSize=a->PrivateDriverDataSize;
    return hres(D3DKMTQueryAdapterInfo(&q),"query");
}
static HRESULT APIENTRY allocateCb(HANDLE h, D3DDDICB_ALLOCATE *a) {
    RtDevice *d=rd(h);
    auto r=static_cast<RtResource*>(a->hResource);
    D3DKMT_CREATEALLOCATION c{};
    c.hDevice=d->device; c.NumAllocations=a->NumAllocations; c.pAllocationInfo2=a->pAllocationInfo2;
    c.pPrivateDriverData=a->pPrivateDriverData; c.PrivateDriverDataSize=a->PrivateDriverDataSize;
    if (r) { CHECK(inDdi && a->NumAllocations==1); c.Flags.CreateResource=c.Flags.CreateShared=1; } // shared ones only on the calling thread
    HRESULT hr=hres(D3DKMTCreateAllocation2(&c),r?"create shared":"create");
    if (FAILED(hr)) return hr;
    allocs+=a->NumAllocations;
    a->hKMResource=c.hResource;
    if (r) *r={c.hResource,a->pAllocationInfo2->hAllocation,c.hGlobalShare};
    return hr;
}
static HRESULT deallocate(HANDLE h, HANDLE resource, UINT n, const D3DKMT_HANDLE *list, D3DDDICB_DESTROYALLOCATION2FLAGS flags) {
    RtDevice *d=rd(h);
    D3DKMT_DESTROYALLOCATION2 a{};
    a.hDevice=d->device; a.Flags=flags;
    if (resource) { auto r=static_cast<RtResource*>(resource); CHECK(r->resource); a.hResource=r->resource; r->resource=0; n=1; }
    else { a.phAllocationList=list; a.AllocationCount=n; }
    HRESULT hr=hres(D3DKMTDestroyAllocation2(&a),"destroy");
    if (SUCCEEDED(hr)) allocs-=n;
    return hr;
}
static HRESULT APIENTRY deallocateCb(HANDLE h, const D3DDDICB_DEALLOCATE *a) { return deallocate(h,a->hResource,a->NumAllocations,a->HandleList,{}); }
static HRESULT APIENTRY deallocate2Cb(HANDLE h, const D3DDDICB_DEALLOCATE2 *a) { return deallocate(h,a->hResource,a->NumAllocations,a->HandleList,a->Flags); }
static HRESULT APIENTRY mapVaCb(HANDLE h, D3DDDI_MAPGPUVIRTUALADDRESS *a) {
    CHECK(rd(h)->paging==a->hPagingQueue);
    HRESULT hr=hres(D3DKMTMapGpuVirtualAddress(a),"map va");
    if (SUCCEEDED(hr) || hr==E_PENDING) vas++;
    return hr;
}
static HRESULT APIENTRY freeVaCb(HANDLE h, const D3DDDICB_FREEGPUVIRTUALADDRESS *a) {
    D3DKMT_FREEGPUVIRTUALADDRESS f{};
    f.hAdapter=rd(h)->adapter; f.BaseAddress=a->BaseAddress; f.Size=a->Size;
    HRESULT hr=hres(D3DKMTFreeGpuVirtualAddress(&f),"free va");
    if (SUCCEEDED(hr)) vas--;
    return hr;
}
static HRESULT APIENTRY residentCb(HANDLE h, D3DDDI_MAKERESIDENT *a) { rd(h); return hres(D3DKMTMakeResident(a),"resident"); }
static HRESULT APIENTRY evictCb(HANDLE h, D3DDDICB_EVICT *a) {
    D3DKMT_EVICT e{};
    e.hDevice=rd(h)->device; e.NumAllocations=a->NumAllocations; e.AllocationList=a->AllocationList; e.Flags=a->Flags;
    return hres(D3DKMTEvict(&e),"evict");
}
static HRESULT APIENTRY lockCb(HANDLE h, D3DDDICB_LOCK2 *a) {
    D3DKMT_LOCK2 l{};
    l.hDevice=rd(h)->device; l.hAllocation=a->hAllocation; l.Flags=a->Flags;
    HRESULT hr=hres(D3DKMTLock2(&l),"lock");
    a->pData=l.pData;
    return hr;
}
static HRESULT APIENTRY unlockCb(HANDLE h, const D3DDDICB_UNLOCK2 *a) {
    D3DKMT_UNLOCK2 u{};
    u.hDevice=rd(h)->device; u.hAllocation=a->hAllocation;
    return hres(D3DKMTUnlock2(&u),"unlock");
}
static HRESULT APIENTRY queueCb(HANDLE h, D3DDDICB_CREATEPAGINGQUEUE *a) {
    RtDevice *d=rd(h);
    D3DKMT_CREATEPAGINGQUEUE q{};
    q.hDevice=d->device; q.Priority=a->Priority; q.PhysicalAdapterIndex=a->PhysicalAdapterIndex;
    HRESULT hr=hres(D3DKMTCreatePagingQueue(&q),"paging queue");
    a->hPagingQueue=d->paging=q.hPagingQueue; a->hSyncObject=q.hSyncObject; a->FenceValueCPUVirtualAddress=q.FenceValueCPUVirtualAddress;
    if (SUCCEEDED(hr)) queues++;
    return hr;
}
static HRESULT APIENTRY unqueueCb(HANDLE h, const D3DDDI_DESTROYPAGINGQUEUE *a) {
    rd(h); auto q=*a; queues--;
    return hres(D3DKMTDestroyPagingQueue(&q),"destroy paging queue");
}
static HRESULT APIENTRY contextCb(HANDLE h, D3DDDICB_CREATECONTEXTVIRTUAL *a) {
    D3DKMT_CREATECONTEXTVIRTUAL c{};
    c.hDevice=rd(h)->device; c.NodeOrdinal=a->NodeOrdinal; c.EngineAffinity=a->EngineAffinity; c.Flags=a->Flags;
    c.pPrivateDriverData=a->pPrivateDriverData; c.PrivateDriverDataSize=a->PrivateDriverDataSize; c.ClientHint=D3DKMT_CLIENTHINT_DX11;
    HRESULT hr=hres(D3DKMTCreateContextVirtual(&c),"context");
    a->hContext=reinterpret_cast<HANDLE>(ULONG_PTR(c.hContext));
    if (SUCCEEDED(hr)) contexts++;
    return hr;
}
static HRESULT APIENTRY uncontextCb(HANDLE h, const D3DDDICB_DESTROYCONTEXT *a) {
    rd(h); D3DKMT_DESTROYCONTEXT c{small(a->hContext)}; contexts--;
    return hres(D3DKMTDestroyContext(&c),"destroy context");
}
static HRESULT APIENTRY syncCb(HANDLE h, D3DDDICB_CREATESYNCHRONIZATIONOBJECT2 *a) {
    D3DKMT_CREATESYNCHRONIZATIONOBJECT2 s{};
    s.hDevice=rd(h)->device; s.Info=a->Info;
    HRESULT hr=hres(D3DKMTCreateSynchronizationObject2(&s),"fence");
    a->Info=s.Info; a->hSyncObject=s.hSyncObject;
    if (SUCCEEDED(hr)) syncs++;
    return hr;
}
static HRESULT APIENTRY unsyncCb(HANDLE h, const D3DDDICB_DESTROYSYNCHRONIZATIONOBJECT *a) {
    rd(h); D3DKMT_DESTROYSYNCHRONIZATIONOBJECT s{a->hSyncObject}; syncs--;
    return hres(D3DKMTDestroySynchronizationObject(&s),"destroy fence");
}
static HRESULT APIENTRY submitCb(HANDLE h, const D3DDDICB_SUBMITCOMMAND *a) {
    rd(h);
    D3DKMT_SUBMITCOMMAND s{};
    s.Commands=a->Commands; s.CommandLength=a->CommandLength; s.BroadcastContextCount=a->BroadcastContextCount;
    CHECK(a->BroadcastContextCount==1 && a->NumPrimaries<=D3DDDI_MAX_WRITTEN_PRIMARIES);
    s.BroadcastContext[0]=small(a->BroadcastContext[0]);
    s.pPrivateDriverData=a->pPrivateDriverData; s.PrivateDriverDataSize=a->PrivateDriverDataSize;
    s.NumPrimaries=a->NumPrimaries;
    memcpy(s.WrittenPrimaries,a->WrittenPrimaries,a->NumPrimaries*sizeof(D3DKMT_HANDLE));
    submits++; primaries+=a->NumPrimaries;
    return hres(D3DKMTSubmitCommand(&s),"submit");
}
static HRESULT APIENTRY signalCb(HANDLE h, const D3DDDICB_SIGNALSYNCHRONIZATIONOBJECTFROMGPU *a) {
    rd(h);
    D3DKMT_SIGNALSYNCHRONIZATIONOBJECTFROMGPU s{};
    s.hContext=small(a->hContext); s.ObjectCount=a->ObjectCount; s.ObjectHandleArray=a->ObjectHandleArray; s.MonitoredFenceValueArray=a->MonitoredFenceValueArray;
    signals++;
    return hres(D3DKMTSignalSynchronizationObjectFromGpu(&s),"signal");
}
static HRESULT APIENTRY waitCb(HANDLE h, const D3DDDICB_WAITFORSYNCHRONIZATIONOBJECTFROMCPU *a) {
    D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU w{};
    w.hDevice=rd(h)->device; w.ObjectCount=a->ObjectCount; w.ObjectHandleArray=a->ObjectHandleArray; w.FenceValueArray=a->FenceValueArray;
    w.hAsyncEvent=a->hAsyncEvent; w.Flags=a->Flags;
    return hres(D3DKMTWaitForSynchronizationObjectFromCpu(&w),"wait");
}
static HRESULT APIENTRY presentCb(HANDLE h, DXGIDDICB_PRESENT *a) { // only records: a real present needs a window or a display
    rd(h); CHECK(inDdi && a->hContext && a->hSrcAllocation);
    presented=a->hSrcAllocation; presents++;
    return S_OK;
}

static int expectedErrors;
static void APIENTRY errorCb(D3D10DDI_HRTCORELAYER, HRESULT hr) {
    if (expectedErrors && hr==E_OUTOFMEMORY) { expectedErrors--; return; }
    fprintf(stderr,"SetError %08lx\n",hr);
    exit(2);
}
static void APIENTRY nothing() {} // runtime state replay; the test binds everything itself

template<class H> static H storage(SIZE_T size) { CHECK(size); H h{}; h.pDrvPrivate=calloc(1,size); CHECK(h.pDrvPrivate); return h; }

struct Texture { D3D10DDI_HRESOURCE h; RtResource *rt; UINT width, height; DXGI_FORMAT format; };
struct Dx {
    RtDevice rt{};
    D3DWDDM2_0DDI_DEVICEFUNCS f{};
    DXGI1_4_DDI_BASE_FUNCTIONS dxgi{};
    D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS um{};
    D3DDDI_DEVICECALLBACKS kt{};
    DXGI_DDI_BASE_CALLBACKS base{};
    D3D10DDI_HDEVICE d{};
    D3D10DDI_HSHADER vs{}, ps{};

    Dx(D3D10_2DDI_ADAPTERFUNCS &a, D3D10DDI_HADAPTER h, D3DKMT_HANDLE adapter) {
        D3DKMT_CREATEDEVICE c{};
        c.hAdapter=adapter;
        CHECK(D3DKMTCreateDevice(&c)>=0);
        rt.device=c.hDevice; rt.adapter=adapter;
        auto slots=reinterpret_cast<void (APIENTRY **)()>(&um);
        for (size_t i=0;i<sizeof(um)/sizeof(*slots);i++) slots[i]=nothing;
        um.pfnSetErrorCb=errorCb;
        kt.pfnAllocateCb=allocateCb; kt.pfnDeallocateCb=deallocateCb; kt.pfnDeallocate2Cb=deallocate2Cb;
        kt.pfnMapGpuVirtualAddressCb=mapVaCb; kt.pfnFreeGpuVirtualAddressCb=freeVaCb; kt.pfnMakeResidentCb=residentCb; kt.pfnEvictCb=evictCb;
        kt.pfnLock2Cb=lockCb; kt.pfnUnlock2Cb=unlockCb; kt.pfnCreatePagingQueueCb=queueCb; kt.pfnDestroyPagingQueueCb=unqueueCb;
        kt.pfnCreateContextVirtualCb=contextCb; kt.pfnDestroyContextCb=uncontextCb;
        kt.pfnCreateSynchronizationObject2Cb=syncCb; kt.pfnDestroySynchronizationObjectCb=unsyncCb;
        kt.pfnSubmitCommandCb=submitCb; kt.pfnSignalSynchronizationObjectFromGpuCb=signalCb; kt.pfnWaitForSynchronizationObjectFromCpuCb=waitCb;
        base.pfnPresentCb=presentCb;
        D3D10DDIARG_CALCPRIVATEDEVICESIZE size{};
        size.Interface=D3DWDDM2_0_DDI_INTERFACE_VERSION; size.Version=UINT(D3DWDDM2_0_DDI_SUPPORTED);
        size.Flags=D3D11DDI_3DPIPELINELEVEL_11_0<<D3D11DDI_CREATEDEVICE_FLAG_3DPIPELINESUPPORT_SHIFT;
        d=storage<D3D10DDI_HDEVICE>(a.pfnCalcPrivateDeviceSize(h,&size));
        D3D10DDIARG_CREATEDEVICE cd{};
        cd.hRTDevice.handle=&rt; cd.Interface=size.Interface; cd.Version=size.Version; cd.Flags=size.Flags; cd.hDrvDevice=d;
        cd.pKTCallbacks=&kt; cd.pWDDM2_0DeviceFuncs=&f; cd.pWDDM2_0UMCallbacks=&um;
        cd.DXGIBaseDDI.pDXGIDDIBaseFunctions5=&dxgi; cd.DXGIBaseDDI.pDXGIBaseCallbacks=&base;
        HRESULT hr=a.pfnCreateDevice(h,&cd);
        if (FAILED(hr)) fprintf(stderr,"CreateDevice %08lx\n",hr);
        CHECK(SUCCEEDED(hr) && dxgi.pfnPresent && dxgi.pfnBlt && !dxgi.pfnPresentMultiplaneOverlay && !dxgi.pfnGetMultiplaneOverlayCaps);
        vs=shader(true); ps=shader(false);
    }
    D3D10DDI_HSHADER shader(bool vertex) {
        ID3DBlob *blob=compile(vertex?vsSource:psSource,vertex?"vs_5_0":"ps_5_0");
        auto words=static_cast<const UINT*>(blob->GetBufferPointer());
        const UINT *code=nullptr;
        for (UINT i=0;i<words[7];i++) {
            auto part=words+words[8+i]/4;
            if (*part==0x58454853 || *part==0x52444853) code=part+2; // SHEX, SHDR
        }
        CHECK(code);
        D3D11_1DDIARG_SIGNATURE_ENTRY in{D3D10_SB_NAME_VERTEX_ID,0,1,D3D10_SB_REGISTER_COMPONENT_UINT32};
        D3D11_1DDIARG_SIGNATURE_ENTRY out{vertex?D3D10_SB_NAME_POSITION:D3D10_SB_NAME_UNDEFINED,0,15,D3D10_SB_REGISTER_COMPONENT_FLOAT32};
        D3D11_1DDIARG_STAGE_IO_SIGNATURES sig{vertex?&in:nullptr,vertex?1u:0u,&out,1};
        auto s=storage<D3D10DDI_HSHADER>(f.pfnCalcPrivateShaderSize(d,code,&sig));
        (vertex?f.pfnCreateVertexShader:f.pfnCreatePixelShader)(d,code,s,{},&sig);
        blob->Release();
        return s;
    }
    Texture texture(UINT w, UINT h, DXGI_FORMAT format, UINT bind, UINT misc=0, UINT usage=D3D10_DDI_USAGE_DEFAULT, UINT samples=1) {
        D3D10DDI_MIPINFO mip{w,h,1,w,h,1};
        D3D11DDIARG_CREATERESOURCE r{};
        r.pMipInfoList=&mip; r.ResourceDimension=D3D10DDIRESOURCE_TEXTURE2D; r.Format=format; r.SampleDesc.Count=samples; r.MipLevels=r.ArraySize=1;
        r.BindFlags=bind; r.MiscFlags=misc; r.Usage=usage; r.MapFlags=usage==D3D10_DDI_USAGE_STAGING?D3D10_DDI_CPU_ACCESS_READ:0;
        Texture t{storage<D3D10DDI_HRESOURCE>(f.pfnCalcPrivateResourceSize(d,&r)),new RtResource{},w,h,format};
        f.pfnCreateResource(d,&r,t.h,{t.rt});
        return t;
    }
    /* What the runtime does for OpenSharedResource. */
    Texture open(const Texture &from) {
        BYTE runtime[64], resource[64], priv[256];
        D3DKMT_QUERYRESOURCEINFO q{};
        q.hDevice=rt.device; q.hGlobalShare=from.rt->share;
        CHECK(D3DKMTQueryResourceInfo(&q)>=0 && q.NumAllocations==1 && q.TotalPrivateDriverDataSize<=sizeof(priv) && q.ResourcePrivateDriverDataSize<=sizeof(resource));
        D3DDDI_OPENALLOCATIONINFO2 info{};
        D3DKMT_OPENRESOURCE o{};
        o.hDevice=rt.device; o.hGlobalShare=from.rt->share; o.NumAllocations=1; o.pOpenAllocationInfo2=&info;
        o.pPrivateRuntimeData=runtime; o.PrivateRuntimeDataSize=q.PrivateRuntimeDataSize;
        o.pResourcePrivateDriverData=resource; o.ResourcePrivateDriverDataSize=q.ResourcePrivateDriverDataSize;
        o.pTotalPrivateDriverDataBuffer=priv; o.TotalPrivateDriverDataBufferSize=q.TotalPrivateDriverDataSize;
        NTSTATUS s=D3DKMTOpenResource2(&o);
        if (s<0) fprintf(stderr,"OpenResource2 %08lx\n",s);
        CHECK(s>=0 && info.PrivateDriverDataSize==sizeof(gw_surface));
        allocs++;
        D3D10DDIARG_OPENRESOURCE a{};
        a.NumAllocations=1; a.pOpenAllocationInfo2=&info; a.hKMResource.handle=o.hResource;
        // First a damaged description: must be refused without touching anything.
        gw_surface bad;
        memcpy(&bad,info.pPrivateDriverData,sizeof(bad));
        bad.pitch/=2;
        auto good=info.pPrivateDriverData;
        info.pPrivateDriverData=&bad;
        auto h=storage<D3D10DDI_HRESOURCE>(f.pfnCalcPrivateOpenedResourceSize(d,&a));
        expectedErrors=1;
        f.pfnOpenResource(d,&a,h,{});
        CHECK(!expectedErrors);
        info.pPrivateDriverData=good;
        Texture t{h,new RtResource{o.hResource,info.hAllocation,0},from.width,from.height,from.format};
        f.pfnOpenResource(d,&a,h,{t.rt});
        return t;
    }
    void destroy(Texture &t) { f.pfnDestroyResource(d,t.h); CHECK(!t.rt->resource); free(t.h.pDrvPrivate); delete t.rt; t={}; }
    D3D10DDI_HRENDERTARGETVIEW view(const Texture &t) {
        D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW v{};
        v.hDrvResource=t.h; v.Format=t.format; v.ResourceDimension=D3D10DDIRESOURCE_TEXTURE2D; v.Tex2D.ArraySize=1;
        auto h=storage<D3D10DDI_HRENDERTARGETVIEW>(f.pfnCalcPrivateRenderTargetViewSize(d,&v));
        f.pfnCreateRenderTargetView(d,&v,h,{});
        return h;
    }
    void unview(D3D10DDI_HRENDERTARGETVIEW v) { f.pfnDestroyRenderTargetView(d,v); free(v.pDrvPrivate); }
    void clear(D3D10DDI_HRENDERTARGETVIEW v, float r, float g, float b) { float c[]{r,g,b,1}; f.pfnClearRenderTargetView(d,v,c); }
    void triangle(D3D10DDI_HRENDERTARGETVIEW v, UINT w, UINT h) { // everything green
        f.pfnVsSetShader(d,vs); f.pfnPsSetShader(d,ps);
        f.pfnSetRenderTargets(d,&v,1,0,{},nullptr,nullptr,1,0,0,0);
        D3D10_DDI_VIEWPORT vp{0,0,float(w),float(h),0,1};
        f.pfnSetViewports(d,1,0,&vp);
        f.pfnIaSetTopology(d,D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        f.pfnDraw(d,3,0);
        f.pfnSetRenderTargets(d,nullptr,0,1,{},nullptr,nullptr,0,0,0,0);
    }
    /* Copies to a staging texture and compares every texel; waits for the GPU. */
    void verify(const Texture &t, UINT expected) {
        Texture s=texture(t.width,t.height,t.format,0,0,D3D10_DDI_USAGE_STAGING);
        f.pfnResourceCopy(d,s.h,t.h);
        f.pfnFlush(d,0,0);
        D3D10DDI_MAPPED_SUBRESOURCE m{};
        f.pfnStagingResourceMap(d,s.h,0,D3D10_DDI_MAP_READ,0,&m);
        CHECK(m.pData && m.RowPitch>=t.width*4);
        for (UINT y=0;y<t.height;y++) for (UINT x=0;x<t.width;x++) {
            UINT got=reinterpret_cast<UINT*>(static_cast<BYTE*>(m.pData)+y*m.RowPitch)[x];
            if (got!=expected) { fprintf(stderr,"(%u,%u): %08x expected %08x\n",x,y,got,expected); exit(1); }
        }
        f.pfnStagingResourceUnmap(d,s.h,0);
        destroy(s);
    }
    void finish() {
        f.pfnVsSetShader(d,{}); f.pfnPsSetShader(d,{});
        for (auto s:{vs,ps}) { f.pfnDestroyShader(d,s); free(s.pDrvPrivate); }
        f.pfnDestroyDevice(d);
        free(d.pDrvPrivate);
        D3DKMT_DESTROYDEVICE x{rt.device};
        CHECK(D3DKMTDestroyDevice(&x)>=0);
    }
};

constexpr UINT RT=D3D10_DDI_BIND_RENDER_TARGET|D3D10_DDI_BIND_SHADER_RESOURCE;
constexpr UINT RGBA_RED=0xff0000ff, RGBA_GREEN=0xff00ff00, BGRA_RED=0xffff0000, BGRA_BLUE=0xff0000ff, BGRA_GREEN=0xff00ff00;

int main(int argc, char **argv) {
    const bool onlyPrivate=argc>1 && !strcmp(argv[1],"private");
    inDdi=true;
    gg_query_out info;
    auto adapter=findAdapter(&info);
    HMODULE mod=LoadLibraryExW(L"garnet_d3d11umd.dll",nullptr,LOAD_LIBRARY_SEARCH_APPLICATION_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(mod);
    auto openAdapter=reinterpret_cast<PFND3D10DDI_OPENADAPTER>(GetProcAddress(mod,"OpenAdapter10_2"));
    CHECK(openAdapter);
    D3DDDI_ADAPTERCALLBACKS ac{};
    ac.pfnQueryAdapterInfoCb=queryCb;
    D3D10_2DDI_ADAPTERFUNCS a{};
    D3D10DDIARG_OPENADAPTER oa{};
    oa.hRTAdapter.handle=reinterpret_cast<HANDLE>(ULONG_PTR(adapter.hAdapter)); oa.pAdapterCallbacks=&ac; oa.pAdapterFuncs_2=&a;
    CHECK(SUCCEEDED(openAdapter(&oa)));
    D3D11DDI_3DPIPELINESUPPORT_CAPS caps{};
    D3D10_2DDIARG_GETCAPS gc{};
    gc.Type=D3D11DDICAPS_3DPIPELINESUPPORT; gc.pData=&caps; gc.DataSize=sizeof(caps);
    CHECK(SUCCEEDED(a.pfnGetCaps(oa.hAdapter,&gc)));
    for (auto level:{D3D11DDI_3DPIPELINELEVEL_10_0,D3D11DDI_3DPIPELINELEVEL_10_1,D3D11DDI_3DPIPELINELEVEL_11_0}) CHECK(caps.Caps&D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(level));
    D3D11_1DDI_ARCHITECTURE_INFO_DATA arch{TRUE};
    gc.Type=D3D11_1DDICAPS_ARCHITECTURE_INFO; gc.pData=&arch; gc.DataSize=sizeof(arch);
    CHECK(SUCCEEDED(a.pfnGetCaps(oa.hAdapter,&gc)) && !arch.TileBasedDeferredRenderer);
    auto tryCallback=reinterpret_cast<int(*)(void*)>(GetProcAddress(mod,"GarnetUmdTryCallback"));
    CHECK(tryCallback);
    PASS("adapter");

    {
        Dx x(a,oa.hAdapter,adapter.hAdapter);
        CHECK(contexts==1 && syncs==1 && queues==1);
        PASS("runtime device");
        auto t=x.texture(64,64,DXGI_FORMAT_R8G8B8A8_UNORM,RT);
        auto v=x.view(t);
        x.clear(v,1,0,0); x.verify(t,RGBA_RED); PASS("runtime clear");
        x.triangle(v,64,64); x.verify(t,RGBA_GREEN); PASS("runtime triangle");
        for (int i=0;i<200;i++) {
            if (i&1) { x.triangle(v,64,64); x.verify(t,RGBA_GREEN); }
            else { x.clear(v,1,0,0); x.verify(t,RGBA_RED); }
        }
        PASS("runtime 200 frames");
        // The driver's own guard, from a thread that is in no DDI call.
        int refused=1;
        std::thread([&]{ refused=tryCallback(x.d.pDrvPrivate); }).join();
        CHECK(refused==0 && !offThread);
        x.clear(v,1,0,0); x.verify(t,RGBA_RED); // and the device survives it
        PASS("foreign callback refused");
        x.unview(v); x.destroy(t); x.finish();
    }
    printf("submits %d signals %d callbacks off the DDI thread %d\n",submits.load(),signals.load(),offThread.load());
    CHECK(submits>=200 && submits==signals && !offThread);
    if (allocs || vas || contexts || syncs || queues) {
        fprintf(stderr,"left: allocs %d vas %d contexts %d fences %d queues %d\n",allocs.load(),vas.load(),contexts.load(),syncs.load(),queues.load());
        return 1;
    }
    PASS("runtime cleanup");
    if (onlyPrivate) return 0;

    {
        Dx x(a,oa.hAdapter,adapter.hAdapter), y(a,oa.hAdapter,adapter.hAdapter);
        // Odd size: pitch and height padding must agree on both sides.
        auto t=x.texture(301,77,DXGI_FORMAT_B8G8R8A8_UNORM,RT,D3D10_DDI_RESOURCE_MISC_SHARED);
        CHECK(t.rt->share);
        PASS("shared create");
        auto v=x.view(t);
        x.clear(v,1,0,0); x.verify(t,BGRA_RED);
        auto o=y.open(t);
        y.verify(o,BGRA_RED);
        PASS("shared open");
        x.triangle(v,301,77); x.verify(t,BGRA_GREEN); y.verify(o,BGRA_GREEN);
        auto w=y.view(o);
        y.clear(w,0,0,1); y.verify(o,BGRA_BLUE); x.verify(t,BGRA_BLUE);
        PASS("shared both ways");
        y.unview(w); y.destroy(o);
        x.clear(v,1,0,0); x.verify(t,BGRA_RED); // the opener leaving does not hurt the owner
        x.unview(v); x.destroy(t);

        Texture b[3]; D3D10DDI_HRENDERTARGETVIEW bv[3]; D3DKMT_HANDLE first[3];
        const float color[3][3]{{1,0,0},{0,1,0},{0,0,1}};
        const UINT pixel[3]{BGRA_RED,BGRA_GREEN,BGRA_BLUE};
        for (int i=0;i<3;i++) {
            b[i]=x.texture(128,64,DXGI_FORMAT_B8G8R8A8_UNORM,RT|D3D10_DDI_BIND_PRESENT);
            bv[i]=x.view(b[i]); first[i]=b[i].rt->allocation;
            x.clear(bv[i],color[i][0],color[i][1],color[i][2]);
        }
        DXGI_DDI_HRESOURCE list[3];
        for (int i=0;i<3;i++) list[i]=reinterpret_cast<DXGI_DDI_HRESOURCE>(b[i].h.pDrvPrivate);
        const auto hd=reinterpret_cast<DXGI_DDI_HDEVICE>(x.d.pDrvPrivate);
        // Windows moves its kernel allocations with the buffers (OBSERVED on 26200).
        auto rotateRt=[&] { auto t=*b[0].rt; *b[0].rt=*b[1].rt; *b[1].rt=*b[2].rt; *b[2].rt=t; };
        for (int turn=0;turn<6;turn++) {
            DXGI_DDI_ARG_PRESENT p{};
            p.hDevice=hd; p.hSurfaceToPresent=list[0];
            CHECK(SUCCEEDED(x.dxgi.pfnPresent(&p)) && presented==first[turn%3]);
            DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES r{};
            r.hDevice=hd; r.pResources=list; r.Resources=3;
            CHECK(SUCCEEDED(x.dxgi.pfnRotateResourceIdentities(&r)));
            rotateRt();
            for (int i=0;i<3;i++) x.verify(b[i],pixel[(turn+1+i)%3]);
        }
        // The views moved too: this writes what buffer 0 stands for now.
        x.clear(bv[0],1,1,1); x.verify(b[0],0xffffffff); x.verify(b[1],BGRA_GREEN);
        PASS("present and rotate");

        auto src=x.texture(64,64,DXGI_FORMAT_R8G8B8A8_UNORM,RT);
        auto sv=x.view(src);
        x.clear(sv,1,0,0);
        DXGI_DDI_ARG_BLT q{};
        q.hDevice=hd; q.hDstResource=list[1]; q.DstRight=128; q.DstBottom=64; q.hSrcResource=reinterpret_cast<DXGI_DDI_HRESOURCE>(src.h.pDrvPrivate);
        q.Flags.Convert=q.Flags.Stretch=1; q.Rotate=DXGI_DDI_MODE_ROTATION_IDENTITY;
        CHECK(SUCCEEDED(x.dxgi.pfnBlt(&q)));
        x.verify(b[1],BGRA_RED); // RGBA -> BGRA, twice as wide
        PASS("stretch blt");
        x.unview(sv); x.destroy(src);

        // Refused presents never reach the runtime.
        const int before=presents;
        DXGI_DDI_ARG_PRESENT np{};
        np.hDevice=hd;
        CHECK(FAILED(x.dxgi.pfnPresent(&np)));
        auto plain=x.texture(64,64,DXGI_FORMAT_B8G8R8A8_UNORM,RT);
        np.hSurfaceToPresent=reinterpret_cast<DXGI_DDI_HRESOURCE>(plain.h.pDrvPrivate);
        CHECK(FAILED(x.dxgi.pfnPresent(&np)));
        np.hSurfaceToPresent=list[0]; np.hDstResource=reinterpret_cast<DXGI_DDI_HRESOURCE>(plain.h.pDrvPrivate);
        CHECK(FAILED(x.dxgi.pfnPresent(&np)));
        DXGI_DDI_ARG_PRESENTSURFACE two[2]{{list[0],0},{reinterpret_cast<DXGI_DDI_HRESOURCE>(plain.h.pDrvPrivate),0}};
        DXGI_DDI_ARG_PRESENT1 p1{};
        p1.hDevice=hd; p1.phSurfacesToPresent=two; p1.SurfacesToPresent=2;
        CHECK(FAILED(x.dxgi.pfnPresent1(&p1)) && presents==before);
        two[0]=two[1]; two[1]={list[0],0};
        CHECK(FAILED(x.dxgi.pfnPresent1(&p1)) && presents==before); // a bad one that is not the last
        // DirectComposition presents several surfaces at once: one PresentCb, for the last.
        p1.SurfacesToPresent=1; two[0]={list[0],0};
        CHECK(SUCCEEDED(x.dxgi.pfnPresent1(&p1)) && presents==before+1);
        const auto alone=presented;
        two[0]={list[1],0}; two[1]={list[0],0}; p1.SurfacesToPresent=2;
        CHECK(SUCCEEDED(x.dxgi.pfnPresent1(&p1)) && presents==before+2 && presented==alone);
        two[0]={list[0],0}; two[1]={list[1],0};
        CHECK(SUCCEEDED(x.dxgi.pfnPresent1(&p1)) && presents==before+3 && presented!=alone);
        x.destroy(plain);
        PASS("present refusals");

        // Destroyed while rotated: the others keep their pixels, their views and a live allocation.
        DXGI_DDI_ARG_ROTATE_RESOURCE_IDENTITIES r{};
        r.hDevice=hd; r.pResources=list; r.Resources=3;
        CHECK(SUCCEEDED(x.dxgi.pfnRotateResourceIdentities(&r))); // white red blue -> red blue white
        rotateRt();
        const auto gone=b[0].rt->allocation;
        x.unview(bv[0]); x.destroy(b[0]);
        x.verify(b[1],BGRA_BLUE); x.verify(b[2],0xffffffff);
        x.triangle(bv[2],128,64); x.verify(b[2],BGRA_GREEN); x.verify(b[1],BGRA_BLUE);
        for (int i=1;i<3;i++) {
            DXGI_DDI_ARG_PRESENT p{};
            p.hDevice=hd; p.hSurfaceToPresent=list[i];
            CHECK(SUCCEEDED(x.dxgi.pfnPresent(&p)) && presented!=gone);
        }
        x.unview(bv[1]); x.destroy(b[1]);
        x.verify(b[2],BGRA_GREEN);
        x.clear(bv[2],1,0,0); x.verify(b[2],BGRA_RED);
        x.unview(bv[2]); x.destroy(b[2]);
        PASS("destroy while rotated");
        y.finish(); x.finish();
    }
    printf("presents %d written primaries %d\n",presents.load(),primaries.load());
    if (allocs || vas || contexts || syncs || queues) {
        fprintf(stderr,"left: allocs %d vas %d contexts %d fences %d queues %d\n",allocs.load(),vas.load(),contexts.load(),syncs.load(),queues.load());
        return 1;
    }
    CHECK(!offThread);
    PASS("shared cleanup");
    CHECK(SUCCEEDED(a.pfnCloseAdapter(oa.hAdapter)));
}
