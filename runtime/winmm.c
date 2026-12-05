/* anywin WINMM (SuperTuxKart bring-up, worker wC): timeGetTime & co, waveOut on top of PulseAudio
 * (libpulse-simple, which PipeWire provides), waveIn without devices.
 *
 * Audio output exists only when the program is linked dynamically (libc.so, see tool/anywin.c):
 * libpulse-simple.so.0 is dlopen'ed and one worker thread per open waveOut device streams the
 * queued WAVEHDR buffers through pa_simple_write.  A static build, a missing library or a server
 * that does not answer give waveOutGetNumDevs() == 0, so callers (OpenAL Soft, SDL's winmm
 * backend) fall back cleanly and the program runs without sound.
 *
 * Callbacks: CALLBACK_FUNCTION (from the worker thread), CALLBACK_EVENT, CALLBACK_THREAD and
 * CALLBACK_WINDOW are supported for WOM_OPEN / WOM_DONE / WOM_CLOSE.  Buffer loops
 * (WHDR_BEGINLOOP / dwLoops) are not implemented: buffers play once.  waveIn: no devices. */
#include "aw.h"
#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

extern char _DYNAMIC[] __attribute__((weak));
extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);
extern BOOL WINAPI __aw_kernel32_SetEvent(HANDLE);
extern BOOL WINAPI __aw_user32_PostMessageW(HWND, UINT, WPARAM, LPARAM);
extern BOOL WINAPI __aw_user32_PostThreadMessageW(DWORD, UINT, WPARAM, LPARAM);

/* ---- MMRESULT values and flags -------------------------------------------------------- */
#define MMSYSERR_NOERROR 0
#define MMSYSERR_ERROR 1
#define MMSYSERR_BADDEVICEID 2
#define MMSYSERR_ALLOCATED 4
#define MMSYSERR_INVALHANDLE 5
#define MMSYSERR_NODRIVER 6
#define MMSYSERR_NOMEM 7
#define MMSYSERR_NOTSUPPORTED 8
#define MMSYSERR_BADERRNUM 9
#define MMSYSERR_INVALFLAG 10
#define MMSYSERR_INVALPARAM 11
#define WAVERR_BADFORMAT 32
#define WAVERR_STILLPLAYING 33
#define WAVERR_UNPREPARED 34

#define WAVE_MAPPER ((UINT)-1)
#define WAVE_FORMAT_QUERY 0x1
#define CALLBACK_TYPEMASK 0x70000
#define CALLBACK_WINDOW 0x10000
#define CALLBACK_THREAD 0x20000
#define CALLBACK_FUNCTION 0x30000
#define CALLBACK_EVENT 0x50000
#define WOM_OPEN 0x3BB
#define WOM_CLOSE 0x3BC
#define WOM_DONE 0x3BD

#define WHDR_DONE 0x1
#define WHDR_PREPARED 0x2
#define WHDR_INQUEUE 0x10

#define WAVE_FORMAT_PCM 1
#define WAVE_FORMAT_IEEE_FLOAT 3
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE

typedef struct {
    LPSTR lpData;
    DWORD dwBufferLength, dwBytesRecorded;
    DWORD_PTR dwUser;
    DWORD dwFlags, dwLoops;
    struct wavehdr_tag *lpNext;
    DWORD_PTR reserved;
} WAVEHDR;
struct wavehdr_tag; /* the C type above uses the tag only as a pointer */

