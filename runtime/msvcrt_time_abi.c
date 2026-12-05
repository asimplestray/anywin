/* anywin runtime - the time_t-width variants of the CRT's time, stat and find functions (namespace
 * msvcrt), built on the 64-bit implementations in msvcrt.c, msvcrt2.c, ucrt_io.c and ucrt_stdlib.c.
 *
 * The CRTs export every function under explicit names: _time32/_time64, _stat32, _stat32i64,
 * _stat64i32, _stat64, _findfirst32 ... _findfirst64, and the wide forms. The undecorated old names
 * (time, localtime, _stat, _stati64, _findfirst, _findfirsti64, ...) are what msvcrt.dll and the
 * pre-2005 CRTs export, and their width depends on the architecture:
 *   x86:  time_t is 32 bits: time = _time32, _stat = _stat32, _stati64 = _stat32i64,
 *         _findfirst = _findfirst32, _findfirsti64 = _findfirst32i64, _ftime = _ftime32 ...
 *   x64:  time_t is 64 bits: time = _time64, _stat = _stat64i32, _stati64 = _stat64,
 *         _findfirst = _findfirst64i32, _findfirsti64 = _findfirst64, _ftime = _ftime64 ...
 * A 32-bit time that does not fit (after 2038) is an error, as in the CRT (-1 / EINVAL). */
#include "aw.h"
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* the 64-bit implementations */
extern int64_t AWCDECL __aw_msvcrt__time64(int64_t *t);
extern void *AWCDECL __aw_msvcrt__localtime64(const int64_t *t);
extern void *AWCDECL __aw_msvcrt__gmtime64(const int64_t *t);
extern int AWCDECL __aw_msvcrt__localtime64_s(void *out, const int64_t *t);
extern int AWCDECL __aw_msvcrt__gmtime64_s(void *out, const int64_t *t);
extern int64_t AWCDECL __aw_msvcrt__mktime64(void *tm);
extern int64_t AWCDECL __aw_msvcrt__mkgmtime64(void *tm);
extern char *AWCDECL __aw_msvcrt__ctime64(const int64_t *t);
extern WCHAR *AWCDECL __aw_msvcrt__wctime64(const int64_t *t);

/* ---- time ---------------------------------------------------------------------------------- */

static int fits32(int64_t v) { return v >= INT_MIN && v <= INT_MAX; }

API(msvcrt, int32_t, _time32, (int32_t *t))
{
    int64_t v = __aw_msvcrt__time64(NULL);
    int32_t r = fits32(v) ? (int32_t)v : -1;
    if (t)
        *t = r;
    return r;
}

API(msvcrt, void *, _localtime32, (const int32_t *t))
{
    if (!t) {
        errno = EINVAL;
        return NULL;
    }
    int64_t v = *t;
    return __aw_msvcrt__localtime64(&v);
}

API(msvcrt, void *, _gmtime32, (const int32_t *t))
{
    if (!t) {
        errno = EINVAL;
        return NULL;
    }
    int64_t v = *t;
    return __aw_msvcrt__gmtime64(&v);
}

API(msvcrt, int, _localtime32_s, (void *out, const int32_t *t))
{
    if (!out || !t)
        return __aw_msvcrt__localtime64_s(out, NULL);
    int64_t v = *t;
    return __aw_msvcrt__localtime64_s(out, &v);
}

API(msvcrt, int, _gmtime32_s, (void *out, const int32_t *t))
{
    if (!out || !t)
        return __aw_msvcrt__gmtime64_s(out, NULL);
    int64_t v = *t;
    return __aw_msvcrt__gmtime64_s(out, &v);
}

API(msvcrt, int32_t, _mktime32, (void *tm))
{
    int64_t v = __aw_msvcrt__mktime64(tm);
    return fits32(v) ? (int32_t)v : -1;
}

API(msvcrt, int32_t, _mkgmtime32, (void *tm))
{
    int64_t v = __aw_msvcrt__mkgmtime64(tm);
    return fits32(v) ? (int32_t)v : -1;
}

