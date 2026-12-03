/* OpenGL on a Wayland window must be refused, not aimed at a bogus X resource.
 *
 * A GLX drawable is an X child window of an X parent, so the Win32 GL side has to hand Xlib a real X
 * id: that is `aw_win.xwin`.  On the X11 backend it is exactly that.  On Wayland it is an opaque index
 * into the backend's surface table (1, 2, 3, ...), so passing it to XCreateWindow() would make Xlib
 * address whichever X resource owns that number -- an unrelated client's window, or nothing at all.  A
 * program that asked for OpenGL on a Wayland session would then draw into another window, or fail
 * without a usable error.
 *
 * The correct behaviour is the one plat_child_create() already gives Vulkan: refuse, and let the caller
 * fall back (SDL picks its video driver at run time; a program that requires GL can run with
 * ANYWIN_BACKEND=x11 under XWayland).
 *
 * This is a normal Win32 program: built with mingw, relinked by anywin, run on a Wayland session.  It
 * drives the real entry points -- GetDC, ChoosePixelFormat, SetPixelFormat, wglCreateContext,
 * wglMakeCurrent, SwapBuffers -- and reports the answers a program actually gets.  Without the guard
 * both the pixel format and the context succeed against a surface index, so a FAIL here is the bug.
 *
 * Prints GLREF lines and GL_REFUSED_OK at the end; tests/wayland.sh owns the expectations.
 */
#include <windows.h>
#include <GL/gl.h>
#include <stdio.h>
#include <string.h>

static int fails;
static void check(int ok, const char *name) {
    printf("GLREF %s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) fails++;
    fflush(stdout);
}

static void pump(int ms) {
    MSG m;
    DWORD end = GetTickCount() + (DWORD)ms;
    while (GetTickCount() < end) {
        if (PeekMessageA(&m, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        } else {
            Sleep(5);
        }
    }
}

int main(void) {
    WNDCLASSA wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "anywin_gl_refuse";
    if (!RegisterClassA(&wc)) {
        printf("GLREF window FAIL (RegisterClass)\n");
        return 1;
    }
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "gl refuse", WS_OVERLAPPEDWINDOW, 20, 20, 200, 150,
                                NULL, NULL, wc.hInstance, NULL);
    if (!hwnd) {
        printf("GLREF window FAIL (CreateWindowEx)\n");
        return 1;
    }
    ShowWindow(hwnd, SW_SHOW);
    pump(400);

    HDC hdc = GetDC(hwnd);
    check(hdc != NULL, "GetDC on a Wayland window");

    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof pfd);
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;

    int fmt = ChoosePixelFormat(hdc, &pfd);
    int setok = SetPixelFormat(hdc, fmt, &pfd);
    HGLRC ctx = wglCreateContext(hdc);
    int cur = ctx ? wglMakeCurrent(hdc, ctx) : 0;
    printf("GLREF format fmt=%d set=%d ctx=%p current=%d\n", fmt, setok, (void *)ctx, cur);
    fflush(stdout);

    /* The decision: nothing that draws through X may be set up on a Wayland window. */
    check(ctx == NULL && !cur, "no GL context is created or made current on a Wayland window");

    int swapped = SwapBuffers(hdc);
    check(!swapped, "SwapBuffers refuses on a Wayland window");

    if (ctx) {
        wglMakeCurrent(NULL, NULL);
        wglDeleteContext(ctx);
    }
    if (hdc) ReleaseDC(hwnd, hdc);
    DestroyWindow(hwnd);
    pump(200);

    printf("GL_REFUSED_%s\n", fails ? "FAIL" : "OK");
    fflush(stdout);
    return fails ? 1 : 0;
}