typedef struct {
    WORD wFormatTag, nChannels;
    DWORD nSamplesPerSec, nAvgBytesPerSec;
    WORD nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX_;

typedef struct {
    WORD wMid, wPid;
    UINT vDriverVersion;
    WCHAR szPname[32];
    DWORD dwFormats;
    WORD wChannels, wReserved1;
    DWORD dwSupport;
} WAVEOUTCAPSW_;

#pragma pack(push, 1)
typedef struct {
    UINT wType;
    union {
        DWORD ms, sample, cb, ticks;
        struct { BYTE hour, min, sec, frame, fps, dummy, pad[2]; } smpte;
        struct { DWORD songptrpos; } midi;
    } u;
} MMTIME_;
#pragma pack(pop)

/* ======================================================================
 * timers
 * ====================================================================== */
typedef struct {
    UINT wPeriodMin, wPeriodMax;
} TIMECAPS_;

API(winmm, DWORD, timeGetTime, (void)) { return aw_tick_ms(); }

/* The timer resolution is already finer than 1 ms (the clock is CLOCK_MONOTONIC and sleeps are
 * not tick based), so a period request is granted without changing anything. */
API(winmm, UINT, timeBeginPeriod, (UINT period))
{
    return period >= 1 && period <= 1000000 ? 0 : 97 /* TIMERR_NOCANDO */;
}

API(winmm, UINT, timeEndPeriod, (UINT period))
{
    return period >= 1 && period <= 1000000 ? 0 : 97;
}

API(winmm, UINT, timeGetDevCaps, (TIMECAPS_ *tc, UINT size))
{
    if (!tc || size < sizeof *tc)
        return 11; /* MMSYSERR_INVALPARAM */
    tc->wPeriodMin = 1;
    tc->wPeriodMax = 1000000;
    return 0;
}

/* ======================================================================
 * PulseAudio (libpulse-simple) loader
 * ====================================================================== */
typedef struct pa_simple pa_simple;
typedef struct {
    int format; /* pa_sample_format_t */
    uint32_t rate;
    uint8_t channels;
} pa_sample_spec_;
typedef struct {
    uint32_t maxlength, tlength, prebuf, minreq, fragsize;
} pa_buffer_attr_;

static pa_simple *(*p_new)(const char *, const char *, int, const char *, const char *, const pa_sample_spec_ *,
                           const void *, const pa_buffer_attr_ *, int *);
static int (*p_write)(pa_simple *, const void *, size_t, int *);
static int (*p_drain)(pa_simple *, int *);
static int (*p_flush)(pa_simple *, int *);
static void (*p_free)(pa_simple *);

#define PA_SAMPLE_U8 0
#define PA_SAMPLE_S16LE 3
#define PA_SAMPLE_FLOAT32LE 5
#define PA_SAMPLE_S32LE 7
#define PA_SAMPLE_S24LE 9
#define PA_STREAM_PLAYBACK 1

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_state; /* 0 unknown, 1 audio available, -1 unavailable */

static int pa_pick_format(const WAVEFORMATEX_ *f, int *pafmt)
{
    WORD tag = f->wFormatTag;
    int bits = f->wBitsPerSample;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        if (f->cbSize < 22)
            return 0;
        const uint8_t *sub = (const uint8_t *)f + 24; /* SubFormat GUID */
        uint32_t d1 = (uint32_t)sub[0] | (uint32_t)sub[1] << 8 | (uint32_t)sub[2] << 16 | (uint32_t)sub[3] << 24;
        tag = (WORD)d1;
    }
    if (tag == WAVE_FORMAT_PCM) {
        switch (bits) {
        case 8: *pafmt = PA_SAMPLE_U8; return 1;
        case 16: *pafmt = PA_SAMPLE_S16LE; return 1;
        case 24: *pafmt = PA_SAMPLE_S24LE; return 1;
        case 32: *pafmt = PA_SAMPLE_S32LE; return 1;
        }
    } else if (tag == WAVE_FORMAT_IEEE_FLOAT && bits == 32) {
        *pafmt = PA_SAMPLE_FLOAT32LE;
        return 1;
    }
    return 0;
}

static int format_ok(const WAVEFORMATEX_ *f)
{
    int pf;
    return f->nChannels >= 1 && f->nChannels <= 32 && f->nSamplesPerSec >= 1000 && f->nSamplesPerSec <= 384000 &&
           f->nBlockAlign == f->nChannels * (f->wBitsPerSample / 8) && pa_pick_format(f, &pf);
}

