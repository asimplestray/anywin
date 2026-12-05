/* advapi32: Event Tracing for Windows, the provider side (EventRegister, EventWrite...).
 *
 * No trace session ever listens: a provider registers and gets a handle, no event is enabled for
 * any level or keyword, and writing an event succeeds and goes nowhere, which is what Windows does
 * for a provider nobody traces. The enable callback is therefore never called. Activity ids
 * (EventActivityIdControl) are kept per thread, as Windows keeps them, since callers read back
 * what they set. REGHANDLE is 64 bits on x86 too. */
#include "aw.h"
#include <sys/random.h>

#define ERROR_SUCCESS 0
#define ERR_INVALID_PARAMETER 87
#define ERR_INVALID_HANDLE 6

#define EVENT_ACTIVITY_CTRL_GET_ID 1
#define EVENT_ACTIVITY_CTRL_SET_ID 2
#define EVENT_ACTIVITY_CTRL_CREATE_ID 3
#define EVENT_ACTIVITY_CTRL_GET_SET_ID 4
#define EVENT_ACTIVITY_CTRL_CREATE_SET_ID 5

typedef struct {
    uint8_t b[16];
} guid_t;

static uint64_t next_handle = 1;
static __thread guid_t activity_id;

API(advapi32, ULONG, EventRegister, (const guid_t *provider, void *callback, void *context, uint64_t *handle))
{
    (void)callback;
    (void)context;
    if (!provider || !handle)
        return ERR_INVALID_PARAMETER;
    *handle = __atomic_fetch_add(&next_handle, 1, __ATOMIC_RELAXED);
    return ERROR_SUCCESS;
}

API(advapi32, ULONG, EventUnregister, (uint64_t handle))
{
    return handle ? ERROR_SUCCESS : ERR_INVALID_HANDLE;
}

API(advapi32, uint8_t, EventEnabled, (uint64_t handle, const void *descriptor))
{
    (void)handle;
    (void)descriptor;
    return FALSE;
}

API(advapi32, uint8_t, EventProviderEnabled, (uint64_t handle, UCHAR level, uint64_t keyword))
{
    (void)handle;
    (void)level;
    (void)keyword;
    return FALSE;
}

API(advapi32, ULONG, EventWrite, (uint64_t handle, const void *descriptor, ULONG count, void *data))
{
    (void)handle;
    (void)descriptor;
    (void)count;
    (void)data;
    return ERROR_SUCCESS;
}

API(advapi32, ULONG, EventWriteTransfer, (uint64_t handle, const void *descriptor, const guid_t *activity,
                                          const guid_t *related, ULONG count, void *data))
{
    (void)handle;
    (void)descriptor;
    (void)activity;
    (void)related;
    (void)count;
    (void)data;
    return ERROR_SUCCESS;
}

API(advapi32, ULONG, EventWriteEx, (uint64_t handle, const void *descriptor, uint64_t filter, ULONG flags,
                                    const guid_t *activity, const guid_t *related, ULONG count, void *data))
{
    (void)handle;
    (void)descriptor;
    (void)filter;
    (void)flags;
    (void)activity;
    (void)related;
    (void)count;
    (void)data;
    return ERROR_SUCCESS;
}

API(advapi32, ULONG, EventWriteString, (uint64_t handle, UCHAR level, uint64_t keyword, const WCHAR *text))
{
    (void)handle;
    (void)level;
    (void)keyword;
    (void)text;
    return ERROR_SUCCESS;
}

API(advapi32, ULONG, EventSetInformation, (uint64_t handle, int info_class, void *info, ULONG len))
{
    (void)handle;
    (void)info_class;
    (void)info;
    (void)len;
    return ERROR_SUCCESS;
}

static void new_guid(guid_t *g)
{
    if (getrandom(g->b, sizeof g->b, 0) != (ssize_t)sizeof g->b)
        for (int i = 0; i < 16; i++)
            g->b[i] = (uint8_t)(rand() >> 7);
    g->b[7] = (uint8_t)((g->b[7] & 0x0F) | 0x40); /* version 4 (Data3 is little-endian) */
    g->b[8] = (uint8_t)((g->b[8] & 0x3F) | 0x80);
}

API(advapi32, ULONG, EventActivityIdControl, (ULONG code, guid_t *id))
{
    if (!id)
        return ERR_INVALID_PARAMETER;
    guid_t t;
    switch (code) {
    case EVENT_ACTIVITY_CTRL_GET_ID:
        *id = activity_id;
        break;
    case EVENT_ACTIVITY_CTRL_SET_ID:
        activity_id = *id;
        break;
    case EVENT_ACTIVITY_CTRL_CREATE_ID:
        new_guid(id);
        break;
    case EVENT_ACTIVITY_CTRL_GET_SET_ID:
        t = activity_id;
        activity_id = *id;
        *id = t;
        break;
    case EVENT_ACTIVITY_CTRL_CREATE_SET_ID:
        *id = activity_id;
        new_guid(&activity_id);
        break;
    default:
        return ERR_INVALID_PARAMETER;
    }
    return ERROR_SUCCESS;
}
