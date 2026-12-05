/* kernel32: RaiseFailFastException. Windows ends the process at once, without unwinding, running
 * exception handlers or DllMain(PROCESS_DETACH): the exit status is the exception code. The runtime
 * does the same: one line on stderr, then _exit with the code (the kernel keeps its low 8 bits, as
 * for any exit status). Stdio buffers are not flushed. A NULL record gives
 * STATUS_FAIL_FAST_EXCEPTION. */
#include "aw.h"
#include "k32.h"
#include <stdio.h>
#include <unistd.h>

#define STATUS_FAIL_FAST_EXCEPTION 0xC0000602u

API(kernel32, void, RaiseFailFastException, (const void *record, const void *context, DWORD flags))
{
    (void)context;
    (void)flags;
    /* EXCEPTION_RECORD starts with ExceptionCode */
    DWORD code = record ? *(const DWORD *)record : STATUS_FAIL_FAST_EXCEPTION;
    fprintf(stderr, "[anywin] fatal: RaiseFailFastException, exception code 0x%08lx\n", (unsigned long)code);
    _exit((int)code);
}
