/* Exports that a self-unpacking DLL resolves at run time with GetProcAddress (its loader stub refuses to
 * attach when one is missing), checked on both architectures:
 *   shlwapi  PathFindFileNameA/W, PathRemoveFileSpecA/W, PathFileExistsA/W
 *   ole32    OleInitialize/OleUninitialize, RegisterDragDrop/RevokeDragDrop, ReleaseStgMedium
 *   user32   CreateIconFromResourceEx (own size and a requested size), ClipCursor with an empty rectangle
 *   imm32    ImmGetCompositionFontA/W
 * Each is also looked up with GetProcAddress, as the stub does. Prints "ok/FAIL <name>" and
 * "done fails=N". Work directory: the current one. */
#define COBJMACROS
#include <windows.h>
#include <imm.h>
#include <objbase.h>
#include <ole2.h>
#include <shlwapi.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        int ok_ = (cond);                                                                          \
        printf("%s %s\n", ok_ ? "ok" : "FAIL", name);                                             \
        fails += !ok_;                                                                             \
    } while (0)

static void lookup_checks(void)
{
    static const struct {
        const char *dll, *fn;
    } want[] = {
        {"shlwapi.dll", "PathFindFileNameA"}, {"shlwapi.dll", "PathFindFileNameW"},
        {"shlwapi.dll", "PathRemoveFileSpecA"}, {"shlwapi.dll", "PathRemoveFileSpecW"},
        {"shlwapi.dll", "PathFileExistsA"}, {"shlwapi.dll", "PathFileExistsW"},
        {"ole32.dll", "OleInitialize"}, {"ole32.dll", "OleUninitialize"},
        {"ole32.dll", "RegisterDragDrop"}, {"ole32.dll", "RevokeDragDrop"},
        {"ole32.dll", "ReleaseStgMedium"}, {"user32.dll", "CreateIconFromResourceEx"},
        {"imm32.dll", "ImmGetCompositionFontA"}, {"imm32.dll", "ImmGetCompositionFontW"},
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        HMODULE h = LoadLibraryA(want[i].dll);
        char name[96];
        snprintf(name, sizeof name, "GetProcAddress %s!%s", want[i].dll, want[i].fn);
        CHECK(name, h && GetProcAddress(h, want[i].fn) != NULL);
    }
}

