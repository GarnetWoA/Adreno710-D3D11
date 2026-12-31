/* A normal D3D11 program on the system runtime, on our adapter by LUID. Needs the driver registered (INF).
 * Usage: rt_test.exe [frames] [shared] [keyed] [window]   default: 1000 frames, offscreen, one device */
#include "test_common.h"
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <psapi.h>

template<class T> struct Com {
    T *p=nullptr;
    ~Com() { if (p) p->Release(); }
    T *operator->() const { return p; }
    operator T*() const { return p; }
    T **operator&() { return &p; }
};
static void ok(HRESULT hr, const char *what) {
    if (SUCCEEDED(hr)) return;
    fprintf(stderr,"FAIL %s: %08lx\n",what,hr);
    exit(1);
}
#define OK(x) ok(x,#x)
struct Gpu { Com<ID3D11Device> dev; Com<ID3D11DeviceContext> ctx; Com<ID3D11VertexShader> vs; Com<ID3D11PixelShader> ps; };

static void create(IDXGIAdapter *adapter, Gpu &g) {
    const D3D_FEATURE_LEVEL want[]{D3D_FEATURE_LEVEL_11_1,D3D_FEATURE_LEVEL_11_0,D3D_FEATURE_LEVEL_10_1,D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL got{};
    HRESULT hr=D3D11CreateDevice(adapter,D3D_DRIVER_TYPE_UNKNOWN,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,want,4,D3D11_SDK_VERSION,&g.dev,&got,&g.ctx);
    printf("D3D11CreateDevice %08lx feature level %x\n",hr,got);
    HMODULE mods[256]; DWORD bytes=0;
    K32EnumProcessModules(GetCurrentProcess(),mods,sizeof(mods),&bytes);
    bool ours=false;
    for (DWORD i=0;i<bytes/sizeof(HMODULE) && i<256;i++) {
        char path[MAX_PATH]="";
        GetModuleFileNameA(mods[i],path,MAX_PATH);
        const char *name=strrchr(path,'\\'); name=name?name+1:path;
        if (!_stricmp(name,"garnet_d3d11umd.dll") || !_stricmp(name,"libvulkan_freedreno.dll") || !_stricmp(name,"d3d10warp.dll") || !_stricmp(name,"d3d11.dll"))
            printf("module %s\n",path);
        ours|=!_stricmp(name,"garnet_d3d11umd.dll");
    }
    ok(hr,"D3D11CreateDevice");
    CHECK(ours);
    ID3DBlob *v=compile(vsSource,"vs_5_0"), *p=compile(psSource,"ps_5_0");
    OK(g.dev->CreateVertexShader(v->GetBufferPointer(),v->GetBufferSize(),nullptr,&g.vs));
    OK(g.dev->CreatePixelShader(p->GetBufferPointer(),p->GetBufferSize(),nullptr,&g.ps));
    v->Release(); p->Release();
}
static void verify(Gpu &g, ID3D11Texture2D *t, UINT expected) {
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    d.Usage=D3D11_USAGE_STAGING; d.BindFlags=d.MiscFlags=0; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
    Com<ID3D11Texture2D> s;
    OK(g.dev->CreateTexture2D(&d,nullptr,&s));
    g.ctx->CopyResource(s,t);
    D3D11_MAPPED_SUBRESOURCE m;
    OK(g.ctx->Map(s,0,D3D11_MAP_READ,0,&m));
    for (UINT y=0;y<d.Height;y++) for (UINT x=0;x<d.Width;x++) {
        UINT got=reinterpret_cast<UINT*>(static_cast<BYTE*>(m.pData)+y*m.RowPitch)[x];
        if (got!=expected) { fprintf(stderr,"FAIL (%u,%u): %08x expected %08x\n",x,y,got,expected); exit(1); }
    }
    g.ctx->Unmap(s,0);
}
static void triangle(Gpu &g, ID3D11RenderTargetView *v, float w, float h) {
    D3D11_VIEWPORT vp{0,0,w,h,0,1};
    g.ctx->OMSetRenderTargets(1,&v,nullptr);
    g.ctx->RSSetViewports(1,&vp);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->VSSetShader(g.vs,nullptr,0); g.ctx->PSSetShader(g.ps,nullptr,0);
    g.ctx->Draw(3,0);
    ID3D11RenderTargetView *none=nullptr;
    g.ctx->OMSetRenderTargets(1,&none,nullptr);
}
static void draw(Gpu &g, ID3D11RenderTargetView *v, const char *vs, const char *ps) { // 256x256, the bound input layout and rasterizer
    ID3DBlob *a=compile(vs,"vs_5_0"), *b=compile(ps,"ps_5_0");
    Com<ID3D11VertexShader> x; Com<ID3D11PixelShader> y;
    OK(g.dev->CreateVertexShader(a->GetBufferPointer(),a->GetBufferSize(),nullptr,&x));
    OK(g.dev->CreatePixelShader(b->GetBufferPointer(),b->GetBufferSize(),nullptr,&y));
    a->Release(); b->Release();
    D3D11_VIEWPORT vp{0,0,256,256,0,1};
    g.ctx->OMSetRenderTargets(1,&v,nullptr);
    g.ctx->RSSetViewports(1,&vp);
    g.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g.ctx->VSSetShader(x,nullptr,0); g.ctx->PSSetShader(y,nullptr,0);
    g.ctx->Draw(3,0);
    ID3D11RenderTargetView *none=nullptr;
    g.ctx->OMSetRenderTargets(1,&none,nullptr);
}
/* Position and color come as signed and unsigned integers; read as float the triangle or its color is wrong. */
static void integers(Gpu &g, ID3D11RenderTargetView *v) {
    static const char vs[]="struct O {float4 p:SV_Position; nointerpolation uint c:C;};"
                           "O main(int2 p:P, uint c:C) {O o; o.p=float4(p,0,1); o.c=c; return o;}";
    static const char ps[]="float4 main(float4 p:SV_Position, nointerpolation uint c:C):SV_Target {return c==0xfedcba98u?float4(0,1,0,1):float4(1,0,1,1);}";
    const struct { INT x,y; UINT c; } vertex[3]{{-1,1,0xfedcba98},{3,1,0xfedcba98},{-1,-3,0xfedcba98}};
    const D3D11_INPUT_ELEMENT_DESC e[]{{"P",0,DXGI_FORMAT_R32G32_SINT,0,0,D3D11_INPUT_PER_VERTEX_DATA,0},{"C",0,DXGI_FORMAT_R32_UINT,0,8,D3D11_INPUT_PER_VERTEX_DATA,0}};
    D3D11_BUFFER_DESC d{sizeof(vertex),D3D11_USAGE_IMMUTABLE,D3D11_BIND_VERTEX_BUFFER,0,0,0};
    D3D11_SUBRESOURCE_DATA data{vertex,0,0};
    Com<ID3D11Buffer> b;
    OK(g.dev->CreateBuffer(&d,&data,&b));
    ID3DBlob *code=compile(vs,"vs_5_0");
    Com<ID3D11InputLayout> l;
    OK(g.dev->CreateInputLayout(e,2,code->GetBufferPointer(),code->GetBufferSize(),&l));
    code->Release();
    ID3D11Buffer *use=b; UINT stride=sizeof(*vertex), offset=0;
    g.ctx->IASetVertexBuffers(0,1,&use,&stride,&offset);
    g.ctx->IASetInputLayout(l);
    draw(g,v,vs,ps);
    g.ctx->IASetInputLayout(nullptr);
}
/* Direct2D's way to antialias: 8 samples per pixel without a multisampled target. Only level 11_1 promises it. */
static bool forced(Gpu &g, ID3D11RenderTargetView *v) {
    if (g.dev->GetFeatureLevel()<D3D_FEATURE_LEVEL_11_1) return false;
    Com<ID3D11Device1> dev;
    OK(g.dev->QueryInterface(__uuidof(ID3D11Device1),reinterpret_cast<void**>(&dev)));
    D3D11_RASTERIZER_DESC1 d{};
    d.FillMode=D3D11_FILL_SOLID; d.CullMode=D3D11_CULL_NONE; d.ForcedSampleCount=8;
    Com<ID3D11RasterizerState1> r;
    OK(dev->CreateRasterizerState1(&d,&r));
    g.ctx->RSSetState(r);
    draw(g,v,vsSource,"float4 main(uint c:SV_Coverage):SV_Target {return countbits(c)==8?float4(0,1,0,1):float4(1,0,1,1);}");
    g.ctx->RSSetState(nullptr);
    return true;
}
constexpr float red[]{1,0,0,1}, blue[]{0,0,1,1};
constexpr UINT RED=0xffff0000, GREEN=0xff00ff00, BLUE=0xff0000ff; // BGRA in memory

static void shared(IDXGIAdapter *adapter, Gpu &a, bool keyed) {
    Gpu b;
    create(adapter,b);
    D3D11_TEXTURE2D_DESC d{301,77,1,1,DXGI_FORMAT_B8G8R8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,0,
                           UINT(keyed?D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX:D3D11_RESOURCE_MISC_SHARED)};
    Com<ID3D11Texture2D> t, o;
    OK(a.dev->CreateTexture2D(&d,nullptr,&t));
    Com<IDXGIResource> r;
    OK(t->QueryInterface(__uuidof(IDXGIResource),reinterpret_cast<void**>(&r)));
    HANDLE h=nullptr;
    OK(r->GetSharedHandle(&h));
    OK(b.dev->OpenSharedResource(h,__uuidof(ID3D11Texture2D),reinterpret_cast<void**>(&o)));
    Com<IDXGIKeyedMutex> ma, mb;
    if (keyed) {
        OK(t->QueryInterface(__uuidof(IDXGIKeyedMutex),reinterpret_cast<void**>(&ma)));
        OK(o->QueryInterface(__uuidof(IDXGIKeyedMutex),reinterpret_cast<void**>(&mb)));
    }
    Com<ID3D11RenderTargetView> v, w;
    OK(a.dev->CreateRenderTargetView(t,nullptr,&v));
    OK(b.dev->CreateRenderTargetView(o,nullptr,&w));
    for (int i=0;i<50;i++) {
        if (keyed) CHECK(ma->AcquireSync(0,5000)==S_OK);
        if (i&1) triangle(a,v,301,77); else a.ctx->ClearRenderTargetView(v,red);
        if (keyed) OK(ma->ReleaseSync(1)); else verify(a,t,i&1?GREEN:RED); // without a mutex the readback is the wait
        if (keyed) CHECK(mb->AcquireSync(1,5000)==S_OK);
        verify(b,o,i&1?GREEN:RED);
        b.ctx->ClearRenderTargetView(w,blue);
        verify(b,o,BLUE);
        if (keyed) { OK(mb->ReleaseSync(0)); CHECK(ma->AcquireSync(0,5000)==S_OK); }
        verify(a,t,BLUE);
        if (keyed) OK(ma->ReleaseSync(0));
    }
}
// blit: the old presentation model. The frame is copied to the window by our miniport (DxgkDdiPresent).
static void window(IDXGIFactory2 *factory, Gpu &g, UINT frames, bool blit) {
    WNDCLASSW c{};
    c.lpfnWndProc=DefWindowProcW; c.hInstance=GetModuleHandleW(nullptr); c.lpszClassName=L"rt_test";
    RegisterClassW(&c);
    HWND hwnd=CreateWindowExW(0,c.lpszClassName,L"rt_test",WS_OVERLAPPEDWINDOW|WS_VISIBLE,100,100,640,480,nullptr,nullptr,c.hInstance,nullptr);
    CHECK(hwnd);
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Format=DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count=1; d.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount=3; d.SwapEffect=DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    if (blit) { d.BufferCount=1; d.SwapEffect=DXGI_SWAP_EFFECT_DISCARD; }
    UINT seen=0, looks=0;
    Com<IDXGISwapChain1> s;
    OK(factory->CreateSwapChainForHwnd(g.dev,hwnd,&d,nullptr,nullptr,&s));
    ULONGLONG start=GetTickCount64();
    for (UINT i=0;i<frames;i++) {
        MSG m;
        while (PeekMessageW(&m,nullptr,0,0,PM_REMOVE)) DispatchMessageW(&m);
        Com<ID3D11Texture2D> t;
        OK(s->GetBuffer(0,__uuidof(ID3D11Texture2D),reinterpret_cast<void**>(&t)));
        Com<ID3D11RenderTargetView> v;
        OK(g.dev->CreateRenderTargetView(t,nullptr,&v));
        const bool tri=i/60&1;
        if (tri) triangle(g,v,640,480); else g.ctx->ClearRenderTargetView(v,blue);
        if (!(i%60)) { if (tri) { D3D11_TEXTURE2D_DESC x; t->GetDesc(&x); triangle(g,v,float(x.Width),float(x.Height)); } verify(g,t,tri?GREEN:BLUE); }
        OK(s->Present(1,0));
        if (blit && i%60==50) { // what GDI finds in the window, 50 equal frames after the change
            HDC dc=GetDC(hwnd); RECT rc; GetClientRect(hwnd,&rc);
            COLORREF p=GetPixel(dc,rc.right/2,rc.bottom/2);
            ReleaseDC(hwnd,dc);
            looks++; seen+=p==(tri?RGB(0,255,0):RGB(0,0,255));
            if (p!=(tri?RGB(0,255,0):RGB(0,0,255))) printf("pixel %06lx in frame %u\n",p,i);
        }
    }
    printf("window: %u presents in %llu ms\n",frames,GetTickCount64()-start);
    if (blit) { printf("blit presents: right pixel %u of %u\n",seen,looks); CHECK(seen==looks); }
    DestroyWindow(hwnd);
}
int main(int argc, char **argv) {
    UINT frames=1000;
    bool wantShared=false, wantKeyed=false, wantWindow=false, wantBlit=false;
    for (int i=1;i<argc;i++) {
        if (!strcmp(argv[i],"shared")) wantShared=true;
        else if (!strcmp(argv[i],"keyed")) wantKeyed=true;
        else if (!strcmp(argv[i],"window")) wantWindow=true;
        else if (!strcmp(argv[i],"blit")) wantBlit=true;
        else frames=strtoul(argv[i],nullptr,10);
    }
    setvbuf(stdout,nullptr,_IONBF,0);
    gg_query_out info;
    auto kmt=findAdapter(&info);
    printf("adapter LUID %lx:%lx\n",kmt.AdapterLuid.HighPart,kmt.AdapterLuid.LowPart);
    Com<IDXGIFactory4> factory;
    OK(CreateDXGIFactory2(0,__uuidof(IDXGIFactory4),reinterpret_cast<void**>(&factory)));
    Com<IDXGIAdapter1> adapter;
    OK(factory->EnumAdapterByLuid(kmt.AdapterLuid,__uuidof(IDXGIAdapter1),reinterpret_cast<void**>(&adapter)));
    DXGI_ADAPTER_DESC1 desc;
    OK(adapter->GetDesc1(&desc));
    printf("adapter \"%ls\" vendor %x device %x flags %x\n",desc.Description,desc.VendorId,desc.DeviceId,desc.Flags);
    Gpu g;
    create(adapter,g);
    PASS("device");
    D3D11_TEXTURE2D_DESC d{256,256,1,1,DXGI_FORMAT_B8G8R8A8_UNORM,{1,0},D3D11_USAGE_DEFAULT,D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE,0,0};
    Com<ID3D11Texture2D> t;
    OK(g.dev->CreateTexture2D(&d,nullptr,&t));
    Com<ID3D11RenderTargetView> v;
    OK(g.dev->CreateRenderTargetView(t,nullptr,&v));
    g.ctx->ClearRenderTargetView(v,red); verify(g,t,RED); PASS("clear");
    triangle(g,v,256,256); verify(g,t,GREEN); PASS("triangle");
    g.ctx->ClearRenderTargetView(v,red); integers(g,v); verify(g,t,GREEN); PASS("integer vertex inputs");
    g.ctx->ClearRenderTargetView(v,red);
    if (forced(g,v)) { verify(g,t,GREEN); PASS("forced sample count"); } else puts("forced sample count: not promised below 11_1");
    ULONGLONG start=GetTickCount64();
    for (UINT i=0;i<frames;i++) {
        if (i&1) triangle(g,v,256,256); else g.ctx->ClearRenderTargetView(v,red);
        if (i%50<2) verify(g,t,i&1?GREEN:RED); else g.ctx->Flush();
    }
    verify(g,t,frames ? (frames&1?RED:GREEN) : GREEN);
    printf("%u frames in %llu ms\n",frames,GetTickCount64()-start);
    PASS("frames");
    if (wantShared) { shared(adapter,g,false); PASS("shared"); }
    if (wantKeyed) { shared(adapter,g,true); PASS("keyed"); }
    if (wantWindow) { window(factory,g,300,false); PASS("window"); }
    if (wantBlit) { window(factory,g,300,true); PASS("blit"); }
    OK(g.dev->GetDeviceRemovedReason());
    PASS("rt_test");
}
