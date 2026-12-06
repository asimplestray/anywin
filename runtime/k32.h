/* anywin runtime - internal interfaces of the kernel32 package (S1).
 * Shared between sync.c and kernel32.c (util.c needs only aw.h).
 * Nothing here is part of the public Win32 surface. */
#ifndef AW_K32_H
#define AW_K32_H
#include "aw.h"
#include <pthread.h>
#include <sys/types.h>

/* ---- sync.c services (defined in sync.c) ----------------------------- */
aw_object *aw_object_new(int type);
int *aw_obj_inherit(aw_object *o);
int aw_obj_fd(aw_object *o);
void aw_obj_set_fd(aw_object *o, int fd);
int aw_obj_type(aw_object *o);
void **aw_obj_ext(aw_object *o);
char **aw_obj_path(aw_object *o);
int *aw_obj_image(aw_object *o);
DWORD aw_locale_canonical(DWORD lcid);          /* k32_localedata.c: 0x0409 / 0x0009 / 0x007F, 0 if unknown */
DWORD aw_locale_from_name(const WCHAR *name);    /* k32_localedata.c: canonical LCID of a locale name */
int aw_locale_info(DWORD lcid, DWORD type, WCHAR *buf, int cch); /* k32_localedata.c */
WCHAR aw_nls_upper(WCHAR c);                     /* k32_locale.c: the case folding of CompareString */                /* H_MAPPING: a SEC_IMAGE mapping */
uint64_t aw_image_mapping_size(int fd);          /* k32_mapimage.c: SizeOfImage, 0 when no PE image */
void *aw_image_view(int fd, void *want, size_t *len); /* k32_mapimage.c: an image view */
int *aw_obj_delete_on_close(aw_object *o);
int *aw_obj_console(aw_object *o);
void aw_obj_reset(aw_object *o);           /* clear the signaled state (timers) */
void aw_obj_set_manual_reset(aw_object *o, int manual);
void aw_obj_signal(aw_object *o);         /* set event-like object signaled + wake waiters */
int aw_obj_is_signaled(aw_object *o);
void aw_wait_signal(void);
void aw_wait_lock(void);
void aw_wait_unlock(void);

/* ---- kernel32.c hooks called from sync.c ----------------------------- */
void aw_file_close(aw_object *o);         /* CloseHandle for H_FILE / H_FIND / H_MAPPING */
void aw_process_close(aw_object *o);      /* CloseHandle for H_PROCESS: frees *aw_obj_ext() */
int aw_process_poll(aw_object *o);        /* child reaping for waits; nonzero when signaled */
void aw_find_release(void *state);        /* file.c: frees a FindFirstFile state */
int aw_dirwatch_cancel(aw_object *o, void *ov); /* k32_dirwatch.c: CancelIo(Ex) of a pending ReadDirectoryChangesW */
void aw_dirwatch_release(aw_object *o);   /* k32_dirwatch.c: stops ReadDirectoryChangesW state of a closing handle */
int aw_pipe_cancel(aw_object *o, void *ov);  /* k32_pipe.c: CancelIo(Ex) of a pending overlapped ConnectNamedPipe */
void aw_pipe_release(aw_object *o);          /* k32_pipe.c: ends a pending connect, forgets a closing server instance */
void aw_dirscan_release(aw_object *o);    /* k32_fileinfo.c: drops the directory scan of a closing handle */
/* k32_fileinfo.c: the directory scan of a handle, in an NT FILE_INFORMATION_CLASS layout (see there) */
enum { AW_DIRQ_OK, AW_DIRQ_NO_MORE, AW_DIRQ_NO_MATCH, AW_DIRQ_PARTIAL, AW_DIRQ_SMALL, AW_DIRQ_FAULT, AW_DIRQ_NOT_DIR,
       AW_DIRQ_BAD_CLASS, AW_DIRQ_NOMEM, AW_DIRQ_ERRNO };
int aw_dir_query(aw_object *o, DWORD ntcls, BYTE *buf, size_t size, int restart, int single, const char *mask,
                 size_t *written);
