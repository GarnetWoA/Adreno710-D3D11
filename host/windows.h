#pragma once
#include <stdlib.h>
#include <stdint.h>
typedef uint64_t UINT64;
typedef uint32_t UINT,DWORD;
typedef uint8_t BYTE;
typedef int BOOL;
typedef size_t SIZE_T;
#define TRUE 1
#define FALSE 0
#define HEAP_ZERO_MEMORY 8
#define HeapAlloc(h,f,s) ((f)?calloc(1,s):malloc(s))
#define HeapFree(h,f,p) free(p)
