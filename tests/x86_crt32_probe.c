/* 32-bit (x86) msvcrt.dll time_t ABI probe. On x86 the undecorated CRT names (time, localtime, mktime,
 * ctime, difftime, _ftime, _stat, _fstat, _stati64, _findfirst, _findfirsti64, ...) use a 32-bit
 * time_t, as in msvcrt.dll and the pre-2005 CRTs that old Windows programs import. Each result goes
 * into a structure of the 32-bit size followed by a canary that must survive. Built with clang
 * --target=i686-pc-windows-msvc against msvcrt.dll (no Windows headers, so the imports are exactly
 * these names). Prints "ok/FAIL <name>" and "done fails=N". */
typedef unsigned short WORD;
typedef unsigned int DWORD;

__declspec(dllimport) int __cdecl printf(const char *, ...);
__declspec(dllimport) int __cdecl fflush(void *);
__declspec(dllimport) int __cdecl strcmp(const char *, const char *);
__declspec(dllimport) int __cdecl strncmp(const char *, const char *, unsigned);
__declspec(dllimport) void *__cdecl fopen(const char *, const char *);
__declspec(dllimport) int __cdecl fputs(const char *, void *);
__declspec(dllimport) int __cdecl fclose(void *);
__declspec(dllimport) int __cdecl _fileno(void *);
__declspec(dllimport) int __cdecl remove(const char *);
__declspec(dllimport) void __cdecl exit(int);

struct tm32 {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday, tm_isdst;
};
__declspec(dllimport) int __cdecl time(int *);
__declspec(dllimport) struct tm32 *__cdecl localtime(const int *);
__declspec(dllimport) struct tm32 *__cdecl gmtime(const int *);
__declspec(dllimport) int __cdecl mktime(struct tm32 *);
__declspec(dllimport) char *__cdecl ctime(const int *);
__declspec(dllimport) double __cdecl difftime(int, int);

struct timeb32 { /* struct _timeb: 12 bytes */
    int time;
    WORD millitm;
    short timezone, dstflag;
};
__declspec(dllimport) void __cdecl _ftime(struct timeb32 *);

struct stat32 { /* struct _stat: 36 bytes */
    DWORD st_dev;
    WORD st_ino, st_mode;
    short st_nlink, st_uid, st_gid;
    DWORD st_rdev;
    int st_size, st_atime_, st_mtime_, st_ctime_;
};
struct stat32i64 { /* struct _stati64: 48 bytes */
    DWORD st_dev;
    WORD st_ino, st_mode;
    short st_nlink, st_uid, st_gid;
    DWORD st_rdev;
    __int64 st_size;
    int st_atime_, st_mtime_, st_ctime_;
};
__declspec(dllimport) int __cdecl _stat(const char *, struct stat32 *);
__declspec(dllimport) int __cdecl _fstat(int, struct stat32 *);
__declspec(dllimport) int __cdecl _stati64(const char *, struct stat32i64 *);

struct finddata32 { /* struct _finddata_t: 280 bytes */
    DWORD attrib;
    int time_create, time_access, time_write;
    DWORD size;
    char name[260];
};
struct finddata32i64 { /* struct _finddatai64_t: 288 bytes */
    DWORD attrib;
    int time_create, time_access, time_write;
    __int64 size;
    char name[260];
};
__declspec(dllimport) long __cdecl _findfirst(const char *, struct finddata32 *);
__declspec(dllimport) int __cdecl _findnext(long, struct finddata32 *);
__declspec(dllimport) long __cdecl _findfirsti64(const char *, struct finddata32i64 *);
__declspec(dllimport) int __cdecl _findclose(long);

int _fltused = 1; /* the MSVC target references it when floating point is used (no CRT startup here) */
static int fails;
#define CHECK(name, cond)                                                                          \
    do {                                                                                           \
        if (cond)                                                                                  \
            printf("ok %s\n", name);                                                               \
        else {                                                                                     \
            printf("FAIL %s (line %d)\n", name, __LINE__);                                         \
            fails++;                                                                               \
        }                                                                                          \
    } while (0)

