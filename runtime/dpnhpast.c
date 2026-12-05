/* anywin DirectPlay NAT Helper (dpnhpast.dll): the module, without a NAT helper.
 *
 * The module exists on every Windows since DirectX 8.1, and programs load it by name to find out whether
 * DirectX 8.1 or later is installed (the DirectX SDK's GetDXVersion does: LoadLibrary("dpnhpast.dll")
 * succeeding is the DirectX 8.1 marker). LoadLibrary, GetProcAddress and FreeLibrary therefore succeed.
 *
 * What does not work: the NAT helper object itself (IDirectPlayNATHelp: UPnP / PAST port mappings).
 * DirectPlayNATHelpCreate fails with DPNHERR_GENERIC and the COM class is not available, which is how
 * the module answers on a machine whose NAT traversal is unavailable; DirectPlay itself is not
 * implemented by the runtime. */
#include "aw.h"

#define E_POINTER ((HRESULT)0x80004003u)
#define E_FAIL ((HRESULT)0x80004005u)
#define DPNHERR_GENERIC E_FAIL
#define CLASS_E_CLASSNOTAVAILABLE ((HRESULT)0x80040111u)

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID_S;

API(dpnhpast, HRESULT, DirectPlayNATHelpCreate, (const GUID_S *iid, void **out))
{
    (void)iid;
    if (!out)
        return E_POINTER;
    *out = NULL;
    return DPNHERR_GENERIC;
}

API(dpnhpast, HRESULT, DllGetClassObject, (const GUID_S *clsid, const GUID_S *iid, void **out))
{
    (void)clsid;
    (void)iid;
    if (!out)
        return E_POINTER;
    *out = NULL;
    return CLASS_E_CLASSNOTAVAILABLE;
}

API(dpnhpast, HRESULT, DllCanUnloadNow, (void)) { return 0; /* S_OK: no object is alive */ }