static pa_simple *open_stream(const WAVEFORMATEX_ *f)
{
    int pf;
    if (!pa_pick_format(f, &pf))
        return NULL;
    pa_sample_spec_ ss = {pf, f->nSamplesPerSec, (uint8_t)f->nChannels};
    /* about 80 ms in the server: the queue the application keeps ahead is what sets the latency,
     * not pulse's default two-second buffer; no pre-buffering so an underrun resumes at once */
    pa_buffer_attr_ ba;
    ba.maxlength = (uint32_t)-1;
    ba.tlength = f->nAvgBytesPerSec / 12;
    ba.tlength -= ba.tlength % (f->nBlockAlign ? f->nBlockAlign : 1);
    if (!ba.tlength)
        ba.tlength = (uint32_t)-1;
    ba.prebuf = 0;
    ba.minreq = (uint32_t)-1;
    ba.fragsize = (uint32_t)-1;
    int err = 0;
    return p_new(NULL, "anywin", PA_STREAM_PLAYBACK, NULL, "waveOut", &ss, NULL, &ba, &err);
}

/* Loads libpulse-simple and checks that a server answers (a throw-away stream). */
static int audio_available(void)
{
    pthread_mutex_lock(&g_mu);
    if (g_state == 0) {
        g_state = -1;
        if (_DYNAMIC) {
            void *h = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_GLOBAL);
            if (h) {
                p_new = dlsym(h, "pa_simple_new");
                p_write = dlsym(h, "pa_simple_write");
                p_drain = dlsym(h, "pa_simple_drain");
                p_flush = dlsym(h, "pa_simple_flush");
                p_free = dlsym(h, "pa_simple_free");
                if (p_new && p_write && p_drain && p_flush && p_free) {
                    WAVEFORMATEX_ f = {WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0};
                    pa_simple *s = open_stream(&f);
                    if (s) {
                        p_free(s);
                        g_state = 1;
                    }
                }
            }
        }
        TRACE("winmm: audio %s\n", g_state > 0 ? "available (PulseAudio)" : "unavailable");
    }
    int ok = g_state > 0;
    pthread_mutex_unlock(&g_mu);
    return ok;
}

/* ---- the output backend for the rest of the runtime (dsound.c) ------------------------------------
 * The same libpulse-simple loader as waveOut, offered as a raw S16LE stream: nothing else dlopens a
 * sound library. aw_audio_available() is 0 in a static program and without a sound server. */
int aw_audio_available(void) { return audio_available(); }

/* an interleaved signed 16-bit stream of `rate` Hz; `tlength_frames` of it stay queued in the
 * server, no pre-buffering so an underrun resumes at once. NULL when it cannot be opened. */
void *aw_audio_open(const char *role, uint32_t rate, int channels, uint32_t tlength_frames)
{
    if (!audio_available() || rate < 1000 || channels < 1 || channels > 8)
        return NULL;
    pa_sample_spec_ ss = {PA_SAMPLE_S16LE, rate, (uint8_t)channels};
    pa_buffer_attr_ ba;
    ba.maxlength = (uint32_t)-1;
    ba.tlength = tlength_frames ? tlength_frames * (uint32_t)channels * 2 : (uint32_t)-1;
    ba.prebuf = 0;
    ba.minreq = (uint32_t)-1;
    ba.fragsize = (uint32_t)-1;
    int err = 0;
    return p_new(NULL, "anywin", PA_STREAM_PLAYBACK, NULL, role ? role : "audio", &ss, NULL, &ba, &err);
}

/* blocks while the server holds a full queue; 0 on success, -1 when the stream has failed */
int aw_audio_write(void *s, const void *data, size_t n)
{
    int err = 0;
    return s && p_write((pa_simple *)s, data, n, &err) >= 0 ? 0 : -1;
}

void aw_audio_close(void *s)
{
    if (s)
        p_free((pa_simple *)s);
}

/* ======================================================================
 * waveOut
 * ====================================================================== */
typedef void(AWCALL *WAVECB)(HANDLE, UINT, DWORD_PTR, DWORD_PTR, DWORD_PTR);

#define WO_MAGIC 0x4f57414eu
typedef struct wo {
    uint32_t magic;
    struct wo *next;
    pa_simple *pa;
    WAVEFORMATEX_ fmt;
    DWORD_PTR cb, inst;
    DWORD cbflags;
    pthread_mutex_t m;       /* queue state */
    pthread_cond_t cv;
    pthread_mutex_t iom;     /* pulse calls */
    WAVEHDR *head, *tail, *cur;
    int paused, closing, exited, io_failed;
    uint64_t bytes_done;
    uint32_t vol;            /* waveOutSetVolume: left in the low word, right in the high word */
} wo;

