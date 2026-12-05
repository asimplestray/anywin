/* anywin DirectSound (dsound.dll): IDirectSound8, IDirectSoundBuffer8 (primary and secondary),
 * IDirectSoundNotify, IDirectSound3DBuffer and IDirectSound3DListener, as software buffers.
 *
 * One device has one mixer thread that runs only while a buffer plays. Every 10 ms it mixes all playing
 * buffers (format conversion, linear resampling to the primary format's rate, volume in hundredths of a
 * dB, pan, the 3D listener's distance attenuation and pan) into S16 stereo and hands it to the output.
 * The output is the winmm.c backend (libpulse-simple, aw_audio_open): the program is dynamic and a sound
 * server answers, or there is none. With no device, which includes every static program, the device,
 * its buffers, cursors and notifications still work and the mixer runs at the same pace, silently:
 * a game that waits on a play cursor or a notification event keeps running.
 *
 * Cursors follow the mixer's consumption. A buffer's play position moves by the source frames the
 * mixer consumed (frequency / output rate per output frame), so it advances in real time and never
 * jumps. The write cursor is one mixer period (10 ms) ahead of the mixer, the play cursor is behind it
 * by the audio already handed to the output (zero without a device). Notifications fire when the mixer
 * passes the offset, a buffer that has been mixed may be refilled. The data of a duplicated buffer is
 * shared, as DirectSound shares it.
 *
 * IKsPropertySet (EAX) is not offered: a QueryInterface for it fails with E_NOINTERFACE and EAX
 * wrappers fall back to plain DirectSound. Capture has no device (DSERR_NODRIVER), effects (SetFX) are
 * not supported, and a secondary buffer is always in software (no hardware voices are reported).
 *
 * The objects are COM objects with the interface's own calling convention (stdcall on x86). Every
 * interface of a buffer is a small {vtable, buffer} record; all share the buffer's reference count.
 * The device's buffers hold a reference on the device. All state of a device is under one mutex. */
#include "aw.h"
#include <pthread.h>
#include <time.h>
#include <math.h>

#define S_OK 0
#define E_NOINTERFACE ((HRESULT)0x80004002u)
#define E_POINTER ((HRESULT)0x80004003u)
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000Eu)
#define CLASS_E_NOAGGREGATION ((HRESULT)0x80040110u)
#define CLASS_E_CLASSNOTAVAILABLE ((HRESULT)0x80040111u)
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154u)
#define CLSCTX_INPROC_SERVER 0x1
#define CLSCTX_INPROC_HANDLER 0x2

#define DS_OK 0
#define DSERR_CONTROLUNAVAIL ((HRESULT)0x8878001Eu)
#define DSERR_INVALIDCALL ((HRESULT)0x88780032u)
#define DSERR_PRIOLEVELNEEDED ((HRESULT)0x88780046u)
#define DSERR_BADFORMAT ((HRESULT)0x88780064u)
#define DSERR_UNSUPPORTED ((HRESULT)0x80004001u)
#define DSERR_NODRIVER ((HRESULT)0x88780078u)
#define DSERR_ALREADYINITIALIZED ((HRESULT)0x88780082u)
#define DSERR_UNINITIALIZED ((HRESULT)0x887800AAu)
#define DSERR_NOINTERFACE E_NOINTERFACE
#define DSERR_NOAGGREGATION CLASS_E_NOAGGREGATION
#define DSERR_INVALIDPARAM E_INVALIDARG
#define DSERR_OUTOFMEMORY E_OUTOFMEMORY

#define DSSCL_NORMAL 1
#define DSSCL_PRIORITY 2
#define DSSCL_EXCLUSIVE 3
#define DSSCL_WRITEPRIMARY 4

#define DSBCAPS_PRIMARYBUFFER 0x1
#define DSBCAPS_LOCHARDWARE 0x4
#define DSBCAPS_LOCSOFTWARE 0x8
#define DSBCAPS_CTRL3D 0x10
#define DSBCAPS_CTRLFREQUENCY 0x20
#define DSBCAPS_CTRLPAN 0x40
#define DSBCAPS_CTRLVOLUME 0x80
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x100
#define DSBCAPS_CTRLFX 0x200
#define DSBCAPS_MUTE3DATMAXDISTANCE 0x20000

#define DSBPLAY_LOOPING 0x1
#define DSBPLAY_LOCDEFER 0x10
#define DSBSTATUS_PLAYING 0x1
#define DSBSTATUS_LOOPING 0x4
#define DSBSTATUS_LOCSOFTWARE 0x10
#define DSBLOCK_FROMWRITECURSOR 0x1
#define DSBLOCK_ENTIREBUFFER 0x2
#define DSBFREQUENCY_MIN 100
#define DSBFREQUENCY_MAX 200000
#define DSBPN_OFFSETSTOP 0xFFFFFFFFu
#define DSBSIZE_MIN 4
#define DSBSIZE_MAX 0x0FFFFFFFu
#define DSBVOLUME_MIN (-10000)
#define DSBPAN_RIGHT 10000

#define DS3DMODE_NORMAL 0
#define DS3DMODE_HEADRELATIVE 1
#define DS3DMODE_DISABLE 2
#define DS3D_DEFERRED 1
#define DSSPEAKER_STEREO 3

#define DSCAPS_PRIMARYMONO 0x1
#define DSCAPS_PRIMARYSTEREO 0x2
#define DSCAPS_PRIMARY8BIT 0x4
#define DSCAPS_PRIMARY16BIT 0x8
#define DSCAPS_CONTINUOUSRATE 0x10
#define DSCAPS_EMULDRIVER 0x20
#define DSCAPS_CERTIFIED 0x40
#define DSCAPS_SECONDARYMONO 0x100
#define DSCAPS_SECONDARYSTEREO 0x200
#define DSCAPS_SECONDARY8BIT 0x400
#define DSCAPS_SECONDARY16BIT 0x800

#define WAVE_FORMAT_PCM 0x0001
#define WAVE_FORMAT_IEEE_FLOAT 0x0003
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE

#define MIX_PERIOD_MS 10
#define DEFAULT_RATE 44100
#define IDLE_CLOSE_NS (5ull * 1000000000ull) /* the output stream is closed after this long without a buffer playing */

typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } GUID_S;

#pragma pack(push, 1)
typedef struct {
    WORD wFormatTag, nChannels;
    DWORD nSamplesPerSec, nAvgBytesPerSec;
    WORD nBlockAlign, wBitsPerSample, cbSize;
} WAVEFORMATEX_;
typedef struct {
    WAVEFORMATEX_ Format;
    WORD wValidBitsPerSample;
    DWORD dwChannelMask;
    GUID_S SubFormat;
} WAVEFORMATEXTENSIBLE_;
#pragma pack(pop)

typedef struct { float x, y, z; } V3;
typedef struct {
    DWORD dwSize;
    V3 vPosition, vVelocity;
    DWORD dwInsideConeAngle, dwOutsideConeAngle;
    V3 vConeOrientation;
    LONG lConeOutsideVolume;
    float flMinDistance, flMaxDistance;
    DWORD dwMode;
} DS3DBUFFER_;
typedef struct {
    DWORD dwSize;
    V3 vPosition, vVelocity, vOrientFront, vOrientTop;
    float flDistanceFactor, flRolloffFactor, flDopplerFactor;
} DS3DLISTENER_;

typedef struct {
    DWORD dwSize, dwFlags, dwBufferBytes, dwReserved;
    WAVEFORMATEX_ *lpwfxFormat;
    GUID_S guid3DAlgorithm;
} DSBUFFERDESC_;
#define DSBUFFERDESC_V1_SIZE offsetof(DSBUFFERDESC_, guid3DAlgorithm)
_Static_assert(sizeof(DS3DBUFFER_) == 64 && sizeof(DS3DLISTENER_) == 64, "DS3D structure sizes");
_Static_assert(sizeof(DSBUFFERDESC_) == (AW_X86 ? 36 : 40), "DSBUFFERDESC size");

typedef struct { DWORD dwSize, dwFlags, dwBufferBytes, dwUnlockTransferRate, dwPlayCpuOverhead; } DSBCAPS_;
typedef struct { DWORD dwOffset; HANDLE hEventNotify; } DSBPOSITIONNOTIFY_;