#define CANARY 0x5A5A5A5Au

int entry(void)
{
    _Static_assert(sizeof(struct stat32) == 36 && sizeof(struct stat32i64) == 48, "stat layouts");
    _Static_assert(sizeof(struct finddata32) == 280 && sizeof(struct finddata32i64) == 288, "find layouts");
    printf("x86 crt32 probe\n");

    struct { int t; DWORD canary; } tv = {0, CANARY};
    int r = time(&tv.t);
    CHECK("time_writes_32_bits", tv.canary == CANARY && tv.t == r && r > 1600000000);

    int when = 86400 * 365 + 3661; /* 1971-01-01 01:01:01 UTC */
    struct tm32 *g = gmtime(&when);
    CHECK("gmtime", g && g->tm_year == 71 && g->tm_mon == 0 && g->tm_mday == 1 && g->tm_hour == 1 &&
                        g->tm_min == 1 && g->tm_sec == 1);
    struct tm32 *l = localtime(&tv.t);
    int back = l ? mktime(l) : -1;
    CHECK("localtime_mktime", back == tv.t);
    int midyear = when + 180 * 86400; /* local time: mid-1971 in every time zone */
    char *c = ctime(&midyear);
    CHECK("ctime", c && !strncmp(c + 20, "1971", 4));
    CHECK("difftime", difftime(100, 40) == 60.0);

    struct { struct timeb32 b; DWORD canary; } tb = {{0}, CANARY};
    _ftime(&tb.b);
    CHECK("ftime", tb.canary == CANARY && tb.b.time >= r && tb.b.millitm < 1000);

    void *f = fopen("crt32_probe.tmp", "wb");
    fputs("hello crt32", f);
    fclose(f);
    struct { struct stat32 s; DWORD canary; } st = {{0}, CANARY};
    CHECK("stat", _stat("crt32_probe.tmp", &st.s) == 0 && st.canary == CANARY && st.s.st_size == 11 &&
                      (st.s.st_mode & 0x8000) && st.s.st_mtime_ >= r - 5);
    struct { struct stat32i64 s; DWORD canary; } sti = {{0}, CANARY};
    CHECK("stati64", _stati64("crt32_probe.tmp", &sti.s) == 0 && sti.canary == CANARY && sti.s.st_size == 11 &&
                         sti.s.st_mtime_ >= r - 5);
    f = fopen("crt32_probe.tmp", "rb");
    struct { struct stat32 s; DWORD canary; } fst = {{0}, CANARY};
    CHECK("fstat", _fstat(_fileno(f), &fst.s) == 0 && fst.canary == CANARY && fst.s.st_size == 11);
    fclose(f);

    struct { struct finddata32 d; DWORD canary; } fd = {{0}, CANARY};
    long h = _findfirst("crt32_probe.t?p", &fd.d);
    CHECK("findfirst", h != -1 && fd.canary == CANARY && !strcmp(fd.d.name, "crt32_probe.tmp") && fd.d.size == 11 &&
                           fd.d.time_write >= r - 5);
    CHECK("findnext_end", h != -1 && _findnext(h, &fd.d) == -1 && fd.canary == CANARY);
    if (h != -1)
        _findclose(h);
    struct { struct finddata32i64 d; DWORD canary; } fdi = {{0}, CANARY};
    h = _findfirsti64("crt32_probe.tmp", &fdi.d);
    CHECK("findfirsti64", h != -1 && fdi.canary == CANARY && fdi.d.size == 11 && !strcmp(fdi.d.name, "crt32_probe.tmp"));
    if (h != -1)
        _findclose(h);
    remove("crt32_probe.tmp");

    printf("done fails=%d\n", fails);
    fflush(0);
    exit(fails ? 1 : 0);
    return 0;
}