static wo *g_wo_list;
static uint32_t g_dev_vol = 0xFFFFFFFFu; /* waveOutSetVolume on the device (id), applied to every stream */

static wo *wo_get(HANDLE h)
{
    pthread_mutex_lock(&g_mu);
    wo *w = g_wo_list;
    while (w && (HANDLE)w != h)
        w = w->next;
    pthread_mutex_unlock(&g_mu);
    return w;
}

static void notify(wo *w, UINT msg, DWORD_PTR p1, DWORD_PTR p2)
{
    switch (w->cbflags) {
    case CALLBACK_FUNCTION:
        if (w->cb)
            ((WAVECB)w->cb)((HANDLE)w, msg, w->inst, p1, p2);
        break;
    case CALLBACK_EVENT:
        if (w->cb)
            __aw_kernel32_SetEvent((HANDLE)w->cb);
        break;
    case CALLBACK_THREAD:
        __aw_user32_PostThreadMessageW((DWORD)w->cb, msg, (WPARAM)w, (LPARAM)p1);
        break;
    case CALLBACK_WINDOW:
        __aw_user32_PostMessageW((HWND)w->cb, msg, (WPARAM)w, (LPARAM)p1);
        break;
    }
}

static void hdr_done(wo *w, WAVEHDR *h)
{
    pthread_mutex_lock(&w->m);
    h->dwFlags = (h->dwFlags & ~WHDR_INQUEUE) | WHDR_DONE;
    pthread_mutex_unlock(&w->m);
    notify(w, WOM_DONE, (DWORD_PTR)h, 0);
}

/* winmm_volume.c: scales PCM / float samples by the stream and device volumes */
void aw_wave_apply_volume(int nch, int bytes, int is_float, uint8_t *buf, size_t len, uint32_t v1, uint32_t v2);

static void apply_volume(const WAVEFORMATEX_ *f, uint8_t *buf, size_t len, uint32_t v1, uint32_t v2)
{
    WORD tag = f->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
        const uint8_t *sub = (const uint8_t *)f + 24;
        tag = (WORD)((uint32_t)sub[0] | (uint32_t)sub[1] << 8);
    }
    aw_wave_apply_volume(f->nChannels, f->wBitsPerSample / 8, tag == WAVE_FORMAT_IEEE_FLOAT, buf, len, v1, v2);
}

static DWORD AWCALL wo_thread(LPVOID arg)
{
    wo *w = arg;
    uint8_t *scaled = NULL;
    size_t scaled_cap = 0;
    for (;;) {
        pthread_mutex_lock(&w->m);
        while (!w->closing && (!w->head || w->paused))
            pthread_cond_wait(&w->cv, &w->m);
        if (!w->head || w->paused) /* closing (waveOutClose only closes an empty queue) */
            break;
        WAVEHDR *h = w->head;
        w->head = (WAVEHDR *)h->lpNext;
        if (!w->head)
            w->tail = NULL;
        h->lpNext = NULL;
        w->cur = h;
        pthread_mutex_unlock(&w->m);

        size_t len = h->dwBufferLength;
        if (w->fmt.nBlockAlign)
            len -= len % w->fmt.nBlockAlign;
        if (!w->io_failed) {
            int err = 0;
            const void *data = h->lpData;
            uint32_t sv = __atomic_load_n(&w->vol, __ATOMIC_RELAXED), dv = __atomic_load_n(&g_dev_vol, __ATOMIC_RELAXED);
            if (len && (sv != 0xFFFFFFFFu || dv != 0xFFFFFFFFu)) {
                /* the application's buffer is not ours to change: scale a copy */
                if (len > scaled_cap) {
                    free(scaled);
                    scaled = malloc(len);
                    scaled_cap = scaled ? len : 0;
                }
                if (scaled) {
                    memcpy(scaled, h->lpData, len);
                    apply_volume(&w->fmt, scaled, len, sv, dv);
                    data = scaled;
                }
            }
            pthread_mutex_lock(&w->iom);
            if (len && p_write(w->pa, data, len, &err) < 0)
                w->io_failed = 1;
            pthread_mutex_unlock(&w->iom);
        }
        if (w->io_failed && w->fmt.nAvgBytesPerSec) /* the server went away: keep real time silently */
            usleep((useconds_t)((uint64_t)len * 1000000u / w->fmt.nAvgBytesPerSec));

        pthread_mutex_lock(&w->m);
        w->bytes_done += len;
        w->cur = NULL;
        pthread_mutex_unlock(&w->m);
        hdr_done(w, h);
    }
    free(scaled);
    w->exited = 1;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->m);
    return 0;
}

