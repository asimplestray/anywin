/* anywin runtime - internal common header */
#ifndef AW_H
#define AW_H
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>

/* Calling conventions at the Windows boundary.
 * x86-64: one convention, ms_abi, for everything.
 * x86 (32-bit build, libanywin32.o): Win32 APIs and callbacks are stdcall (callee pops), the C
 * runtime and its callbacks (qsort comparators, atexit, signal...) are cdecl. A variadic function
 * is always cdecl (GCC ignores stdcall on it), which is also what Windows does (wsprintfA).
 *   WINAPI / AWCALL  stdcall on x86: Win32 APIs, window/thread/timer procs, COM methods
 *   AWCDECL          cdecl on x86: CRT callbacks and other __cdecl entry points
 *   AW_THISCALL      thiscall on x86 (MSVC C++ member functions): `this` in ecx, callee pops */
#ifdef __i386__
#define AW_X86 1
#define WINAPI __attribute__((stdcall))
#define AWCALL __attribute__((stdcall))
#define AWCDECL __attribute__((cdecl))
#define AW_THISCALL __attribute__((thiscall))
/* A Windows va_list is a plain pointer into the caller's argument area on x86, like i386 SysV */
#define __builtin_ms_va_list __builtin_va_list
#define __builtin_ms_va_start __builtin_va_start
#define __builtin_ms_va_end __builtin_va_end
#define __builtin_ms_va_copy __builtin_va_copy
#else
#define AW_X86 0
#define WINAPI __attribute__((ms_abi))
#define AWCALL __attribute__((ms_abi))
#define AWCDECL __attribute__((ms_abi))
#define AW_THISCALL __attribute__((ms_abi))
#endif

/* Each thread's signal stack. A fault's exception dispatch runs there, and with it whatever the
 * program's handlers do: a managed runtime compiles and runs its catch and filter code during the
 * dispatch, which on Windows runs on the thread's stack. So it is as large as a thread stack
 * usually is; it is reserved address space (MAP_NORESERVE), only the pages a dispatch touches
 * cost memory. x86 address space is scarce: smaller there. */
#if AW_X86
#define AW_SIGSTACK_SIZE ((size_t)1 << 20)
#else
#define AW_SIGSTACK_SIZE ((size_t)8 << 20)
#endif

/* An explicit alignment pad that only the x86-64 layout has (pointer-sized members follow it) */
#if AW_X86
#define AW_PAD64(name)
#else
#define AW_PAD64(name) DWORD name;
#endif

typedef int32_t BOOL, LONG, INT;
typedef uint32_t DWORD, UINT, ULONG;
typedef uint16_t WORD, USHORT, ATOM, WCHAR;
typedef uint8_t BYTE, UCHAR;
typedef int16_t SHORT;
/* pointer-sized integers follow the target; 64-bit integers are 8-aligned in structures as MSVC
 * lays them out on x86 too (the i386 SysV ABI would align them to 4) */
typedef intptr_t LONG_PTR, INT_PTR, LPARAM, LRESULT;
typedef uintptr_t ULONG_PTR, UINT_PTR, WPARAM, DWORD_PTR, SIZE_T;
typedef int64_t __attribute__((aligned(8))) LONGLONG;
typedef uint64_t __attribute__((aligned(8))) ULONGLONG, DWORD64;
typedef void *HANDLE, *HWND, *HINSTANCE, *HMODULE, *HDC, *HGDIOBJ, *HBRUSH, *HPEN, *HFONT, *HBITMAP, *HRGN,
    *HICON, *HCURSOR, *HMENU, *HKEY, *HPALETTE, *HRSRC, *HGLOBAL, *HLOCAL, *HMONITOR, *HACCEL, *HIMAGELIST,
    *HTHEME;
typedef void *LPVOID;
typedef const void *LPCVOID;
typedef char *LPSTR;
typedef const char *LPCSTR;
typedef WCHAR *LPWSTR;
typedef const WCHAR *LPCWSTR;
typedef DWORD COLORREF;
typedef LONG HRESULT;

#define TRUE 1
#define FALSE 0
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define MAX_PATH 260

typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;
typedef struct { LONG cx, cy; } SIZE;
typedef struct { DWORD dwLowDateTime, dwHighDateTime; } FILETIME;
typedef struct { WORD wYear, wMonth, wDayOfWeek, wDay, wHour, wMinute, wSecond, wMilliseconds; } SYSTEMTIME;

