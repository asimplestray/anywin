/* kernel32: memory resource notifications, large pages and VirtualAllocEx(Numa).
 *
 * A resource notification is an event object (manual reset) created with the state /proc/meminfo
 * shows at creation: a low-memory handle is signaled when memory is low, a high-memory handle when it
 * is not. The signaled state is not re-evaluated while a program waits on the handle;
 * QueryMemoryResourceNotification reads the current state. "Low" means MemAvailable is under 1/16 of
 * MemTotal. If /proc/meminfo cannot be read, memory is not low.
 *
 * Large pages are not supported: GetLargePageMinimum returns 0 and VirtualAlloc refuses
 * MEM_LARGE_PAGES. There is one NUMA node (node 0). Another process's memory is not reachable from
 * here, so VirtualAllocEx takes the calling process only. */
#define _GNU_SOURCE
#include "aw.h"
#include "k32.h"
#include <stdio.h>
#include <unistd.h>

#define ERR_ACCESS_DENIED 5
#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87

/* MEMORY_RESOURCE_NOTIFICATION_TYPE */
#define AW_LOW_MEMORY_NOTIFICATION 0
#define AW_HIGH_MEMORY_NOTIFICATION 1

void *WINAPI __aw_kernel32_VirtualAlloc(void *addr, SIZE_T size, DWORD type, DWORD prot);

/* the extra pointer of a notification event points at one of these: its address is the tag */
static const char notify_tags[2];

static void fail(DWORD e) { aw_set_last_error(e); }

/* 1 when MemAvailable is under 1/16 of MemTotal */
static int memory_low(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f)
        return 0;
    unsigned long long total = 0, avail = 0;
    char line[256];
    while (fgets(line, sizeof line, f) && (!total || !avail)) {
        sscanf(line, "MemTotal: %llu kB", &total);
        sscanf(line, "MemAvailable: %llu kB", &avail);
    }
    fclose(f);
    return total && avail * 16 < total;
}

/* The state of a notification type: low memory is "low", high memory is "not low". */
static int type_state(int type)
{
    int low = memory_low();
    return type == AW_LOW_MEMORY_NOTIFICATION ? low : !low;
}

API(kernel32, HANDLE, CreateMemoryResourceNotification, (int type))
{
    if (type != AW_LOW_MEMORY_NOTIFICATION && type != AW_HIGH_MEMORY_NOTIFICATION)
        return fail(ERR_INVALID_PARAMETER), NULL;
    aw_object *o = aw_object_new(H_EVENT);
    aw_obj_set_manual_reset(o, 1);
    if (type_state(type))
        aw_obj_signal(o);
    *aw_obj_ext(o) = (void *)&notify_tags[type];
    HANDLE h = aw_handle_alloc(H_EVENT, o);
    if (!h) {
        free(o);
        fail(8); /* ERROR_NOT_ENOUGH_MEMORY */
        return NULL;
    }
    aw_set_last_error(0);
    return h;
}

API(kernel32, BOOL, QueryMemoryResourceNotification, (HANDLE h, BOOL *state))
{
    void *o = aw_handle_get(h, H_EVENT);
    if (!o)
        return fail(ERR_INVALID_HANDLE), FALSE;
    void *tag = *aw_obj_ext(o);
    int type;
    if (tag == (void *)&notify_tags[0])
        type = AW_LOW_MEMORY_NOTIFICATION;
    else if (tag == (void *)&notify_tags[1])
        type = AW_HIGH_MEMORY_NOTIFICATION;
    else
        return fail(ERR_INVALID_HANDLE), FALSE; /* an event that is not a resource notification */
    if (!state)
        return fail(ERR_INVALID_PARAMETER), FALSE;
    *state = type_state(type);
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, SIZE_T, GetLargePageMinimum, (void)) { return 0; }

/* The calling process: the pseudo handle, or a handle to this pid. Any other live process: access
 * denied, as ReadProcessMemory. */
static int self_or_fail(HANDLE process)
{
    if (process == (HANDLE)(intptr_t)-1 || aw_process_pid(process) == (int)getpid())
        return 1;
    fail(aw_handle_get(process, H_PROCESS) ? ERR_ACCESS_DENIED : ERR_INVALID_HANDLE);
    return 0;
}

API(kernel32, void *, VirtualAllocEx, (HANDLE process, void *addr, SIZE_T size, DWORD type, DWORD prot))
{
    if (!self_or_fail(process))
        return NULL;
    return __aw_kernel32_VirtualAlloc(addr, size, type, prot);
}

/* One node: a preferred node of 0 or none (NUMA_NO_PREFERRED_NODE) is taken, any other is refused. */
API(kernel32, void *, VirtualAllocExNuma, (HANDLE process, void *addr, SIZE_T size, DWORD type, DWORD prot, DWORD node))
{
    if (node != 0 && node != 0xffffffffu)
        return fail(ERR_INVALID_PARAMETER), NULL;
    if (!self_or_fail(process))
        return NULL;
    return __aw_kernel32_VirtualAlloc(addr, size, type, prot);
}