API(winmm, UINT, waveOutGetNumDevs, (void)) { return audio_available() ? 1 : 0; }

API(winmm, UINT, waveOutGetDevCapsW, (UINT_PTR id, WAVEOUTCAPSW_ *caps, UINT size))
{
    if (!caps || !size)
        return MMSYSERR_INVALPARAM;
    if (!audio_available())
        return MMSYSERR_NODRIVER;
    if (id != 0 && (UINT)id != WAVE_MAPPER)
        return MMSYSERR_BADDEVICEID;
    WAVEOUTCAPSW_ c;
    memset(&c, 0, sizeof c);
    c.wMid = 0xFF;
    c.wPid = 0x01;
    c.vDriverVersion = 0x0100;
    static const char name[] = "PulseAudio (anywin)";
    for (size_t i = 0; name[i]; i++)
        c.szPname[i] = (WCHAR)(unsigned char)name[i];
    c.dwFormats = 0xFFF; /* every standard 11.025..96 kHz 8/16-bit mono/stereo format */
    c.wChannels = 2;
    c.dwSupport = 0x4 | 0x8 | 0x20; /* WAVECAPS_VOLUME | LRVOLUME | SAMPLEACCURATE */
    memcpy(caps, &c, size < sizeof c ? size : sizeof c);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutGetErrorTextW, (UINT err, WCHAR *text, UINT cch))
{
    const char *s;
    switch (err) {
    case 0: s = "No error."; break;
    case 1: s = "Unspecified error."; break;
    case 2: s = "The specified device identifier is out of range."; break;
    case 3: s = "The driver failed to enable."; break;
    case 4: s = "The specified device is already in use. Wait until it is free, and then try again."; break;
    case 5: s = "The specified device handle is invalid."; break;
    case 6: s = "There is no driver installed on your system."; break;
    case 7: s = "Not enough memory is available."; break;
    case 8: s = "This function is not supported."; break;
    case 9: s = "The error value passed in is not in range."; break;
    case 10: s = "Invalid flag."; break;
    case 11: s = "Invalid parameter."; break;
    case 32: s = "The specified format is not supported or cannot be translated."; break;
    case 33: s = "The wave header is still in use."; break;
    case 34: s = "The wave header has not been prepared."; break;
    case 35: s = "The device is synchronous."; break;
    default:
        if (text && cch)
            text[0] = 0;
        return MMSYSERR_BADERRNUM;
    }
    if (!text || !cch)
        return MMSYSERR_INVALPARAM;
    UINT i = 0;
    for (; s[i] && i + 1 < cch; i++)
        text[i] = (WCHAR)(unsigned char)s[i];
    text[i] = 0;
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutOpen,
    (HANDLE *phwo, UINT id, const WAVEFORMATEX_ *fmt, DWORD_PTR cb, DWORD_PTR inst, DWORD flags))
{
    if (!fmt)
        return MMSYSERR_INVALPARAM;
    if (!audio_available())
        return MMSYSERR_NODRIVER;
    if (id != 0 && id != WAVE_MAPPER)
        return MMSYSERR_BADDEVICEID;
    if (!format_ok(fmt))
        return WAVERR_BADFORMAT;
    if (flags & WAVE_FORMAT_QUERY)
        return MMSYSERR_NOERROR;
    if (!phwo)
        return MMSYSERR_INVALPARAM;
    DWORD cbt = flags & CALLBACK_TYPEMASK;
    if (cbt != 0 && cbt != CALLBACK_WINDOW && cbt != CALLBACK_THREAD && cbt != CALLBACK_FUNCTION && cbt != CALLBACK_EVENT)
        return MMSYSERR_INVALFLAG;
    wo *w = calloc(1, sizeof *w);
    if (!w)
        return MMSYSERR_NOMEM;
    w->magic = WO_MAGIC;
    w->vol = 0xFFFFFFFFu;
    memcpy(&w->fmt, fmt, sizeof w->fmt);
    w->cb = cb;
    w->inst = inst;
    w->cbflags = cbt;
    pthread_mutex_init(&w->m, NULL);
    pthread_mutex_init(&w->iom, NULL);
    pthread_cond_init(&w->cv, NULL);
    w->pa = open_stream(fmt);
    if (!w->pa) {
        free(w);
        return MMSYSERR_ALLOCATED;
    }
    if (!aw_create_thread(wo_thread, w, 0, 0, NULL)) {
        p_free(w->pa);
        free(w);
        return MMSYSERR_NOMEM;
    }
    pthread_mutex_lock(&g_mu);
    w->next = g_wo_list;
    g_wo_list = w;
    pthread_mutex_unlock(&g_mu);
    *phwo = w;
    notify(w, WOM_OPEN, 0, 0);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutPrepareHeader, (HANDLE hwo, WAVEHDR *h, UINT size))
{
    if (!wo_get(hwo))
        return MMSYSERR_INVALHANDLE;
    if (!h || size < sizeof(WAVEHDR) || !h->lpData)
        return MMSYSERR_INVALPARAM;
    h->dwFlags |= WHDR_PREPARED;
    h->dwFlags &= ~WHDR_DONE;
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutUnprepareHeader, (HANDLE hwo, WAVEHDR *h, UINT size))
{
    if (!wo_get(hwo))
        return MMSYSERR_INVALHANDLE;
    if (!h || size < sizeof(WAVEHDR))
        return MMSYSERR_INVALPARAM;
    if (h->dwFlags & WHDR_INQUEUE)
        return WAVERR_STILLPLAYING;
    h->dwFlags &= ~(WHDR_PREPARED | WHDR_DONE);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutWrite, (HANDLE hwo, WAVEHDR *h, UINT size))
{
    wo *w = wo_get(hwo);
    if (!w)
        return MMSYSERR_INVALHANDLE;
    if (!h || size < sizeof(WAVEHDR))
        return MMSYSERR_INVALPARAM;
    if (!(h->dwFlags & WHDR_PREPARED))
        return WAVERR_UNPREPARED;
    pthread_mutex_lock(&w->m);
    if (h->dwFlags & WHDR_INQUEUE) {
        pthread_mutex_unlock(&w->m);
        return WAVERR_STILLPLAYING;
    }
    h->dwFlags = (h->dwFlags & ~WHDR_DONE) | WHDR_INQUEUE;
    h->lpNext = NULL;
    if (w->tail)
        w->tail->lpNext = (struct wavehdr_tag *)h;
    else
        w->head = h;
    w->tail = h;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->m);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutReset, (HANDLE hwo))
{
    wo *w = wo_get(hwo);
    if (!w)
        return MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&w->m);
    WAVEHDR *q = w->head;
    w->head = w->tail = NULL;
    w->paused = 0;
    w->bytes_done = 0;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->m);
    /* every queued buffer is returned as done; the one being written (if any) completes on its own */
    while (q) {
        WAVEHDR *next = (WAVEHDR *)q->lpNext;
        q->lpNext = NULL;
        hdr_done(w, q);
        q = next;
    }
    pthread_mutex_lock(&w->iom);
    if (!w->io_failed)
        p_flush(w->pa, &(int){0});
    pthread_mutex_unlock(&w->iom);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutPause, (HANDLE hwo))
{
    wo *w = wo_get(hwo);
    if (!w)
        return MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&w->m);
    w->paused = 1;
    pthread_mutex_unlock(&w->m);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutRestart, (HANDLE hwo))
{
    wo *w = wo_get(hwo);
    if (!w)
        return MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&w->m);
    w->paused = 0;
    pthread_cond_broadcast(&w->cv);
    pthread_mutex_unlock(&w->m);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutGetPosition, (HANDLE hwo, MMTIME_ *t, UINT size))
{
    wo *w = wo_get(hwo);
    if (!w)
        return MMSYSERR_INVALHANDLE;
    if (!t || size < sizeof *t)
        return MMSYSERR_INVALPARAM;
    pthread_mutex_lock(&w->m);
    uint64_t b = w->bytes_done;
    pthread_mutex_unlock(&w->m);
    switch (t->wType) {
    case 4: /* TIME_BYTES */
        t->u.cb = (DWORD)b;
        break;
    case 1: /* TIME_MS */
        t->u.ms = w->fmt.nAvgBytesPerSec ? (DWORD)(b * 1000 / w->fmt.nAvgBytesPerSec) : 0;
        break;
    default: /* TIME_SAMPLES is the fallback for the formats we cannot express */
        t->wType = 2;
        t->u.sample = w->fmt.nBlockAlign ? (DWORD)(b / w->fmt.nBlockAlign) : 0;
        break;
    }
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutClose, (HANDLE hwo))
{
    wo *w = wo_get(hwo);
    if (!w)
        return MMSYSERR_INVALHANDLE;
    pthread_mutex_lock(&w->m);
    if (w->head || w->cur) {
        pthread_mutex_unlock(&w->m);
        return WAVERR_STILLPLAYING;
    }
    w->closing = 1;
    pthread_cond_broadcast(&w->cv);
    while (!w->exited)
        pthread_cond_wait(&w->cv, &w->m);
    pthread_mutex_unlock(&w->m);
    pthread_mutex_lock(&g_mu);
    for (wo **pp = &g_wo_list; *pp; pp = &(*pp)->next)
        if (*pp == w) {
            *pp = w->next;
            break;
        }
    pthread_mutex_unlock(&g_mu);
    if (!w->io_failed) {
        p_drain(w->pa, &(int){0});
    }
    p_free(w->pa);
    notify(w, WOM_CLOSE, 0, 0);
    w->magic = 0;
    free(w);
    return MMSYSERR_NOERROR;
}

