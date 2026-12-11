#ifndef _WLX_COMMON_H
#define _WLX_COMMON_H

#include <stdint.h>

#if defined(__WIN32__) || defined(_WIN32) || defined(_WIN64)
  #define DCPCALL __attribute__((stdcall))
  #define WLX_EXPORT __declspec(dllexport)
#else
  #define DCPCALL
  #define WLX_EXPORT __attribute__((visibility("default")))
#endif

#ifndef MAX_PATH
  #define MAX_PATH 260
#endif

typedef int32_t LONG;
typedef uint32_t DWORD;
typedef uint16_t WORD;
typedef void *HANDLE;
typedef HANDLE HICON;
typedef HANDLE HBITMAP;
typedef HANDLE HWND;
typedef int BOOL;
typedef char CHAR;
typedef uint16_t WCHAR;
typedef intptr_t LPARAM;
typedef uintptr_t WPARAM;

#pragma pack(push, 1)
typedef struct _RECT {
    LONG left;
    LONG top;
    LONG right;
    LONG bottom;
} RECT, *PRECT;
#pragma pack(pop)

#endif /* _WLX_COMMON_H */
