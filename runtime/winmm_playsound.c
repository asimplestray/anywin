/* anywin winmm: PlaySoundA/W and sndPlaySoundA/W, played through the runtime's own waveOut.
 *
 * The sound is a RIFF/WAVE image from a file (SND_FILENAME; the name is also searched for with
 * SearchPath and a ".wav" extension), a WAVE resource (SND_RESOURCE), memory (SND_MEMORY) or a
 * system sound alias (SND_ALIAS, SND_ALIAS_ID: HKCU\AppEvents\Schemes\Apps\.Default\NAME\.Current).
 * Without a type flag the name is tried as an alias, then as a file. When nothing is found the
 * "SystemDefault" alias is tried unless SND_NODEFAULT is given.
 *
 * As in Wine, one sound plays at a time: a new call (and PlaySound(NULL), SND_PURGE) stops the one
 * playing and waits for it to end; SND_NOSTOP fails instead while one plays. A synchronous call
 * returns TRUE once the sound has played and FALSE when it could not be found, parsed or played -
 * with no audio device (a static program, see winmm.c) it returns FALSE. SND_ASYNC returns TRUE
 * at once and plays on a thread (SND_MEMORY data is copied first); SND_LOOP repeats an
 * asynchronous sound until it is stopped (a synchronous SND_LOOP plays once). */
#include "aw.h"
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#define SND_ASYNC 0x0001
#define SND_NODEFAULT 0x0002
#define SND_MEMORY 0x0004
#define SND_LOOP 0x0008
#define SND_NOSTOP 0x0010
#define SND_PURGE 0x0040
#define SND_ALIAS 0x00010000
#define SND_FILENAME 0x00020000
#define SND_RESOURCE_BIT 0x00040000
#define SND_ALIAS_ID_BITS 0x00110000

#define WAVE_MAPPER_ ((UINT)-1)
#define CALLBACK_FUNCTION_ 0x30000
#define WOM_DONE_ 0x3BD
#define WHDR_DONE_ 0x1

/* the WAVEHDR of winmm.c */
typedef struct ps_hdr {
    char *lpData;
    DWORD dwBufferLength, dwBytesRecorded;
    DWORD_PTR dwUser;
    DWORD dwFlags, dwLoops;
    struct ps_hdr *lpNext;
    DWORD_PTR reserved;
} PS_WAVEHDR;

extern UINT WINAPI __aw_winmm_waveOutOpen(HANDLE *, UINT, const void *, DWORD_PTR, DWORD_PTR, DWORD);
extern UINT WINAPI __aw_winmm_waveOutPrepareHeader(HANDLE, PS_WAVEHDR *, UINT);
extern UINT WINAPI __aw_winmm_waveOutUnprepareHeader(HANDLE, PS_WAVEHDR *, UINT);
extern UINT WINAPI __aw_winmm_waveOutWrite(HANDLE, PS_WAVEHDR *, UINT);
extern UINT WINAPI __aw_winmm_waveOutReset(HANDLE);
extern UINT WINAPI __aw_winmm_waveOutClose(HANDLE);
extern HANDLE WINAPI __aw_kernel32_CreateFileW(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
extern BOOL WINAPI __aw_kernel32_ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
extern DWORD WINAPI __aw_kernel32_GetFileSize(HANDLE, DWORD *);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE);
extern DWORD WINAPI __aw_kernel32_SearchPathW(const WCHAR *, const WCHAR *, const WCHAR *, DWORD, WCHAR *, WCHAR **);
extern DWORD WINAPI __aw_kernel32_ExpandEnvironmentStringsW(const WCHAR *, WCHAR *, DWORD);
extern LONG WINAPI __aw_advapi32_RegOpenKeyExW(HKEY, const WCHAR *, DWORD, DWORD, HKEY *);
extern LONG WINAPI __aw_advapi32_RegQueryValueExW(HKEY, const WCHAR *, DWORD *, DWORD *, BYTE *, DWORD *);
extern LONG WINAPI __aw_advapi32_RegCloseKey(HKEY);
extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);

#define MAX_SOUND (64u << 20)

typedef struct ps {
    uint8_t *data;   /* the RIFF image (owned) */
    size_t size;
    DWORD flags;
    int stop;        /* under g_mu */
} ps;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER; /* stop requests, buffer completion, end */
static ps *g_cur;                                       /* the sound playing */