API(msvcrt, char *, _ctime32, (const int32_t *t))
{
    if (!t) {
        errno = EINVAL;
        return NULL;
    }
    int64_t v = *t;
    return __aw_msvcrt__ctime64(&v);
}

API(msvcrt, WCHAR *, _wctime32, (const int32_t *t))
{
    if (!t) {
        errno = EINVAL;
        return NULL;
    }
    int64_t v = *t;
    return __aw_msvcrt__wctime64(&v);
}

API(msvcrt, double, _difftime32, (int32_t a, int32_t b)) { return (double)a - (double)b; }

/* struct __timeb32 { __time32_t time; unsigned short millitm; short timezone; short dstflag; } */
typedef struct {
    int32_t time;
    uint16_t millitm;
    int16_t timezone, dstflag;
} win_timeb32;
typedef struct {
    int64_t time;
    uint16_t millitm;
    int16_t timezone, dstflag;
    uint16_t pad;
} win_timeb64;
_Static_assert(sizeof(win_timeb32) == 12, "struct __timeb32");
extern void AWCDECL __aw_msvcrt__ftime64(win_timeb64 *out);

API(msvcrt, void, _ftime32, (win_timeb32 * out))
{
    if (!out)
        return;
    win_timeb64 b;
    __aw_msvcrt__ftime64(&b);
    out->time = (int32_t)b.time;
    out->millitm = b.millitm;
    out->timezone = b.timezone;
    out->dstflag = b.dstflag;
}

/* ---- stat ---------------------------------------------------------------------------------- */

struct win_stat64 { /* struct _stat64 */
    uint32_t st_dev;
    uint16_t st_ino, st_mode;
    int16_t st_nlink, st_uid, st_gid, pad;
    uint32_t st_rdev, pad2;
    LONGLONG st_size, w_atime, w_mtime, w_ctime;
};
_Static_assert(sizeof(struct win_stat64) == 56, "struct _stat64");

struct win_stat32 { /* struct _stat32 */
    uint32_t st_dev;
    uint16_t st_ino, st_mode;
    int16_t st_nlink, st_uid, st_gid, pad;
    uint32_t st_rdev;
    int32_t st_size, w_atime, w_mtime, w_ctime;
};
_Static_assert(sizeof(struct win_stat32) == 36, "struct _stat32");

struct win_stat32i64 { /* struct _stat32i64 */
    uint32_t st_dev;
    uint16_t st_ino, st_mode;
    int16_t st_nlink, st_uid, st_gid, pad;
    uint32_t st_rdev, pad2;
    LONGLONG st_size;
    int32_t w_atime, w_mtime, w_ctime, pad3;
};
_Static_assert(sizeof(struct win_stat32i64) == 48, "struct _stat32i64");

extern int AWCDECL __aw_msvcrt__stat64(const char *path, struct win_stat64 *out);
extern int AWCDECL __aw_msvcrt__wstat64(const WCHAR *path, struct win_stat64 *out);
extern int AWCDECL __aw_msvcrt__fstat64(int fd, struct win_stat64 *out);

#define STAT_HEAD(o, s)                                                                                     \
    do {                                                                                                    \
        memset((o), 0, sizeof *(o));                                                                        \
        (o)->st_dev = (s).st_dev;                                                                           \
        (o)->st_ino = (s).st_ino;                                                                           \
        (o)->st_mode = (s).st_mode;                                                                         \
        (o)->st_nlink = (s).st_nlink;                                                                       \
        (o)->st_uid = (s).st_uid;                                                                           \
        (o)->st_gid = (s).st_gid;                                                                           \
        (o)->st_rdev = (s).st_rdev;                                                                         \
    } while (0)