/* Windows calling convention callbacks */
typedef LRESULT(AWCALL *WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef INT_PTR(AWCALL *DLGPROC)(HWND, UINT, WPARAM, LPARAM);
typedef void(AWCALL *TIMERPROC)(HWND, UINT, UINT_PTR, DWORD);
typedef DWORD(AWCALL *THREADPROC)(LPVOID);
typedef void(AWCALL *VOIDPROC)(void);
typedef int(AWCALL *INTPROC)(void);

/* ---- export registry ------------------------------------------------- */
struct aw_export {
    const char *module;
    const char *name;
    void *addr;
};

#define AW_EXPORT_ENTRY(mod, nm, sym)                                                                     \
    static const struct aw_export __aw_exp_##mod##_##sym __attribute__((used, section("aw_exports"),       \
                                                                         aligned(sizeof(void *)))) = {#mod, nm, (void *)&sym};

/* The calling convention of a module's exports: AW_MODCC(mod) is cdecl for the C runtime
 * ("msvcrt": every CRT DLL maps there) and for msvcp140 (MSVC C++ free functions default to __cdecl; its
 * member functions are AW_THISCALL, see msvcp.h) and WINAPI for every other module. On x86-64 both are
 * ms_abi. */
#define AW_PROBE_ ~, 1
#define AW_CDECL_MOD_msvcrt AW_PROBE_
#define AW_CDECL_MOD_msvcp140 AW_PROBE_ /* the C++ library's C functions (_Mtx_lock...) and free functions are __cdecl */
#define AW_SECOND_(a, b, ...) b
#define AW_SECOND(...) AW_SECOND_(__VA_ARGS__, 0, )
#define AW_IS_CDECL_MOD(mod) AW_SECOND(AW_CDECL_MOD_##mod)
#define AW_CC_SEL_(x) AW_CC_SEL_##x
#define AW_CC_SEL(x) AW_CC_SEL_(x)
#define AW_CC_SEL_1 AWCDECL
#define AW_CC_SEL_0 WINAPI
#define AW_MODCC(mod) AW_CC_SEL(AW_IS_CDECL_MOD(mod))

/* Define an exported API function: API(kernel32, DWORD, GetLastError, (void)) { ... } */
#define API(mod, ret, name, args)                                                                          \
    ret AW_MODCC(mod) __aw_##mod##_##name args;                                                            \
    AW_EXPORT_ENTRY(mod, #name, __aw_##mod##_##name)                                                       \
    ret AW_MODCC(mod) __aw_##mod##_##name args

/* An export whose convention differs from its module's: APICC(ntdll, AWCDECL, int, _snprintf, (...)) */
#define APICC(mod, cc, ret, name, args)                                                                    \
    ret cc __aw_##mod##_##name args;                                                                       \
    AW_EXPORT_ENTRY(mod, #name, __aw_##mod##_##name)                                                       \
    ret cc __aw_##mod##_##name args

/* Exported variadic function (ms_abi varargs) */
#define APIV API

/* Export an existing C symbol `cname` under a name that is not a C identifier (decorated C++ names:
 * "?f@ns@@YAXXZ"). The runtime symbol is __aw_<mod>_<expname>; it is emitted by the assembler as a
 * quoted alias because the compiler does not quote asm labels. */
#define AW_EXPORT_ASM(mod, expname, cname)                                                                 \
    __asm__(".globl \"__aw_" #mod "_" expname "\"\n\t.set \"__aw_" #mod "_" expname "\", " #cname "\n"); \
    static const struct aw_export __aw_exp_##cname __attribute__((used, section("aw_exports"), aligned(sizeof(void *)))) = \
        {#mod, expname, (void *)&cname}

/* Exported function with a symbol name that isn't a C identifier */
#define API_ASM(mod, expname, ret, cname, args)                                                            \
    ret AW_MODCC(mod) cname args;                                                                                 \
    AW_EXPORT_ASM(mod, expname, cname);                                                                    \
    ret AW_MODCC(mod) cname args

/* Exported data */
#define APIDATA(mod, type, name)                                                                           \
    extern type __aw_##mod##_##name;                                                                       \
    AW_EXPORT_ENTRY(mod, #name, __aw_##mod##_##name)                                                       \
    type __aw_##mod##_##name

/* Exported data with a symbol name that isn't a C identifier: APIDATA_ASM(mod, "?x@@3HA", int, cname) = v; */
#define APIDATA_ASM(mod, expname, type, cname)                                                             \
    extern type cname;                                                                                     \
    AW_EXPORT_ASM(mod, expname, cname);                                                                    \
    type cname

/* Export an existing function under another module/name */
#define ALIAS(mod, name, target)                                                                           \
    extern __typeof(target) __aw_##mod##_##name __attribute__((alias(#target)));                           \
    AW_EXPORT_ENTRY(mod, #name, __aw_##mod##_##name)

#define AW_STR_(x) #x
#define AW_STR(x) AW_STR_(x)

/* A function run once at process start, after the TEB, the loader, the CRT and SEH are set up
 * and before any DllMain, so it may call the runtime's WINAPI functions (start.c). For a part of
 * the runtime linked only into some programs (steamclient.c), which has no place in start.c. */
typedef void (*aw_init_fn)(void);
#define AW_PROCESS_INIT(fn)                                                                                \
    static const aw_init_fn __aw_init_##fn __attribute__((used, section("aw_inits"))) = fn;

/* ---- runtime internals ------------------------------------------------ */
extern char __aw_image_base[];
extern const uintptr_t __aw_image_entry;
extern const int __aw_image_subsystem;

void *aw_find_export(const char *module, const char *name);
extern int aw_debug;
#define TRACE(...) do { if (aw_debug) aw_log(__VA_ARGS__); } while (0)
void aw_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* input path trace (ANYWIN_INPUT_TRACE=1): one line per step, with a millisecond clock and the thread */
extern int aw_itrace_on;
void aw_itrace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define ITRACE(...) do { if (aw_itrace_on) aw_itrace(__VA_ARGS__); } while (0)
void aw_fatal(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));

/* TEB / PEB field offsets. The TEB is reached through %gs on x86-64 and %fs on x86, as on Windows. */
#if AW_X86
#define AW_TEB_SEG "fs"
#define AW_TEB_EXCEPTIONLIST 0x00
#define AW_TEB_STACKBASE 0x04
#define AW_TEB_STACKLIMIT 0x08
#define AW_TEB_FIBERDATA 0x10
#define AW_TEB_SELF 0x18
#define AW_TEB_PID 0x20
#define AW_TEB_TID 0x24
#define AW_TEB_TLSPTR 0x2c
#define AW_TEB_PEB 0x30
#define AW_TEB_LASTERROR 0x34
#define AW_TEB_DEALLOCSTACK 0xe0c
#define AW_TEB_TLSSLOTS 0xe10
#define AW_TEB_TLSEXPANSION 0xf94
#define AW_TEB_GUARANTEE 0xf78 /* GuaranteedStackBytes */
#define AW_PEB_IMAGEBASE 0x08
#define AW_PEB_LDR 0x0c
#define AW_PEB_PARAMS 0x10
#define AW_PEB_HEAP 0x18
#define AW_PEB_NPROCS 0x64
#define AW_PEB_OSMAJOR 0xa4
#else
#define AW_TEB_SEG "gs"
#define AW_TEB_EXCEPTIONLIST 0x00
#define AW_TEB_STACKBASE 0x08
#define AW_TEB_STACKLIMIT 0x10
#define AW_TEB_FIBERDATA 0x20
#define AW_TEB_SELF 0x30
#define AW_TEB_PID 0x40
#define AW_TEB_TID 0x48
#define AW_TEB_TLSPTR 0x58
#define AW_TEB_PEB 0x60
#define AW_TEB_LASTERROR 0x68
#define AW_TEB_DEALLOCSTACK 0x1478
#define AW_TEB_TLSSLOTS 0x1480
#define AW_TEB_TLSEXPANSION 0x1780
#define AW_TEB_GUARANTEE 0x1748 /* GuaranteedStackBytes */
#define AW_PEB_IMAGEBASE 0x10
#define AW_PEB_LDR 0x18
#define AW_PEB_PARAMS 0x20
#define AW_PEB_HEAP 0x30
#define AW_PEB_NPROCS 0xb8
#define AW_PEB_OSMAJOR 0x118
#endif
/* PE optional header: the data directories (the runtime's PE format matches its own word size) */
#define AW_PE_NDIRS_OFF (AW_X86 ? 92 : 108)
#define AW_PE_DIRS_OFF (AW_X86 ? 96 : 112)

/* The end of the user address space a program sees: 128 TB on x64; on x86 2 GB, or 4 GB for an exe
 * marked IMAGE_FILE_LARGE_ADDRESS_AWARE (as under WOW64). lpMaximumApplicationAddress is 64 KB + 1
 * below it, MEMORYSTATUS(EX) total virtual 128 KB below it. */
extern char __aw_image_base[];
static inline uint64_t aw_va_limit(void)
{
#if AW_X86
    const unsigned char *b = (const unsigned char *)__aw_image_base;
    uint32_t lfanew;
    uint16_t ch;
    __builtin_memcpy(&lfanew, b + 0x3c, 4);
    __builtin_memcpy(&ch, b + lfanew + 22, 2); /* FileHeader.Characteristics */
    return (ch & 0x20) ? 0x100000000ull : 0x80000000ull;
#else
    return 1ull << 47;
#endif
}

/* VARIANT / PROPVARIANT: vt and three reserved words, then the value union at +8 (DECIMAL overlays
 * all of it): 24 bytes on x64, 16 on x86 */
#define AW_VARIANT_SIZE (AW_X86 ? 16 : 24)

/* OVERLAPPED { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent; }:
 * 0/8/16/20/24 on x64, 0/4/8/12/16 on x86. Internal holds the NTSTATUS, InternalHigh the bytes. */
#define AW_OV_STATUS(ov) (*(volatile ULONG_PTR *)((char *)(ov) + 0))
#define AW_OV_BYTES(ov) (*(volatile ULONG_PTR *)((char *)(ov) + sizeof(void *)))
#define AW_OV_OFFSET(ov) (*(const DWORD *)((const char *)(ov) + 2 * sizeof(void *)))
#define AW_OV_OFFSETHIGH(ov) (*(const DWORD *)((const char *)(ov) + 2 * sizeof(void *) + 4))
#define AW_OV_EVENT(ov) (*(HANDLE *)((char *)(ov) + 2 * sizeof(void *) + 8))
#define AW_STR_(x) #x
#define AW_STR(x) AW_STR_(x)

/* TEB / threads */
typedef struct aw_teb aw_teb;
aw_teb *aw_teb_current(void);
aw_teb *aw_teb_create(void *stack_base, size_t stack_size);
void aw_thread_attach(void);
void aw_set_last_error(DWORD e);
DWORD aw_get_last_error(void);
#define SetLastErrorInt(e) aw_set_last_error(e)
DWORD aw_errno_to_win(int e);
DWORD aw_current_tid(void);

/* strings */
size_t aw_wcslen(const WCHAR *s);
char *aw_w2u(const WCHAR *w, int len);       /* malloc'd utf-8, len -1 = nul terminated */
WCHAR *aw_u2w(const char *s, int len);       /* malloc'd utf-16 */
int aw_u2w_buf(const char *s, int len, WCHAR *out, int outlen); /* returns chars written (no nul) */
int aw_w2u_buf(const WCHAR *w, int len, char *out, int outlen);
int aw_w2u_term(const WCHAR *w, int len, char *out, int outlen);
int aw_invalid_parameter_soft(void);       /* ucrt_rt.c: the installed invalid-parameter handler, if any (secure CRT functions) */
#define IS_INTRESOURCE(p) (((uintptr_t)(p) >> 16) == 0)

/* paths */
char *aw_unix_path(const char *winpath);     /* malloc'd */
char *aw_exe_unix_path(const char *win);  /* as aw_unix_path; the own exe's Windows name -> this ELF */
char *aw_unix_pathW(const WCHAR *winpath);
char *aw_win_path(const char *unixpath);     /* malloc'd */

/* installed font faces (font_list.c): one per registry entry, fonts directory order */
typedef struct aw_font_face {
    const char *family, *style;     /* UTF-8, from the 'name' table (IDs 1 and 2) */
    int weight, italic, fixed;      /* usWeightClass, italic / oblique, monospaced */
    int panose_family, panose_serif;/* PANOSE bFamilyType, bSerifStyle */
    int upem, ascent, descent;      /* font units: unitsPerEm, usWinAscent, usWinDescent */
    int avg_width, max_width;       /* xAvgCharWidth, advanceWidthMax */
    uint32_t codepages;             /* OS/2 ulCodePageRange1 (0: not given) */
} aw_font_face;
int aw_font_faces(const aw_font_face **faces);

/* kernel handles */
enum {
    H_NONE, H_FILE, H_EVENT, H_MUTEX, H_SEM, H_THREAD, H_PROCESS, H_FIND, H_MAPPING, H_CONSOLE_IN, H_TIMER,
    H_IOCP, H_JOB, H_SNAP
};
typedef struct aw_object aw_object;
HANDLE aw_handle_alloc(int type, void *obj);
void *aw_handle_get(HANDLE h, int type);
aw_object *aw_handle_object(HANDLE h);
int aw_handle_fd(HANDLE h);

/* time */
uint64_t aw_now_filetime(void);
uint32_t aw_tick_ms(void);

/* resources */
void *aw_find_resource(void *module, const void *type, const void *name, uint32_t *size);

/* GUI hooks used by kernel parts */
extern void (*aw_gui_atexit)(void);

#endif
