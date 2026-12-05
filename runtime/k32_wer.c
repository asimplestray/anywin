/* kernel32: Windows Error Reporting registration (api-ms-win-core-windowserrorreporting).
 *
 * There is no error reporting service to hand crashes to, so registrations are accepted and kept
 * nowhere: a runtime that registers its out-of-process exception module (a managed runtime does,
 * and treats a missing export as a failed start) goes on, and nothing ever calls the module. */
#include "aw.h"

#define S_OK 0
#define E_INVALIDARG 0x80070057u

/* HRESULT WerRegisterRuntimeExceptionModule(PCWSTR pwszOutOfProcessCallbackDll, PVOID pContext) */
API(kernel32, HRESULT, WerRegisterRuntimeExceptionModule, (const WCHAR *dll, void *context))
{
    (void)context;
    return dll && *dll ? S_OK : (HRESULT)E_INVALIDARG;
}

API(kernel32, HRESULT, WerUnregisterRuntimeExceptionModule, (const WCHAR *dll, void *context))
{
    (void)context;
    return dll && *dll ? S_OK : (HRESULT)E_INVALIDARG;
}
