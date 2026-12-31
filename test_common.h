/* Shared by the test programs. */
#pragma once
#include "headers.h"
#include <d3dkmthk.h>
#include <d3dcompiler.h>
#include "garnet_wddm_abi.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define PASS(x) do { puts(x " PASS"); fflush(stdout); } while (0)

/* Our WDDM adapter: the one whose miniport answers the private query. The handle stays open. */
static D3DKMT_ADAPTERINFO findAdapter(gg_query_out *info) {
    D3DKMT_ADAPTERINFO list[16];
    D3DKMT_ENUMADAPTERS2 e{};
    e.NumAdapters=16; e.pAdapters=list;
    CHECK(D3DKMTEnumAdapters2(&e)>=0);
    for (UINT i=0;i<e.NumAdapters;i++) {
        *info={};
        D3DKMT_QUERYADAPTERINFO q{};
        q.hAdapter=list[i].hAdapter; q.Type=KMTQAITYPE_UMDRIVERPRIVATE; q.pPrivateDriverData=info; q.PrivateDriverDataSize=sizeof(*info);
        if (D3DKMTQueryAdapterInfo(&q)>=0 && info->h.size==sizeof(*info) && info->h.version==GG_ABI_VERSION && info->chip_id==0x07010000) return list[i];
    }
    fputs("FAIL: no Garnet WDDM adapter\n",stderr);
    exit(1);
}
static ID3DBlob *compile(const char *src, const char *target) {
    ID3DBlob *blob=nullptr, *err=nullptr;
    if (FAILED(D3DCompile(src,strlen(src),nullptr,nullptr,nullptr,"main",target,0,0,&blob,&err))) {
        fprintf(stderr,"%s\n",err?(char*)err->GetBufferPointer():"D3DCompile failed");
        exit(1);
    }
    return blob;
}
static const char vsSource[]="float4 main(uint id:SV_VertexID):SV_Position {return float4(id==1?3:-1,id==2?-3:1,0,1);}";
static const char psSource[]="float4 main():SV_Target {return float4(0,1,0,1);}";