/* _stat32: a size or a time that does not fit is EOVERFLOW, like the CRT */
static int to32(int rc, const struct win_stat64 *s, struct win_stat32 *o)
{
    if (rc)
        return rc;
    if (s->st_size > INT_MAX || !fits32(s->w_atime) || !fits32(s->w_mtime) || !fits32(s->w_ctime)) {
        errno = EOVERFLOW;
        return -1;
    }
    STAT_HEAD(o, *s);
    o->st_size = (int32_t)s->st_size;
    o->w_atime = (int32_t)s->w_atime;
    o->w_mtime = (int32_t)s->w_mtime;
    o->w_ctime = (int32_t)s->w_ctime;
    return 0;
}

static int to32i64(int rc, const struct win_stat64 *s, struct win_stat32i64 *o)
{
    if (rc)
        return rc;
    if (!fits32(s->w_atime) || !fits32(s->w_mtime) || !fits32(s->w_ctime)) {
        errno = EOVERFLOW;
        return -1;
    }
    STAT_HEAD(o, *s);
    o->st_size = s->st_size;
    o->w_atime = (int32_t)s->w_atime;
    o->w_mtime = (int32_t)s->w_mtime;
    o->w_ctime = (int32_t)s->w_ctime;
    return 0;
}

#define STAT_VARIANT(name, arg, call, conv, type)                                                           \
    API(msvcrt, int, name, (arg, struct type * out))                                                        \
    {                                                                                                       \
        if (!out) {                                                                                         \
            errno = EINVAL;                                                                                 \
            return -1;                                                                                      \
        }                                                                                                   \
        struct win_stat64 s;                                                                                \
        return conv(call, &s, out);                                                                         \
    }
STAT_VARIANT(_stat32, const char *path, __aw_msvcrt__stat64(path, &s), to32, win_stat32)
STAT_VARIANT(_wstat32, const WCHAR *path, __aw_msvcrt__wstat64(path, &s), to32, win_stat32)
STAT_VARIANT(_fstat32, int fd, __aw_msvcrt__fstat64(fd, &s), to32, win_stat32)
STAT_VARIANT(_stat32i64, const char *path, __aw_msvcrt__stat64(path, &s), to32i64, win_stat32i64)
STAT_VARIANT(_fstat32i64, int fd, __aw_msvcrt__fstat64(fd, &s), to32i64, win_stat32i64)

/* ---- find ---------------------------------------------------------------------------------- *
 * Every variant goes through _wfindfirst64 / _wfindnext64 and narrows the record:
 *   _finddata32_t     attrib, 3 x time32, size32,        name: 280 bytes (wide 540)
 *   _finddata32i64_t  attrib, 3 x time32, size64 at 16,  name at 24: 288 (wide 544)
 *   _finddata64i32_t  attrib, 3 x time64 at 8, size32,   name at 36: 296 (wide 560)
 *   _finddata64_t     attrib, 3 x time64 at 8, size64,   name at 40: 304 (wide 560)
 * A time that does not fit the 32-bit forms is reported as -1, like the CRT. */
struct win_wfinddata64 {
    uint32_t attrib;
    LONGLONG time_create, time_access, time_write, size;
    WCHAR name[260];
};
extern intptr_t AWCDECL __aw_msvcrt__wfindfirst64(const WCHAR *spec, struct win_wfinddata64 *fd);
extern int AWCDECL __aw_msvcrt__wfindnext64(intptr_t h, struct win_wfinddata64 *fd);

#define FIND_STRUCT(tag, ttype, stype, ctype)                                                               \
    struct tag {                                                                                            \
        uint32_t attrib;                                                                                    \
        ttype time_create, time_access, time_write;                                                         \
        stype size;                                                                                         \
        ctype name[260];                                                                                    \
    }
