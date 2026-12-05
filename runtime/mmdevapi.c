/* anywin Core Audio (mmdevapi): the WASAPI shared-mode render path over libpulse-simple.
 *
 * MMDeviceEnumerator, MMDevice, IPropertyStore, IMMDeviceCollection, AudioClient and
 * AudioRenderClient are COM objects with ms_abi vtables, created by
 * ole32!CoCreateInstance(CLSID_MMDeviceEnumerator). Middleware whose Windows output speaks only
 * WASAPI (fmod, for one) has an audio device through them.
 *
 * One render endpoint exists, and only when the program is linked dynamically, libpulse-simple
 * loads and a sound server answers (the same check as winmm's waveOut). Otherwise the enumerator
 * reports no endpoint (E_NOTFOUND, empty collections), as on a machine without a sound card.
 *
 * Each AudioClient keeps the WASAPI endpoint buffer as a ring of the size Initialize asked for.
 * GetBuffer/ReleaseBuffer fill it, GetCurrentPadding reports how much of it is queued, and one
 * worker thread per client moves one 10 ms period at a time to the pulse stream. pa_simple_write
 * blocks while the server holds a short target length (tlength), so the server's clock paces the
 * worker; after each period it signals the event of an event-driven stream. An empty ring plays
 * silence, as an underrun does on Windows. Shared mode only: exclusive mode is refused. */
#include "aw.h"
#include <dlfcn.h>
#include <pthread.h>

extern char _DYNAMIC[] __attribute__((weak));
extern BOOL WINAPI __aw_kernel32_SetEvent(HANDLE h);
extern void *WINAPI __aw_ole32_CoTaskMemAlloc(SIZE_T n);

#define S_OK 0
#define S_FALSE 1
#define E_NOINTERFACE ((HRESULT)0x80004002u)
#define E_POINTER ((HRESULT)0x80004003u)
#define E_ACCESSDENIED ((HRESULT)0x80070005u)
#define E_OUTOFMEMORY ((HRESULT)0x8007000Eu)
#define E_INVALIDARG ((HRESULT)0x80070057u)
#define E_NOTFOUND ((HRESULT)0x80070490u) /* HRESULT_FROM_WIN32(ERROR_NOT_FOUND) */
#define REGDB_E_CLASSNOTREG ((HRESULT)0x80040154u)
#define CLASS_E_NOAGGREGATION ((HRESULT)0x80040110u)
#define STG_E_ACCESSDENIED ((HRESULT)0x80030005u)
#define AUDCLNT_E_NOT_INITIALIZED ((HRESULT)0x88890001u)
#define AUDCLNT_E_ALREADY_INITIALIZED ((HRESULT)0x88890002u)
#define AUDCLNT_E_DEVICE_INVALIDATED ((HRESULT)0x88890004u)
#define AUDCLNT_E_NOT_STOPPED ((HRESULT)0x88890005u)
#define AUDCLNT_E_BUFFER_TOO_LARGE ((HRESULT)0x88890006u)
#define AUDCLNT_E_OUT_OF_ORDER ((HRESULT)0x88890007u)
#define AUDCLNT_E_UNSUPPORTED_FORMAT ((HRESULT)0x88890008u)
#define AUDCLNT_E_INVALID_SIZE ((HRESULT)0x88890009u)
#define AUDCLNT_E_BUFFER_OPERATION_PENDING ((HRESULT)0x8889000Bu)
#define AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED ((HRESULT)0x8889000Eu)
#define AUDCLNT_E_BUFFER_SIZE_ERROR ((HRESULT)0x88890016u)
#define AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED ((HRESULT)0x88890011u)
#define AUDCLNT_E_EVENTHANDLE_NOT_SET ((HRESULT)0x88890014u)

#define CLSCTX_INPROC_SERVER 0x1
#define CLSCTX_INPROC_HANDLER 0x2
#define AUDCLNT_SHAREMODE_SHARED 0
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000
#define AUDCLNT_BUFFERFLAGS_SILENT 0x2
#define DEVICE_STATE_ACTIVE 0x1
#define DEVICE_STATEMASK_ALL 0xF
#define STGM_READ 0
#define E_RENDER 0
#define E_CAPTURE 1
#define E_ALL 2
#define ROLE_COUNT 3

#define WAVE_FORMAT_PCM 0x0001
#define WAVE_FORMAT_IEEE_FLOAT 0x0003
#define WAVE_FORMAT_EXTENSIBLE 0xFFFE

#define REFTIMES_PER_SEC 10000000LL
#define MIX_RATE 48000
#define MIX_CHANNELS 2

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