struct stat;
DWORD aw_stat_attrs(const struct stat *st, const char *name); /* file.c: FILE_ATTRIBUTE_* of a stat */
int aw_apc_run(DWORD tid);                /* run the APCs queued for the calling thread (sync.c) */

/* ---- kernel32.c services --------------------------------------------- */
extern char aw_exe_unix[4096], aw_exe_win[4096];
extern char aw_curdir_win[4096];          /* current directory as a Windows path, taken at startup */
void aw_init_environment(void);
HANDLE aw_std_handle(int which);          /* 0 in, 1 out, 2 err */
void *aw_process_heap(void);              /* identity of the process heap (PEB.ProcessHeap) */
void *aw_unhandled_filter(void);             /* last SetUnhandledExceptionFilter value (package C reads it) */

/* ---- sync.c accessors for process and thread objects (k32_proc.c) ---- */
void aw_obj_set_finished(aw_object *o, DWORD code);
DWORD aw_obj_exit_code(aw_object *o);
int aw_obj_finished(aw_object *o);
HANDLE aw_current_thread_handle(void);

/* ---- sync.c: priority classes and levels as nice values (see "priorities" there) ---- */
#define AW_IDLE_PRIORITY_CLASS 0x00000040u
#define AW_BELOW_NORMAL_PRIORITY_CLASS 0x00004000u
#define AW_NORMAL_PRIORITY_CLASS 0x00000020u
#define AW_ABOVE_NORMAL_PRIORITY_CLASS 0x00008000u
#define AW_HIGH_PRIORITY_CLASS 0x00000080u
#define AW_REALTIME_PRIORITY_CLASS 0x00000100u
#define AW_PROCESS_MODE_BACKGROUND_BEGIN 0x00100000u
#define AW_PROCESS_MODE_BACKGROUND_END 0x00200000u
#define AW_THREAD_MODE_BACKGROUND_BEGIN 0x00010000
#define AW_THREAD_MODE_BACKGROUND_END 0x00020000
int aw_priority_class_nice(DWORD cls);      /* a class's nice; INT_MIN when cls is not a class */
DWORD aw_priority_class_of_nice(int nice);  /* the class a nice value falls in */
int aw_priority_level_delta(int level);     /* a thread level's offset from its class's nice */
int aw_nice_floor(int pid);                 /* the lowest nice pid's threads may get (0: this process) */
int aw_nice_allowed(int want, int home, int floor); /* the nice to set for a wanted one */
DWORD aw_priority_class(void);              /* this process's class */
DWORD aw_set_priority_class(DWORD cls);     /* SetPriorityClass on this process: 0 or an error */
int aw_child_nice(DWORD flags, DWORD *cls); /* a new child's nice (INT_MIN: inherited) and class */

/* ---- k32_proc.c: process handles ---- */
int aw_process_pid(HANDLE h); /* this process for (HANDLE)-1; 0 when h is not a live process */
/* Get/SetThreadPriority on a process handle (CreateProcess's primary-thread handle is one) */
BOOL aw_process_set_thread_priority(HANDLE h, int level);
int aw_process_get_thread_priority(HANDLE h);
/* ---- kernel32.c: replaces the std handle (SetStdHandle) ---- */
void aw_set_std_handle(int which, HANDLE h);
/* ---- k32_pipe.c: named pipes (\\.\pipe\name) ---- */
int aw_pipe_name(const char *win);
HANDLE aw_pipe_open(const char *win, DWORD access, DWORD disp);

/* ---- k32_iocp.c: completion ports and overlapped I/O completion ---- */
void aw_iocp_close(aw_object *o);
void aw_iocp_associate(HANDLE file, HANDLE iocp, uint64_t key);
void aw_iocp_dissociate(HANDLE file);
/* Fills OVERLAPPED.Internal/.InternalHigh, sets its event and queues a packet on the completion port
 * the handle is associated with (none: only the event is signalled). */
void aw_iocp_complete(HANDLE file, void *ov, uint32_t status, uint64_t bytes);
int aw_iocp_skip_success(HANDLE file); /* FILE_SKIP_COMPLETION_PORT_ON_SUCCESS is in effect */

#endif
