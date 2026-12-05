/* Probe for the msvcp140 gap closing: _Lockit, the time/perf/random_device helpers,
 * ios_base::operator bool, basic_istream::_Ipfx, basic_ios::tie, basic_streambuf's _Init and
 * pointer accessors, basic_streambuf::getloc, the codecvt<char,char> facet and locale
 * _Getgloballocale, std::_Fiopen, the wide stream members (read/write/gcount/clear), and
 * seekg/tellg for both character types.
 *
 * The stream objects are the hand-built ones of tests/msvcp_probe.c (MSVC STL layout, no CRT);
 * the streambuf's virtuals are supplied here, including the wide element variants and a seekable
 * position. Built with clang for the mingw target; tests/msvcp_more.sh makes the import library
 * from the IMPF/IMPD declarations and links the exe with mingw gcc. Prints name=ok|FAIL and
 * failures=N. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void *memset(void *d, int c, size_t n) { unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, size_t n) { unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }

#define IMPF(ret, name, args, mangled) __declspec(dllimport) ret name args __asm__(mangled)
#define IMPD(type, name, mangled) __declspec(dllimport) extern type name __asm__(mangled)
#define CT "DU?$char_traits@D@std@@"
#define WCT "_WU?$char_traits@_W@std@@"
#define SB "?$basic_streambuf@" CT "@std@@"
#define WSB "?$basic_streambuf@" WCT "@std@@"
#define OS "?$basic_ostream@" CT "@std@@"
#define WOS "?$basic_ostream@" WCT "@std@@"
#define IS "?$basic_istream@" CT "@std@@"
#define WIS "?$basic_istream@" WCT "@std@@"
#define IOS "?$basic_ios@" CT "@std@@"
#define WIOS "?$basic_ios@" WCT "@std@@"
#define SBP "PEAV?$basic_streambuf@" CT "@1@"
#define FPOS "V?$fpos@U_Mbstatet@@@2@"

/* ---- imports --------------------------------------------------------------------------------------- */
IMPF(void *, sb_ctor, (void *), "??0" SB "IEAA@XZ");
IMPF(void, sb_dtor, (void *), "??1" SB "UEAA@XZ");
IMPF(void, sb_Lock, (void *), "?_Lock@" SB "UEAAXXZ");
IMPF(void, sb_Unlock, (void *), "?_Unlock@" SB "UEAAXXZ");
IMPF(int, sb_overflow, (void *, int), "?overflow@" SB "MEAAHH@Z");
IMPF(int, sb_pbackfail, (void *, int), "?pbackfail@" SB "MEAAHH@Z");
IMPF(long long, sb_showmanyc, (void *), "?showmanyc@" SB "MEAA_JXZ");
IMPF(int, sb_underflow, (void *), "?underflow@" SB "MEAAHXZ");
IMPF(int, sb_uflow, (void *), "?uflow@" SB "MEAAHXZ");
IMPF(long long, sb_xsgetn, (void *, char *, long long), "?xsgetn@" SB "MEAA_JPEAD_J@Z");
IMPF(long long, sb_xsputn, (void *, const char *, long long), "?xsputn@" SB "MEAA_JPEBD_J@Z");
IMPF(void *, sb_seekoff, (void *, void *, long long, int, int), "?seekoff@" SB "MEAA?AV?$fpos@U_Mbstatet@@@2@_JHH@Z");
IMPF(void *, sb_seekpos, (void *, void *, void *, int), "?seekpos@" SB "MEAA?AV?$fpos@U_Mbstatet@@@2@V32@H@Z");
IMPF(void *, sb_setbuf, (void *, char *, long long), "?setbuf@" SB "MEAAPEAV12@PEAD_J@Z");
IMPF(int, sb_sync, (void *), "?sync@" SB "MEAAHXZ");
IMPF(void, sb_imbue, (void *, const void *), "?imbue@" SB "MEAAXAEBVlocale@2@@Z");
IMPF(void, sb_Init, (void *), "?_Init@" SB "IEAAXXZ");
IMPF(void, sb_Init6, (void *, char **, char **, int *, char **, char **, int *),
     "?_Init@" SB "IEAAXPEAPEAD0PEAH001@Z");
