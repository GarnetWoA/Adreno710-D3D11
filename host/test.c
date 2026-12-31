#include <assert.h>
#include <string.h>
#include "tritonDxbc.h"
int main(void) {
 const char *names[]={"POSITION","TEXCOORD"}; UINT indices[]={0,1}, regs[]={0,2}; SIZE_T n;
 void *p=tritonBuildInputSigDxbc(names,indices,regs,2,&n);
 assert(p && !memcmp(p,"DXBC",4)); TritonDxbcSig s[2]={0};
 assert(tritonDxbcParseSig(p,n,TRUE,s,2)==2);
 assert(!strcmp(s[1].Name,"TEXCOORD") && s[1].Register==2 && s[1].SemanticIndex==1);
 assert(!tritonDxbcParseSig(p,12,TRUE,s,2)); free(p);
 UINT cs[]={0x50050,3,0x0100003e};
 p=tritonBuildDxbc(0,cs,sizeof(cs),NULL,0,NULL,0,NULL,0,20,&n);
 assert(p && !memcmp(p,"DXBC",4) && ((UINT*)p)[6]==n); free(p);
}