FIND_STRUCT(fd32, int32_t, uint32_t, char);
FIND_STRUCT(fd32i64, int32_t, LONGLONG, char);
FIND_STRUCT(fd64i32, LONGLONG, uint32_t, char);
FIND_STRUCT(fd64, LONGLONG, LONGLONG, char);
FIND_STRUCT(wfd32, int32_t, uint32_t, WCHAR);
FIND_STRUCT(wfd32i64, int32_t, LONGLONG, WCHAR);
FIND_STRUCT(wfd64i32, LONGLONG, uint32_t, WCHAR);
_Static_assert(sizeof(struct fd32) == 280 && sizeof(struct fd32i64) == 288, "struct _finddata32");
_Static_assert(sizeof(struct fd64i32) == 296 && sizeof(struct fd64) == 304, "struct _finddata64");
_Static_assert(sizeof(struct wfd32) == 540 && sizeof(struct wfd32i64) == 544, "struct _wfinddata32");
_Static_assert(sizeof(struct wfd64i32) == 560, "struct _wfinddata64i32_t");

static int64_t t32(int64_t t) { return fits32(t) ? t : -1; }

#define FILL(o, w, T, nm)                                                                                   \
    do {                                                                                                    \
        (o)->attrib = (w).attrib;                                                                           \
        (o)->time_create = T((w).time_create);                                                              \
        (o)->time_access = T((w).time_access);                                                              \
        (o)->time_write = T((w).time_write);                                                                \
        (o)->size = (w).size;                                                                               \
        nm;                                                                                                 \
    } while (0)
#define T64(x) (x)
#define NARROW_NAME(o, w) aw_w2u_buf((w).name, -1, (o)->name, 260)
#define WIDE_NAME(o, w) memcpy((o)->name, (w).name, sizeof (o)->name)

/* the narrow forms take a narrow pattern */
static intptr_t find_first_u(const char *spec, struct win_wfinddata64 *w)
{
    if (!spec) {
        errno = EINVAL;
        return -1;
    }
    WCHAR *ws = aw_u2w(spec, -1);
    if (!ws) {
        errno = ENOMEM;
        return -1;
    }
    intptr_t h = __aw_msvcrt__wfindfirst64(ws, w);
    free(ws);
    return h;
}

#define FIND_PAIR(first, next, type, T, NAME, ctype)                                                        \
    API(msvcrt, intptr_t, first, (const ctype *spec, struct type *out))                                     \
    {                                                                                                       \
        struct win_wfinddata64 w;                                                                           \
        if (!out) {                                                                                         \
            errno = EINVAL;                                                                                 \
            return -1;                                                                                      \
        }                                                                                                   \
        intptr_t h = FIND_FIRST_##ctype(spec, &w);                                                          \
        if (h != -1)                                                                                        \
            FILL(out, w, T, NAME(out, w));                                                                  \
        return h;                                                                                           \
    }                                                                                                       \
    API(msvcrt, int, next, (intptr_t h, struct type * out))                                                 \
    {                                                                                                       \
        struct win_wfinddata64 w;                                                                           \
        if (!out) {                                                                                         \
            errno = EINVAL;                                                                                 \
            return -1;                                                                                      \
        }                                                                                                   \
        int r = __aw_msvcrt__wfindnext64(h, &w);                                                            \
        if (!r)                                                                                             \
            FILL(out, w, T, NAME(out, w));                                                                  \
        return r;                                                                                           \
    }
#define FIND_FIRST_char find_first_u
#define FIND_FIRST_WCHAR __aw_msvcrt__wfindfirst64
FIND_PAIR(_findfirst32, _findnext32, fd32, t32, NARROW_NAME, char)
FIND_PAIR(_findfirst32i64, _findnext32i64, fd32i64, t32, NARROW_NAME, char)
FIND_PAIR(_findfirst64i32, _findnext64i32, fd64i32, T64, NARROW_NAME, char)
FIND_PAIR(_findfirst64, _findnext64, fd64, T64, NARROW_NAME, char)
FIND_PAIR(_wfindfirst32, _wfindnext32, wfd32, t32, WIDE_NAME, WCHAR)
FIND_PAIR(_wfindfirst32i64, _wfindnext32i64, wfd32i64, t32, WIDE_NAME, WCHAR)
FIND_PAIR(_wfindfirst64i32, _wfindnext64i32, wfd64i32, T64, WIDE_NAME, WCHAR)

