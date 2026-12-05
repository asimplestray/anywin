// Managed side of tests/managed_pinvoke.sh: the P/Invoke methods that anywin --list must read
// from this assembly's metadata (ImplMap and ModuleRef rows).
using System.Runtime.InteropServices;

public static class ManagedPinvokeProbe
{
    // implemented by the runtime under the exact name
    [DllImport("kernel32.dll", EntryPoint = "GetLastError")]
    public static extern uint GetLastError();

    // no exact "CreateFile" in the runtime, but CreateFileW: the CLR tries the W suffix for Unicode
    [DllImport("kernel32", EntryPoint = "CreateFile", CharSet = CharSet.Unicode)]
    public static extern nint OpenW(string name, uint access, uint share, nint security, uint disposition, uint flags, nint template);

    // ExactSpelling: the CLR does not add the suffix, so the runtime's CreateFileW does not count
    [DllImport("kernel32", EntryPoint = "CreateFile", CharSet = CharSet.Unicode, ExactSpelling = true)]
    public static extern nint OpenExact(string name, uint access, uint share, nint security, uint disposition, uint flags, nint template);

    // a Windows library the runtime emulates, a function it does not have
    [DllImport("kernel32", EntryPoint = "AnywinNoSuchFunction")]
    public static extern int Missing();

    // libraries that are not Windows DLLs: not listed
    [DllImport("libSystem.Native", EntryPoint = "SystemNative_Read")]
    public static extern int NotWindows(int fd, byte[] buffer, int count);

    [DllImport("SDL2", EntryPoint = "SDL_Init")]
    public static extern int Shipped(uint flags);
}