/* ---- finding the sound ------------------------------------------------------------------------ */
static uint8_t *read_file(const WCHAR *name, size_t *size)
{
    HANDLE h = __aw_kernel32_CreateFileW(name, 0x80000000u /* GENERIC_READ */, 1, NULL, 3 /* OPEN_EXISTING */, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        WCHAR path[1024];
        DWORD n = __aw_kernel32_SearchPathW(NULL, name, u".wav", 1024, path, NULL);
        if (!n || n >= 1024)
            return NULL;
        h = __aw_kernel32_CreateFileW(path, 0x80000000u, 1, NULL, 3, 0, NULL);
        if (h == INVALID_HANDLE_VALUE)
            return NULL;
    }
    DWORD hi = 0, lo = __aw_kernel32_GetFileSize(h, &hi), got = 0;
    uint8_t *buf = NULL;
    if (lo != 0xFFFFFFFFu && !hi && lo >= 12 && lo <= MAX_SOUND && (buf = malloc(lo))) {
        if (!__aw_kernel32_ReadFile(h, buf, lo, &got, NULL) || got != lo) {
            free(buf);
            buf = NULL;
        }
    }
    __aw_kernel32_CloseHandle(h);
    *size = got;
    return buf;
}

/* the file a sound alias names, from the user's sound scheme */
static uint8_t *read_alias(const WCHAR *alias, size_t *size)
{
    static const WCHAR prefix[] = u"AppEvents\\Schemes\\Apps\\.Default\\";
    static const WCHAR suffix[] = u"\\.Current";
    size_t n = aw_wcslen(alias), np = sizeof prefix / 2 - 1, ns = sizeof suffix / 2 - 1;
    if (!n || n > 200)
        return NULL;
    WCHAR key[300];
    memcpy(key, prefix, np * 2);
    memcpy(key + np, alias, n * 2);
    memcpy(key + np + n, suffix, (ns + 1) * 2);
    HKEY hk;
    if (__aw_advapi32_RegOpenKeyExW((HKEY)(uintptr_t)0x80000001 /* HKEY_CURRENT_USER */, key, 0, 0x20019 /* KEY_READ */, &hk))
        return NULL;
    WCHAR val[1024], path[1024];
    DWORD type = 0, cb = sizeof val - 2;
    LONG err = __aw_advapi32_RegQueryValueExW(hk, NULL, NULL, &type, (BYTE *)val, &cb);
    __aw_advapi32_RegCloseKey(hk);
    if (err || (type != 1 && type != 2) || cb < 4) /* REG_SZ, REG_EXPAND_SZ */
        return NULL;
    val[cb / 2] = 0;
    const WCHAR *file = val;
    if (type == 2) {
        DWORD m = __aw_kernel32_ExpandEnvironmentStringsW(val, path, 1024);
        if (!m || m > 1024)
            return NULL;
        file = path;
    }
    return file[0] ? read_file(file, size) : NULL;
}

static const WCHAR *alias_of_id(const void *id)
{
    switch ((uintptr_t)id) {
    case 'S' | ('*' << 8): return u"SystemAsterisk";
    case 'S' | ('?' << 8): return u"SystemQuestion";
    case 'S' | ('H' << 8): return u"SystemHand";
    case 'S' | ('E' << 8): return u"SystemExit";
    case 'S' | ('s' << 8): return u"SystemStart";
    case 'S' | ('W' << 8): return u"SystemWelcome";
    case 'S' | ('!' << 8): return u"SystemExclamation";
    case 'S' | ('D' << 8): return u"SystemDefault";
    }
    return NULL;
}

/* the length of a RIFF image in memory (0 if it is not one) */
static size_t riff_size(const uint8_t *p)
{
    if (memcmp(p, "RIFF", 4))
        return 0;
    uint32_t n;
    memcpy(&n, p + 4, 4);
    return n <= MAX_SOUND ? (size_t)n + 8 : 0;
}

static uint8_t *copy_bytes(const void *p, size_t n)
{
    uint8_t *b = n ? malloc(n) : NULL;
    if (b)
        memcpy(b, p, n);
    return b;
}