static const GUID_S CLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID_S IID_IUnknown_ = {0x00000000, 0x0000, 0x0000, {0xC0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID_S IID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID_S IID_IMMDevice = {0xD666063F, 0x1587, 0x4E43, {0x81, 0xF1, 0xB9, 0x48, 0xE8, 0x07, 0x36, 0x3F}};
static const GUID_S IID_IMMDeviceCollection = {0x0BD7A1BE, 0x7A1A, 0x44DB, {0x83, 0x97, 0xCC, 0x53, 0x92, 0x38, 0x7B, 0x5E}};
static const GUID_S IID_IMMEndpoint = {0x1BE09788, 0x6894, 0x4089, {0x85, 0x86, 0x9A, 0x2A, 0x6C, 0x26, 0x5A, 0xC5}};
static const GUID_S IID_IPropertyStore = {0x886D8EEB, 0x8CF2, 0x4446, {0x8D, 0x02, 0xCD, 0xBA, 0x1D, 0xBD, 0xCF, 0x99}};
static const GUID_S IID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const GUID_S IID_IAudioRenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
/* KSDATAFORMAT_SUBTYPE_xxx = {tag-0000-0010-8000-00AA00389B71} */
static const uint8_t ks_subtype_tail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

static int guid_eq(const GUID_S *a, const GUID_S *b) { return a && b && !memcmp(a, b, sizeof *a); }

/* ======================================================================
 * PulseAudio (libpulse-simple)
 * ====================================================================== */
typedef struct pa_simple pa_simple;
typedef struct { int format; uint32_t rate; uint8_t channels; } pa_sample_spec_;
typedef struct { uint32_t maxlength, tlength, prebuf, minreq, fragsize; } pa_buffer_attr_;

static pa_simple *(*p_new)(const char *, const char *, int, const char *, const char *, const pa_sample_spec_ *,
                           const void *, const pa_buffer_attr_ *, int *);
static int (*p_write)(pa_simple *, const void *, size_t, int *);
static int (*p_flush)(pa_simple *, int *);
static void (*p_free)(pa_simple *);

#define PA_SAMPLE_U8 0
#define PA_SAMPLE_S16LE 3
#define PA_SAMPLE_FLOAT32LE 5
#define PA_SAMPLE_S32LE 7
#define PA_SAMPLE_S24LE 9
#define PA_STREAM_PLAYBACK 1

static pthread_once_t pulse_once = PTHREAD_ONCE_INIT;
static int pulse_ok;

/* The stream format for a WAVEFORMATEX the runtime can play: PCM 8/16/24/32-bit or 32-bit float,
 * plain or WAVE_FORMAT_EXTENSIBLE, 1..8 channels (pulse has a default channel map up to 8). The
 * same check serves IsFormatSupported and Initialize, so both always agree. */
static int pick_format(const WAVEFORMATEX_ *f, int *pafmt)
{
    if (!f || f->nChannels < 1 || f->nChannels > 8 || f->nSamplesPerSec < 1000 || f->nSamplesPerSec > 384000)
        return 0;
    if (f->wBitsPerSample % 8 || f->nBlockAlign != f->nChannels * (f->wBitsPerSample / 8))
        return 0;
    WORD tag = f->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE_ *x = (const WAVEFORMATEXTENSIBLE_ *)f;
        if (f->cbSize < sizeof *x - sizeof x->Format || memcmp(&x->SubFormat.d2, ks_subtype_tail, 12) ||
            x->SubFormat.d1 > 0xFFFF)
            return 0;
        tag = (WORD)x->SubFormat.d1;
    }
    int pf = -1;
    if (tag == WAVE_FORMAT_PCM)
        pf = f->wBitsPerSample == 8    ? PA_SAMPLE_U8
             : f->wBitsPerSample == 16 ? PA_SAMPLE_S16LE
             : f->wBitsPerSample == 24 ? PA_SAMPLE_S24LE
             : f->wBitsPerSample == 32 ? PA_SAMPLE_S32LE
                                       : -1;
    else if (tag == WAVE_FORMAT_IEEE_FLOAT && f->wBitsPerSample == 32)
        pf = PA_SAMPLE_FLOAT32LE;
    if (pf < 0)
        return 0;
    if (pafmt)
        *pafmt = pf;
    return 1;
}

/* the server keeps about two periods (at least 40 ms) queued: enough to ride out scheduling
 * jitter, short enough that the worker stays close to the application's writes */
static pa_simple *pulse_open(int pafmt, uint32_t rate, int channels, uint32_t block, uint32_t period_frames)
{
    pa_sample_spec_ ss = {pafmt, rate, (uint8_t)channels};
    uint32_t tl = period_frames * 2;
    if (tl < rate / 25)
        tl = rate / 25;
    pa_buffer_attr_ ba = {(uint32_t)-1, tl * block, (uint32_t)-1, period_frames * block, (uint32_t)-1};
    int err = 0;
    pa_simple *s = p_new(NULL, "anywin", PA_STREAM_PLAYBACK, NULL, "WASAPI", &ss, NULL, &ba, &err);
    TRACE("mmdevapi: pa_simple_new(fmt=%d rate=%u ch=%d) -> %p err=%d\n", pafmt, rate, channels, (void *)s, err);
    return s;
}

/* Loads libpulse-simple and checks that a server answers with a throw-away stream, so the
 * endpoint is advertised only when playback can actually open. */
static void pulse_load(void)
{
    if (!_DYNAMIC)
        return; /* a static ELF cannot dlopen reliably: no endpoint */
    void *h = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_GLOBAL);
    if (!h)
        return;
    p_new = dlsym(h, "pa_simple_new");
    p_write = dlsym(h, "pa_simple_write");
    p_flush = dlsym(h, "pa_simple_flush");
    p_free = dlsym(h, "pa_simple_free");
    if (!p_new || !p_write || !p_flush || !p_free)
        return;
    pa_simple *s = pulse_open(PA_SAMPLE_FLOAT32LE, MIX_RATE, MIX_CHANNELS, 8, MIX_RATE / 100);
    if (s) {
        p_free(s);
        pulse_ok = 1;
    }
    TRACE("mmdevapi: render endpoint %s\n", pulse_ok ? "available (PulseAudio)" : "unavailable");
}