static const GUID_S IID_IUnknown_ = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S IID_IClassFactory_ = {0x00000001, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S CLSID_DirectSound_ = {0x47D4D946, 0x62E8, 0x11CF, {0x93, 0xBC, 0x44, 0x45, 0x53, 0x54, 0, 0}};
static const GUID_S CLSID_DirectSound8_ = {0x3901CC3F, 0x84B5, 0x4FA4, {0xBA, 0x35, 0xAA, 0x81, 0x72, 0xB8, 0xA0, 0x9B}};
static const GUID_S IID_IDirectSound_ = {0x279AFA83, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID_S IID_IDirectSound8_ = {0xC50A7E93, 0xF395, 0x4834, {0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66}};
static const GUID_S IID_IDirectSoundBuffer_ = {0x279AFA85, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID_S IID_IDirectSoundBuffer8_ = {0x6825A449, 0x7524, 0x4D82, {0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E}};
static const GUID_S IID_IDirectSound3DListener_ = {0x279AFA84, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID_S IID_IDirectSound3DBuffer_ = {0x279AFA86, 0x4981, 0x11CE, {0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60}};
static const GUID_S IID_IDirectSoundNotify_ = {0xB0210783, 0x89CD, 0x11D0, {0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16}};
static const GUID_S DSDEVID_DefaultPlayback_ = {0xDEF00000, 0x9C6D, 0x47ED, {0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03}};
static const GUID_S DSDEVID_DefaultVoicePlayback_ = {0xDEF00002, 0x9C6D, 0x47ED, {0xAA, 0xF1, 0x4D, 0xDA, 0x8F, 0x2B, 0x5C, 0x03}};
/* the one playback device: what enumeration reports and GetDeviceID maps the defaults to */
static const GUID_S g_device_guid = {0x6E9C1F20, 0x3A5B, 0x4E7D, {0x9B, 0x21, 0x41, 0x4E, 0x59, 0x57, 0x49, 0x4E}};

static int guid_eq(const GUID_S *a, const GUID_S *b) { return a && b && !memcmp(a, b, sizeof *a); }

extern BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);
extern BOOL WINAPI __aw_kernel32_CloseHandle(HANDLE h);
extern HANDLE aw_create_thread(THREADPROC proc, void *arg, size_t stack, DWORD flags, DWORD *tid);
/* winmm.c: the audio output shared with waveOut */
extern int aw_audio_available(void);
extern void *aw_audio_open(const char *role, uint32_t rate, int channels, uint32_t tlength_frames);
extern int aw_audio_write(void *s, const void *data, size_t n);
extern void aw_audio_close(void *s);

static LONG ref_inc(LONG *r) { return __atomic_add_fetch(r, 1, __ATOMIC_ACQ_REL); }
static LONG ref_dec(LONG *r) { return __atomic_sub_fetch(r, 1, __ATOMIC_ACQ_REL); }

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* ======================================================================
 * objects
 * ====================================================================== */
typedef struct DSD DSD;
typedef struct DSB DSB;

typedef struct { const void *vtbl; DSB *b; } IFACE; /* one interface of a buffer */

typedef struct {
    LONG refs; /* buffers sharing the bytes (DuplicateSoundBuffer) */
    uint32_t size;
    uint8_t pad[8];
    uint8_t bytes[];
} bufdata;

struct DSB {
    IFACE ibuf, i3d, inotify, ilistener; /* ibuf first: the IDirectSoundBuffer pointer is the DSB */
    LONG refs;
    DSD *dev;
    DSB *next;
    int primary;
    DWORD flags;
    bufdata *data;
    uint32_t size, block, nframes;
    uint8_t fmt[sizeof(WAVEFORMATEXTENSIBLE_)]; /* the format as GetFormat returns it */
    uint32_t fmt_len;
    int ch, bits, isfloat;
    uint32_t rate;  /* the format's rate */
    uint32_t freq;  /* current rate (SetFrequency) */
    LONG vol, pan;
    int playing, looping;
    double pos;     /* play position in source frames: what the mixer has consumed */
    double played;  /* source frames consumed since Play */
    DSBPOSITIONNOTIFY_ *notify;
    uint32_t nnotify;
    DS3DBUFFER_ p3d, p3d_pending;
    int p3d_has_pending;
};

struct DSD {
    const void *vtbl; /* IDirectSound8 */
    LONG refs;        /* the device interface plus one for every live buffer */
    int initialized;
    pthread_mutex_t mu;
    pthread_cond_t cv;      /* wakes the mixer (monotonic clock) */
    pthread_cond_t exit_cv; /* the mixer has ended */
    DSB *bufs;              /* secondary buffers */
    DSB *prim;              /* the primary buffer, once created; freed with the device */
    DWORD coop;
    DWORD speaker;
    uint32_t out_rate;
    int closing, thread_started, thread_exited;
    uint32_t lead;          /* output frames mixed but not yet audible */
    DS3DLISTENER_ lis, lis_pending;
    int lis_has_pending;
};

/* ---- WAVEFORMATEX ----------------------------------------------------------------------------- */
/* Validates a format a buffer can play and fills the buffer's format fields. */
static int parse_format(DSB *b, const WAVEFORMATEX_ *f)
{
    if (!f || f->nChannels < 1 || f->nChannels > 8 || f->nSamplesPerSec < 1 || f->nSamplesPerSec > 400000 ||
        !f->wBitsPerSample || f->wBitsPerSample % 8 || f->wBitsPerSample > 32)
        return 0;
    WORD tag = f->wFormatTag;
    size_t len = sizeof(WAVEFORMATEX_);
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE_ *x = (const WAVEFORMATEXTENSIBLE_ *)f;
        if (f->cbSize < sizeof *x - sizeof x->Format || x->SubFormat.d1 > 0xFFFF ||
            x->SubFormat.d2 != 0 || x->SubFormat.d3 != 0x10)
            return 0;
        tag = (WORD)x->SubFormat.d1;
        len = sizeof *x;
    }
    int isfloat = 0;
    if (tag == WAVE_FORMAT_IEEE_FLOAT && f->wBitsPerSample == 32)
        isfloat = 1;
    else if (tag != WAVE_FORMAT_PCM)
        return 0;
    uint32_t block = (uint32_t)f->nChannels * (f->wBitsPerSample / 8);
    memset(b->fmt, 0, sizeof b->fmt);
    memcpy(b->fmt, f, len);
    WAVEFORMATEX_ *s = (WAVEFORMATEX_ *)b->fmt;
    s->nBlockAlign = (WORD)block; /* DirectSound derives it, whatever the caller wrote */
    s->nAvgBytesPerSec = f->nSamplesPerSec * block;
    if (tag == WAVE_FORMAT_PCM)
        s->cbSize = 0;
    b->fmt_len = (uint32_t)len;
    b->ch = f->nChannels;
    b->bits = f->wBitsPerSample;
    b->isfloat = isfloat;
    b->block = block;
    b->rate = b->freq = f->nSamplesPerSec;
    return 1;
}

static bufdata *data_new(uint32_t size, int bits)
{
    bufdata *d = calloc(1, sizeof(bufdata) + size);
    if (!d)
        return NULL;
    d->refs = 1;
    d->size = size;
    if (bits == 8)
        memset(d->bytes, 0x80, size); /* silence of unsigned 8-bit */
    return d;
}

static void data_release(bufdata *d)
{
    if (d && !ref_dec(&d->refs))
        free(d);
}

/* ======================================================================
 * mixing
 * ====================================================================== */
static float db_gain(LONG hundredths)
{
    if (hundredths <= DSBVOLUME_MIN)
        return 0.0f;
    if (hundredths >= 0)
        return 1.0f;
    return powf(10.0f, (float)hundredths / 2000.0f);
}

static void pan_gains(LONG pan, float *l, float *r)
{
    *l = *r = 1.0f;
    if (pan > 0)
        *l = db_gain(-pan);
    else if (pan < 0)
        *r = db_gain(pan);
}

/* the 3D listener's effect on a buffer: distance attenuation (inverse distance rolloff between the
 * minimum and the maximum distance, no further attenuation past it) and pan from the direction */
static void apply_3d(const DSD *d, const DSB *b, float *gl, float *gr)
{
    const DS3DBUFFER_ *p = &b->p3d;
    const DS3DLISTENER_ *L = &d->lis;
    if (p->dwMode == DS3DMODE_DISABLE)
        return;
    V3 rel = p->vPosition;
    V3 right = {1, 0, 0};
    if (p->dwMode != DS3DMODE_HEADRELATIVE) {
        rel.x -= L->vPosition.x;
        rel.y -= L->vPosition.y;
        rel.z -= L->vPosition.z;
        right.x = L->vOrientTop.y * L->vOrientFront.z - L->vOrientTop.z * L->vOrientFront.y;
        right.y = L->vOrientTop.z * L->vOrientFront.x - L->vOrientTop.x * L->vOrientFront.z;
        right.z = L->vOrientTop.x * L->vOrientFront.y - L->vOrientTop.y * L->vOrientFront.x;
        float rl = sqrtf(right.x * right.x + right.y * right.y + right.z * right.z);
        if (rl > 1e-6f) {
            right.x /= rl;
            right.y /= rl;
            right.z /= rl;
        } else {
            right = (V3){1, 0, 0};
        }
    }
    float dist = sqrtf(rel.x * rel.x + rel.y * rel.y + rel.z * rel.z);
    float mn = p->flMinDistance > 0 ? p->flMinDistance : 1.0f;
    float g = 1.0f;
    if (dist > p->flMaxDistance) {
        if (b->flags & DSBCAPS_MUTE3DATMAXDISTANCE)
            g = 0.0f;
        dist = p->flMaxDistance;
    }
    if (g > 0.0f && dist > mn)
        g = mn / (mn + L->flRolloffFactor * (dist - mn));
    float pan = 0.0f;
    if (dist > 1e-6f)
        pan = (rel.x * right.x + rel.y * right.y + rel.z * right.z) / sqrtf(rel.x * rel.x + rel.y * rel.y + rel.z * rel.z);
    *gl *= g;
    *gr *= g;
    if (pan > 0.0f)
        *gl *= sqrtf(1.0f - pan);
    else if (pan < 0.0f)
        *gr *= sqrtf(1.0f + pan);
}

static void buffer_gains(const DSD *d, const DSB *b, float *gl, float *gr)
{
    *gl = *gr = 1.0f;
    if (b->primary)
        return; /* the primary's volume and pan are the master, applied after the mix */
    float v = db_gain(b->vol), pl, pr;
    pan_gains(b->pan, &pl, &pr);
    *gl = v * pl;
    *gr = v * pr;
    if (b->flags & DSBCAPS_CTRL3D)
        apply_3d(d, b, gl, gr);
}

static inline float sample_at(const DSB *b, const uint8_t *p)
{
    switch (b->bits) {
    case 8: return ((int)p[0] - 128) * (1.0f / 128.0f);
    case 16: { int16_t v; memcpy(&v, p, 2); return v * (1.0f / 32768.0f); }
    case 24: { int32_t v = (int32_t)(p[0] | p[1] << 8 | (int8_t)p[2] << 16); return v * (1.0f / 8388608.0f); }
    default:
        if (b->isfloat) { float f; memcpy(&f, p, 4); return f; }
        { int32_t v; memcpy(&v, p, 4); return v * (1.0f / 2147483648.0f); }
    }
}

/* one frame as left/right: a mono buffer feeds both, more than two channels play the first two */
static inline void fetch_frame(const DSB *b, uint32_t idx, float *l, float *r)
{
    const uint8_t *p = b->data->bytes + (size_t)idx * b->block;
    *l = sample_at(b, p);
    *r = b->ch > 1 ? sample_at(b, p + b->bits / 8) : *l;
}

static void fire_range(DSB *b, uint32_t from, uint32_t to)
{
    for (uint32_t i = 0; i < b->nnotify; i++) {
        DWORD o = b->notify[i].dwOffset;
        if (o != DSBPN_OFFSETSTOP && o >= from && o < to && b->notify[i].hEventNotify)
            __aw_kernel32_SetEvent(b->notify[i].hEventNotify);
    }
}

static void fire_stop(DSB *b)
{
    for (uint32_t i = 0; i < b->nnotify; i++)
        if (b->notify[i].dwOffset == DSBPN_OFFSETSTOP && b->notify[i].hEventNotify)
            __aw_kernel32_SetEvent(b->notify[i].hEventNotify);
}

/* mixes `frames` output frames of one playing buffer into acc (interleaved float stereo) and advances it */
static void mix_buffer(const DSD *d, DSB *b, float *acc, uint32_t frames, uint32_t out_rate)
{
    float gl, gr;
    buffer_gains(d, b, &gl, &gr);
    double step = (double)b->freq / out_rate;
    uint32_t nfr = b->nframes;
    double p0 = b->pos;
    int wrapped = 0, ended = 0;
    for (uint32_t i = 0; i < frames; i++) {
        uint32_t i0 = (uint32_t)b->pos;
        if (i0 >= nfr)
            i0 = nfr - 1;
        uint32_t i1 = i0 + 1;
        if (i1 >= nfr)
            i1 = b->looping ? 0 : i0;
        float l0, r0, l1, r1;
        fetch_frame(b, i0, &l0, &r0);
        fetch_frame(b, i1, &l1, &r1);
        float f = (float)(b->pos - (double)i0);
        acc[2 * i] += (l0 + (l1 - l0) * f) * gl;
        acc[2 * i + 1] += (r0 + (r1 - r0) * f) * gr;
        b->pos += step;
        b->played += step;
        if (b->pos >= nfr) {
            if (b->looping) {
                while (b->pos >= nfr)
                    b->pos -= nfr;
                wrapped = 1;
            } else {
                b->pos = 0;
                b->playing = 0;
                ended = 1;
                break;
            }
        }
    }
    uint32_t from = (uint32_t)p0 * b->block, to = (uint32_t)b->pos * b->block;
    if (ended) {
        fire_range(b, from, b->size);
        fire_stop(b);
    } else if (wrapped) {
        fire_range(b, from, b->size);
        fire_range(b, 0, to);
    } else {
        fire_range(b, from, to);
    }
}

static int any_playing(const DSD *d)
{
    if (d->prim && d->prim->playing && d->coop == DSSCL_WRITEPRIMARY && d->prim->data)
        return 1;
    for (const DSB *b = d->bufs; b; b = b->next)
        if (b->playing)
            return 1;
    return 0;
}

static uint32_t period_frames(uint32_t rate) { return rate * MIX_PERIOD_MS / 1000; }

/* absolute-time wait on the device's condition; the caller holds the mutex */
static void wait_until(DSD *d, uint64_t deadline_ns)
{
    struct timespec t = {(time_t)(deadline_ns / 1000000000ull), (long)(deadline_ns % 1000000000ull)};
    pthread_cond_timedwait(&d->cv, &d->mu, &t);
}

static DWORD WINAPI mixer_main(void *arg)
{
    DSD *d = arg;
    float *acc = NULL;
    int16_t *pcm = NULL;
    size_t cap = 0;
    void *stream = NULL;
    uint32_t stream_rate = 0;
    int running = 0;
    uint64_t next = 0, start = 0, mixed = 0, idle_since = now_ns();
    const uint64_t period_ns = (uint64_t)MIX_PERIOD_MS * 1000000ull;

    pthread_mutex_lock(&d->mu);
    while (!d->closing) {
        if (!any_playing(d)) {
            running = 0;
            d->lead = 0;
            if (stream) {
                uint64_t now = now_ns();
                if (now - idle_since >= IDLE_CLOSE_NS) {
                    void *s = stream;
                    stream = NULL;
                    pthread_mutex_unlock(&d->mu);
                    aw_audio_close(s);
                    pthread_mutex_lock(&d->mu);
                    continue;
                }
                wait_until(d, idle_since + IDLE_CLOSE_NS);
            } else {
                pthread_cond_wait(&d->cv, &d->mu);
            }
            continue;
        }
        uint32_t rate = d->out_rate;
        if (!running || (stream && stream_rate != rate)) {
            void *old = NULL;
            if (stream && stream_rate != rate) { /* the primary format changed: a new stream; an idle one is reused */
                old = stream;
                stream = NULL;
            }
            pthread_mutex_unlock(&d->mu);
            aw_audio_close(old);
            if (!stream && aw_audio_available())
                stream = aw_audio_open("DirectSound", rate, 2, rate / 16);
            stream_rate = rate;
            pthread_mutex_lock(&d->mu);
            running = 1;
            start = next = now_ns();
            if (stream) /* four periods of lead, so scheduling jitter does not underrun the server */
                next -= 3 * period_ns;
            mixed = 0;
            continue;
        }
        uint32_t frames = period_frames(rate);
        if (cap < frames) {
            free(acc);
            free(pcm);
            cap = frames;
            acc = malloc(cap * 2 * sizeof *acc);
            pcm = malloc(cap * 2 * sizeof *pcm);
            if (!acc || !pcm)
                break;
        }
        memset(acc, 0, (size_t)frames * 2 * sizeof *acc);
        for (DSB *b = d->bufs; b; b = b->next)
            if (b->playing)
                mix_buffer(d, b, acc, frames, rate);
        if (d->prim && d->prim->playing && d->coop == DSSCL_WRITEPRIMARY && d->prim->data)
            mix_buffer(d, d->prim, acc, frames, rate);
        float ml, mr;
        if (d->prim) {
            float v = db_gain(d->prim->vol);
            pan_gains(d->prim->pan, &ml, &mr);
            ml *= v;
            mr *= v;
        } else {
            ml = mr = 1.0f;
        }
        for (uint32_t i = 0; i < frames; i++) {
            float l = acc[2 * i] * ml, r = acc[2 * i + 1] * mr;
            l = l > 1.0f ? 1.0f : l < -1.0f ? -1.0f : l;
            r = r > 1.0f ? 1.0f : r < -1.0f ? -1.0f : r;
            pcm[2 * i] = (int16_t)lrintf(l * 32767.0f);
            pcm[2 * i + 1] = (int16_t)lrintf(r * 32767.0f);
        }
        mixed += frames;
        uint64_t now = now_ns();
        uint64_t elapsed = (now - start) * rate / 1000000000ull;
        d->lead = mixed > elapsed ? (uint32_t)(mixed - elapsed) : 0;
        if (d->lead > rate / 5)
            d->lead = rate / 5;
        void *st = stream;
        idle_since = now;
        pthread_mutex_unlock(&d->mu);
        int failed = st && aw_audio_write(st, pcm, (size_t)frames * 4) < 0;
        if (failed)
            aw_audio_close(st);
        pthread_mutex_lock(&d->mu);
        if (failed && stream == st)
            stream = NULL; /* the sound server went away: carry on silently */
        next += period_ns;
        now = now_ns();
        if (now > next + 20 * period_ns)
            next = now; /* far behind (suspended): resume, do not mix a burst of catch-up */
        while (!d->closing && now_ns() < next && any_playing(d))
            wait_until(d, next);
    }
    pthread_mutex_unlock(&d->mu);
    aw_audio_close(stream);
    free(acc);
    free(pcm);
    pthread_mutex_lock(&d->mu);
    d->thread_exited = 1;
    pthread_cond_broadcast(&d->exit_cv);
    pthread_mutex_unlock(&d->mu);
    return 0;
}

/* starts the mixer on the first Play; the caller holds the mutex */
static void ensure_mixer(DSD *d)
{
    if (!d->thread_started) {
        HANDLE h = aw_create_thread(mixer_main, d, 0, 0, NULL);
        if (h) {
            d->thread_started = 1;
            __aw_kernel32_CloseHandle(h);
        } else {
            TRACE("dsound: mixer thread not started\n");
        }
    }
    pthread_cond_broadcast(&d->cv);
}

/* ======================================================================
 * device
 * ====================================================================== */
static void dev_destroy(DSD *d)
{
    pthread_mutex_lock(&d->mu);
    d->closing = 1;
    pthread_cond_broadcast(&d->cv);
    while (d->thread_started && !d->thread_exited)
        pthread_cond_wait(&d->exit_cv, &d->mu);
    pthread_mutex_unlock(&d->mu);
    if (d->prim) {
        data_release(d->prim->data);
        free(d->prim->notify);
        free(d->prim);
    }
    pthread_mutex_destroy(&d->mu);
    pthread_cond_destroy(&d->cv);
    pthread_cond_destroy(&d->exit_cv);
    free(d);
}

static void dev_release(DSD *d)
{
    if (!ref_dec(&d->refs))
        dev_destroy(d);
}

static const void *const ds_vtbl[];
static const void *const buf_vtbl[], *const n3d_vtbl[], *const notify_vtbl[], *const lis_vtbl[];

static void listener_defaults(DS3DLISTENER_ *l)
{
    memset(l, 0, sizeof *l);
    l->dwSize = sizeof *l;
    l->vOrientFront = (V3){0, 0, 1};
    l->vOrientTop = (V3){0, 1, 0};
    l->flDistanceFactor = 1.0f;
    l->flRolloffFactor = 1.0f;
    l->flDopplerFactor = 1.0f;
}

static DSD *dev_new(int initialized)
{
    DSD *d = calloc(1, sizeof *d);
    if (!d)
        return NULL;
    d->vtbl = ds_vtbl;
    d->refs = 1;
    d->initialized = initialized;
    d->coop = DSSCL_NORMAL;
    d->speaker = DSSPEAKER_STEREO;
    d->out_rate = DEFAULT_RATE;
    pthread_mutex_init(&d->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&d->cv, &ca);
    pthread_cond_init(&d->exit_cv, &ca);
    pthread_condattr_destroy(&ca);
    listener_defaults(&d->lis);
    listener_defaults(&d->lis_pending);
    return d;
}

/* ---- buffers --------------------------------------------------------------------------------- */
static void buf_init_ifaces(DSB *b)
{
    b->ibuf = (IFACE){buf_vtbl, b};
    b->i3d = (IFACE){n3d_vtbl, b};
    b->inotify = (IFACE){notify_vtbl, b};
    b->ilistener = (IFACE){lis_vtbl, b};
}

static void p3d_defaults(DS3DBUFFER_ *p)
{
    memset(p, 0, sizeof *p);
    p->dwSize = sizeof *p;
    p->dwInsideConeAngle = p->dwOutsideConeAngle = 360;
    p->vConeOrientation = (V3){0, 0, 1};
    p->flMinDistance = 1.0f;
    p->flMaxDistance = 1000000000.0f;
    p->dwMode = DS3DMODE_NORMAL;
}

static DSB *buf_new(DSD *d, DWORD flags)
{
    DSB *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->dev = d;
    b->flags = flags;
    b->refs = 1;
    b->primary = (flags & DSBCAPS_PRIMARYBUFFER) != 0;
    buf_init_ifaces(b);
    p3d_defaults(&b->p3d);
    p3d_defaults(&b->p3d_pending);
    return b;
}

/* a reference on a buffer is a reference on its device too, except for the primary, which the device
 * itself keeps (its last Release leaves it in place until the device ends) */
static ULONG buf_addref(DSB *b)
{
    ref_inc(&b->dev->refs);
    return (ULONG)ref_inc(&b->refs);
}

static void buf_destroy(DSB *b)
{
    DSD *d = b->dev;
    pthread_mutex_lock(&d->mu);
    for (DSB **pp = &d->bufs; *pp; pp = &(*pp)->next)
        if (*pp == b) {
            *pp = b->next;
            break;
        }
    pthread_mutex_unlock(&d->mu);
    data_release(b->data);
    free(b->notify);
    free(b);
}

static ULONG buf_release(DSB *b)
{
    DSD *d = b->dev;
    LONG r = ref_dec(&b->refs);
    if (!r) {
        if (b->primary) {
            pthread_mutex_lock(&d->mu);
            b->playing = 0; /* kept by the device; recreated on request with its state */
            pthread_mutex_unlock(&d->mu);
        } else {
            buf_destroy(b);
        }
    }
    dev_release(d);
    return (ULONG)r;
}

/* the play and write cursors in bytes; the caller holds the device mutex */
static void positions(const DSB *b, uint32_t *play, uint32_t *write)
{
    uint32_t pos = (uint32_t)b->pos;
    uint32_t p = pos, w = pos;
    if (b->playing && b->nframes) {
        double step = (double)b->freq / (b->dev->out_rate ? b->dev->out_rate : DEFAULT_RATE);
        double lag = b->dev->lead * step;
        if (lag > b->played)
            lag = b->played;
        double pp = b->pos - lag;
        if (pp < 0)
            pp += b->nframes;
        p = (uint32_t)pp;
        w = (pos + (uint32_t)((double)b->freq * MIX_PERIOD_MS / 1000.0) + 1) % b->nframes;
    }
    *play = p * b->block;
    *write = w * b->block;
}

/* ---- IDirectSoundBuffer(8) -------------------------------------------------------------------- */
static HRESULT WINAPI buf_QueryInterface(IFACE *This, const GUID_S *iid, void **out)
{
    DSB *b = This->b;
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!iid)
        return E_INVALIDARG;
    void *r = NULL;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IDirectSoundBuffer_) || guid_eq(iid, &IID_IDirectSoundBuffer8_))
        r = &b->ibuf;
    else if (guid_eq(iid, &IID_IDirectSound3DBuffer_) && !b->primary && (b->flags & DSBCAPS_CTRL3D))
        r = &b->i3d;
    else if (guid_eq(iid, &IID_IDirectSound3DListener_) && b->primary && (b->flags & DSBCAPS_CTRL3D))
        r = &b->ilistener;
    else if (guid_eq(iid, &IID_IDirectSoundNotify_) && !b->primary && (b->flags & DSBCAPS_CTRLPOSITIONNOTIFY))
        r = &b->inotify;
    if (!r) {
        TRACE("dsound: buffer QueryInterface %08x -> E_NOINTERFACE\n", iid->d1); /* IKsPropertySet, IDirectSoundFXxxx... */
        return E_NOINTERFACE;
    }
    buf_addref(b);
    *out = r;
    return S_OK;
}
static ULONG WINAPI buf_AddRef(IFACE *This) { return buf_addref(This->b); }
static ULONG WINAPI buf_Release(IFACE *This) { return buf_release(This->b); }