/* the RIFF image of the sound a call names, copied */
static uint8_t *find_sound(const void *snd, HMODULE mod, DWORD flags, size_t *size)
{
    uint8_t *d = NULL;
    *size = 0;
    if ((flags & SND_ALIAS_ID_BITS) == SND_ALIAS_ID_BITS) {
        const WCHAR *a = alias_of_id(snd);
        d = a ? read_alias(a, size) : NULL;
    } else if (flags & SND_RESOURCE_BIT) {
        uint32_t n = 0;
        const void *r = aw_find_resource(mod, u"WAVE", snd, &n);
        if (r && n >= 12 && riff_size(r) && riff_size(r) <= n)
            d = copy_bytes(r, *size = riff_size(r));
    } else if (flags & SND_MEMORY) {
        size_t n = riff_size(snd);
        if (n)
            d = copy_bytes(snd, *size = n);
    } else if (flags & SND_ALIAS) {
        d = read_alias(snd, size);
    } else if (flags & SND_FILENAME) {
        d = read_file(snd, size);
    } else {
        d = read_alias(snd, size);
        if (!d)
            d = read_file(snd, size);
    }
    if (!d && !(flags & SND_NODEFAULT))
        d = read_alias(u"SystemDefault", size);
    return d;
}

/* "fmt " and "data" chunks of a RIFF/WAVE image */
static int parse_wave(const uint8_t *d, size_t size, uint8_t fmt[64], const uint8_t **pcm, uint32_t *len)
{
    if (size < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4))
        return 0;
    int have_fmt = 0;
    *pcm = NULL;
    for (size_t o = 12; o + 8 <= size;) {
        uint32_t n;
        memcpy(&n, d + o + 4, 4);
        size_t body = o + 8, avail = size - body < n ? size - body : n;
        if (!memcmp(d + o, "fmt ", 4) && avail >= 16) {
            memset(fmt, 0, 64);
            memcpy(fmt, d + body, avail < 64 ? avail : 64);
            if (avail < 18)
                fmt[16] = fmt[17] = 0; /* PCMWAVEFORMAT: no cbSize */
            have_fmt = 1;
        } else if (!memcmp(d + o, "data", 4)) {
            *pcm = d + body;
            *len = (uint32_t)avail;
        }
        o = body + n + (n & 1);
    }
    return have_fmt && *pcm;
}

/* ---- playing -------------------------------------------------------------------------------- */
static void AWCALL wave_done(HANDLE hwo, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR p2)
{
    (void)hwo;
    (void)inst;
    (void)p1;
    (void)p2;
    if (msg == WOM_DONE_) {
        pthread_mutex_lock(&g_mu);
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
}

/* plays p (looping while asked) and ends it: TRUE when the sound played */
static BOOL play(ps *p)
{
    uint8_t fmt[64] __attribute__((aligned(8)));
    const uint8_t *pcm;
    uint32_t len = 0;
    BOOL ok = FALSE;
    HANDLE hwo = NULL;
    if (parse_wave(p->data, p->size, fmt, &pcm, &len) &&
        !__aw_winmm_waveOutOpen(&hwo, WAVE_MAPPER_, fmt, (DWORD_PTR)wave_done, 0, CALLBACK_FUNCTION_)) {
        PS_WAVEHDR h;
        memset(&h, 0, sizeof h);
        h.lpData = (char *)pcm;
        h.dwBufferLength = len;
        if (!__aw_winmm_waveOutPrepareHeader(hwo, &h, sizeof h)) {
            ok = TRUE;
            int again;
            do {
                if (__aw_winmm_waveOutWrite(hwo, &h, sizeof h)) {
                    ok = FALSE;
                    break;
                }
                pthread_mutex_lock(&g_mu);
                while (!(__atomic_load_n(&h.dwFlags, __ATOMIC_ACQUIRE) & WHDR_DONE_) && !p->stop) {
                    struct timespec ts;
                    clock_gettime(CLOCK_REALTIME, &ts);
                    ts.tv_nsec += 100 * 1000000L; /* a safety net: WOM_DONE wakes us */
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec++;
                        ts.tv_nsec -= 1000000000L;
                    }
                    pthread_cond_timedwait(&g_cv, &g_mu, &ts);
                }
                int stopped = p->stop;
                pthread_mutex_unlock(&g_mu);
                if (stopped) {
                    __aw_winmm_waveOutReset(hwo);
                    while (!(__atomic_load_n(&h.dwFlags, __ATOMIC_ACQUIRE) & WHDR_DONE_))
                        usleep(1000); /* the buffer being written completes on its own */
                }
                again = !stopped && (p->flags & (SND_LOOP | SND_ASYNC)) == (SND_LOOP | SND_ASYNC);
            } while (again);
            __aw_winmm_waveOutUnprepareHeader(hwo, &h, sizeof h);
        }
        __aw_winmm_waveOutClose(hwo);
    }
    pthread_mutex_lock(&g_mu);
    if (g_cur == p)
        g_cur = NULL;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    free(p->data);
    free(p);
    return ok;
}