static int endpoint_available(void)
{
    pthread_once(&pulse_once, pulse_load);
    return pulse_ok;
}

/* ======================================================================
 * objects
 * ====================================================================== */
typedef struct { const void *vtbl; LONG refs; } ca_obj; /* enumerator, device, property store */
typedef struct { const void *vtbl; LONG refs; UINT count; } ca_collection;
/* the endpoint: IMMDevice, and IMMEndpoint as a second interface of the same object */
typedef struct { const void *vtbl; LONG refs; const void *ep_vtbl; } ca_device;

typedef struct ca_client {
    const void *vtbl;
    LONG refs;
    pthread_mutex_t m;
    pthread_cond_t cv;
    /* set by Initialize */
    int inited, event_mode, pafmt, channels;
    uint32_t rate, block, buffer_frames, period_frames;
    uint8_t silence;
    uint8_t *ring, *stage, *chunk; /* endpoint buffer, GetBuffer packet, one period for pulse */
    uint32_t rd, fill;             /* ring read position and queued frames */
    int granted;                   /* a GetBuffer packet is outstanding */
    uint32_t granted_frames;
    /* playback */
    HANDLE event;
    pa_simple *pa;
    pthread_t worker;
    int worker_up, started, busy, quit, failed;
} ca_client;

typedef struct { const void *vtbl; LONG refs; ca_client *client; } ca_render;

static const void *const enum_vtbl[], *const dev_vtbl[], *const ep_vtbl[], *const coll_vtbl[], *const ps_vtbl[];
static const void *const client_vtbl[], *const render_vtbl[];

static LONG ref_inc(LONG *r) { return __atomic_add_fetch(r, 1, __ATOMIC_ACQ_REL); }
static LONG ref_dec(LONG *r) { return __atomic_sub_fetch(r, 1, __ATOMIC_ACQ_REL); }

static void *new_obj(const void *vtbl, size_t size)
{
    ca_obj *o = calloc(1, size);
    if (o) {
        o->vtbl = vtbl;
        o->refs = 1;
    }
    return o;
}