static HRESULT WINAPI buf_GetCaps(IFACE *This, DSBCAPS_ *caps)
{
    DSB *b = This->b;
    if (!caps || caps->dwSize < sizeof *caps)
        return E_INVALIDARG;
    caps->dwFlags = (b->flags & ~(DSBCAPS_LOCHARDWARE)) | DSBCAPS_LOCSOFTWARE;
    caps->dwBufferBytes = b->size;
    caps->dwUnlockTransferRate = 0;
    caps->dwPlayCpuOverhead = 0;
    return DS_OK;
}

static HRESULT WINAPI buf_GetCurrentPosition(IFACE *This, DWORD *play, DWORD *write)
{
    DSB *b = This->b;
    DSD *d = b->dev;
    uint32_t p = 0, w = 0;
    pthread_mutex_lock(&d->mu);
    positions(b, &p, &w);
    pthread_mutex_unlock(&d->mu);
    if (play)
        *play = p;
    if (write)
        *write = w;
    return DS_OK;
}

static HRESULT WINAPI buf_GetFormat(IFACE *This, WAVEFORMATEX_ *fmt, DWORD size, DWORD *written)
{
    DSB *b = This->b;
    if (!fmt && !written)
        return E_INVALIDARG;
    if (!fmt) {
        *written = b->fmt_len;
        return DS_OK;
    }
    DWORD n = size < b->fmt_len ? size : b->fmt_len;
    memcpy(fmt, b->fmt, n);
    if (written)
        *written = n;
    return DS_OK;
}