IMPF(long long, sb_Gnavail, (const void *), "?_Gnavail@" SB "IEBA_JXZ");
IMPF(long long, sb_Pnavail, (const void *), "?_Pnavail@" SB "IEBA_JXZ");
IMPF(char *, sb_Gninc, (void *), "?_Gninc@" SB "IEAAPEADXZ");
IMPF(char *, sb_Gndec, (void *), "?_Gndec@" SB "IEAAPEADXZ");
IMPF(void *, sb_getloc, (void *, const void *), "?getloc@" SB "QEBA?AVlocale@2@XZ");

IMPF(void *, ios_ctor, (void *), "??0" IOS "IEAA@XZ");
IMPF(void, ios_clear, (void *, int, unsigned char), "?clear@" IOS "QEAAXH_N@Z");
IMPF(void, ios_clear_w, (void *, int, unsigned char), "?clear@" WIOS "QEAAXH_N@Z");
IMPF(unsigned char, ios_bool, (const void *), "??Bios_base@std@@QEBA_NXZ");
IMPF(void *, ios_tie, (const void *), "?tie@" IOS "QEBAPEAV?$basic_ostream@" CT "@2@XZ");
IMPF(void *, os_ctor, (void *, void *, unsigned char, unsigned char), "??0" OS "QEAA@" SBP "_N@Z");
IMPF(void *, is_ctor, (void *, void *, unsigned char, unsigned char), "??0" IS "QEAA@" SBP "_N@Z");
IMPF(unsigned char, is_Ipfx, (void *, unsigned char), "?_Ipfx@" IS "QEAA_N_N@Z");
IMPF(void *, is_seekg_off, (void *, long long, int), "?seekg@" IS "QEAAAEAV12@_JH@Z");
IMPF(void *, is_seekg_pos, (void *, const void *), "?seekg@" IS "QEAAAEAV12@" FPOS "@Z");
IMPF(void *, is_tellg, (void *, void *), "?tellg@" IS "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ");
IMPF(void *, is_W_seekg_off, (void *, long long, int), "?seekg@" WIS "QEAAAEAV12@_JH@Z");
IMPF(void *, is_W_seekg_pos, (void *, const void *), "?seekg@" WIS "QEAAAEAV12@" FPOS "@Z");
IMPF(void *, is_W_tellg, (void *, void *), "?tellg@" WIS "QEAA?AV?$fpos@U_Mbstatet@@@2@XZ");
IMPF(void *, os_W_write, (void *, const unsigned short *, long long), "?write@" WOS "QEAAAEAV12@PEB_W_J@Z");
IMPF(void *, is_W_read, (void *, unsigned short *, long long), "?read@" WIS "QEAAAEAV12@PEA_W_J@Z");
IMPF(long long, is_W_gcount, (const void *), "?gcount@" WIS "QEBA_JXZ");

IMPF(void *, Lockit_kind, (int *, int), "??0_Lockit@std@@QEAA@H@Z");
IMPF(void *, Lockit_default, (int *), "??0_Lockit@std@@QEAA@XZ");
IMPF(void, Lockit_dtor, (int *), "??1_Lockit@std@@QEAA@XZ");
IMPF(long long, Xtime_get_ticks, (void), "_Xtime_get_ticks");
IMPF(long long, Query_perf_counter, (void), "_Query_perf_counter");
IMPF(long long, Query_perf_frequency, (void), "_Query_perf_frequency");
IMPF(unsigned, Random_device, (void), "?_Random_device@std@@YAIXZ");

IMPF(void *, Getgloballocale, (void), "?_Getgloballocale@locale@std@@CAPEAV_Locimp@12@XZ");
IMPF(unsigned long long, codecvt_Getcat, (const void **, const void *),
     "?_Getcat@?$codecvt@DDU_Mbstatet@@@std@@SA_KPEAPEBVfacet@locale@2@PEBV42@@Z");
IMPF(unsigned char, codecvt_always_noconv, (const void *), "?always_noconv@codecvt_base@std@@QEBA_NXZ");
IMPF(int, codecvt_in, (const void *, void *, const char *, const char *, const char **, char *, char *, char **),
     "?in@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z");
IMPF(int, codecvt_out, (const void *, void *, const char *, const char *, const char **, char *, char *, char **),
     "?out@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEBD1AEAPEBDPEAD3AEAPEAD@Z");