/* ======================================================================
 * waveIn: no capture devices
 * ====================================================================== */
API(winmm, UINT, waveInGetNumDevs, (void)) { return 0; }

API(winmm, UINT, waveInGetDevCapsW, (UINT_PTR id, void *caps, UINT size))
{
    (void)id;
    (void)caps;
    (void)size;
    return MMSYSERR_BADDEVICEID;
}

API(winmm, UINT, waveInOpen, (HANDLE *phwi, UINT id, const WAVEFORMATEX_ *fmt, DWORD_PTR cb, DWORD_PTR inst, DWORD flags))
{
    (void)id;
    (void)fmt;
    (void)cb;
    (void)inst;
    (void)flags;
    if (phwi)
        *phwi = NULL;
    return MMSYSERR_BADDEVICEID;
}

#define WAVEIN_INVALID(name, args)                                                                         \
    API(winmm, UINT, name, args) { return MMSYSERR_INVALHANDLE; }
WAVEIN_INVALID(waveInClose, (HANDLE h))
WAVEIN_INVALID(waveInPrepareHeader, (HANDLE h, void *hdr, UINT size))
WAVEIN_INVALID(waveInUnprepareHeader, (HANDLE h, void *hdr, UINT size))
WAVEIN_INVALID(waveInAddBuffer, (HANDLE h, void *hdr, UINT size))
WAVEIN_INVALID(waveInReset, (HANDLE h))
WAVEIN_INVALID(waveInStart, (HANDLE h))
WAVEIN_INVALID(waveInStop, (HANDLE h))

