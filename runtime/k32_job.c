/* kernel32: job objects. A job is a handle with no enforcement behind it: Linux has no per-job
 * accounting imposed from outside the process, and the runtime does not throttle or limit its
 * children. AssignProcessToJobObject and SetInformationJobObject validate their handles and report
 * success, which is what programs that put themselves (or a helper process) in a job to keep it
 * from outliving them use it for. CreateJobObjectW with a name creates an unnamed job: job names
 * live in a per-session namespace that has no counterpart here. */
#include "aw.h"
#include "k32.h"
#include <unistd.h>

#define ERR_INVALID_HANDLE 6
#define ERR_INVALID_PARAMETER 87
#define ERR_BAD_LENGTH 24

/* The job the calling process was first assigned to, or NULL. Only the calling process's membership
 * is recorded: IsProcessInJob reports every other process as in no job. The job is remembered by its
 * handle value; closing it does not clear the record. */
static HANDLE own_job;

/* a process handle that names the calling process (the pseudo handle, or a handle to its pid) */
static int is_self(HANDLE process)
{
    return process == (HANDLE)(intptr_t)-1 || aw_process_pid(process) == (int)getpid();
}

API(kernel32, HANDLE, CreateJobObjectW, (void *sa, const WCHAR *name))
{
    (void)sa;
    (void)name;
    aw_object *o = aw_object_new(H_JOB);
    HANDLE h = aw_handle_alloc(H_JOB, o);
    if (!h) {
        free(o);
        aw_set_last_error(8);
        return NULL;
    }
    aw_set_last_error(0);
    return h;
}

API(kernel32, BOOL, AssignProcessToJobObject, (HANDLE job, HANDLE process))
{
    if (!aw_handle_get(job, H_JOB) ||
        (process != (HANDLE)(intptr_t)-1 && !aw_handle_get(process, H_PROCESS))) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (is_self(process) && !own_job)
        own_job = job;
    aw_set_last_error(0);
    return TRUE;
}

/* Layouts of the job information structures. The 64-bit members are LONGLONG / ULONGLONG (8-aligned
 * on x86, as MSVC lays them out); SIZE_T and ULONG_PTR follow the target word. */
typedef struct {
    LONGLONG PerProcessUserTimeLimit;
    LONGLONG PerJobUserTimeLimit;
    DWORD LimitFlags;
    SIZE_T MinimumWorkingSetSize;
    SIZE_T MaximumWorkingSetSize;
    DWORD ActiveProcessLimit;
    ULONG_PTR Affinity;
    DWORD PriorityClass;
    DWORD SchedulingClass;
} aw_job_basic_limit;

typedef struct {
    ULONGLONG ReadOperationCount, WriteOperationCount, OtherOperationCount;
    ULONGLONG ReadTransferCount, WriteTransferCount, OtherTransferCount;
} aw_job_io_counters;

typedef struct {
    aw_job_basic_limit BasicLimitInformation;
    aw_job_io_counters IoInfo;
    SIZE_T ProcessMemoryLimit, JobMemoryLimit, PeakProcessMemoryUsed, PeakJobMemoryUsed;
} aw_job_ext_limit;

typedef struct {
    DWORD ControlFlags;
    union {
        DWORD CpuRate;
        DWORD Weight;
        struct {
            WORD MinRate;
            WORD MaxRate;
        } Range;
    } u;
} aw_job_cpu_rate;

_Static_assert(sizeof(aw_job_basic_limit) == (AW_X86 ? 48 : 64), "JOBOBJECT_BASIC_LIMIT_INFORMATION size");
_Static_assert(sizeof(aw_job_ext_limit) == (AW_X86 ? 112 : 144), "JOBOBJECT_EXTENDED_LIMIT_INFORMATION size");
_Static_assert(sizeof(aw_job_cpu_rate) == 8, "JOBOBJECT_CPU_RATE_CONTROL_INFORMATION size");

/* Nothing is enforced on a job, so every limit is zero: the information is the all-zero structure
 * of the class. A NULL job means the calling process's job; with none, the query fails. Classes
 * other than BasicLimitInformation (2), ExtendedLimitInformation (9) and CpuRateControlInformation
 * (15) are not answered. */
API(kernel32, BOOL, QueryInformationJobObject, (HANDLE job, int cls, void *info, DWORD len, DWORD *retlen))
{
    if (!job)
        job = own_job;
    if (!job || !aw_handle_get(job, H_JOB)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    DWORD need;
    switch (cls) {
    case 2: /* JobObjectBasicLimitInformation */
        need = sizeof(aw_job_basic_limit);
        break;
    case 9: /* JobObjectExtendedLimitInformation */
        need = sizeof(aw_job_ext_limit);
        break;
    case 15: /* JobObjectCpuRateControlInformation */
        need = sizeof(aw_job_cpu_rate);
        break;
    default:
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    if (len < need) {
        aw_set_last_error(ERR_BAD_LENGTH);
        return FALSE;
    }
    if (!info) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    memset(info, 0, need);
    if (retlen)
        *retlen = need;
    aw_set_last_error(0);
    return TRUE;
}

/* TRUE with *result set: the calling process is in the job it was assigned to (in any job when job
 * is NULL). No other process is reported as in a job. */
API(kernel32, BOOL, IsProcessInJob, (HANDLE process, HANDLE job, BOOL *result))
{
    if (!is_self(process) && !aw_handle_get(process, H_PROCESS)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (job && !aw_handle_get(job, H_JOB)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    if (!result) {
        aw_set_last_error(ERR_INVALID_PARAMETER);
        return FALSE;
    }
    *result = is_self(process) && own_job && (!job || job == own_job);
    aw_set_last_error(0);
    return TRUE;
}

API(kernel32, BOOL, SetInformationJobObject, (HANDLE job, int cls, const void *info, DWORD len))
{
    (void)cls;
    (void)info;
    (void)len;
    if (!aw_handle_get(job, H_JOB)) {
        aw_set_last_error(ERR_INVALID_HANDLE);
        return FALSE;
    }
    aw_set_last_error(0);
    return TRUE;
}
