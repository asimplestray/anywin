/* Test driver for anywin --sys-to-ko: every kernel-mechanism the translation
 * must get right, nothing more. Compiled with mingw-w64's
 * x86_64-w64-mingw32-gcc, -nostdlib, against a stub import library of the
 * ntoskrnl functions the runtime shim implements. */

#include "ntk_abi.h"

typedef int (*adder_t)(int, int);
static int add2(int a, int b);
static int add3b(int a, int b);

static int g_counter = 42;           /* writable, initialized: .data */
static unsigned char g_scratch[256]; /* writable, zero: .bss tail */
static int g_pool_ok;

/* absolute pointers handled by the base relocation tables: one table in a
 * read-only section (the bytes stay where the image put them) and one in a
 * writable section (the pointer bytes are merges into the writable copy) */
/* non-static so mingw emits the address constant as a real base relocation */
const adder_t g_ops_ro[2] = {add2, add3b}; /* read-only: relocations in .rdata */
static adder_t g_ops_rw[2] = {0};

static int add2(int a, int b)
{
    return a + b;
}

static int add3b(int a, int b)
{
    return a * b;
}

/* a switch wide enough for a jump table: rdata-resident, image-relative.
 * The selector comes from a runtime value and each arm does its own
 * arithmetic, so the compiler must keep a real indirect jump instead of
 * folding a constant argument into a straight-line return. */
static int pick(int k)
{
    volatile int kk = k; /* keeps the switch a real jump table in the binary */
    int r;
    switch (kk) {
    case 0:  r = g_counter + 10; break;
    case 1:  r = g_counter + 20; break;
    case 2:  r = g_counter + 30; break;
    case 3:  r = g_counter + 40; break;
    case 4:  r = g_counter + 50; break;
    case 5:  r = g_counter + 60; break;
    case 6:  r = g_counter + 70; break;
    case 7:  r = g_counter + 80; break;
    case 8:  r = g_counter + 90; break;
    case 9:  r = g_counter + 100; break;
    case 10: r = g_counter + 110; break;
    case 11: r = g_counter + 120; break;
    default: r = -1; break;
    }
    return r;
}

static void __stdcall driver_unload(void *drv)
{
    (void)drv;
    DbgPrintEx(0, 0, "anywin-sysko-probe: unload reached\n");
}

NTSTATUS __stdcall DriverEntry(PDRIVER_OBJECT drv, PUNICODE_STRING regpath)
{
    (void)regpath;

    /* unicode string built by the shim; %wZ rides through the shim's
     * narrow formatter and must reach dmesg as the plain path */
    UNICODE_STRING u;
    RtlInitUnicodeString(&u, L"\\Registry");
    if (u.Length != 9 * 2 || u.MaximumLength != (9 + 1) * 2)
        return STATUS_UNSUCCESSFUL;
    DbgPrint("anywin-sysko-probe: path=%wZ\n", &u);

    /* pool round-trip */
    void *p = ExAllocatePoolWithTag(NonPagedPool, 128, 0x4b4f5741u /* AWOK */);
    if (!p)
        return STATUS_INSUFFICIENT_RES;
    unsigned char *b = (unsigned char *)p;
    for (int i = 0; i < 128; i++)
        b[i] = (unsigned char)i;
    for (int i = 0; i < 128; i++)
        if (b[i] != (unsigned char)i)
            return STATUS_UNSUCCESSFUL;
    ExFreePoolWithTag(p, 0x4b4f5741u);
    g_pool_ok = 1;

    /* pointer tables */
    if ((*g_ops_ro[0])(1, 2) != 3 || (*g_ops_ro[1])(3, 4) != 12)
        return STATUS_UNSUCCESSFUL;
    g_ops_rw[0] = &add2;
    if ((*g_ops_rw[0])(10, 20) != 30)
        return STATUS_UNSUCCESSFUL;

    /* jump table: runtime selectors, so the arms and the indirect jump are
     * real instructions in the binary rather than folded constants */
    volatile int sel = 7;
    if (pick(sel) != 80 || pick(sel + 4) != 120 || pick(sel + 92) != -1)
        return STATUS_UNSUCCESSFUL;

    LARGE_INTEGER t;
    KeQuerySystemTime(&t);
    if (t.QuadPart == 0)
        g_counter = -3;

    /* .bss writes (rip-relative to writable memory) */
    for (int i = 0; i < 256; i += 3)
        g_scratch[i] = (unsigned char)(g_counter + i);
    unsigned long long sum = 0;
    for (int i = 0; i < 256; i++)
        sum += g_scratch[i];

    /* 64-bit division by a runtime divisor: a real divq the compiler
     * cannot fold into a multiply, and a result the return path reads */
    unsigned long long div = (unsigned long long)(g_counter | 1);
    unsigned long long q = (sum << 16) / div;
    if (q == 0 || q > (sum << 16))
        return STATUS_UNSUCCESSFUL;

    /* a narrow NT string through the shim's %Z conversion: byte-exact,
     * Length counted in bytes as the WDM definition says */
    ANSI_STRING a;
    RtlInitAnsiString(&a, "ansi-string-ok");
    if (a.Length != 14)
        return STATUS_UNSUCCESSFUL;
    DbgPrint("anywin-sysko-probe: ansi=%Z\n", &a);

    /* four register arguments plus four stack arguments: the assembly
     * wrapper must read the caller's stack slots at their real addresses */
    DbgPrintEx(0, 0, "anywin-sysko-probe: stack=%d%d%d%d%d%d%d%d\n",
               1, 2, 3, 4, 5, 6, 7, 8);

    /* the Windows kernel-mode shared data page: the translator rewrites the
     * movabs immediate to the shim's shadow; a zero counter means the page
     * the read reached is not the shim's, so the DriverEntry fails and the
     * whole gate notices */
    volatile unsigned long long *ksd = (volatile unsigned long long *)0xfffff78000000320ull;
    unsigned long long tick = *ksd;
    DbgPrint("anywin-sysko-probe: ksd=%llu\n", tick);
    if (!tick)
        return STATUS_UNSUCCESSFUL;

    DbgPrint("anywin-sysko-probe: DriverEntry ok: counter=%d pool=%d sum=%llu q=%llu\n", g_counter,
             g_pool_ok, sum, q);
    drv->DriverUnload = driver_unload;
    return STATUS_SUCCESS;
}