static HRESULT WINAPI buf_GetVolume(IFACE *This, LONG *vol)
{
    DSB *b = This->b;
    if (!vol)
        return E_INVALIDARG;
    if (!(b->flags & DSBCAPS_CTRLVOLUME))
        return DSERR_CONTROLUNAVAIL;
    *vol = b->vol;
    return DS_OK;
}

static HRESULT WINAPI buf_GetPan(IFACE *This, LONG *pan)
{
    DSB *b = This->b;
    if (!pan)
        return E_INVALIDARG;
    if (!(b->flags & DSBCAPS_CTRLPAN))
        return DSERR_CONTROLUNAVAIL;
    *pan = b->pan;
    return DS_OK;
}

static HRESULT WINAPI buf_GetFrequency(IFACE *This, DWORD *freq)
{
    DSB *b = This->b;
    if (!freq)
        return E_INVALIDARG;
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY))
        return DSERR_CONTROLUNAVAIL;
    *freq = b->freq;
    return DS_OK;
}

static HRESULT WINAPI buf_GetStatus(IFACE *This, DWORD *status)
{
    DSB *b = This->b;
    if (!status)
        return E_INVALIDARG;
    pthread_mutex_lock(&b->dev->mu);
    *status = DSBSTATUS_LOCSOFTWARE | (b->playing ? DSBSTATUS_PLAYING : 0) | (b->playing && b->looping ? DSBSTATUS_LOOPING : 0);
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}

static HRESULT WINAPI buf_Initialize(IFACE *This, void *ds, const DSBUFFERDESC_ *desc) { return DSERR_ALREADYINITIALIZED; }

