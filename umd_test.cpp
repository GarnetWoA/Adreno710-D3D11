#include "headers.h"
#include <d3dcompiler.h>
#include <initializer_list>
#include <cstdio>
#include <cstdlib>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static bool expectSharedFailure;
static void APIENTRY error(D3D10DDI_HRTCORELAYER, HRESULT hr) {
    if (expectSharedFailure && hr==E_OUTOFMEMORY) { expectSharedFailure=false; return; }
    fprintf(stderr, "SetError %08lx\n", hr);
    exit(2);
}
static void *storage(SIZE_T size) {
    CHECK(size);
    void *p = calloc(1,size);
    CHECK(p);
    return p;
}
static D3DWDDM2_0DDI_DEVICEFUNCS f;
static D3D10DDI_HDEVICE d;
static D3D10DDI_HSHADER shader(bool vs) {
    const char *src = vs ?
        "float4 main(uint id:SV_VertexID):SV_Position {return float4(id==1?3:-1,id==2?-3:1,0,1);}" :
        "float4 main():SV_Target {return float4(0,1,0,1);}";
    ID3DBlob *blob = nullptr;
    CHECK(SUCCEEDED(D3DCompile(src,strlen(src),nullptr,nullptr,nullptr,"main",vs?"vs_5_0":"ps_5_0",0,0,&blob,nullptr)));
    auto words = (const UINT*)blob->GetBufferPointer();
    const UINT *code = nullptr;
    for (UINT i=0;i<words[7];++i) {
        auto part = words + words[8+i]/4;
        if (*part == 0x58454853 || *part == 0x52444853) code = part+2; // SHEX / SHDR
    }
    CHECK(code);
    D3D11_1DDIARG_SIGNATURE_ENTRY in{D3D10_SB_NAME_VERTEX_ID,0,1,D3D10_SB_REGISTER_COMPONENT_UINT32};
    D3D11_1DDIARG_SIGNATURE_ENTRY out{vs?D3D10_SB_NAME_POSITION:D3D10_SB_NAME_UNDEFINED,0,15,D3D10_SB_REGISTER_COMPONENT_FLOAT32};
    D3D11_1DDIARG_STAGE_IO_SIGNATURES sig{vs?&in:nullptr,vs?1u:0u,&out,1};
    D3D10DDI_HSHADER s{storage(f.pfnCalcPrivateShaderSize(d,code,&sig))};
    (vs?f.pfnCreateVertexShader:f.pfnCreatePixelShader)(d,code,s,{},&sig);
    blob->Release();
    return s;
}
int main() {
    HMODULE mod = LoadLibraryExW(L"garnet_d3d11umd.dll",nullptr,LOAD_LIBRARY_SEARCH_APPLICATION_DIR|LOAD_LIBRARY_SEARCH_SYSTEM32);
    CHECK(mod);
    auto open = (PFND3D10DDI_OPENADAPTER)GetProcAddress(mod,"OpenAdapter10_2");
    CHECK(open && open(nullptr)==E_INVALIDARG);
    D3D10_2DDI_ADAPTERFUNCS a{};
    D3D10DDIARG_OPENADAPTER oa{};
    oa.pAdapterFuncs_2=&a;
    CHECK(SUCCEEDED(open(&oa)));
    auto h=oa.hAdapter;
    UINT n=0;
    UINT64 v=0;
    CHECK(SUCCEEDED(a.pfnGetSupportedVersions(h,&n,nullptr)) && n==1);
    CHECK(SUCCEEDED(a.pfnGetSupportedVersions(h,&n,&v)) && v==D3DWDDM2_0_DDI_SUPPORTED);
    D3D11DDI_3DPIPELINESUPPORT_CAPS caps{};
    D3D10_2DDIARG_GETCAPS c{};
    c.Type=D3D11DDICAPS_3DPIPELINESUPPORT; c.pData=&caps; c.DataSize=sizeof(caps);
    CHECK(SUCCEEDED(a.pfnGetCaps(h,&c)) && (caps.Caps&D3D11DDI_ENCODE_3DPIPELINESUPPORT_CAP(D3D11DDI_3DPIPELINELEVEL_11_0)));
    D3D10DDIARG_CALCPRIVATEDEVICESIZE size{};
    size.Interface=v>>32; size.Version=UINT(v);
    size.Flags=D3D11DDI_3DPIPELINELEVEL_11_0 << D3D11DDI_CREATEDEVICE_FLAG_3DPIPELINESUPPORT_SHIFT;
    d.pDrvPrivate=storage(a.pfnCalcPrivateDeviceSize(h,&size));
    D3DWDDM2_0DDI_CORELAYER_DEVICECALLBACKS cb{};
    cb.pfnSetErrorCb=error;
    DXGI1_4_DDI_BASE_FUNCTIONS dx{};
    D3D10DDIARG_CREATEDEVICE cd{};
    cd.Interface=size.Interface; cd.Version=size.Version; cd.hDrvDevice=d;
    cd.Flags=size.Flags;
    cd.pWDDM2_0DeviceFuncs=&f; cd.pWDDM2_0UMCallbacks=&cb;
    cd.DXGIBaseDDI.pDXGIDDIBaseFunctions5=&dx;
    CHECK(SUCCEEDED(a.pfnCreateDevice(h,&cd)));
    DXGI_DDI_ARG_PRESENT present{};
    CHECK(dx.pfnPresent(nullptr)==E_INVALIDARG);
    present.hDevice=reinterpret_cast<DXGI_DDI_HDEVICE>(d.pDrvPrivate);
    CHECK(dx.pfnPresent(&present)==DXGI_ERROR_UNSUPPORTED); // no runtime, nothing to present with
    puts("device PASS");
    D3D10DDI_MIPINFO mip{64,64,1,64,64,1};
    D3D11DDIARG_CREATERESOURCE r{};
    r.pMipInfoList=&mip; r.ResourceDimension=D3D10DDIRESOURCE_TEXTURE2D;
    r.Format=DXGI_FORMAT_R8G8B8A8_UNORM; r.SampleDesc.Count=r.MipLevels=r.ArraySize=1;
    r.BindFlags=D3D10_DDI_BIND_RENDER_TARGET;
    auto texture=[&]{
        D3D10DDI_HRESOURCE t{storage(f.pfnCalcPrivateResourceSize(d,&r))};
        f.pfnCreateResource(d,&r,t,{}); return t;
    };
    r.MiscFlags=D3D10_DDI_RESOURCE_MISC_SHARED;
    expectSharedFailure=true;
    auto refused=texture();
    CHECK(!expectSharedFailure);
    free(refused.pDrvPrivate);
    r.MiscFlags=0;
    auto rt=texture();
    r.BindFlags=0; r.Usage=D3D10_DDI_USAGE_STAGING; r.MapFlags=D3D10_DDI_CPU_ACCESS_READ;
    auto staging=texture();
    D3DWDDM2_0DDIARG_CREATERENDERTARGETVIEW view{};
    view.hDrvResource=rt; view.Format=r.Format; view.ResourceDimension=r.ResourceDimension; view.Tex2D.ArraySize=1;
    D3D10DDI_HRENDERTARGETVIEW target{storage(f.pfnCalcPrivateRenderTargetViewSize(d,&view))};
    f.pfnCreateRenderTargetView(d,&view,target,{});
    auto verify=[&](UINT expected){
        f.pfnResourceCopy(d,staging,rt);
        f.pfnFlush(d,0,0);
        D3D10DDI_MAPPED_SUBRESOURCE map{};
        f.pfnStagingResourceMap(d,staging,0,D3D10_DDI_MAP_READ,0,&map);
        CHECK(map.pData && map.RowPitch>=256);
        for(UINT y=0;y<64;y++) for(UINT x=0;x<64;x++) {
            UINT got=((UINT*)((BYTE*)map.pData+y*map.RowPitch))[x];
            if(got!=expected) fprintf(stderr,"(%u,%u): %08x expected %08x\n",x,y,got,expected);
            CHECK(got==expected);
        }
        f.pfnStagingResourceUnmap(d,staging,0);
    };
    float red[]={1,0,0,1};
    f.pfnClearRenderTargetView(d,target,red);
    verify(0xff0000ff); puts("clear PASS");
    auto vs=shader(true), ps=shader(false);
    f.pfnVsSetShader(d,vs); f.pfnPsSetShader(d,ps);
    f.pfnSetRenderTargets(d,&target,1,0,{},nullptr,nullptr,1,0,0,0);
    D3D10_DDI_VIEWPORT vp{0,0,64,64,0,1};
    f.pfnSetViewports(d,1,0,&vp);
    f.pfnIaSetTopology(d,D3D10_DDI_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    f.pfnDraw(d,3,0);
    verify(0xff00ff00); puts("triangle PASS");
    f.pfnVsSetShader(d,{}); f.pfnPsSetShader(d,{});
    f.pfnSetRenderTargets(d,nullptr,0,1,{},nullptr,nullptr,0,0,0,0);
    for(auto s:{vs,ps}) { f.pfnDestroyShader(d,s); free(s.pDrvPrivate); }
    f.pfnDestroyRenderTargetView(d,target); free(target.pDrvPrivate);
    for(auto t:{rt,staging}) { f.pfnDestroyResource(d,t); free(t.pDrvPrivate); }
    f.pfnDestroyDevice(d); free(d.pDrvPrivate);
    CHECK(SUCCEEDED(a.pfnCloseAdapter(h)));
}