static DWORD AWCALL play_thread(LPVOID arg)
{
    play(arg);
    return 0;
}

/* stops the sound playing and waits for its end; called with g_mu held */
static void stop_current(void)
{
    while (g_cur) {
        g_cur->stop = 1;
        pthread_cond_broadcast(&g_cv);
        pthread_cond_wait(&g_cv, &g_mu);
    }
}

static BOOL play_sound(const void *snd, HMODULE mod, DWORD flags)
{
    pthread_mutex_lock(&g_mu);
    if ((flags & SND_NOSTOP) && g_cur) {
        pthread_mutex_unlock(&g_mu);
        return FALSE;
    }
    stop_current();
    pthread_mutex_unlock(&g_mu);
    if (!snd || (flags & SND_PURGE))
        return TRUE;

    ps *p = calloc(1, sizeof *p);
    if (!p)
        return FALSE;
    p->flags = flags;
    p->data = find_sound(snd, mod, flags, &p->size);
    if (!p->data) {
        free(p);
        return (flags & SND_ASYNC) != 0; /* as Wine: an asynchronous call has already succeeded */
    }
    pthread_mutex_lock(&g_mu);
    stop_current(); /* another thread may have started one meanwhile */
    g_cur = p;
    pthread_mutex_unlock(&g_mu);
    if (!(flags & SND_ASYNC))
        return play(p);
    HANDLE th = aw_create_thread(play_thread, p, 0, 0, NULL);
    if (!th) {
        pthread_mutex_lock(&g_mu);
        g_cur = NULL;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
        free(p->data);
        free(p);
        return FALSE;
    }
    __aw_kernel32_CloseHandle(th);
    return TRUE;
}

API(winmm, BOOL, PlaySoundW, (const WCHAR *snd, HMODULE mod, DWORD flags)) { return play_sound(snd, mod, flags); }

/* the name as UTF-16 unless it is not a string (memory, an alias ID, a resource ID) */
static int name_is_string(const void *snd, DWORD flags)
{
    if (!snd || (flags & SND_PURGE) || (flags & SND_ALIAS_ID_BITS) == SND_ALIAS_ID_BITS)
        return 0;
    if (flags & SND_RESOURCE_BIT)
        return !IS_INTRESOURCE(snd);
    return !(flags & SND_MEMORY);
}

API(winmm, BOOL, PlaySoundA, (const char *snd, HMODULE mod, DWORD flags))
{
    if (!name_is_string(snd, flags))
        return play_sound(snd, mod, flags);
    WCHAR *w = aw_u2w(snd, -1);
    BOOL r = play_sound(w, mod, flags);
    free(w);
    return r;
}

API(winmm, BOOL, PlaySound, (const char *snd, HMODULE mod, DWORD flags)) { return __aw_winmm_PlaySoundA(snd, mod, flags); }

#define SNDPLAY_FLAGS (SND_ASYNC | SND_LOOP | SND_MEMORY | SND_NODEFAULT | SND_NOSTOP)
API(winmm, BOOL, sndPlaySoundW, (const WCHAR *snd, UINT flags)) { return play_sound(snd, NULL, flags & SNDPLAY_FLAGS); }
API(winmm, BOOL, sndPlaySoundA, (const char *snd, UINT flags)) { return __aw_winmm_PlaySoundA(snd, NULL, flags & SNDPLAY_FLAGS); }