/* ---- volume ------------------------------------------------------------------------------ */
/* hwo is a waveOut handle (that stream's volume) or a device id (the volume of every stream on the
 * device: id 0 or WAVE_MAPPER). The volume is applied to the samples before they are written. */
API(winmm, UINT, waveOutSetVolume, (HANDLE hwo, DWORD volume))
{
    wo *w = wo_get(hwo);
    if (w) {
        __atomic_store_n(&w->vol, volume, __ATOMIC_RELAXED);
        return MMSYSERR_NOERROR;
    }
    uintptr_t id = (uintptr_t)hwo;
    if (id != 0 && (UINT)id != WAVE_MAPPER)
        return id < 0x10000 ? MMSYSERR_BADDEVICEID : MMSYSERR_INVALHANDLE;
    if (!audio_available())
        return MMSYSERR_NODRIVER;
    __atomic_store_n(&g_dev_vol, volume, __ATOMIC_RELAXED);
    return MMSYSERR_NOERROR;
}

API(winmm, UINT, waveOutGetVolume, (HANDLE hwo, DWORD *volume))
{
    if (!volume)
        return MMSYSERR_INVALPARAM;
    wo *w = wo_get(hwo);
    if (w) {
        *volume = __atomic_load_n(&w->vol, __ATOMIC_RELAXED);
        return MMSYSERR_NOERROR;
    }
    uintptr_t id = (uintptr_t)hwo;
    if (id != 0 && (UINT)id != WAVE_MAPPER)
        return id < 0x10000 ? MMSYSERR_BADDEVICEID : MMSYSERR_INVALHANDLE;
    if (!audio_available())
        return MMSYSERR_NODRIVER;
    *volume = __atomic_load_n(&g_dev_vol, __ATOMIC_RELAXED);
    return MMSYSERR_NOERROR;
}

