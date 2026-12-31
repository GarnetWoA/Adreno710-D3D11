#pragma once
/* Common include prologue: d3d10umddi.h for a user-mode ARM64 build, both header mixes. */
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <winternl.h>
#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif
typedef LARGE_INTEGER PHYSICAL_ADDRESS; /* kernel typedef used by d3dkmddi.h */
/* The SDK spec constants have external linkage in C. */
#define _D3D10_CONSTANTS
#define _D3D10_1_CONSTANTS
#include <d3d10umddi.h>

/* Data model the two mixes must share. */
C_ASSERT(sizeof(long) == 4);
C_ASSERT(sizeof(wchar_t) == 2);
C_ASSERT(sizeof(long double) == 8);
C_ASSERT(sizeof(void *) == 8);
C_ASSERT(sizeof(enum D3D10DDIRESOURCE_TYPE) == 4);