/* ---- the undecorated old names -------------------------------------------------------------
 * A tail jump to the implementation (the arguments are untouched), so the target may live in another
 * file: an alias attribute cannot. */
#define OLDNAME(name, target)                                                                               \
    __asm__(".text\n\t.globl __aw_msvcrt_" #name "\n__aw_msvcrt_" #name ":\n\tjmp " #target "\n");          \
    extern char __aw_msvcrt_##name[];                                                                       \
    AW_EXPORT_ENTRY(msvcrt, #name, __aw_msvcrt_##name);
#if AW_X86
OLDNAME(time, __aw_msvcrt__time32)
OLDNAME(localtime, __aw_msvcrt__localtime32)
OLDNAME(gmtime, __aw_msvcrt__gmtime32)
OLDNAME(mktime, __aw_msvcrt__mktime32)
OLDNAME(_mkgmtime, __aw_msvcrt__mkgmtime32)
OLDNAME(ctime, __aw_msvcrt__ctime32)
OLDNAME(_wctime, __aw_msvcrt__wctime32)
OLDNAME(difftime, __aw_msvcrt__difftime32)
OLDNAME(_ftime, __aw_msvcrt__ftime32)
OLDNAME(_stat, __aw_msvcrt__stat32)
OLDNAME(_wstat, __aw_msvcrt__wstat32)
OLDNAME(_fstat, __aw_msvcrt__fstat32)
OLDNAME(_stati64, __aw_msvcrt__stat32i64)
OLDNAME(_fstati64, __aw_msvcrt__fstat32i64)
OLDNAME(_wstati64, __aw_msvcrt__wstat32i64)
OLDNAME(_findfirst, __aw_msvcrt__findfirst32)
OLDNAME(_findnext, __aw_msvcrt__findnext32)
OLDNAME(_findfirsti64, __aw_msvcrt__findfirst32i64)
OLDNAME(_findnexti64, __aw_msvcrt__findnext32i64)
OLDNAME(_wfindfirst, __aw_msvcrt__wfindfirst32)
OLDNAME(_wfindnext, __aw_msvcrt__wfindnext32)
OLDNAME(_wfindfirsti64, __aw_msvcrt__wfindfirst32i64)
OLDNAME(_wfindnexti64, __aw_msvcrt__wfindnext32i64)
#else /* time, ctime, _wctime and difftime are the 64-bit functions in ucrt_stdlib.c / msvcrt2.c */
OLDNAME(localtime, __aw_msvcrt__localtime64)
OLDNAME(gmtime, __aw_msvcrt__gmtime64)
OLDNAME(mktime, __aw_msvcrt__mktime64)
OLDNAME(_mkgmtime, __aw_msvcrt__mkgmtime64)
OLDNAME(_ftime, __aw_msvcrt__ftime64)
OLDNAME(_stat, __aw_msvcrt__stat64i32)
OLDNAME(_wstat, __aw_msvcrt__wstat64i32)
OLDNAME(_fstat, __aw_msvcrt__fstat64i32)
OLDNAME(_stati64, __aw_msvcrt__stat64)
OLDNAME(_wstati64, __aw_msvcrt__wstat64)
OLDNAME(_fstati64, __aw_msvcrt__fstat64)
OLDNAME(_findfirst, __aw_msvcrt__findfirst64i32)
OLDNAME(_findnext, __aw_msvcrt__findnext64i32)
OLDNAME(_findfirsti64, __aw_msvcrt__findfirst64)
OLDNAME(_findnexti64, __aw_msvcrt__findnext64)
OLDNAME(_wfindfirst, __aw_msvcrt__wfindfirst64i32)
OLDNAME(_wfindnext, __aw_msvcrt__wfindnext64i32)
OLDNAME(_wfindfirsti64, __aw_msvcrt__wfindfirst64)
OLDNAME(_wfindnexti64, __aw_msvcrt__wfindnext64)
#endif