/* shared IUnknown for the objects that expose one interface and free themselves */
static HRESULT obj_qi(void *This, const GUID_S *iid, void **out, const GUID_S *own)
{
    if (!out)
        return E_POINTER;
    if (guid_eq(iid, &IID_IUnknown_) || guid_eq(iid, own)) {
        ref_inc(&((ca_obj *)This)->refs);
        *out = This;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI obj_addref(void *This) { return (ULONG)ref_inc(&((ca_obj *)This)->refs); }
static ULONG WINAPI obj_release(void *This)
{
    LONG r = ref_dec(&((ca_obj *)This)->refs);
    if (r == 0)
        free(This);
    return (ULONG)r;
}

static const WCHAR endpoint_id[] = {'{', '0', '.', '0', '.', '0', '.', '0', '0', '0', '0', '0', '0', '0', '0', '}',
                                    '.', 'a', 'n', 'y', 'w', 'i', 'n', '-', 'p', 'u', 'l', 's', 'e', 0};

static HRESULT new_device(void **out)
{
    ca_device *d = new_obj(dev_vtbl, sizeof(ca_device));
    if (d)
        d->ep_vtbl = ep_vtbl;
    *out = d;
    return d ? S_OK : E_OUTOFMEMORY;
}

/* the endpoint mix format: 32-bit float stereo at 48 kHz, WAVE_FORMAT_EXTENSIBLE */
static WAVEFORMATEX_ *alloc_mix_format(void)
{
    WAVEFORMATEXTENSIBLE_ *x = __aw_ole32_CoTaskMemAlloc(sizeof *x);
    if (!x)
        return NULL;
    memset(x, 0, sizeof *x);
    x->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    x->Format.nChannels = MIX_CHANNELS;
    x->Format.nSamplesPerSec = MIX_RATE;
    x->Format.wBitsPerSample = 32;
    x->Format.nBlockAlign = MIX_CHANNELS * 4;
    x->Format.nAvgBytesPerSec = MIX_RATE * MIX_CHANNELS * 4;
    x->Format.cbSize = sizeof *x - sizeof x->Format;
    x->wValidBitsPerSample = 32;
    x->dwChannelMask = 0x3; /* SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT */
    x->SubFormat.d1 = WAVE_FORMAT_IEEE_FLOAT;
    memcpy(&x->SubFormat.d2, ks_subtype_tail, 12);
    return &x->Format;
}

/* ======================================================================
 * IMMDeviceEnumerator
 * ====================================================================== */
static HRESULT WINAPI en_qi(void *This, const GUID_S *iid, void **out)
{
    return obj_qi(This, iid, out, &IID_IMMDeviceEnumerator);
}
static HRESULT WINAPI en_EnumAudioEndpoints(void *This, int flow, DWORD mask, void **out)
{
    (void)This;
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (flow < E_RENDER || flow > E_ALL || !mask || (mask & ~DEVICE_STATEMASK_ALL))
        return E_INVALIDARG;
    ca_collection *c = new_obj(coll_vtbl, sizeof *c);
    if (!c)
        return E_OUTOFMEMORY;
    c->count = (flow != E_CAPTURE && (mask & DEVICE_STATE_ACTIVE) && endpoint_available()) ? 1 : 0;
    TRACE("mmdevapi: EnumAudioEndpoints flow=%d mask=%x -> %u\n", flow, mask, c->count);
    *out = c;
    return S_OK;
}
static HRESULT WINAPI en_GetDefaultAudioEndpoint(void *This, int flow, int role, void **out)
{
    (void)This;
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (flow < E_RENDER || flow >= E_ALL || role < 0 || role >= ROLE_COUNT)
        return E_INVALIDARG;
    TRACE("mmdevapi: GetDefaultAudioEndpoint flow=%d role=%d\n", flow, role);
    if (flow != E_RENDER || !endpoint_available())
        return E_NOTFOUND;
    return new_device(out);
}
static HRESULT WINAPI en_GetDevice(void *This, const WCHAR *id, void **out)
{
    (void)This;
    if (out)
        *out = NULL;
    if (!id || !out)
        return E_POINTER;
    size_t i = 0;
    while (endpoint_id[i] && id[i] == endpoint_id[i])
        i++;
    if (id[i] != endpoint_id[i] || !endpoint_available())
        return E_NOTFOUND;
    return new_device(out);
}
/* The one endpoint never changes state, so a registered client is correctly never notified. */
static HRESULT WINAPI en_RegisterEndpointNotificationCallback(void *This, void *client)
{
    (void)This;
    return client ? S_OK : E_POINTER;
}
static HRESULT WINAPI en_UnregisterEndpointNotificationCallback(void *This, void *client)
{
    (void)This;
    return client ? S_OK : E_POINTER;
}

/* ======================================================================
 * IMMDeviceCollection
 * ====================================================================== */
static HRESULT WINAPI co_qi(void *This, const GUID_S *iid, void **out)
{
    return obj_qi(This, iid, out, &IID_IMMDeviceCollection);
}
static HRESULT WINAPI co_GetCount(void *This, UINT *n)
{
    if (!n)
        return E_POINTER;
    *n = ((ca_collection *)This)->count;
    return S_OK;
}
static HRESULT WINAPI co_Item(void *This, UINT i, void **out)
{
    if (!out)
        return E_POINTER;
    *out = NULL;
    if (i >= ((ca_collection *)This)->count)
        return E_INVALIDARG;
    return new_device(out);
}

/* ======================================================================
 * IMMDevice
 * ====================================================================== */
static HRESULT client_create(void **out);

static HRESULT WINAPI dev_qi(void *This, const GUID_S *iid, void **out)
{
    if (out && guid_eq(iid, &IID_IMMEndpoint)) {
        ca_device *d = This;
        ref_inc(&d->refs);
        *out = &d->ep_vtbl;
        return S_OK;
    }
    return obj_qi(This, iid, out, &IID_IMMDevice);
}
static HRESULT WINAPI dev_Activate(void *This, const GUID_S *iid, DWORD clsctx, void *params, void **out)
{
    (void)This;
    (void)clsctx;
    (void)params;
    if (!iid || !out)
        return E_POINTER;
    *out = NULL;
    TRACE("mmdevapi: IMMDevice::Activate iid=%08x\n", iid->d1);
    if (!guid_eq(iid, &IID_IAudioClient))
        return E_NOINTERFACE;
    return client_create(out);
}
static HRESULT WINAPI dev_OpenPropertyStore(void *This, DWORD access, void **out)
{
    (void)This;
    if (!out)
        return E_POINTER;
    *out = NULL;
    if ((access & 3) != STGM_READ)
        return E_ACCESSDENIED;
    *out = new_obj(ps_vtbl, sizeof(ca_obj));
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI dev_GetId(void *This, WCHAR **out)
{
    (void)This;
    if (!out)
        return E_POINTER;
    *out = __aw_ole32_CoTaskMemAlloc(sizeof endpoint_id);
    if (!*out)
        return E_OUTOFMEMORY;
    memcpy(*out, endpoint_id, sizeof endpoint_id);
    return S_OK;
}
static HRESULT WINAPI dev_GetState(void *This, DWORD *state)
{
    (void)This;
    if (!state)
        return E_POINTER;
    *state = DEVICE_STATE_ACTIVE;
    return S_OK;
}

/* ======================================================================
 * IMMEndpoint: the device's data flow. The one endpoint renders.
 * ====================================================================== */
static ca_device *ep_dev(void *This) { return (ca_device *)((uint8_t *)This - offsetof(ca_device, ep_vtbl)); }
static HRESULT WINAPI ep_qi(void *This, const GUID_S *iid, void **out) { return dev_qi(ep_dev(This), iid, out); }
static ULONG WINAPI ep_addref(void *This) { return obj_addref(ep_dev(This)); }
static ULONG WINAPI ep_release(void *This) { return obj_release(ep_dev(This)); }
static HRESULT WINAPI ep_GetDataFlow(void *This, int *flow)
{
    (void)This;
    if (!flow)
        return E_POINTER;
    *flow = E_RENDER;
    return S_OK;
}

/* ======================================================================
 * IPropertyStore (read-only): the endpoint's names, form factor and mix format
 * ====================================================================== */
#define VT_UI4 19
#define VT_LPWSTR 31
#define VT_BLOB 65

typedef struct { WORD vt, r1, r2, r3; union { uint32_t ul; void *p; struct { uint32_t cb; void *data; } blob; } u; } PROPVARIANT_;
typedef struct { GUID_S fmtid; DWORD pid; } PROPERTYKEY_;

enum { K_FRIENDLY_NAME, K_DEVICE_DESC, K_INTERFACE_NAME, K_FORM_FACTOR, K_DEVICE_FORMAT, K_COUNT };
static const PROPERTYKEY_ ca_keys[K_COUNT] = {
    {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14}, /* PKEY_Device_FriendlyName */
    {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 2},  /* PKEY_Device_DeviceDesc */
    {{0x026E516E, 0xB814, 0x414B, {0x83, 0xCD, 0x85, 0x6D, 0x6F, 0xEF, 0x48, 0x22}}, 2},  /* PKEY_DeviceInterface_FriendlyName */
    {{0x1DA5D803, 0xD492, 0x4EDD, {0x8C, 0x23, 0xE0, 0xC0, 0xFF, 0xEE, 0x7F, 0x0E}}, 0},  /* PKEY_AudioEndpoint_FormFactor */
    {{0xF19F064D, 0x082C, 0x4E27, {0xBC, 0x73, 0x68, 0x82, 0xA1, 0xBB, 0x8E, 0x4C}}, 0},  /* PKEY_AudioEngine_DeviceFormat */
};

static HRESULT WINAPI ps_qi(void *This, const GUID_S *iid, void **out)
{
    return obj_qi(This, iid, out, &IID_IPropertyStore);
}
static HRESULT WINAPI ps_GetCount(void *This, DWORD *n)
{
    (void)This;
    if (!n)
        return E_POINTER;
    *n = K_COUNT;
    return S_OK;
}
static HRESULT WINAPI ps_GetAt(void *This, DWORD i, PROPERTYKEY_ *key)
{
    (void)This;
    if (!key)
        return E_POINTER;
    if (i >= K_COUNT)
        return E_INVALIDARG;
    *key = ca_keys[i];
    return S_OK;
}
static HRESULT WINAPI ps_GetValue(void *This, const PROPERTYKEY_ *key, PROPVARIANT_ *pv)
{
    (void)This;
    if (!key || !pv)
        return E_POINTER;
    memset(pv, 0, sizeof *pv);
    int k = 0;
    while (k < K_COUNT && !(guid_eq(&key->fmtid, &ca_keys[k].fmtid) && key->pid == ca_keys[k].pid))
        k++;
    switch (k) {
    case K_FRIENDLY_NAME:
    case K_DEVICE_DESC:
    case K_INTERFACE_NAME:
        pv->u.p = aw_u2w(k == K_FRIENDLY_NAME ? "Speakers (anywin)" : k == K_DEVICE_DESC ? "Speakers" : "anywin", -1);
        if (!pv->u.p)
            return E_OUTOFMEMORY;
        pv->vt = VT_LPWSTR;
        return S_OK;
    case K_FORM_FACTOR:
        pv->vt = VT_UI4;
        pv->u.ul = 1; /* Speakers */
        return S_OK;
    case K_DEVICE_FORMAT:
        pv->u.blob.data = alloc_mix_format();
        if (!pv->u.blob.data)
            return E_OUTOFMEMORY;
        pv->u.blob.cb = sizeof(WAVEFORMATEXTENSIBLE_);
        pv->vt = VT_BLOB;
        return S_OK;
    }
    return S_OK; /* unknown key: VT_EMPTY */
}
static HRESULT WINAPI ps_SetValue(void *This, const PROPERTYKEY_ *key, const PROPVARIANT_ *pv)
{
    (void)This;
    (void)key;
    (void)pv;
    return STG_E_ACCESSDENIED;
}
static HRESULT WINAPI ps_Commit(void *This)
{
    (void)This;
    return STG_E_ACCESSDENIED;
}

/* ======================================================================
 * IAudioClient
 * ====================================================================== */
static void *client_worker(void *arg)
{
    ca_client *c = arg;
    size_t chunk_bytes = (size_t)c->period_frames * c->block;
    pthread_mutex_lock(&c->m);
    for (;;) {
        while (!c->quit && !c->started) {
            if (c->busy) {
                c->busy = 0;
                pthread_cond_broadcast(&c->cv); /* Stop waits for this */
            }
            pthread_cond_wait(&c->cv, &c->m);
        }
        if (c->quit)
            break;
        c->busy = 1;
        /* one period from the ring, padded with silence on underrun */
        uint32_t n = c->fill < c->period_frames ? c->fill : c->period_frames;
        size_t off = (size_t)c->rd * c->block, len = (size_t)n * c->block;
        size_t ring_bytes = (size_t)c->buffer_frames * c->block, first = ring_bytes - off;
        if (first >= len)
            memcpy(c->chunk, c->ring + off, len);
        else {
            memcpy(c->chunk, c->ring + off, first);
            memcpy(c->chunk + first, c->ring, len - first);
        }
        memset(c->chunk + len, c->silence, chunk_bytes - len);
        c->rd = (c->rd + n) % c->buffer_frames;
        c->fill -= n;
        pthread_mutex_unlock(&c->m);
        int err = 0;
        int r = p_write(c->pa, c->chunk, chunk_bytes, &err); /* blocks: the server paces this loop */
        pthread_mutex_lock(&c->m);
        if (r < 0) {
            TRACE("mmdevapi: pa_simple_write failed err=%d: stream invalidated\n", err);
            c->failed = 1;
            c->started = 0;
        }
        if (c->event_mode && c->event)
            __aw_kernel32_SetEvent(c->event); /* also wakes a waiter to see the failure */
    }
    pthread_mutex_unlock(&c->m);
    return NULL;
}

static void client_dispose(ca_client *c)
{
    if (c->worker_up) {
        pthread_mutex_lock(&c->m);
        c->quit = 1;
        pthread_cond_broadcast(&c->cv);
        pthread_mutex_unlock(&c->m);
        pthread_join(c->worker, NULL);
    }
    if (c->pa)
        p_free(c->pa);
    free(c->ring);
    free(c->stage);
    free(c->chunk);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->m);
    free(c);
}

static HRESULT client_create(void **out)
{
    ca_client *c = new_obj(client_vtbl, sizeof *c);
    if (!c)
        return E_OUTOFMEMORY;
    if (pthread_mutex_init(&c->m, NULL)) {
        free(c);
        return E_OUTOFMEMORY;
    }
    if (pthread_cond_init(&c->cv, NULL)) {
        pthread_mutex_destroy(&c->m);
        free(c);
        return E_OUTOFMEMORY;
    }
    *out = c;
    return S_OK;
}

static HRESULT WINAPI cl_qi(void *This, const GUID_S *iid, void **out)
{
    return obj_qi(This, iid, out, &IID_IAudioClient);
}
static ULONG WINAPI cl_release(void *This)
{
    ca_client *c = This;
    LONG r = ref_dec(&c->refs);
    if (r == 0)
        client_dispose(c);
    return (ULONG)r;
}

static HRESULT WINAPI cl_Initialize(void *This, int share, DWORD flags, long long dur, long long period,
                                    const WAVEFORMATEX_ *fmt, const GUID_S *session)
{
    (void)period;
    (void)session;
    ca_client *c = This;
    if (!fmt)
        return E_POINTER;
    TRACE("mmdevapi: Initialize share=%d flags=%x dur=%lld tag=%x ch=%u rate=%u bits=%u\n", share, flags, dur,
          fmt->wFormatTag, fmt->nChannels, fmt->nSamplesPerSec, fmt->wBitsPerSample);
    if (share != AUDCLNT_SHAREMODE_SHARED)
        return AUDCLNT_E_EXCLUSIVE_MODE_NOT_ALLOWED;
    if (dur < 0)
        return E_INVALIDARG;
    int pafmt;
    if (!pick_format(fmt, &pafmt))
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    pthread_mutex_lock(&c->m);
    HRESULT hr = S_OK;
    if (c->inited) {
        hr = AUDCLNT_E_ALREADY_INITIALIZED;
        goto out;
    }
    if (dur > 20 * REFTIMES_PER_SEC) { /* more than 20 s of buffer */
        hr = AUDCLNT_E_BUFFER_SIZE_ERROR;
        goto out;
    }
    uint32_t rate = fmt->nSamplesPerSec, period_frames = (rate + 99) / 100; /* 10 ms */
    /* at least the requested duration, rounded up to whole frames, and never under two periods */
    long long frames = (dur * rate + REFTIMES_PER_SEC - 1) / REFTIMES_PER_SEC;
    if (frames < 2LL * period_frames)
        frames = 2LL * period_frames;
    uint32_t block = fmt->nBlockAlign;
    c->ring = malloc((size_t)frames * block);
    c->stage = malloc((size_t)frames * block);
    c->chunk = malloc((size_t)period_frames * block);
    if (!c->ring || !c->stage || !c->chunk) {
        free(c->ring);
        free(c->stage);
        free(c->chunk);
        c->ring = c->stage = c->chunk = NULL;
        hr = E_OUTOFMEMORY;
        goto out;
    }
    c->pafmt = pafmt;
    c->channels = fmt->nChannels;
    c->rate = rate;
    c->block = block;
    c->buffer_frames = (uint32_t)frames;
    c->period_frames = period_frames;
    c->silence = pafmt == PA_SAMPLE_U8 ? 0x80 : 0;
    c->event_mode = (flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0;
    c->inited = 1;
    TRACE("mmdevapi: Initialize -> %u frames, period %u, event=%d\n", c->buffer_frames, period_frames, c->event_mode);
out:
    pthread_mutex_unlock(&c->m);
    return hr;
}

/* the state checks shared by the methods that need an initialized, valid stream */
static HRESULT stream_state(ca_client *c)
{
    if (!c->inited)
        return AUDCLNT_E_NOT_INITIALIZED;
    if (c->failed)
        return AUDCLNT_E_DEVICE_INVALIDATED;
    return S_OK;
}

static HRESULT WINAPI cl_GetBufferSize(void *This, UINT *frames)
{
    ca_client *c = This;
    if (!frames)
        return E_POINTER;
    if (!c->inited)
        return AUDCLNT_E_NOT_INITIALIZED;
    *frames = c->buffer_frames;
    return S_OK;
}
static HRESULT WINAPI cl_GetStreamLatency(void *This, long long *lat)
{
    ca_client *c = This;
    if (!lat)
        return E_POINTER;
    if (!c->inited)
        return AUDCLNT_E_NOT_INITIALIZED;
    uint32_t tl = c->period_frames * 2 > c->rate / 25 ? c->period_frames * 2 : c->rate / 25; /* see pulse_open */
    *lat = (long long)tl * REFTIMES_PER_SEC / c->rate;
    return S_OK;
}
static HRESULT WINAPI cl_GetCurrentPadding(void *This, UINT *pad)
{
    ca_client *c = This;
    if (!pad)
        return E_POINTER;
    pthread_mutex_lock(&c->m);
    HRESULT hr = stream_state(c);
    *pad = hr == S_OK ? c->fill : 0;
    pthread_mutex_unlock(&c->m);
    return hr;
}
static HRESULT WINAPI cl_IsFormatSupported(void *This, int share, const WAVEFORMATEX_ *fmt, WAVEFORMATEX_ **closest)
{
    (void)This;
    if (closest)
        *closest = NULL;
    if (!fmt)
        return E_POINTER;
    if (share != AUDCLNT_SHAREMODE_SHARED)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    if (pick_format(fmt, NULL))
        return S_OK;
    if (!closest)
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    *closest = alloc_mix_format(); /* the mix format always initializes */
    return *closest ? S_FALSE : E_OUTOFMEMORY;
}
static HRESULT WINAPI cl_GetMixFormat(void *This, WAVEFORMATEX_ **out)
{
    (void)This;
    if (!out)
        return E_POINTER;
    *out = alloc_mix_format();
    return *out ? S_OK : E_OUTOFMEMORY;
}
static HRESULT WINAPI cl_GetDevicePeriod(void *This, long long *def, long long *mn)
{
    (void)This;
    if (!def && !mn)
        return E_POINTER;
    if (def)
        *def = REFTIMES_PER_SEC / 100; /* the worker's 10 ms period */
    if (mn)
        *mn = REFTIMES_PER_SEC / 100;
    return S_OK;
}
static HRESULT WINAPI cl_Start(void *This)
{
    ca_client *c = This;
    pthread_mutex_lock(&c->m);
    HRESULT hr = stream_state(c);
    if (hr != S_OK)
        goto out;
    if (c->started) {
        hr = AUDCLNT_E_NOT_STOPPED;
        goto out;
    }
    if (c->event_mode && !c->event) {
        hr = AUDCLNT_E_EVENTHANDLE_NOT_SET;
        goto out;
    }
    /* the stream and the worker are created once and kept across Stop/Start */
    if (!c->pa) {
        if (!endpoint_available() ||
            !(c->pa = pulse_open(c->pafmt, c->rate, c->channels, c->block, c->period_frames))) {
            hr = AUDCLNT_E_DEVICE_INVALIDATED;
            goto out;
        }
    }
    if (!c->worker_up) {
        if (pthread_create(&c->worker, NULL, client_worker, c)) {
            hr = E_OUTOFMEMORY; /* stays stopped; Start can be retried */
            goto out;
        }
        c->worker_up = 1;
    }
    c->started = 1;
    pthread_cond_broadcast(&c->cv);
    TRACE("mmdevapi: Start (%u frames queued)\n", c->fill);
out:
    pthread_mutex_unlock(&c->m);
    return hr;
}
/* Returns once the worker has finished its current period: no frame is written and no event is
 * signaled after Stop returns. Queued frames stay in the ring for the next Start. */
static HRESULT WINAPI cl_Stop(void *This)
{
    ca_client *c = This;
    pthread_mutex_lock(&c->m);
    HRESULT hr = c->inited ? (c->started ? S_OK : S_FALSE) : AUDCLNT_E_NOT_INITIALIZED;
    c->started = 0;
    pthread_cond_broadcast(&c->cv);
    while (c->busy)
        pthread_cond_wait(&c->cv, &c->m);
    pthread_mutex_unlock(&c->m);
    return hr;
}
static HRESULT WINAPI cl_Reset(void *This)
{
    ca_client *c = This;
    pthread_mutex_lock(&c->m);
    HRESULT hr = stream_state(c);
    if (hr == S_OK && c->started)
        hr = AUDCLNT_E_NOT_STOPPED;
    else if (hr == S_OK && c->granted)
        hr = AUDCLNT_E_BUFFER_OPERATION_PENDING;
    if (hr == S_OK) {
        c->rd = c->fill = 0;
        int err = 0;
        if (c->pa && p_flush(c->pa, &err) < 0) { /* the worker is idle: Stop waited for it */
            c->failed = 1;
            hr = AUDCLNT_E_DEVICE_INVALIDATED;
        }
    }
    pthread_mutex_unlock(&c->m);
    return hr;
}
static HRESULT WINAPI cl_SetEventHandle(void *This, HANDLE ev)
{
    ca_client *c = This;
    if (!ev)
        return E_INVALIDARG;
    pthread_mutex_lock(&c->m);
    HRESULT hr = !c->inited ? AUDCLNT_E_NOT_INITIALIZED : !c->event_mode ? AUDCLNT_E_EVENTHANDLE_NOT_EXPECTED : S_OK;
    if (hr == S_OK)
        c->event = ev;
    pthread_mutex_unlock(&c->m);
    return hr;
}
static HRESULT WINAPI cl_GetService(void *This, const GUID_S *iid, void **out)
{
    ca_client *c = This;
    if (!iid || !out)
        return E_POINTER;
    *out = NULL;
    if (!c->inited)
        return AUDCLNT_E_NOT_INITIALIZED;
    TRACE("mmdevapi: GetService iid=%08x\n", iid->d1);
    if (!guid_eq(iid, &IID_IAudioRenderClient))
        return E_NOINTERFACE;
    ca_render *r = new_obj(render_vtbl, sizeof *r);
    if (!r)
        return E_OUTOFMEMORY;
    r->client = c;
    ref_inc(&c->refs);
    *out = r;
    return S_OK;
}

/* ======================================================================
 * IAudioRenderClient
 * ====================================================================== */
static HRESULT WINAPI rc_qi(void *This, const GUID_S *iid, void **out)
{
    return obj_qi(This, iid, out, &IID_IAudioRenderClient);
}
static ULONG WINAPI rc_release(void *This)
{
    ca_render *r = This;
    LONG n = ref_dec(&r->refs);
    if (n == 0) {
        cl_release(r->client); /* the last reference to the client may be this one */
        free(r);
    }
    return (ULONG)n;
}
static HRESULT WINAPI rc_GetBuffer(void *This, UINT frames, BYTE **data)
{
    ca_client *c = ((ca_render *)This)->client;
    if (!data)
        return E_POINTER;
    *data = NULL;
    pthread_mutex_lock(&c->m);
    HRESULT hr = stream_state(c);
    if (hr == S_OK && c->granted)
        hr = AUDCLNT_E_OUT_OF_ORDER;
    else if (hr == S_OK && frames > c->buffer_frames - c->fill)
        hr = AUDCLNT_E_BUFFER_TOO_LARGE;
    if (hr == S_OK && frames) {
        c->granted = 1;
        c->granted_frames = frames;
        *data = c->stage;
    }
    pthread_mutex_unlock(&c->m);
    return hr;
}
static HRESULT WINAPI rc_ReleaseBuffer(void *This, UINT frames, DWORD flags)
{
    ca_client *c = ((ca_render *)This)->client;
    pthread_mutex_lock(&c->m);
    HRESULT hr = stream_state(c);
    if (hr != S_OK || (!c->granted && !frames))
        goto out;
    if (!c->granted) {
        hr = AUDCLNT_E_OUT_OF_ORDER;
        goto out;
    }
    if (frames > c->granted_frames) {
        hr = AUDCLNT_E_INVALID_SIZE;
        goto out;
    }
    size_t len = (size_t)frames * c->block;
    if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
        memset(c->stage, c->silence, len);
    /* GetBuffer granted at most the free space, so the packet fits behind the queued frames */
    size_t ring_bytes = (size_t)c->buffer_frames * c->block;
    size_t off = (size_t)((c->rd + c->fill) % c->buffer_frames) * c->block, first = ring_bytes - off;
    if (first >= len)
        memcpy(c->ring + off, c->stage, len);
    else {
        memcpy(c->ring + off, c->stage, first);
        memcpy(c->ring, c->stage + first, len - first);
    }
    c->fill += frames;
    c->granted = 0;
out:
    pthread_mutex_unlock(&c->m);
    return hr;
}

/* ======================================================================
 * vtables and activation
 * ====================================================================== */
static const void *const enum_vtbl[] = {
    (void *)en_qi, (void *)obj_addref, (void *)obj_release, (void *)en_EnumAudioEndpoints,
    (void *)en_GetDefaultAudioEndpoint, (void *)en_GetDevice, (void *)en_RegisterEndpointNotificationCallback,
    (void *)en_UnregisterEndpointNotificationCallback};
static const void *const coll_vtbl[] = {(void *)co_qi, (void *)obj_addref, (void *)obj_release, (void *)co_GetCount,
                                        (void *)co_Item};
static const void *const dev_vtbl[] = {(void *)dev_qi,    (void *)obj_addref,         (void *)obj_release,
                                       (void *)dev_Activate, (void *)dev_OpenPropertyStore, (void *)dev_GetId,
                                       (void *)dev_GetState};
static const void *const ep_vtbl[] = {(void *)ep_qi, (void *)ep_addref, (void *)ep_release, (void *)ep_GetDataFlow};
static const void *const ps_vtbl[] = {(void *)ps_qi,       (void *)obj_addref, (void *)obj_release,
                                      (void *)ps_GetCount, (void *)ps_GetAt,   (void *)ps_GetValue,
                                      (void *)ps_SetValue, (void *)ps_Commit};
static const void *const client_vtbl[] = {
    (void *)cl_qi,          (void *)obj_addref,          (void *)cl_release,         (void *)cl_Initialize,
    (void *)cl_GetBufferSize, (void *)cl_GetStreamLatency, (void *)cl_GetCurrentPadding, (void *)cl_IsFormatSupported,
    (void *)cl_GetMixFormat, (void *)cl_GetDevicePeriod,  (void *)cl_Start,           (void *)cl_Stop,
    (void *)cl_Reset,       (void *)cl_SetEventHandle,   (void *)cl_GetService};
static const void *const render_vtbl[] = {(void *)rc_qi, (void *)obj_addref, (void *)rc_release, (void *)rc_GetBuffer,
                                          (void *)rc_ReleaseBuffer};

/* ole32!CoCreateInstance for the classes this module implements; REGDB_E_CLASSNOTREG for any
 * other class or a request that cannot be served in process. */
HRESULT aw_mmdevapi_create(const void *clsid, void *outer, DWORD ctx, const void *iid, void **out)
{
    if (out)
        *out = NULL;
    if (!guid_eq(clsid, &CLSID_MMDeviceEnumerator) || !(ctx & (CLSCTX_INPROC_SERVER | CLSCTX_INPROC_HANDLER)))
        return REGDB_E_CLASSNOTREG;
    if (!out || !iid)
        return E_POINTER;
    if (outer)
        return CLASS_E_NOAGGREGATION;
    void *e = new_obj(enum_vtbl, sizeof(ca_obj));
    if (!e)
        return E_OUTOFMEMORY;
    HRESULT hr = en_qi(e, iid, out);
    obj_release(e);
    TRACE("mmdevapi: CoCreateInstance(MMDeviceEnumerator, iid=%08x) -> %x\n", ((const GUID_S *)iid)->d1, (unsigned)hr);
    return hr;
}
