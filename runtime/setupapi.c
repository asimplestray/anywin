/* anywin: SETUPAPI and HID.DLL (SuperTuxKart bring-up, worker wC).
 *
 * SDL2's HIDAPI and raw-input joystick discovery enumerate HID device interfaces through
 * SetupDi*.  There are no Windows device nodes here, so every device information set is empty:
 * the enumeration calls report ERROR_NO_MORE_ITEMS and the remaining queries fail cleanly.
 * Joystick support through this path is out of scope. */
#include "aw.h"

#define E_INVALID_PARAMETER 87
#define E_INVALID_HANDLE 6
#define E_INVALID_DATA 13
#define E_NO_MORE_ITEMS 259

typedef struct {
    uint32_t magic;
} aw_devset;
#define DEVSET_MAGIC 0x53564544u

typedef struct {
    DWORD Data1;
    WORD Data2, Data3;
    BYTE Data4[8];
} GUID_W;

static HANDLE devset_new(void)
{
    aw_devset *s = calloc(1, sizeof *s);
    if (!s)
        return INVALID_HANDLE_VALUE;
    s->magic = DEVSET_MAGIC;
    return s;
}

static aw_devset *devset_get(HANDLE h)
{
    aw_devset *s = h;
    if (!s || s == INVALID_HANDLE_VALUE || s->magic != DEVSET_MAGIC) {
        aw_set_last_error(E_INVALID_HANDLE);
        return NULL;
    }
    return s;
}

API(setupapi, HANDLE, SetupDiGetClassDevsA, (const GUID_W *cls, const char *enumerator, HWND parent, DWORD flags))
{
    (void)cls;
    (void)enumerator;
    (void)parent;
    (void)flags;
    return devset_new();
}

API(setupapi, HANDLE, SetupDiGetClassDevsW, (const GUID_W *cls, const WCHAR *enumerator, HWND parent, DWORD flags))
{
    (void)cls;
    (void)enumerator;
    (void)parent;
    (void)flags;
    return devset_new();
}

API(setupapi, BOOL, SetupDiDestroyDeviceInfoList, (HANDLE set))
{
    aw_devset *s = devset_get(set);
    if (!s)
        return FALSE;
    s->magic = 0;
    free(s);
    return TRUE;
}

API(setupapi, BOOL, SetupDiEnumDeviceInfo, (HANDLE set, DWORD index, void *data))
{
    (void)index;
    (void)data;
    if (!devset_get(set))
        return FALSE;
    aw_set_last_error(E_NO_MORE_ITEMS);
    return FALSE;
}

API(setupapi, BOOL, SetupDiEnumDeviceInterfaces, (HANDLE set, void *info, const GUID_W *cls, DWORD index, void *data))
{
    (void)info;
    (void)cls;
    (void)index;
    (void)data;
    if (!devset_get(set))
        return FALSE;
    aw_set_last_error(E_NO_MORE_ITEMS);
    return FALSE;
}

API(setupapi, BOOL, SetupDiGetDeviceInterfaceDetailA, (HANDLE set, void *data, void *detail, DWORD size, DWORD *need, void *info))
{
    (void)set;
    (void)data;
    (void)detail;
    (void)size;
    (void)info;
    if (need)
        *need = 0;
    aw_set_last_error(E_INVALID_PARAMETER); /* no interface data can exist */
    return FALSE;
}

API(setupapi, BOOL, SetupDiGetDeviceInterfaceDetailW, (HANDLE set, void *data, void *detail, DWORD size, DWORD *need, void *info))
{
    (void)set;
    (void)data;
    (void)detail;
    (void)size;
    (void)info;
    if (need)
        *need = 0;
    aw_set_last_error(E_INVALID_PARAMETER);
    return FALSE;
}

API(setupapi, BOOL, SetupDiGetDeviceRegistryPropertyA, (HANDLE set, void *info, DWORD prop, DWORD *type, BYTE *buf, DWORD size, DWORD *need))
{
    (void)set;
    (void)info;
    (void)prop;
    (void)buf;
    (void)size;
    if (type)
        *type = 0;
    if (need)
        *need = 0;
    aw_set_last_error(E_INVALID_DATA);
    return FALSE;
}