IMPF(int, codecvt_unshift, (const void *, void *, char *, char *, char **),
     "?unshift@?$codecvt@DDU_Mbstatet@@@std@@QEBAHAEAU_Mbstatet@@PEAD1AEAPEAD@Z");
IMPD(int, locale_id_cnt, "?_Id_cnt@id@locale@std@@0HA");
IMPD(unsigned long long, codecvt_id, "?id@?$codecvt@DDU_Mbstatet@@@std@@2V0locale@2@A");

IMPF(void *, Fiopen, (const char *, int, int), "?_Fiopen@std@@YAPEAU_iobuf@@PEBDHH@Z");

/* ---- reporting ------------------------------------------------------------------------------------- */
static HANDLE out;
static int fails;

static DWORD slen(const char *s) { DWORD n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { DWORD w; WriteFile(out, s, slen(s), &w, NULL); }
static void check(const char *what, int ok)
{
    put(what);
    if (ok) put("=ok\n");
    else { put("=FAIL\n"); fails++; }
}
static int seq(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

/* ---- layouts (see msvcp.h) -------------------------------------------------------------------------- */
typedef struct {
    void **vptr;
    char *gfirst, *pfirst, **igfirst, **ipfirst;
    char *gnext, *pnext, **ignext, **ipnext;
    int gcount, pcount;
    int *igcount, *ipcount;
    void *plocale;
} sb_t;
typedef struct { long long off, pos; int state, pad; } fpos_t_;

static char sbmem[104] __attribute__((aligned(16)));
static char osmem[128] __attribute__((aligned(16)));
static char ismem[128] __attribute__((aligned(16)));
#define SBX ((sb_t *)sbmem)
#define IOS_OF(p) ((char *)(p) + (*(int **)(p))[1])
#define STATE(p) (*(int *)(IOS_OF(p) + 16))

static char putbuf[256];
static int putn;
static const char *getsrc;
static int getleft;
static unsigned short wputbuf[128];
static int wputn;
static const unsigned short *wgetsrc;
static int wgetleft;
static long long cur_pos;

/* virtual slots, shared by the narrow and wide use of the same streambuf object */
static void *WINAPI my_dtor(void *p, unsigned f) { sb_dtor(p); (void)f; return p; }
static int WINAPI my_overflow(void *p, int c) { (void)p; return c == -1 ? -1 : (int)(unsigned char)c; }
static int WINAPI my_pbackfail(void *p, int c) { (void)p, (void)c; return -1; }
static long long WINAPI my_showmanyc(void *p) { (void)p; return 0; }
static int WINAPI my_underflow(void *p) { (void)p; return -1; }
static int WINAPI my_uflow(void *p) { (void)p; return -1; }
static long long WINAPI my_xsgetn(void *p, char *d, long long n)
{
    (void)p;
    long long k = n < getleft ? n : getleft;
    memcpy(d, getsrc, (size_t)k);
    getsrc += k;
    getleft -= (int)k;
    cur_pos += k;
    return k;
}
static long long WINAPI my_xsputn(void *p, const char *s, long long n)
{
    (void)p;
    long long k = n < (long long)(sizeof putbuf - putn) ? n : (long long)(sizeof putbuf - putn);
    memcpy(putbuf + putn, s, (size_t)k);
    putn += (int)k;
    return k;
}
static long long WINAPI my_wxsgetn(void *p, unsigned short *d, long long n)
{
    (void)p;
    long long k = n < wgetleft ? n : wgetleft;
    memcpy(d, wgetsrc, (size_t)k * 2);
    wgetsrc += k;
    wgetleft -= (int)k;
    return k;
}
static long long WINAPI my_wxsputn(void *p, const unsigned short *s, long long n)
{
    (void)p;
    long long k = n < (long long)(128 - wputn) ? n : (long long)(128 - wputn);
    memcpy(wputbuf + wputn, s, (size_t)k * 2);
    wputn += (int)k;
    return k;
}
static void *WINAPI my_seekoff(void *p, void *ret, long long off, int dir, int mode)
{
    (void)p, (void)mode;
    long long base = dir == 0 ? 0 : dir == 1 ? cur_pos : 0;
    fpos_t_ *fp = ret;
    fp->off = base + off;
    fp->pos = 0;
    fp->state = 0;
    cur_pos = fp->off;
    return ret;
}
static void *WINAPI my_seekpos(void *p, void *ret, const void *pos, int mode)
{
    (void)p, (void)mode;
    const fpos_t_ *in = pos;
    fpos_t_ *fp = ret;
    fp->off = cur_pos = in->off;
    fp->pos = 0;
    fp->state = 0;
    return ret;
}
static void *WINAPI my_setbuf(void *p, char *b, long long n) { (void)p, (void)b, (void)n; return p; }
static int WINAPI my_sync(void *p) { (void)p; return 0; }
static void WINAPI my_imbue(void *p, const void *l) { (void)p, (void)l; }

/* byte-element versions for the narrow stream phases */
static long long WINAPI my_xsgetn_b(void *p, char *d, long long n)
{
    (void)p;
    long long k = n < getleft ? n : getleft;
    memcpy(d, getsrc, (size_t)k);
    getsrc += k;
    getleft -= (int)k;
    cur_pos += k;
    return k;
}
static long long WINAPI my_xsputn_b(void *p, const char *s, long long n)
{
    (void)p;
    long long k = n < (long long)(sizeof putbuf - putn) ? n : (long long)(sizeof putbuf - putn);
    memcpy(putbuf + putn, s, (size_t)k);
    putn += (int)k;
    return k;
}

static void set_get_area(const char *s)
{
    *SBX->igfirst = (char *)s;
    *SBX->ignext = (char *)s;
    *SBX->igcount = (int)slen(s);
}

static void *sb_vt[15];

static void init_sb(void)
{
    sb_ctor(sbmem);
    sb_vt[0] = (void *)my_dtor;
    sb_vt[1] = (void *)sb_Lock;
    sb_vt[2] = (void *)sb_Unlock;
    sb_vt[3] = (void *)my_overflow;
    sb_vt[4] = (void *)my_pbackfail;
    sb_vt[5] = (void *)my_showmanyc;
    sb_vt[6] = (void *)my_underflow;
    sb_vt[7] = (void *)my_uflow;
    sb_vt[8] = (void *)my_xsgetn_b;
    sb_vt[9] = (void *)my_xsputn_b;
    sb_vt[10] = (void *)my_seekoff;
    sb_vt[11] = (void *)my_seekpos;
    sb_vt[12] = (void *)my_setbuf;
    sb_vt[13] = (void *)my_sync;
    sb_vt[14] = (void *)my_imbue;
    *(void ***)sbmem = sb_vt;
}

/* ---- checks ---------------------------------------------------------------------------------------- */
static void test_lockit(void)
{
    int a = 0, b = 0;
    check("lockit_ctor_kind", Lockit_kind(&a, 2) == &a && a == 2);
    check("lockit_recursive", Lockit_kind(&a, 2) == &a); /* same kind on the same thread */
    Lockit_dtor(&a);
    Lockit_dtor(&a);
    check("lockit_default", Lockit_default(&b) == &b && b == 0);
    Lockit_dtor(&b);
    check("lockit_locale", Lockit_kind(&a, 0) == &a && a == 0);
    Lockit_dtor(&a);
}

static void test_time(void)
{
    long long t1 = Xtime_get_ticks();
    long long t2 = Xtime_get_ticks();
    check("xtime_since_1970", t1 > 17000000000000000ll);
    check("xtime_increases", t2 >= t1);
    check("perf_frequency", Query_perf_frequency() > 0);
    long long c1 = Query_perf_counter();
    Sleep(3);
    long long c2 = Query_perf_counter();
    check("perf_counter_increases", c2 > c1);
    unsigned r1 = Random_device(), r2 = Random_device();
    check("random_device", r1 != 0xdeadbeef || r2 != 0xdeadbeef); /* must simply not crash */
}

static void test_ios(void)
{
    char b[72];
    memset(b, 0, sizeof b);
    check("ios_bool_good", ios_bool(b) == 1);
    *(int *)(b + 16) = 2;
    check("ios_bool_fail", ios_bool(b) == 0);
    *(int *)(b + 16) = 4;
    check("ios_bool_bad", ios_bool(b) == 0);

    char is[128];
    memset(is, 0x11, sizeof is);
    check("is_ctor", is_ctor(is, sbmem, 0, 1) == is);
    void *tied = (void *)0x1234;
    *(void **)(IOS_OF(is) + 80) = tied;
    check("ios_tie", ios_tie(IOS_OF(is)) == tied);
    *(void **)(IOS_OF(is) + 80) = NULL;

    /* _Ipfx skips white space, fails at end of input */
    static const char text[] = "  \t\ntrail";
    set_get_area(text);
    check("ipfx_skip", is_Ipfx(is, 0) == 1 && **SBX->ignext == 't');
    *SBX->ignext = (char *)text + sizeof text - 1;
    *SBX->igcount = 0;
    check("ipfx_eof", is_Ipfx(is, 0) == 0 && (STATE(is) & 3) == 3);
    ios_clear(IOS_OF(is), 0, 0);
    set_get_area(text);
    check("ipfx_noskip", is_Ipfx(is, 1) == 1 && **SBX->ignext == ' ');

    /* _Init puts the indirection pointers at the members and clears both areas */
    char fresh[104];
    memset(fresh, 0, sizeof fresh);
    sb_Init(fresh);
    sb_t *f = (sb_t *)fresh;
    check("sb_Init", f->igfirst == &f->gfirst && f->ipfirst == &f->pfirst && f->ignext == &f->gnext &&
                        f->ipnext == &f->pnext && f->igcount == &f->gcount && f->ipcount == &f->pcount &&
                        f->gfirst == NULL && f->pfirst == NULL && f->gcount == 0 && f->pcount == 0);
    char *gf = NULL, *gn = NULL, *pf = NULL, *pn = NULL;
    int gc = 7, pc = 9;
    sb_Init6(fresh, &gf, &gn, &gc, &pf, &pn, &pc);
    check("sb_Init6", f->igfirst == &gf && f->ignext == &gn && f->igcount == &gc && f->ipfirst == &pf &&
                          f->ipnext == &pn && f->ipcount == &pc);

    /* pointer accessors */
    static char area[8];
    *SBX->ipfirst = area;
    *SBX->ipnext = area + 2;
    *SBX->ipcount = 6;
    check("pnavail", sb_Pnavail(sbmem) == 6);
    *SBX->ignext = area + 1;
    *SBX->igcount = 5;
    check("gnavail", sb_Gnavail(sbmem) == 5);
    char *was = *SBX->ignext;
    check("gninc", sb_Gninc(sbmem) == was && *SBX->ignext == was + 1 && *SBX->igcount == 4);
    check("gndec", sb_Gndec(sbmem) == was && *SBX->ignext == was && *SBX->igcount == 5);

    /* getloc returns the locale value of the buffer */
    void *ret[1] = {NULL};
    check("sb_getloc", sb_getloc(sbmem, ret) == ret && ret[0] != NULL);
    check("getgloballocale", Getgloballocale() != NULL && ret[0] == Getgloballocale());
}

static void test_locale(void)
{
    check("locale_id_cnt", locale_id_cnt >= 0);
    check("codecvt_id_zero", codecvt_id == 0);
    const void *facet = NULL;
    unsigned long long cat = codecvt_Getcat(&facet, NULL);
    check("codecvt_getcat", cat == 2 && facet != NULL);
    check("codecvt_noconv", codecvt_always_noconv(facet) == 1);

    char state[8] = {0};
    const char *src = "abc";
    char dst[8] = {0};
    const char *mid1 = NULL;
    char *mid2 = NULL;
    check("codecvt_in", codecvt_in(facet, state, src, src + 3, &mid1, dst, dst + 8, &mid2) == 3 &&
                            mid1 == src && mid2 == dst);
    check("codecvt_out", codecvt_out(facet, state, src, src + 3, &mid1, dst, dst + 8, &mid2) == 3);
    mid2 = NULL;
    check("codecvt_unshift", codecvt_unshift(facet, state, dst, dst + 8, &mid2) == 3 && mid2 == dst);
}

static void test_fiopen(void)
{
    DeleteFileA("fi_a.bin");
    void *fp = Fiopen("fi_a.bin", 0x12, 0); /* out|trunc */
    check("fiopen_create", fp != NULL);
    check("fiopen_created", GetFileAttributesA("fi_a.bin") != INVALID_FILE_ATTRIBUTES);
    void *rp = Fiopen("fi_a.bin", 0x01, 0); /* in */
    check("fiopen_read", rp != NULL);
    check("fiopen_noreplace", Fiopen("fi_a.bin", 0x82, 0) == NULL); /* out|_Noreplace */
    check("fiopen_missing", Fiopen("fi_missing.bin", 0x21, 0) == NULL); /* in|binary */
    check("fiopen_invalid", Fiopen("fi_a.bin", 0, 0) == NULL);
    check("fiopen_append", Fiopen("fi_a.bin", 0x2a, 0) != NULL); /* out|app|binary */
    DeleteFileA("fi_a.bin");
}

static void test_seek(void)
{
    char is[128];
    memset(is, 0, sizeof is);
    is_ctor(is, sbmem, 0, 1);
    cur_pos = 0;
    fpos_t_ fp;
    memset(&fp, 0, sizeof fp);
    check("tellg_zero", is_tellg(is, &fp) == &fp && fp.off == 0);
    check("seekg_off", is_seekg_off(is, 123, 0) == is && cur_pos == 123);
    memset(&fp, 0, sizeof fp);
    check("tellg_123", is_tellg(is, &fp) == &fp && fp.off == 123);
    fpos_t_ want = {456, 0, 0, 0};
    check("seekg_pos", is_seekg_pos(is, &want) == is && cur_pos == 456);
    memset(&fp, 0, sizeof fp);
    check("tellg_456", is_tellg(is, &fp) == &fp && fp.off == 456);

    /* the wide spellings use the same object layout and the same streambuf virtuals */
    char wis[128];
    memset(wis, 0, sizeof wis);
    is_ctor(wis, sbmem, 0, 1);
    cur_pos = 7;
    memset(&fp, 0, sizeof fp);
    check("tellg_W", is_W_tellg(wis, &fp) == &fp && fp.off == 7);
    check("seekg_W_off", is_W_seekg_off(wis, 99, 0) == wis && cur_pos == 99);
    want.off = 33;
    check("seekg_W_pos", is_W_seekg_pos(wis, &want) == wis && cur_pos == 33);
    memset(&fp, 0, sizeof fp);
    check("tellg_W_33", is_W_tellg(wis, &fp) == &fp && fp.off == 33);

    /* a null buffer fails the seek instead of crashing */
    *(int *)(IOS_OF(is) + 16) = 0;
    *(void **)(IOS_OF(is) + 72) = NULL;
    want.off = 5;
    check("seekg_null_buf", is_seekg_pos(is, &want) == is && (STATE(is) & 2) != 0);
}

static void test_wide(void)
{
    char os[128];
    memset(os, 0, sizeof os);
    os_ctor(os, sbmem, 0, 1);
    static const unsigned short text[] = {'h', 'e', 'l', 'l', 'o'};
    wputn = 0;
    check("wide_write", os_W_write(os, text, 5) == os && wputn == 5 &&
                            wputbuf[0] == 'h' && wputbuf[4] == 'o');
    static const unsigned short more[] = {' ', 'w'};
    os_W_write(os, more, 2);
    check("wide_write_more", wputn == 7 && wputbuf[5] == ' ' && wputbuf[6] == 'w');

    char is[128];
    memset(is, 0, sizeof is);
    is_ctor(is, sbmem, 0, 1);
    static const unsigned short src[] = {'a', 'b', 'c', 'd', 'e'};
    wgetsrc = src;
    wgetleft = 5;
    unsigned short got[8] = {0};
    check("wide_read", is_W_read(is, got, 4) == is && is_W_gcount(is) == 4 && got[0] == 'a' && got[3] == 'd');
    check("wide_read_short", is_W_read(is, got, 4) == is && is_W_gcount(is) == 1 && (STATE(is) & 3) == 3);

    /* clear of the wide basic_ios resets the shared state */
    ios_clear_w(IOS_OF(is), 0, 0);
    check("wide_clear", STATE(is) == 0);
}

int entry(void)
{
    out = GetStdHandle(STD_OUTPUT_HANDLE);
    init_sb();
    test_lockit();
    test_time();
    test_ios();
    test_locale();
    test_fiopen();
    test_seek();
    /* the wide test installs the wide element virtuals and restores the byte ones afterwards */
    sb_vt[8] = (void *)my_wxsgetn;
    sb_vt[9] = (void *)my_wxsputn;
    test_wide();
    put("failures=");
    {
        char n[8]; int i = 8; n[--i] = 0;
        int v = fails;
        do { n[--i] = (char)('0' + v % 10); v /= 10; } while (v);
        put(n + i);
        put("\n");
    }
    return fails != 0;
}