/* the primary buffer has memory only for a program that writes the primary buffer itself; the caller holds the mutex */
static HRESULT primary_alloc(DSB *b)
{
    if (b->data)
        return DS_OK;
    uint32_t bytes = b->block * b->rate / 4; /* a quarter second */
    bytes -= bytes % b->block;
    b->data = data_new(bytes, b->bits);
    if (!b->data)
        return E_OUTOFMEMORY;
    b->size = bytes;
    b->nframes = bytes / b->block;
    return DS_OK;
}

static HRESULT WINAPI buf_Lock(IFACE *This, DWORD ofs, DWORD bytes, void **p1, DWORD *n1, void **p2, DWORD *n2, DWORD flags)
{
    DSB *b = This->b;
    DSD *d = b->dev;
    if (!p1 || !n1)
        return E_INVALIDARG;
    *p1 = NULL;
    *n1 = 0;
    if (p2)
        *p2 = NULL;
    if (n2)
        *n2 = 0;
    pthread_mutex_lock(&d->mu);
    HRESULT hr = DS_OK;
    if (b->primary) {
        if (d->coop != DSSCL_WRITEPRIMARY)
            hr = DSERR_PRIOLEVELNEEDED;
        else
            hr = primary_alloc(b);
    }
    if (hr == DS_OK) {
        if (flags & DSBLOCK_FROMWRITECURSOR) {
            uint32_t pl, wr;
            positions(b, &pl, &wr);
            ofs = wr;
        }
        if (flags & DSBLOCK_ENTIREBUFFER) {
            ofs = 0;
            bytes = b->size;
        }
        if (ofs >= b->size || bytes == 0 || bytes > b->size)
            hr = E_INVALIDARG;
    }
    if (hr == DS_OK) {
        uint32_t first = b->size - ofs < bytes ? b->size - ofs : bytes;
        *p1 = b->data->bytes + ofs;
        *n1 = first;
        if (first < bytes && p2 && n2) {
            *p2 = b->data->bytes;
            *n2 = bytes - first;
        }
    }
    pthread_mutex_unlock(&d->mu);
    return hr;
}

static HRESULT WINAPI buf_Play(IFACE *This, DWORD res, DWORD prio, DWORD flags)
{
    DSB *b = This->b;
    DSD *d = b->dev;
    if (res || (prio && !(flags & DSBPLAY_LOCDEFER)))
        return E_INVALIDARG;
    if (b->primary && !(flags & DSBPLAY_LOOPING))
        return E_INVALIDARG;
    pthread_mutex_lock(&d->mu);
    HRESULT hr = DS_OK;
    if (b->primary && d->coop == DSSCL_WRITEPRIMARY)
        hr = primary_alloc(b);
    if (hr == DS_OK) {
        if (!b->playing)
            b->played = 0;
        b->playing = 1;
        b->looping = (flags & DSBPLAY_LOOPING) != 0;
        if (!b->primary || d->coop == DSSCL_WRITEPRIMARY)
            ensure_mixer(d);
    }
    pthread_mutex_unlock(&d->mu);
    return hr;
}

static HRESULT WINAPI buf_SetCurrentPosition(IFACE *This, DWORD pos)
{
    DSB *b = This->b;
    if (b->primary)
        return DSERR_INVALIDCALL;
    if (pos >= b->size)
        return E_INVALIDARG;
    pthread_mutex_lock(&b->dev->mu);
    b->pos = pos / b->block;
    b->played = 0;
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}

static HRESULT WINAPI buf_SetFormat(IFACE *This, const WAVEFORMATEX_ *fmt)
{
    DSB *b = This->b;
    DSD *d = b->dev;
    if (!b->primary)
        return DSERR_INVALIDCALL;
    if (!fmt)
        return E_INVALIDARG;
    pthread_mutex_lock(&d->mu);
    HRESULT hr;
    if (d->coop < DSSCL_PRIORITY)
        hr = DSERR_PRIOLEVELNEEDED;
    else if (!parse_format(b, fmt))
        hr = DSERR_BADFORMAT;
    else {
        uint32_t r = fmt->nSamplesPerSec;
        d->out_rate = r < 8000 ? 8000 : r > 192000 ? 192000 : r;
        if (b->data) { /* the primary buffer's own memory follows the format */
            data_release(b->data);
            b->data = NULL;
            b->size = b->nframes = 0;
            b->pos = 0;
            primary_alloc(b);
        }
        hr = DS_OK;
    }
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    return hr;
}

static HRESULT WINAPI buf_SetVolume(IFACE *This, LONG vol)
{
    DSB *b = This->b;
    if (!(b->flags & DSBCAPS_CTRLVOLUME))
        return DSERR_CONTROLUNAVAIL;
    if (vol < DSBVOLUME_MIN || vol > 0)
        return E_INVALIDARG;
    b->vol = vol;
    return DS_OK;
}

static HRESULT WINAPI buf_SetPan(IFACE *This, LONG pan)
{
    DSB *b = This->b;
    if (!(b->flags & DSBCAPS_CTRLPAN))
        return DSERR_CONTROLUNAVAIL;
    if (pan < -DSBPAN_RIGHT || pan > DSBPAN_RIGHT)
        return E_INVALIDARG;
    b->pan = pan;
    return DS_OK;
}

static HRESULT WINAPI buf_SetFrequency(IFACE *This, DWORD freq)
{
    DSB *b = This->b;
    if (!(b->flags & DSBCAPS_CTRLFREQUENCY))
        return DSERR_CONTROLUNAVAIL;
    if (freq == 0)
        freq = b->rate; /* DSBFREQUENCY_ORIGINAL */
    if (freq < DSBFREQUENCY_MIN || freq > DSBFREQUENCY_MAX)
        return E_INVALIDARG;
    b->freq = freq;
    return DS_OK;
}

static HRESULT WINAPI buf_Stop(IFACE *This)
{
    DSB *b = This->b;
    pthread_mutex_lock(&b->dev->mu);
    if (b->playing) {
        b->playing = 0;
        fire_stop(b);
    }
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}

static HRESULT WINAPI buf_Unlock(IFACE *This, void *p1, DWORD n1, void *p2, DWORD n2)
{
    DSB *b = This->b;
    if (!p1 && n1)
        return E_INVALIDARG;
    if (b->data) {
        if (p1 && ((uint8_t *)p1 < b->data->bytes || (uint8_t *)p1 + n1 > b->data->bytes + b->size))
            return E_INVALIDARG;
        if (p2 && ((uint8_t *)p2 < b->data->bytes || (uint8_t *)p2 + n2 > b->data->bytes + b->size))
            return E_INVALIDARG;
    }
    return DS_OK;
}

static HRESULT WINAPI buf_Restore(IFACE *This) { return DS_OK; } /* buffers are never lost */

/* IDirectSoundBuffer8 */
static HRESULT WINAPI buf_SetFX(IFACE *This, DWORD n, void *desc, DWORD *results) { return n ? DSERR_CONTROLUNAVAIL : DS_OK; }
static HRESULT WINAPI buf_AcquireResources(IFACE *This, DWORD flags, DWORD n, DWORD *results) { return DSERR_CONTROLUNAVAIL; }
static HRESULT WINAPI buf_GetObjectInPath(IFACE *This, const GUID_S *obj, DWORD idx, const GUID_S *iid, void **out)
{
    if (out)
        *out = NULL;
    return DSERR_CONTROLUNAVAIL;
}

static const void *const buf_vtbl[] = {
    (void *)buf_QueryInterface, (void *)buf_AddRef,        (void *)buf_Release,       (void *)buf_GetCaps,
    (void *)buf_GetCurrentPosition, (void *)buf_GetFormat, (void *)buf_GetVolume,    (void *)buf_GetPan,
    (void *)buf_GetFrequency,   (void *)buf_GetStatus,     (void *)buf_Initialize,    (void *)buf_Lock,
    (void *)buf_Play,           (void *)buf_SetCurrentPosition, (void *)buf_SetFormat, (void *)buf_SetVolume,
    (void *)buf_SetPan,         (void *)buf_SetFrequency,  (void *)buf_Stop,          (void *)buf_Unlock,
    (void *)buf_Restore,        (void *)buf_SetFX,         (void *)buf_AcquireResources, (void *)buf_GetObjectInPath,
};

/* ---- IDirectSoundNotify ----------------------------------------------------------------------- */
static HRESULT WINAPI notify_QueryInterface(IFACE *This, const GUID_S *iid, void **out)
{
    return buf_QueryInterface(This, iid, out);
}
static HRESULT WINAPI notify_SetNotificationPositions(IFACE *This, DWORD count, const DSBPOSITIONNOTIFY_ *pos)
{
    DSB *b = This->b;
    DSD *d = b->dev;
    if (count && !pos)
        return E_INVALIDARG;
    if (count > 1024)
        return E_INVALIDARG;
    for (DWORD i = 0; i < count; i++)
        if (pos[i].dwOffset != DSBPN_OFFSETSTOP && pos[i].dwOffset >= b->size)
            return E_INVALIDARG;
    DSBPOSITIONNOTIFY_ *n = NULL;
    if (count) {
        n = malloc(count * sizeof *n);
        if (!n)
            return E_OUTOFMEMORY;
        memcpy(n, pos, count * sizeof *n);
    }
    pthread_mutex_lock(&d->mu);
    DSBPOSITIONNOTIFY_ *old = b->notify;
    b->notify = n;
    b->nnotify = count;
    pthread_mutex_unlock(&d->mu);
    free(old);
    return DS_OK;
}
static const void *const notify_vtbl[] = {(void *)notify_QueryInterface, (void *)buf_AddRef, (void *)buf_Release,
                                          (void *)notify_SetNotificationPositions};