/* ---- HID.DLL -------------------------------------------------------------------------- */
API(hid, void, HidD_GetHidGuid, (GUID_W *g))
{
    if (!g)
        return;
    g->Data1 = 0x4D1E55B2u;
    g->Data2 = 0xF16F;
    g->Data3 = 0x11CF;
    static const BYTE d4[8] = {0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30};
    memcpy(g->Data4, d4, 8);
}

API(hid, BOOL, HidD_GetAttributes, (HANDLE dev, void *attr))
{
    (void)dev;
    (void)attr;
    aw_set_last_error(E_INVALID_HANDLE); /* no HID device handle can exist */
    return FALSE;
}

API(hid, BOOL, HidD_SetOutputReport, (HANDLE dev, void *buf, DWORD len))
{
    (void)dev;
    (void)buf;
    (void)len;
    aw_set_last_error(E_INVALID_HANDLE);
    return FALSE;
}

/* The rest of the hid.dll surface SDL's hidapi and raw-input joystick code resolve with
 * GetProcAddress at init. hidapi gives up (and SDL retries on every joystick poll) when one is
 * missing; with them present it initializes and then finds no device. There are no HID devices,
 * so every call on a device fails. */
#define HIDP_STATUS_INVALID_PREPARSED_DATA ((LONG)0xC0110001)
static BOOL hid_nodev(void)
{
    aw_set_last_error(E_INVALID_HANDLE);
    return FALSE;
}
API(hid, BOOL, HidD_GetSerialNumberString, (HANDLE dev, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetManufacturerString, (HANDLE dev, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetProductString, (HANDLE dev, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetIndexedString, (HANDLE dev, ULONG idx, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_SetFeature, (HANDLE dev, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetFeature, (HANDLE dev, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetInputReport, (HANDLE dev, void *buf, ULONG len)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetPreparsedData, (HANDLE dev, void **pp))
{
    if (pp)
        *pp = NULL;
    return hid_nodev();
}
API(hid, BOOL, HidD_FreePreparsedData, (void *pp)) { return pp != NULL; }
API(hid, BOOL, HidD_SetNumInputBuffers, (HANDLE dev, ULONG n)) { return hid_nodev(); }
API(hid, BOOL, HidD_GetNumInputBuffers, (HANDLE dev, ULONG *n)) { return hid_nodev(); }
API(hid, LONG, HidP_GetCaps, (void *pp, void *caps)) { return HIDP_STATUS_INVALID_PREPARSED_DATA; }
API(hid, LONG, HidP_GetButtonCaps, (int type, void *caps, USHORT *len, void *pp))
{
    if (len)
        *len = 0;
    return HIDP_STATUS_INVALID_PREPARSED_DATA;
}
API(hid, LONG, HidP_GetValueCaps, (int type, void *caps, USHORT *len, void *pp))
{
    if (len)
        *len = 0;
    return HIDP_STATUS_INVALID_PREPARSED_DATA;
}
API(hid, ULONG, HidP_MaxDataListLength, (int type, void *pp)) { return 0; }
API(hid, LONG, HidP_GetData, (int type, void *data, ULONG *len, void *pp, void *report, ULONG rlen))
{
    if (len)
        *len = 0;
    return HIDP_STATUS_INVALID_PREPARSED_DATA;
}
API(hid, LONG, HidP_GetLinkCollectionNodes, (void *nodes, ULONG *len, void *pp))
{
    if (len)
        *len = 0;
    return HIDP_STATUS_INVALID_PREPARSED_DATA;
}

/* ---- device interface queries on an empty set -------------------------------------------- */
#define E_NO_SUCH_DEVINST 0xE000020Bu /* APPLICATION_ERROR_MASK | ERROR_SEVERITY_ERROR | 0x20B */

API(setupapi, BOOL, SetupDiGetDeviceRegistryPropertyW,
    (HANDLE set, void *info, DWORD prop, DWORD *type, BYTE *buf, DWORD size, DWORD *need))
{
    (void)info;
    (void)prop;
    if (type)
        *type = 0;
    if (need)
        *need = 0;
    if (!devset_get(set))
        return FALSE;
    if (buf && size)
        buf[0] = 0;
    aw_set_last_error(E_NO_SUCH_DEVINST);
    return FALSE;
}

API(setupapi, HKEY, SetupDiOpenDeviceInterfaceRegKey, (HANDLE set, void *info, DWORD index, DWORD sam))
{
    (void)info;
    (void)index;
    (void)sam;
    if (!devset_get(set))
        return INVALID_HANDLE_VALUE;
    aw_set_last_error(E_NO_SUCH_DEVINST);
    return INVALID_HANDLE_VALUE;
}

API(setupapi, BOOL, SetupDiGetDeviceInterfaceAlias, (HANDLE set, void *info, const GUID_W *alias, void *out))
{
    (void)info;
    (void)alias;
    if (out)
        memset(out, 0, 24 + sizeof(ULONG_PTR)); /* SP_DEVICE_INTERFACE_DATA: 32 bytes on x64, 28 on x86 */
    if (!devset_get(set))
        return FALSE;
    aw_set_last_error(E_NO_SUCH_DEVINST);
    return FALSE;
}

/* Setting usages needs a parsed report descriptor, and no preparsed data can be produced here
 * (there are no HID device nodes), so both calls report the documented "not parsed" status. */
API(hid, LONG, HidP_SetUsages,
    (int type, USHORT page, USHORT link, USHORT *usages, ULONG *n, void *pp, void *report, ULONG rlen))
{
    (void)type;
    (void)page;
    (void)link;
    (void)usages;
    (void)n;
    (void)pp;
    (void)report;
    (void)rlen;
    return HIDP_STATUS_INVALID_PREPARSED_DATA;
}

API(hid, LONG, HidP_SetUsageValue,
    (int type, USHORT page, USHORT link, USHORT usage, ULONG value, void *pp, void *report, ULONG rlen))
{
    (void)type;
    (void)page;
    (void)link;
    (void)usage;
    (void)value;
    (void)pp;
    (void)report;
    (void)rlen;
    return HIDP_STATUS_INVALID_PREPARSED_DATA;
}

API(setupapi, HKEY, SetupDiOpenDevRegKey, (HANDLE set, void *info, DWORD scope, DWORD profile, DWORD keytype, DWORD sam))
{
    (void)info;
    (void)scope;
    (void)profile;
    (void)keytype;
    (void)sam;
    if (!devset_get(set))
        return INVALID_HANDLE_VALUE;
    aw_set_last_error(E_NO_SUCH_DEVINST);
    return INVALID_HANDLE_VALUE;
}

/* the Ex form adds a device-info set to append to and a machine name: local, empty sets either way */
API(setupapi, HANDLE, SetupDiGetClassDevsExA,
    (const GUID_W *cls, const char *enumerator, HWND parent, DWORD flags, HANDLE set, const char *machine, void *rsv))
{
    (void)cls;
    (void)enumerator;
    (void)parent;
    (void)flags;
    (void)rsv;
    if (machine && *machine) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (set && set != INVALID_HANDLE_VALUE)
        return devset_get(set) ? set : INVALID_HANDLE_VALUE;
    return devset_new();
}

API(setupapi, HANDLE, SetupDiGetClassDevsExW,
    (const GUID_W *cls, const WCHAR *enumerator, HWND parent, DWORD flags, HANDLE set, const WCHAR *machine, void *rsv))
{
    (void)cls;
    (void)enumerator;
    (void)parent;
    (void)flags;
    (void)rsv;
    if (machine && *machine) {
        aw_set_last_error(E_INVALID_PARAMETER);
        return INVALID_HANDLE_VALUE;
    }
    if (set && set != INVALID_HANDLE_VALUE)
        return devset_get(set) ? set : INVALID_HANDLE_VALUE;
    return devset_new();
}

/* no device can be named by an element of an empty set */
API(setupapi, BOOL, SetupDiGetDeviceInstanceIdA, (HANDLE set, void *info, char *id, DWORD size, DWORD *need))
{
    (void)info;
    (void)id;
    (void)size;
    (void)need;
    if (devset_get(set))
        aw_set_last_error(E_INVALID_PARAMETER);
    return FALSE;
}

API(setupapi, BOOL, SetupDiGetDeviceInstanceIdW, (HANDLE set, void *info, WCHAR *id, DWORD size, DWORD *need))
{
    (void)info;
    (void)id;
    (void)size;
    (void)need;
    if (devset_get(set))
        aw_set_last_error(E_INVALID_PARAMETER);
    return FALSE;
}