static void shlwapi_checks(void)
{
    CHECK("PathFindFileNameW file", !wcscmp(PathFindFileNameW(L"C:\\dir\\file.txt"), L"file.txt"));
    CHECK("PathFindFileNameW forward slash", !wcscmp(PathFindFileNameW(L"C:/dir/file.txt"), L"file.txt"));
    CHECK("PathFindFileNameW trailing separator", !wcscmp(PathFindFileNameW(L"C:\\dir\\"), L"dir\\"));
    CHECK("PathFindFileNameW drive", !wcscmp(PathFindFileNameW(L"C:file"), L"file"));
    CHECK("PathFindFileNameW plain name", !wcscmp(PathFindFileNameW(L"name"), L"name"));
    CHECK("PathFindFileNameA", !strcmp(PathFindFileNameA("a\\b\\c.dll"), "c.dll"));

    WCHAR w[MAX_PATH];
    wcscpy(w, L"C:\\dir\\file.txt");
    CHECK("PathRemoveFileSpecW file", PathRemoveFileSpecW(w) && !wcscmp(w, L"C:\\dir"));
    wcscpy(w, L"C:\\file.txt");
    CHECK("PathRemoveFileSpecW keeps the drive root", PathRemoveFileSpecW(w) && !wcscmp(w, L"C:\\"));
    wcscpy(w, L"C:\\");
    CHECK("PathRemoveFileSpecW root unchanged", !PathRemoveFileSpecW(w) && !wcscmp(w, L"C:\\"));
    wcscpy(w, L"\\file");
    CHECK("PathRemoveFileSpecW keeps the root", PathRemoveFileSpecW(w) && !wcscmp(w, L"\\"));
    wcscpy(w, L"file");
    CHECK("PathRemoveFileSpecW bare name", PathRemoveFileSpecW(w) && w[0] == 0);
    char a[MAX_PATH];
    strcpy(a, "dir\\sub\\x.dll");
    CHECK("PathRemoveFileSpecA", PathRemoveFileSpecA(a) && !strcmp(a, "dir\\sub"));

    HANDLE f = CreateFileA("exists.tmp", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    CloseHandle(f);
    CHECK("PathFileExistsA file", PathFileExistsA("exists.tmp"));
    CHECK("PathFileExistsW file", PathFileExistsW(L"exists.tmp"));
    CHECK("PathFileExistsW directory", PathFileExistsW(L"."));
    CHECK("PathFileExistsW missing", !PathFileExistsW(L"missing.tmp"));
    DeleteFileA("exists.tmp");
}

/* an IDropTarget that only counts references */
static LONG target_refs = 1;
static HRESULT WINAPI dt_qi(IDropTarget *t, REFIID iid, void **out)
{
    (void)iid;
    *out = t;
    InterlockedIncrement(&target_refs);
    return S_OK;
}
static ULONG WINAPI dt_addref(IDropTarget *t) { (void)t; return InterlockedIncrement(&target_refs); }
static ULONG WINAPI dt_release(IDropTarget *t) { (void)t; return InterlockedDecrement(&target_refs); }
static HRESULT WINAPI dt_enter(IDropTarget *t, IDataObject *o, DWORD k, POINTL p, DWORD *e)
{
    (void)t, (void)o, (void)k, (void)p, (void)e;
    return S_OK;
}
static HRESULT WINAPI dt_over(IDropTarget *t, DWORD k, POINTL p, DWORD *e)
{
    (void)t, (void)k, (void)p, (void)e;
    return S_OK;
}
static HRESULT WINAPI dt_leave(IDropTarget *t) { (void)t; return S_OK; }
static IDropTargetVtbl dt_vtbl = {dt_qi, dt_addref, dt_release, dt_enter, dt_over, dt_leave, dt_enter};
static IDropTarget drop_target = {&dt_vtbl};

static LONG unk_refs = 1;
static ULONG WINAPI unk_release(IUnknown *u) { (void)u; return InterlockedDecrement(&unk_refs); }
static ULONG WINAPI unk_addref(IUnknown *u) { (void)u; return InterlockedIncrement(&unk_refs); }
static HRESULT WINAPI unk_qi(IUnknown *u, REFIID iid, void **out)
{
    (void)u, (void)iid, (void)out;
    return E_NOINTERFACE;
}
static IUnknownVtbl unk_vtbl = {unk_qi, unk_addref, unk_release};
static IUnknown unk = {&unk_vtbl};

static void ole32_checks(void)
{
    CHECK("OleInitialize", SUCCEEDED(OleInitialize(NULL)));
    HWND hwnd = CreateWindowExA(0, "STATIC", "drop", WS_OVERLAPPED, 0, 0, 100, 100, NULL, NULL, NULL, NULL);
    CHECK("window", hwnd != NULL);
    CHECK("RevokeDragDrop before registering", RevokeDragDrop(hwnd) == DRAGDROP_E_NOTREGISTERED);
    CHECK("RegisterDragDrop", RegisterDragDrop(hwnd, &drop_target) == S_OK);
    CHECK("RegisterDragDrop keeps a reference", target_refs == 2);
    CHECK("RegisterDragDrop twice", RegisterDragDrop(hwnd, &drop_target) == DRAGDROP_E_ALREADYREGISTERED);
    CHECK("RegisterDragDrop NULL target", RegisterDragDrop(hwnd, NULL) == E_INVALIDARG);
    CHECK("RegisterDragDrop bad window", RegisterDragDrop((HWND)(ULONG_PTR)0x1234560, &drop_target) == DRAGDROP_E_INVALIDHWND);
    CHECK("RevokeDragDrop", RevokeDragDrop(hwnd) == S_OK && target_refs == 1);
    CHECK("RevokeDragDrop again", RevokeDragDrop(hwnd) == DRAGDROP_E_NOTREGISTERED);
    DestroyWindow(hwnd);

    STGMEDIUM m;
    memset(&m, 0, sizeof m);
    m.tymed = TYMED_HGLOBAL;
    m.hGlobal = GlobalAlloc(GMEM_MOVEABLE, 64);
    ReleaseStgMedium(&m);
    CHECK("ReleaseStgMedium HGLOBAL", m.tymed == TYMED_NULL);

    memset(&m, 0, sizeof m);
    m.tymed = TYMED_HGLOBAL;
    m.hGlobal = GlobalAlloc(GMEM_MOVEABLE, 64);
    m.pUnkForRelease = &unk;
    HGLOBAL kept = m.hGlobal;
    ReleaseStgMedium(&m);
    CHECK("ReleaseStgMedium releases pUnkForRelease", unk_refs == 0 && m.pUnkForRelease == NULL);
    CHECK("ReleaseStgMedium leaves the data to pUnkForRelease", GlobalSize(kept) == 64);
    GlobalFree(kept);

    HANDLE f = CreateFileA("medium.tmp", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    CloseHandle(f);
    memset(&m, 0, sizeof m);
    m.tymed = TYMED_FILE;
    m.lpszFileName = CoTaskMemAlloc(sizeof L"medium.tmp");
    memcpy(m.lpszFileName, L"medium.tmp", sizeof L"medium.tmp");
    ReleaseStgMedium(&m);
    CHECK("ReleaseStgMedium TYMED_FILE deletes the file", GetFileAttributesA("medium.tmp") == INVALID_FILE_ATTRIBUTES);
    ReleaseStgMedium(NULL);
    OleUninitialize();
}

/* a 16x16 32bpp icon resource (BITMAPINFOHEADER, XOR pixels, AND mask) */
static BYTE *make_icon_resource(DWORD *size)
{
    static BYTE res[40 + 16 * 16 * 4 + 16 * 4];
    BITMAPINFOHEADER *bi = (BITMAPINFOHEADER *)res;
    memset(res, 0, sizeof res);
    bi->biSize = 40;
    bi->biWidth = 16;
    bi->biHeight = 32;
    bi->biPlanes = 1;
    bi->biBitCount = 32;
    DWORD *px = (DWORD *)(res + 40);
    for (int i = 0; i < 16 * 16; i++)
        px[i] = 0xFF00FF00u;
    *size = sizeof res;
    return res;
}

/* the icon's own size: drawn at (0, 0) with no size given into a black 64x64 DIB, the green
 * pixels span it */
static void icon_size(HICON h, int *w, int *hgt)
{
    BITMAPINFO bi;
    void *bits;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = 64;
    bi.bmiHeader.biHeight = -64;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    *w = *hgt = 0;
    if (!dc || !bmp)
        return;
    memset(bits, 0, 64 * 64 * 4);
    HGDIOBJ old = SelectObject(dc, bmp);
    DrawIconEx(dc, 0, 0, h, 0, 0, 0, NULL, DI_NORMAL);
    const DWORD *px = bits;
    while (*w < 64 && (px[*w] & 0x00FFFFFFu) == 0x0000FF00u)
        (*w)++;
    while (*hgt < 64 && (px[*hgt * 64] & 0x00FFFFFFu) == 0x0000FF00u)
        (*hgt)++;
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
}

static void user32_checks(void)
{
    DWORD size;
    BYTE *res = make_icon_resource(&size);
    int w, h;
    HICON own = CreateIconFromResourceEx(res, size, TRUE, 0x00030000, 0, 0, 0);
    icon_size(own, &w, &h);
    CHECK("CreateIconFromResourceEx own size", own && w == 16 && h == 16);
    HICON big = CreateIconFromResourceEx(res, size, TRUE, 0x00030000, 32, 32, 0);
    icon_size(big, &w, &h);
    CHECK("CreateIconFromResourceEx requested size", big && w == 32 && h == 32);
    CHECK("CreateIconFromResourceEx bad data", CreateIconFromResourceEx(res, 8, TRUE, 0x00030000, 0, 0, 0) == NULL);
    DestroyIcon(own);
    DestroyIcon(big);

    RECT empty = {10, 10, 10, 10}, inverted = {20, 20, 10, 10};
    CHECK("ClipCursor empty rectangle", ClipCursor(&empty));
    CHECK("ClipCursor inverted rectangle fails", !ClipCursor(&inverted));
    ClipCursor(NULL);
}

static void imm32_checks(void)
{
    LOGFONTW lfw;
    LOGFONTA lfa;
    HIMC himc = ImmGetContext(NULL);
    CHECK("ImmGetCompositionFontW without IME", !ImmGetCompositionFontW(himc, &lfw));
    CHECK("ImmGetCompositionFontA without IME", !ImmGetCompositionFontA(himc, &lfa));
}

int main(void)
{
    lookup_checks();
    shlwapi_checks();
    ole32_checks();
    user32_checks();
    imm32_checks();
    printf("done fails=%d\n", fails);
    return fails ? 1 : 0;
}