/* ---- IDirectSound3DBuffer --------------------------------------------------------------------- */
static void p3d_set(DSB *b, const DS3DBUFFER_ *p, DWORD apply)
{
    pthread_mutex_lock(&b->dev->mu);
    if (apply == DS3D_DEFERRED) {
        b->p3d_pending = *p;
        b->p3d_has_pending = 1;
    } else {
        b->p3d = *p;
    }
    pthread_mutex_unlock(&b->dev->mu);
}

static HRESULT WINAPI n3d_GetAllParameters(IFACE *This, DS3DBUFFER_ *p)
{
    if (!p || p->dwSize < sizeof *p)
        return E_INVALIDARG;
    DWORD sz = p->dwSize;
    *p = This->b->p3d;
    p->dwSize = sz;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetConeAngles(IFACE *This, DWORD *in, DWORD *out)
{
    if (!in || !out)
        return E_INVALIDARG;
    *in = This->b->p3d.dwInsideConeAngle;
    *out = This->b->p3d.dwOutsideConeAngle;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetConeOrientation(IFACE *This, V3 *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.vConeOrientation;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetConeOutsideVolume(IFACE *This, LONG *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.lConeOutsideVolume;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetMaxDistance(IFACE *This, float *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.flMaxDistance;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetMinDistance(IFACE *This, float *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.flMinDistance;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetMode(IFACE *This, DWORD *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.dwMode;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetPosition(IFACE *This, V3 *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.vPosition;
    return DS_OK;
}
static HRESULT WINAPI n3d_GetVelocity(IFACE *This, V3 *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->p3d.vVelocity;
    return DS_OK;
}
static HRESULT WINAPI n3d_SetAllParameters(IFACE *This, const DS3DBUFFER_ *p, DWORD apply)
{
    if (!p || p->dwSize < sizeof *p || p->flMinDistance <= 0 || p->flMaxDistance <= 0 || p->dwMode > DS3DMODE_DISABLE)
        return E_INVALIDARG;
    DS3DBUFFER_ n = *p;
    n.dwSize = sizeof n;
    p3d_set(This->b, &n, apply);
    return DS_OK;
}
#define N3D_SET(fn, field_expr, valtype, check)                                                            \
    static HRESULT WINAPI fn(IFACE *This, valtype v, DWORD apply)                                          \
    {                                                                                                      \
        if (!(check))                                                                                      \
            return E_INVALIDARG;                                                                           \
        DSB *b = This->b;                                                                                  \
        pthread_mutex_lock(&b->dev->mu);                                                                   \
        DS3DBUFFER_ *p = apply == DS3D_DEFERRED ? &b->p3d_pending : &b->p3d;                               \
        if (apply == DS3D_DEFERRED && !b->p3d_has_pending) {                                               \
            b->p3d_pending = b->p3d;                                                                       \
            b->p3d_has_pending = 1;                                                                        \
        }                                                                                                  \
        field_expr;                                                                                        \
        pthread_mutex_unlock(&b->dev->mu);                                                                 \
        return DS_OK;                                                                                      \
    }
N3D_SET(n3d_SetMaxDistance, p->flMaxDistance = v, float, v > 0)
N3D_SET(n3d_SetMinDistance, p->flMinDistance = v, float, v > 0)
N3D_SET(n3d_SetMode, p->dwMode = v, DWORD, v <= DS3DMODE_DISABLE)
N3D_SET(n3d_SetConeOutsideVolume, p->lConeOutsideVolume = v, LONG, v >= DSBVOLUME_MIN && v <= 0)
static HRESULT WINAPI n3d_SetConeAngles(IFACE *This, DWORD in, DWORD out, DWORD apply)
{
    if (in > 360 || out > 360)
        return E_INVALIDARG;
    DSB *b = This->b;
    pthread_mutex_lock(&b->dev->mu);
    DS3DBUFFER_ *p = apply == DS3D_DEFERRED ? &b->p3d_pending : &b->p3d;
    if (apply == DS3D_DEFERRED && !b->p3d_has_pending) {
        b->p3d_pending = b->p3d;
        b->p3d_has_pending = 1;
    }
    p->dwInsideConeAngle = in;
    p->dwOutsideConeAngle = out;
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}
static HRESULT WINAPI n3d_SetConeOrientation(IFACE *This, float x, float y, float z, DWORD apply)
{
    DSB *b = This->b;
    pthread_mutex_lock(&b->dev->mu);
    DS3DBUFFER_ *p = apply == DS3D_DEFERRED ? &b->p3d_pending : &b->p3d;
    if (apply == DS3D_DEFERRED && !b->p3d_has_pending) {
        b->p3d_pending = b->p3d;
        b->p3d_has_pending = 1;
    }
    p->vConeOrientation = (V3){x, y, z};
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}
static HRESULT WINAPI n3d_SetPosition(IFACE *This, float x, float y, float z, DWORD apply)
{
    DSB *b = This->b;
    pthread_mutex_lock(&b->dev->mu);
    DS3DBUFFER_ *p = apply == DS3D_DEFERRED ? &b->p3d_pending : &b->p3d;
    if (apply == DS3D_DEFERRED && !b->p3d_has_pending) {
        b->p3d_pending = b->p3d;
        b->p3d_has_pending = 1;
    }
    p->vPosition = (V3){x, y, z};
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}
static HRESULT WINAPI n3d_SetVelocity(IFACE *This, float x, float y, float z, DWORD apply)
{
    DSB *b = This->b;
    pthread_mutex_lock(&b->dev->mu);
    DS3DBUFFER_ *p = apply == DS3D_DEFERRED ? &b->p3d_pending : &b->p3d;
    if (apply == DS3D_DEFERRED && !b->p3d_has_pending) {
        b->p3d_pending = b->p3d;
        b->p3d_has_pending = 1;
    }
    p->vVelocity = (V3){x, y, z};
    pthread_mutex_unlock(&b->dev->mu);
    return DS_OK;
}
static HRESULT WINAPI n3d_QueryInterface(IFACE *This, const GUID_S *iid, void **out) { return buf_QueryInterface(This, iid, out); }
static const void *const n3d_vtbl[] = {
    (void *)n3d_QueryInterface, (void *)buf_AddRef,           (void *)buf_Release,         (void *)n3d_GetAllParameters,
    (void *)n3d_GetConeAngles,  (void *)n3d_GetConeOrientation, (void *)n3d_GetConeOutsideVolume, (void *)n3d_GetMaxDistance,
    (void *)n3d_GetMinDistance, (void *)n3d_GetMode,          (void *)n3d_GetPosition,     (void *)n3d_GetVelocity,
    (void *)n3d_SetAllParameters,
    (void *)n3d_SetConeAngles,  (void *)n3d_SetConeOrientation, (void *)n3d_SetConeOutsideVolume, (void *)n3d_SetMaxDistance,
    (void *)n3d_SetMinDistance, (void *)n3d_SetMode,          (void *)n3d_SetPosition,     (void *)n3d_SetVelocity,
};

/* ---- IDirectSound3DListener ------------------------------------------------------------------- */
static DS3DLISTENER_ *lis_target(DSD *d, DWORD apply)
{
    if (apply == DS3D_DEFERRED) {
        if (!d->lis_has_pending) {
            d->lis_pending = d->lis;
            d->lis_has_pending = 1;
        }
        return &d->lis_pending;
    }
    return &d->lis;
}
static HRESULT WINAPI lis_QueryInterface(IFACE *This, const GUID_S *iid, void **out) { return buf_QueryInterface(This, iid, out); }
static HRESULT WINAPI lis_GetAllParameters(IFACE *This, DS3DLISTENER_ *p)
{
    if (!p || p->dwSize < sizeof *p)
        return E_INVALIDARG;
    DWORD sz = p->dwSize;
    *p = This->b->dev->lis;
    p->dwSize = sz;
    return DS_OK;
}
static HRESULT WINAPI lis_GetDistanceFactor(IFACE *This, float *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->dev->lis.flDistanceFactor;
    return DS_OK;
}
static HRESULT WINAPI lis_GetDopplerFactor(IFACE *This, float *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->dev->lis.flDopplerFactor;
    return DS_OK;
}
static HRESULT WINAPI lis_GetOrientation(IFACE *This, V3 *front, V3 *top)
{
    if (!front || !top)
        return E_INVALIDARG;
    *front = This->b->dev->lis.vOrientFront;
    *top = This->b->dev->lis.vOrientTop;
    return DS_OK;
}
static HRESULT WINAPI lis_GetPosition(IFACE *This, V3 *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->dev->lis.vPosition;
    return DS_OK;
}
static HRESULT WINAPI lis_GetRolloffFactor(IFACE *This, float *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->dev->lis.flRolloffFactor;
    return DS_OK;
}
static HRESULT WINAPI lis_GetVelocity(IFACE *This, V3 *v)
{
    if (!v)
        return E_INVALIDARG;
    *v = This->b->dev->lis.vVelocity;
    return DS_OK;
}
static HRESULT WINAPI lis_SetAllParameters(IFACE *This, const DS3DLISTENER_ *p, DWORD apply)
{
    if (!p || p->dwSize < sizeof *p || p->flDistanceFactor < 0 || p->flRolloffFactor < 0 || p->flRolloffFactor > 10 ||
        p->flDopplerFactor < 0 || p->flDopplerFactor > 10)
        return E_INVALIDARG;
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    *lis_target(d, apply) = *p;
    lis_target(d, apply)->dwSize = sizeof *p;
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static HRESULT WINAPI lis_SetDistanceFactor(IFACE *This, float v, DWORD apply)
{
    if (v <= 0)
        return E_INVALIDARG;
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    lis_target(d, apply)->flDistanceFactor = v;
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static HRESULT WINAPI lis_SetDopplerFactor(IFACE *This, float v, DWORD apply)
{
    if (v < 0 || v > 10)
        return E_INVALIDARG;
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    lis_target(d, apply)->flDopplerFactor = v;
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static HRESULT WINAPI lis_SetOrientation(IFACE *This, float fx, float fy, float fz, float tx, float ty, float tz, DWORD apply)
{
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    DS3DLISTENER_ *l = lis_target(d, apply);
    l->vOrientFront = (V3){fx, fy, fz};
    l->vOrientTop = (V3){tx, ty, tz};
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static HRESULT WINAPI lis_SetPosition(IFACE *This, float x, float y, float z, DWORD apply)
{
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    lis_target(d, apply)->vPosition = (V3){x, y, z};
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static HRESULT WINAPI lis_SetRolloffFactor(IFACE *This, float v, DWORD apply)
{
    if (v < 0 || v > 10)
        return E_INVALIDARG;
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    lis_target(d, apply)->flRolloffFactor = v;
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static HRESULT WINAPI lis_SetVelocity(IFACE *This, float x, float y, float z, DWORD apply)
{
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    lis_target(d, apply)->vVelocity = (V3){x, y, z};
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
/* applies every deferred listener and buffer setting */
static HRESULT WINAPI lis_CommitDeferredSettings(IFACE *This)
{
    DSD *d = This->b->dev;
    pthread_mutex_lock(&d->mu);
    if (d->lis_has_pending) {
        d->lis = d->lis_pending;
        d->lis_has_pending = 0;
    }
    for (DSB *b = d->bufs; b; b = b->next)
        if (b->p3d_has_pending) {
            b->p3d = b->p3d_pending;
            b->p3d_has_pending = 0;
        }
    pthread_mutex_unlock(&d->mu);
    return DS_OK;
}
static const void *const lis_vtbl[] = {
    (void *)lis_QueryInterface, (void *)buf_AddRef,          (void *)buf_Release,       (void *)lis_GetAllParameters,
    (void *)lis_GetDistanceFactor, (void *)lis_GetDopplerFactor, (void *)lis_GetOrientation, (void *)lis_GetPosition,
    (void *)lis_GetRolloffFactor, (void *)lis_GetVelocity,   (void *)lis_SetAllParameters, (void *)lis_SetDistanceFactor,
    (void *)lis_SetDopplerFactor, (void *)lis_SetOrientation, (void *)lis_SetPosition, (void *)lis_SetRolloffFactor,
    (void *)lis_SetVelocity,    (void *)lis_CommitDeferredSettings,
};

/* ---- IDirectSound8 ---------------------------------------------------------------------------- */
static HRESULT WINAPI ds_QueryInterface(DSD *d, const GUID_S *iid, void **out)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!iid)
        return E_INVALIDARG;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IDirectSound_) || guid_eq(iid, &IID_IDirectSound8_)) {
        ref_inc(&d->refs);
        *out = d;
        return S_OK;
    }
    return E_NOINTERFACE;
}
static ULONG WINAPI ds_AddRef(DSD *d) { return (ULONG)ref_inc(&d->refs); }
static ULONG WINAPI ds_Release(DSD *d)
{
    LONG r = ref_dec(&d->refs);
    if (!r)
        dev_destroy(d);
    return (ULONG)r;
}

static HRESULT new_primary(DSD *d, DWORD flags)
{
    DSB *b = buf_new(d, flags);
    if (!b)
        return E_OUTOFMEMORY;
    b->refs = 0; /* the caller adds the reference it hands out */
    WAVEFORMATEX_ f = {WAVE_FORMAT_PCM, 2, DEFAULT_RATE, DEFAULT_RATE * 4, 4, 16, 0};
    parse_format(b, &f);
    b->vol = 0;
    d->prim = b;
    return DS_OK;
}

static HRESULT WINAPI ds_CreateSoundBuffer(DSD *d, const DSBUFFERDESC_ *desc, void **out, void *outer)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    if (!desc || !out || desc->dwSize < DSBUFFERDESC_V1_SIZE)
        return E_INVALIDARG;
    *out = NULL;
    if (outer)
        return DSERR_NOAGGREGATION;
    DWORD flags = desc->dwFlags;
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        if (desc->dwBufferBytes || desc->lpwfxFormat)
            return E_INVALIDARG;
        pthread_mutex_lock(&d->mu);
        HRESULT hr = d->prim ? DS_OK : new_primary(d, flags | DSBCAPS_PRIMARYBUFFER);
        DSB *b = d->prim;
        pthread_mutex_unlock(&d->mu);
        if (hr != DS_OK)
            return hr;
        buf_addref(b);
        *out = &b->ibuf;
        return DS_OK;
    }
    if ((flags & DSBCAPS_CTRLFX) && !desc->lpwfxFormat)
        return E_INVALIDARG;
    if (!desc->lpwfxFormat || desc->dwBufferBytes < DSBSIZE_MIN || desc->dwBufferBytes > DSBSIZE_MAX)
        return E_INVALIDARG;
    DSB *b = buf_new(d, flags);
    if (!b)
        return E_OUTOFMEMORY;
    if (!parse_format(b, desc->lpwfxFormat)) {
        free(b);
        return DSERR_BADFORMAT;
    }
    if ((flags & DSBCAPS_CTRL3D) && b->ch != 1) { /* 3D buffers are mono */
        free(b);
        return E_INVALIDARG;
    }
    uint32_t size = desc->dwBufferBytes;
    size += (b->block - size % b->block) % b->block;
    b->size = size;
    b->nframes = size / b->block;
    b->data = data_new(size, b->bits);
    if (!b->data) {
        free(b);
        return E_OUTOFMEMORY;
    }
    ref_inc(&d->refs);
    pthread_mutex_lock(&d->mu);
    b->next = d->bufs;
    d->bufs = b;
    pthread_mutex_unlock(&d->mu);
    *out = &b->ibuf;
    TRACE("dsound: CreateSoundBuffer %u Hz %d ch %d bit, %u bytes, flags %#x -> %p\n", b->rate, b->ch, b->bits, size, flags, (void *)b);
    return DS_OK;
}

static HRESULT WINAPI ds_GetCaps(DSD *d, DWORD *caps)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    if (!caps || caps[0] < 96)
        return E_INVALIDARG;
    DWORD size = caps[0];
    memset(caps, 0, size < 96 ? size : 96);
    caps[0] = size;
    caps[1] = DSCAPS_PRIMARYMONO | DSCAPS_PRIMARYSTEREO | DSCAPS_PRIMARY8BIT | DSCAPS_PRIMARY16BIT | DSCAPS_CONTINUOUSRATE |
              DSCAPS_EMULDRIVER | DSCAPS_CERTIFIED | DSCAPS_SECONDARYMONO | DSCAPS_SECONDARYSTEREO | DSCAPS_SECONDARY8BIT |
              DSCAPS_SECONDARY16BIT;
    caps[2] = DSBFREQUENCY_MIN; /* dwMinSecondarySampleRate */
    caps[3] = DSBFREQUENCY_MAX; /* dwMaxSecondarySampleRate */
    caps[4] = 1;                /* dwPrimaryBuffers; no hardware mixing or memory: the rest stays 0 */
    return DS_OK;
}

static HRESULT WINAPI ds_DuplicateSoundBuffer(DSD *d, IFACE *src, void **out)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    if (!src || !out)
        return E_INVALIDARG;
    *out = NULL;
    pthread_mutex_lock(&d->mu);
    DSB *s = NULL;
    for (DSB *b = d->bufs; b; b = b->next)
        if (&b->ibuf == src)
            s = b;
    HRESULT hr = DS_OK;
    DSB *n = NULL;
    if (!s) {
        hr = src == (IFACE *)d->prim ? DSERR_INVALIDCALL : E_INVALIDARG; /* the primary cannot be duplicated */
    } else if (!(n = buf_new(d, s->flags & ~DSBCAPS_PRIMARYBUFFER))) {
        hr = E_OUTOFMEMORY;
    } else {
        memcpy(n->fmt, s->fmt, sizeof n->fmt);
        n->fmt_len = s->fmt_len;
        n->ch = s->ch;
        n->bits = s->bits;
        n->isfloat = s->isfloat;
        n->block = s->block;
        n->rate = s->rate;
        n->freq = s->freq;
        n->vol = s->vol;
        n->pan = s->pan;
        n->p3d = s->p3d;
        n->size = s->size;
        n->nframes = s->nframes;
        n->data = s->data;
        ref_inc(&s->data->refs);
        ref_inc(&d->refs);
        n->next = d->bufs;
        d->bufs = n;
        *out = &n->ibuf;
    }
    pthread_mutex_unlock(&d->mu);
    return hr;
}

static HRESULT WINAPI ds_SetCooperativeLevel(DSD *d, HWND hwnd, DWORD level)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    if (level < DSSCL_NORMAL || level > DSSCL_WRITEPRIMARY)
        return E_INVALIDARG;
    pthread_mutex_lock(&d->mu);
    d->coop = level;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->mu);
    TRACE("dsound: SetCooperativeLevel %u\n", level);
    return DS_OK;
}

static HRESULT WINAPI ds_Compact(DSD *d)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    return d->coop < DSSCL_PRIORITY ? DSERR_PRIOLEVELNEEDED : DS_OK;
}

static HRESULT WINAPI ds_GetSpeakerConfig(DSD *d, DWORD *cfg)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    if (!cfg)
        return E_INVALIDARG;
    *cfg = d->speaker;
    return DS_OK;
}

static HRESULT WINAPI ds_SetSpeakerConfig(DSD *d, DWORD cfg)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    DWORD config = cfg & 0xFF;
    if (config < 1 || config > 8 || config == 2) /* DSSPEAKER_DIRECTOUT (0) and the reserved values */
        return E_INVALIDARG;
    d->speaker = cfg;
    return DS_OK;
}

static HRESULT WINAPI ds_Initialize(DSD *d, const GUID_S *dev)
{
    if (d->initialized)
        return DSERR_ALREADYINITIALIZED;
    if (dev && !guid_eq(dev, &DSDEVID_DefaultPlayback_) && !guid_eq(dev, &DSDEVID_DefaultVoicePlayback_) &&
        !guid_eq(dev, &g_device_guid))
        return DSERR_NODRIVER;
    d->initialized = 1;
    return DS_OK;
}

static HRESULT WINAPI ds_VerifyCertification(DSD *d, DWORD *cert)
{
    if (!d->initialized)
        return DSERR_UNINITIALIZED;
    if (!cert)
        return E_INVALIDARG;
    *cert = 0; /* DSCERT_CERTIFIED would be 0 too: both mean the driver is fine */
    return DS_OK;
}

static const void *const ds_vtbl[] = {
    (void *)ds_QueryInterface, (void *)ds_AddRef,          (void *)ds_Release,           (void *)ds_CreateSoundBuffer,
    (void *)ds_GetCaps,        (void *)ds_DuplicateSoundBuffer, (void *)ds_SetCooperativeLevel, (void *)ds_Compact,
    (void *)ds_GetSpeakerConfig, (void *)ds_SetSpeakerConfig, (void *)ds_Initialize,    (void *)ds_VerifyCertification,
};

/* ======================================================================
 * exports
 * ====================================================================== */
static int device_guid_ok(const GUID_S *g)
{
    static const GUID_S zero;
    return !g || guid_eq(g, &zero) || guid_eq(g, &DSDEVID_DefaultPlayback_) || guid_eq(g, &DSDEVID_DefaultVoicePlayback_) ||
           guid_eq(g, &g_device_guid);
}

static HRESULT create_device(const GUID_S *dev, void **out, void *outer)
{
    if (!out)
        return E_INVALIDARG;
    *out = NULL;
    if (!device_guid_ok(dev))
        return DSERR_NODRIVER;
    if (outer)
        return DSERR_NOAGGREGATION;
    DSD *d = dev_new(1);
    if (!d)
        return E_OUTOFMEMORY;
    *out = d;
    TRACE("dsound: device created %p (audio output %s)\n", (void *)d, aw_audio_available() ? "available" : "silent");
    return DS_OK;
}

API(dsound, HRESULT, DirectSoundCreate, (const GUID_S *dev, void **out, void *outer)) { return create_device(dev, out, outer); }
API(dsound, HRESULT, DirectSoundCreate8, (const GUID_S *dev, void **out, void *outer)) { return create_device(dev, out, outer); }

typedef BOOL(WINAPI *dsenum_a)(GUID_S *guid, const char *desc, const char *module, void *ctx);
typedef BOOL(WINAPI *dsenum_w)(GUID_S *guid, const WCHAR *desc, const WCHAR *module, void *ctx);

static HRESULT enumerate_a(dsenum_a cb, void *ctx)
{
    if (!cb)
        return E_INVALIDARG;
    if (!cb(NULL, "Primary Sound Driver", "", ctx))
        return DS_OK;
    GUID_S g = g_device_guid;
    cb(&g, "Anywin Audio Output", "anywin", ctx);
    return DS_OK;
}

static void widen(WCHAR *dst, const char *s)
{
    while ((*dst++ = (WCHAR)(unsigned char)*s++))
        ;
}

static HRESULT enumerate_w(dsenum_w cb, void *ctx)
{
    if (!cb)
        return E_INVALIDARG;
    WCHAR d1[40], m1[2] = {0, 0}, d2[40], m2[16];
    widen(d1, "Primary Sound Driver");
    if (!cb(NULL, d1, m1, ctx))
        return DS_OK;
    GUID_S g = g_device_guid;
    widen(d2, "Anywin Audio Output");
    widen(m2, "anywin");
    cb(&g, d2, m2, ctx);
    return DS_OK;
}

API(dsound, HRESULT, DirectSoundEnumerateA, (dsenum_a cb, void *ctx)) { return enumerate_a(cb, ctx); }
API(dsound, HRESULT, DirectSoundEnumerateW, (dsenum_w cb, void *ctx)) { return enumerate_w(cb, ctx); }

/* no capture device: DirectSoundCaptureEnumerate reports none and creation fails as on a machine without one */
API(dsound, HRESULT, DirectSoundCaptureEnumerateA, (dsenum_a cb, void *ctx)) { return cb ? DS_OK : E_INVALIDARG; }
API(dsound, HRESULT, DirectSoundCaptureEnumerateW, (dsenum_w cb, void *ctx)) { return cb ? DS_OK : E_INVALIDARG; }
API(dsound, HRESULT, DirectSoundCaptureCreate, (const GUID_S *dev, void **out, void *outer))
{
    if (!out)
        return E_INVALIDARG;
    *out = NULL;
    return DSERR_NODRIVER;
}
API(dsound, HRESULT, DirectSoundCaptureCreate8, (const GUID_S *dev, void **out, void *outer))
{
    if (!out)
        return E_INVALIDARG;
    *out = NULL;
    return DSERR_NODRIVER;
}
API(dsound, HRESULT, DirectSoundFullDuplexCreate,
    (const GUID_S *cap, const GUID_S *render, const void *capdesc, const void *renderdesc, HWND hwnd, DWORD level,
     void **fd, void **capbuf, void **renderbuf, void *outer))
{
    if (fd)
        *fd = NULL;
    if (capbuf)
        *capbuf = NULL;
    if (renderbuf)
        *renderbuf = NULL;
    return DSERR_NODRIVER;
}

API(dsound, HRESULT, GetDeviceID, (const GUID_S *src, GUID_S *dst))
{
    if (!dst)
        return E_INVALIDARG;
    if (!device_guid_ok(src))
        return E_INVALIDARG;
    *dst = g_device_guid;
    return DS_OK;
}

/* ---- COM class: CoCreateInstance and DllGetClassObject ------------------------------------------ */
static int is_dsound_clsid(const GUID_S *c) { return guid_eq(c, &CLSID_DirectSound_) || guid_eq(c, &CLSID_DirectSound8_); }

static HRESULT create_uninitialized(void *outer, const void *iid, void **out)
{
    if (outer)
        return CLASS_E_NOAGGREGATION;
    DSD *d = dev_new(0); /* the program calls IDirectSound::Initialize */
    if (!d)
        return E_OUTOFMEMORY;
    HRESULT hr = ds_QueryInterface(d, iid, out);
    ds_Release(d);
    return hr;
}

/* ole32!CoCreateInstance for CLSID_DirectSound and CLSID_DirectSound8 (called by com.c) */
HRESULT aw_dsound_create(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out)
{
    if (out)
        *out = NULL;
    if (!is_dsound_clsid(clsid) || !(ctx & (CLSCTX_INPROC_SERVER | CLSCTX_INPROC_HANDLER)))
        return REGDB_E_CLASSNOTREG;
    if (!out || !iid)
        return E_POINTER;
    return create_uninitialized(outer, iid, out);
}

typedef struct { const void *vtbl; } CF;
static HRESULT WINAPI cf_QueryInterface(CF *This, const GUID_S *iid, void **out)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, &IID_IClassFactory_)) {
        *out = This;
        return S_OK;
    }
    return E_NOINTERFACE;
}
static ULONG WINAPI cf_AddRef(CF *This) { return 2; }
static ULONG WINAPI cf_Release(CF *This) { return 1; }
static HRESULT WINAPI cf_CreateInstance(CF *This, void *outer, const GUID_S *iid, void **out)
{
    if (!out || !iid)
        return E_POINTER;
    *out = NULL;
    return create_uninitialized(outer, iid, out);
}
static HRESULT WINAPI cf_LockServer(CF *This, BOOL lock) { return S_OK; }
static const void *const cf_vtbl[] = {(void *)cf_QueryInterface, (void *)cf_AddRef, (void *)cf_Release,
                                      (void *)cf_CreateInstance, (void *)cf_LockServer};
static CF g_cf = {cf_vtbl};

API(dsound, HRESULT, DllGetClassObject, (const GUID_S *clsid, const GUID_S *iid, void **out))
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (!is_dsound_clsid(clsid))
        return CLASS_E_CLASSNOTAVAILABLE;
    return cf_QueryInterface(&g_cf, iid, out);
}

API(dsound, HRESULT, DllCanUnloadNow, (void)) { return 1; /* S_FALSE */ }