/* ---- device messages and the waveIn error text ------------------------------------------- */
API(winmm, UINT, waveOutMessage, (HANDLE hwo, UINT msg, DWORD_PTR p1, DWORD_PTR p2))
{
    (void)msg;
    (void)p1;
    (void)p2;
    if (wo_get(hwo))
        return MMSYSERR_NOTSUPPORTED; /* no DRV_* message is implemented for the PulseAudio stream */
    uintptr_t id = (uintptr_t)hwo;
    if (id == 0 || (UINT)id == WAVE_MAPPER)
        return MMSYSERR_NOTSUPPORTED;
    return id < 0x10000 ? MMSYSERR_BADDEVICEID : MMSYSERR_INVALHANDLE;
}

API(winmm, UINT, waveInMessage, (HANDLE hwi, UINT msg, DWORD_PTR p1, DWORD_PTR p2))
{
    (void)msg;
    (void)p1;
    (void)p2;
    (void)hwi;
    return MMSYSERR_NODRIVER; /* there is no capture device, so no device to ask */
}

API(winmm, UINT, waveInGetErrorTextW, (UINT err, WCHAR *text, UINT cch))
{
    return __aw_winmm_waveOutGetErrorTextW(err, text, cch);
}

/* WAVEOUTCAPSA: the same record as the wide one with a 32-byte ANSI product name. */
typedef struct {
    WORD wMid, wPid;
    UINT vDriverVersion;
    char szPname[32];
    DWORD dwFormats;
    WORD wChannels, wReserved1;
    DWORD dwSupport;
} WAVEOUTCAPSA_;

API(winmm, UINT, waveOutGetDevCapsA, (UINT_PTR id, WAVEOUTCAPSA_ *caps, UINT size))
{
    if (!caps || !size)
        return MMSYSERR_INVALPARAM;
    WAVEOUTCAPSW_ w;
    UINT rc = __aw_winmm_waveOutGetDevCapsW(id, &w, sizeof w);
    if (rc)
        return rc;
    WAVEOUTCAPSA_ a;
    memset(&a, 0, sizeof a);
    a.wMid = w.wMid;
    a.wPid = w.wPid;
    a.vDriverVersion = w.vDriverVersion;
    for (int i = 0; i < 31 && w.szPname[i]; i++)
        a.szPname[i] = (char)(w.szPname[i] < 0x80 ? w.szPname[i] : '?');
    a.dwFormats = w.dwFormats;
    a.wChannels = w.wChannels;
    a.wReserved1 = w.wReserved1;
    a.dwSupport = w.dwSupport;
    memcpy(caps, &a, size < sizeof a ? size : sizeof a);
    return MMSYSERR_NOERROR;
}

/* waveInGetNumDevs() is 0, so the ANSI form reports the same bad device id as the wide one. */
API(winmm, UINT, waveInGetDevCapsA, (UINT_PTR id, void *caps, UINT size))
{
    (void)id;
    (void)caps;
    (void)size;
    return MMSYSERR_BADDEVICEID;
}
