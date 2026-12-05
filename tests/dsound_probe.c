/* DirectSound probe (x86-64 and x86): device, primary and secondary buffers, Lock with wraparound, looping
 * playback with a moving play cursor, position notifications, volume/pan/frequency, 3D and notify
 * interfaces, EAX's IKsPropertySet, enumeration, capture, CoCreateInstance.
 *   dsound_probe [hold]      hold: keep a buffer playing for a few seconds at the end (the test script looks for
 *                            the output stream on the sound server)
 * Built with -DORD it creates the device through DirectSoundCreate8 imported by ordinal (11), as a game
 * linked against the DirectX SDK's import library does.
 * Prints "ok NAME" / "FAIL NAME" lines and "done fails=N"; exit status 0 when nothing failed. The same result
 * is expected with no audio device (static program, no sound server) and with one. */
#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

#ifdef ORD
HRESULT WINAPI DSOrd8(LPCGUID, LPDIRECTSOUND8 *, LPUNKNOWN);
#endif

static int fails;
#define CHECK(name, cond)                                                                                  \
    do {                                                                                                   \
        if (cond)                                                                                          \
            printf("ok %s\n", name);                                                                       \
        else {                                                                                             \
            printf("FAIL %s\n", name);                                                                     \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)
#define CHECKHR(name, hr, want)                                                                            \
    do {                                                                                                   \
        HRESULT h_ = (hr);                                                                                 \
        if (h_ == (want))                                                                                  \
            printf("ok %s\n", name);                                                                       \
        else {                                                                                             \
            printf("FAIL %s (hr=%08lx, want %08lx)\n", name, (unsigned long)h_, (unsigned long)(HRESULT)(want)); \
            fails++;                                                                                       \
        }                                                                                                  \
    } while (0)

static const GUID IID_IKsPropertySet_ = {0x31EFAC30, 0x515C, 0x11D0, {0xA9, 0xAA, 0x00, 0xAA, 0x00, 0x61, 0xBE, 0x93}};

static int enum_count;
static int enum_first_null;
static BOOL CALLBACK enum_cb(LPGUID guid, LPCSTR desc, LPCSTR mod, LPVOID ctx)
{
    if (enum_count++ == 0)
        enum_first_null = guid == NULL && desc && !strcmp(desc, "Primary Sound Driver");
    return TRUE;
}
static int wenum_count;
static BOOL CALLBACK wenum_cb(LPGUID guid, LPCWSTR desc, LPCWSTR mod, LPVOID ctx)
{
    wenum_count++;
    return TRUE;
}

static void fill_sine(short *p, int frames, int freq_div)
{
    for (int i = 0; i < frames; i++)
        p[i] = (short)(8000 * sin(i * 6.2831853 / freq_div));
}

/* a mono 16-bit buffer description */
static void mk_desc(DSBUFFERDESC *d, WAVEFORMATEX *w, DWORD flags, DWORD frames, DWORD rate)
{
    memset(w, 0, sizeof *w);
    w->wFormatTag = WAVE_FORMAT_PCM;
    w->nChannels = 1;
    w->nSamplesPerSec = rate;
    w->wBitsPerSample = 16;
    w->nBlockAlign = 2;
    w->nAvgBytesPerSec = rate * 2;
    memset(d, 0, sizeof *d);
    d->dwSize = sizeof *d;
    d->dwFlags = flags;
    d->dwBufferBytes = frames * 2;
    d->lpwfxFormat = w;
}

int main(int argc, char **argv)
{
    int hold = argc > 1 && !strcmp(argv[1], "hold");
    HRESULT hr;
    IDirectSound8 *ds = NULL;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);

    CHECK("struct_sizes", sizeof(DS3DBUFFER) == 64 && sizeof(DS3DLISTENER) == 64 && sizeof(DSCAPS) == 96 && sizeof(DSBCAPS) == 20);
    /* the import by ordinal and by name are the same function */
    HMODULE m = LoadLibraryA("dsound.dll");
    CHECK("loadlibrary_dsound", m != NULL);
    CHECK("ordinal_11_is_DirectSoundCreate8",
          m && GetProcAddress(m, MAKEINTRESOURCEA(11)) && GetProcAddress(m, MAKEINTRESOURCEA(11)) == GetProcAddress(m, "DirectSoundCreate8"));
    CHECK("ordinal_1_is_DirectSoundCreate",
          m && GetProcAddress(m, MAKEINTRESOURCEA(1)) && GetProcAddress(m, MAKEINTRESOURCEA(1)) == GetProcAddress(m, "DirectSoundCreate"));

#ifdef ORD
    hr = DSOrd8(NULL, &ds, NULL);
    CHECKHR("DirectSoundCreate8_by_ordinal", hr, DS_OK);
#else
    hr = DirectSoundCreate8(NULL, &ds, NULL);
    CHECKHR("DirectSoundCreate8", hr, DS_OK);
#endif
    if (hr != DS_OK || !ds) {
        printf("done fails=%d\n", fails + 1);
        return 1;
    }
    CHECKHR("SetCooperativeLevel_priority", IDirectSound8_SetCooperativeLevel(ds, GetDesktopWindow(), DSSCL_PRIORITY), DS_OK);

    DSCAPS caps;
    memset(&caps, 0, sizeof caps);
    caps.dwSize = sizeof caps;
    CHECKHR("GetCaps", IDirectSound8_GetCaps(ds, &caps), DS_OK);
    CHECK("caps_rates", caps.dwMinSecondarySampleRate == DSBFREQUENCY_MIN && caps.dwMaxSecondarySampleRate >= 48000);
    CHECK("caps_formats", (caps.dwFlags & DSCAPS_SECONDARY16BIT) && (caps.dwFlags & DSCAPS_PRIMARYSTEREO));
    DWORD spk = 0;
    CHECKHR("GetSpeakerConfig", IDirectSound8_GetSpeakerConfig(ds, &spk), DS_OK);
    CHECKHR("Compact", IDirectSound8_Compact(ds), DS_OK);
    CHECKHR("Initialize_again", IDirectSound8_Initialize(ds, NULL), DSERR_ALREADYINITIALIZED);

    /* primary buffer: format, volume, 3D listener */
    DSBUFFERDESC pd;
    memset(&pd, 0, sizeof pd);
    pd.dwSize = sizeof pd;
    pd.dwFlags = DSBCAPS_PRIMARYBUFFER | DSBCAPS_CTRLVOLUME | DSBCAPS_CTRL3D;
    IDirectSoundBuffer *prim = NULL;
    CHECKHR("CreateSoundBuffer_primary", IDirectSound8_CreateSoundBuffer(ds, &pd, &prim, NULL), DS_OK);
    WAVEFORMATEX pw = {WAVE_FORMAT_PCM, 2, 44100, 44100 * 4, 4, 16, 0};
    CHECKHR("primary_SetFormat", prim ? IDirectSoundBuffer_SetFormat(prim, &pw) : E_FAIL, DS_OK);
    WAVEFORMATEX got;
    DWORD wrote = 0;
    memset(&got, 0xAA, sizeof got);
    CHECKHR("primary_GetFormat", prim ? IDirectSoundBuffer_GetFormat(prim, &got, sizeof got, &wrote) : E_FAIL, DS_OK);
    CHECK("primary_format_roundtrip", got.nChannels == 2 && got.nSamplesPerSec == 44100 && got.wBitsPerSample == 16 && got.nBlockAlign == 4);
    CHECKHR("primary_SetVolume", prim ? IDirectSoundBuffer_SetVolume(prim, -300) : E_FAIL, DS_OK);
    IDirectSound3DListener *lis = NULL;
    CHECKHR("primary_QI_3DListener", prim ? IDirectSoundBuffer_QueryInterface(prim, &IID_IDirectSound3DListener, (void **)&lis) : E_FAIL, DS_OK);
    if (lis) {
        CHECKHR("listener_SetPosition", IDirectSound3DListener_SetPosition(lis, 1.5f, 2.5f, 3.5f, DS3D_IMMEDIATE), DS_OK);
        D3DVECTOR v;
        IDirectSound3DListener_GetPosition(lis, &v);
        CHECK("listener_position_roundtrip", v.x == 1.5f && v.y == 2.5f && v.z == 3.5f);
        IDirectSound3DListener_SetRolloffFactor(lis, 2.0f, DS3D_DEFERRED);
        float ro = 0;
        IDirectSound3DListener_GetRolloffFactor(lis, &ro);
        CHECK("listener_deferred_not_applied", ro == 1.0f);
        IDirectSound3DListener_CommitDeferredSettings(lis);
        IDirectSound3DListener_GetRolloffFactor(lis, &ro);
        CHECK("listener_commit_applies", ro == 2.0f);
        IDirectSound3DListener_SetRolloffFactor(lis, 1.0f, DS3D_IMMEDIATE);
        IDirectSound3DListener_SetPosition(lis, 0, 0, 0, DS3D_IMMEDIATE);
        DS3DLISTENER all;
        memset(&all, 0, sizeof all);
        all.dwSize = sizeof all;
        CHECKHR("listener_GetAllParameters", IDirectSound3DListener_GetAllParameters(lis, &all), DS_OK);
        CHECK("listener_defaults", all.vOrientFront.z == 1.0f && all.vOrientTop.y == 1.0f && all.flDopplerFactor == 1.0f);
        IDirectSound3DListener_Release(lis);
    }

    /* a secondary buffer, one second of mono 22050 Hz */
    WAVEFORMATEX w;
    DSBUFFERDESC d;
    const DWORD frames = 22050, size = frames * 2;
    mk_desc(&d, &w, DSBCAPS_CTRLVOLUME | DSBCAPS_CTRLPAN | DSBCAPS_CTRLFREQUENCY | DSBCAPS_CTRLPOSITIONNOTIFY |
                        DSBCAPS_CTRL3D | DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_GLOBALFOCUS,
            frames, 22050);
    IDirectSoundBuffer *buf = NULL;
    CHECKHR("CreateSoundBuffer_secondary", IDirectSound8_CreateSoundBuffer(ds, &d, &buf, NULL), DS_OK);
    if (!buf) {
        printf("done fails=%d\n", fails + 1);
        return 1;
    }
    DSBCAPS bc;
    memset(&bc, 0, sizeof bc);
    bc.dwSize = sizeof bc;
    CHECKHR("buffer_GetCaps", IDirectSoundBuffer_GetCaps(buf, &bc), DS_OK);
    CHECK("buffer_caps_size", bc.dwBufferBytes == size && (bc.dwFlags & DSBCAPS_CTRLVOLUME));
    IDirectSoundBuffer8 *buf8 = NULL;
    CHECKHR("QI_IDirectSoundBuffer8", IDirectSoundBuffer_QueryInterface(buf, &IID_IDirectSoundBuffer8, (void **)&buf8), DS_OK);
    if (buf8)
        IDirectSoundBuffer8_Release(buf8);

    /* Lock with wraparound: 300 bytes starting 100 bytes before the end */
    void *p1 = NULL, *p2 = NULL;
    DWORD n1 = 0, n2 = 0;
    CHECKHR("Lock_wrap", IDirectSoundBuffer_Lock(buf, size - 100, 300, &p1, &n1, &p2, &n2, 0), DS_OK);
    CHECK("Lock_wrap_parts", p1 && n1 == 100 && p2 && n2 == 200);
    if (p1 && p2) {
        memset(p1, 0x11, n1);
        memset(p2, 0x22, n2);
    }
    CHECKHR("Unlock_wrap", IDirectSoundBuffer_Unlock(buf, p1, n1, p2, n2), DS_OK);
    p1 = p2 = NULL;
    n1 = n2 = 0;
    CHECKHR("Lock_all", IDirectSoundBuffer_Lock(buf, 0, 0, &p1, &n1, &p2, &n2, DSBLOCK_ENTIREBUFFER), DS_OK);
    CHECK("Lock_all_one_part", p1 && n1 == size && !p2 && n2 == 0);
    CHECK("wrap_content", p1 && ((unsigned char *)p1)[0] == 0x22 && ((unsigned char *)p1)[199] == 0x22 &&
                              ((unsigned char *)p1)[200] == 0 && ((unsigned char *)p1)[size - 1] == 0x11);
    if (p1)
        fill_sine((short *)p1, frames, 50); /* 441 Hz at 22050 Hz */
    IDirectSoundBuffer_Unlock(buf, p1, n1, NULL, 0);
    CHECKHR("Lock_past_end", IDirectSoundBuffer_Lock(buf, size, 4, &p1, &n1, &p2, &n2, 0), E_INVALIDARG);
    CHECKHR("Lock_too_long", IDirectSoundBuffer_Lock(buf, 0, size + 2, &p1, &n1, &p2, &n2, 0), E_INVALIDARG);

    /* volume, pan, frequency */
    LONG lv = 1, lp = 1;
    DWORD fr = 0;
    CHECKHR("SetVolume", IDirectSoundBuffer_SetVolume(buf, -1234), DS_OK);
    IDirectSoundBuffer_GetVolume(buf, &lv);
    CHECK("volume_roundtrip", lv == -1234);
    CHECKHR("SetVolume_positive", IDirectSoundBuffer_SetVolume(buf, 1), E_INVALIDARG);
    CHECKHR("SetVolume_below_min", IDirectSoundBuffer_SetVolume(buf, -10001), E_INVALIDARG);
    CHECKHR("SetPan", IDirectSoundBuffer_SetPan(buf, -500), DS_OK);
    IDirectSoundBuffer_GetPan(buf, &lp);
    CHECK("pan_roundtrip", lp == -500);
    CHECKHR("SetPan_out_of_range", IDirectSoundBuffer_SetPan(buf, 10001), E_INVALIDARG);
    CHECKHR("SetFrequency", IDirectSoundBuffer_SetFrequency(buf, 33000), DS_OK);
    IDirectSoundBuffer_GetFrequency(buf, &fr);
    CHECK("frequency_roundtrip", fr == 33000);
    CHECKHR("SetFrequency_too_low", IDirectSoundBuffer_SetFrequency(buf, 50), E_INVALIDARG);
    CHECKHR("SetFrequency_original", IDirectSoundBuffer_SetFrequency(buf, DSBFREQUENCY_ORIGINAL), DS_OK);
    IDirectSoundBuffer_GetFrequency(buf, &fr);
    CHECK("frequency_original", fr == 22050);
    IDirectSoundBuffer_SetVolume(buf, 0);
    IDirectSoundBuffer_SetPan(buf, 0);

    /* interfaces: 3D buffer and notify yes, EAX's IKsPropertySet no */
    IDirectSound3DBuffer *b3 = NULL;
    CHECKHR("QI_3DBuffer", IDirectSoundBuffer_QueryInterface(buf, &IID_IDirectSound3DBuffer, (void **)&b3), DS_OK);
    if (b3) {
        DS3DBUFFER p3;
        memset(&p3, 0, sizeof p3);
        p3.dwSize = sizeof p3;
        CHECKHR("3DBuffer_GetAllParameters", IDirectSound3DBuffer_GetAllParameters(b3, &p3), DS_OK);
        CHECK("3DBuffer_defaults", p3.flMinDistance == 1.0f && p3.flMaxDistance > 1e6f && p3.dwMode == DS3DMODE_NORMAL &&
                                       p3.dwInsideConeAngle == 360 && p3.dwOutsideConeAngle == 360);
        CHECKHR("3DBuffer_SetPosition", IDirectSound3DBuffer_SetPosition(b3, 10.0f, 0.0f, 5.0f, DS3D_IMMEDIATE), DS_OK);
        D3DVECTOR v;
        IDirectSound3DBuffer_GetPosition(b3, &v);
        CHECK("3DBuffer_position_roundtrip", v.x == 10.0f && v.z == 5.0f);
        CHECKHR("3DBuffer_SetMinDistance", IDirectSound3DBuffer_SetMinDistance(b3, 2.0f, DS3D_IMMEDIATE), DS_OK);
        CHECKHR("3DBuffer_SetMinDistance_bad", IDirectSound3DBuffer_SetMinDistance(b3, -1.0f, DS3D_IMMEDIATE), E_INVALIDARG);
        CHECKHR("3DBuffer_SetMode", IDirectSound3DBuffer_SetMode(b3, DS3DMODE_HEADRELATIVE, DS3D_IMMEDIATE), DS_OK);
        DWORD mode = 99;
        IDirectSound3DBuffer_GetMode(b3, &mode);
        CHECK("3DBuffer_mode_roundtrip", mode == DS3DMODE_HEADRELATIVE);
        IDirectSound3DBuffer_SetMode(b3, DS3DMODE_NORMAL, DS3D_IMMEDIATE);
        IDirectSound3DBuffer_Release(b3);
    }
    void *ks = (void *)1;
    CHECKHR("QI_IKsPropertySet_refused", IDirectSoundBuffer_QueryInterface(buf, &IID_IKsPropertySet_, &ks), E_NOINTERFACE);
    CHECK("QI_IKsPropertySet_null_out", ks == NULL);

    /* notifications at byte 4000, 8000 (on the way) and when it stops */
    HANDLE ev1 = CreateEventA(NULL, FALSE, FALSE, NULL), ev2 = CreateEventA(NULL, FALSE, FALSE, NULL),
           evstop = CreateEventA(NULL, FALSE, FALSE, NULL);
    IDirectSoundNotify *nt = NULL;
    CHECKHR("QI_Notify", IDirectSoundBuffer_QueryInterface(buf, &IID_IDirectSoundNotify, (void **)&nt), DS_OK);
    if (nt) {
        DSBPOSITIONNOTIFY pn[3] = {{4000, ev1}, {8000, ev2}, {DSBPN_OFFSETSTOP, evstop}};
        CHECKHR("SetNotificationPositions", IDirectSoundNotify_SetNotificationPositions(nt, 3, pn), DS_OK);
        DSBPOSITIONNOTIFY bad = {size, ev1};
        CHECKHR("SetNotificationPositions_past_end", IDirectSoundNotify_SetNotificationPositions(nt, 1, &bad), E_INVALIDARG);
        CHECKHR("SetNotificationPositions_again", IDirectSoundNotify_SetNotificationPositions(nt, 3, pn), DS_OK);
        IDirectSoundNotify_Release(nt); /* the notification list belongs to the buffer */
    }

    /* a stopped buffer's cursors are the position, and SetCurrentPosition moves them */
    DWORD play = 1, write = 1, status = 0;
    CHECKHR("SetCurrentPosition", IDirectSoundBuffer_SetCurrentPosition(buf, 1000), DS_OK);
    IDirectSoundBuffer_GetCurrentPosition(buf, &play, &write);
    CHECK("stopped_cursors_at_position", play == 1000 && write == 1000);
    CHECKHR("SetCurrentPosition_past_end", IDirectSoundBuffer_SetCurrentPosition(buf, size), E_INVALIDARG);
    IDirectSoundBuffer_SetCurrentPosition(buf, 0);
    IDirectSoundBuffer_GetStatus(buf, &status);
    CHECK("status_stopped", !(status & DSBSTATUS_PLAYING));

    /* looping playback: the play cursor advances in real time, steadily */
    DWORD t0 = GetTickCount();
    CHECKHR("Play_looping", IDirectSoundBuffer_Play(buf, 0, 0, DSBPLAY_LOOPING), DS_OK);
    IDirectSoundBuffer_GetStatus(buf, &status);
    CHECK("status_playing_looping", (status & DSBSTATUS_PLAYING) && (status & DSBSTATUS_LOOPING));
    DWORD prev = 0, maxstep = 0, last = 0;
    int monotonic = 1;
    for (int i = 0; i < 8; i++) { /* 8 x 25 ms */
        Sleep(25);
        DWORD pl = 0, wr = 0;
        IDirectSoundBuffer_GetCurrentPosition(buf, &pl, &wr);
        if (pl < prev)
            monotonic = 0;
        if (pl - prev > maxstep)
            maxstep = pl - prev;
        prev = pl;
        last = pl;
        (void)wr;
    }
    DWORD elapsed = GetTickCount() - t0;
    DWORD expect = elapsed * 22050 * 2 / 1000; /* bytes at 22050 Hz mono 16 bit */
    printf("# play cursor %lu after %lu ms (expected about %lu), largest step %lu\n", (unsigned long)last, (unsigned long)elapsed,
           (unsigned long)expect, (unsigned long)maxstep);
    CHECK("cursor_monotonic", monotonic);
    CHECK("cursor_advances", last > expect / 3);
    CHECK("cursor_not_ahead", last < expect * 2 + 4000);
    CHECK("cursor_no_jump", maxstep < expect); /* no step as large as the whole interval */
    DWORD pl = 0, wr = 0;
    IDirectSoundBuffer_GetCurrentPosition(buf, &pl, &wr);
    CHECK("write_cursor_ahead_of_play", ((wr + size - pl) % size) > 0 && ((wr + size - pl) % size) < size / 4);
    Sleep(150);
    CHECK("notification_4000", WaitForSingleObject(ev1, 0) == WAIT_OBJECT_0);
    CHECK("notification_8000", WaitForSingleObject(ev2, 0) == WAIT_OBJECT_0);
    CHECK("no_stop_notification_while_playing", WaitForSingleObject(evstop, 0) == WAIT_TIMEOUT);

    /* frequency change takes effect on the running buffer: twice the rate, twice the speed */
    IDirectSoundBuffer_GetCurrentPosition(buf, &pl, &wr);
    DWORD ta = GetTickCount();
    IDirectSoundBuffer_SetFrequency(buf, 44100);
    Sleep(100);
    DWORD pl2 = 0;
    IDirectSoundBuffer_GetCurrentPosition(buf, &pl2, &wr);
    DWORD tb = GetTickCount() - ta;
    DWORD adv = (pl2 + size - pl) % size;
    DWORD want2 = tb * 44100 * 2 / 1000;
    printf("# at 44100 Hz the cursor moved %lu in %lu ms (about %lu expected)\n", (unsigned long)adv, (unsigned long)tb, (unsigned long)want2);
    CHECK("frequency_changes_speed", adv > want2 / 3 && adv < want2 * 2);
    IDirectSoundBuffer_SetFrequency(buf, DSBFREQUENCY_ORIGINAL);

    CHECKHR("Stop", IDirectSoundBuffer_Stop(buf), DS_OK);
    CHECK("stop_notification", WaitForSingleObject(evstop, 500) == WAIT_OBJECT_0);
    IDirectSoundBuffer_GetStatus(buf, &status);
    CHECK("status_after_stop", !(status & DSBSTATUS_PLAYING));
    DWORD s1 = 0, s2 = 0;
    IDirectSoundBuffer_GetCurrentPosition(buf, &s1, NULL);
    Sleep(60);
    IDirectSoundBuffer_GetCurrentPosition(buf, &s2, NULL);
    CHECK("stopped_cursor_holds", s1 == s2);

    /* a buffer that is not looping plays to the end and stops by itself, signalling its stop event */
    WAVEFORMATEX w2;
    DSBUFFERDESC d2;
    mk_desc(&d2, &w2, DSBCAPS_CTRLPOSITIONNOTIFY | DSBCAPS_GETCURRENTPOSITION2, 2205, 22050); /* 100 ms */
    IDirectSoundBuffer *shortb = NULL;
    CHECKHR("CreateSoundBuffer_short", IDirectSound8_CreateSoundBuffer(ds, &d2, &shortb, NULL), DS_OK);
    if (shortb) {
        HANDLE ends = CreateEventA(NULL, FALSE, FALSE, NULL);
        IDirectSoundNotify *sn = NULL;
        IDirectSoundBuffer_QueryInterface(shortb, &IID_IDirectSoundNotify, (void **)&sn);
        DSBPOSITIONNOTIFY spn = {DSBPN_OFFSETSTOP, ends};
        if (sn) {
            IDirectSoundNotify_SetNotificationPositions(sn, 1, &spn);
            IDirectSoundNotify_Release(sn);
        }
        DWORD ts = GetTickCount();
        CHECKHR("Play_once", IDirectSoundBuffer_Play(shortb, 0, 0, 0), DS_OK);
        DWORD wr_ = WaitForSingleObject(ends, 2000);
        DWORD took = GetTickCount() - ts;
        printf("# the 100 ms buffer stopped after %lu ms\n", (unsigned long)took);
        CHECK("play_once_stops", wr_ == WAIT_OBJECT_0 && took >= 60 && took < 600);
        IDirectSoundBuffer_GetStatus(shortb, &status);
        CHECK("play_once_status", !(status & DSBSTATUS_PLAYING));
        IDirectSoundBuffer_GetCurrentPosition(shortb, &s1, NULL);
        CHECK("play_once_rewinds", s1 == 0);
        CloseHandle(ends);
        IDirectSoundBuffer_Release(shortb);
    }

    /* a duplicate shares the data */
    IDirectSoundBuffer *dup = NULL;
    CHECKHR("DuplicateSoundBuffer", IDirectSound8_DuplicateSoundBuffer(ds, buf, &dup), DS_OK);
    if (dup) {
        void *a = NULL, *b = NULL;
        DWORD na = 0, nb = 0;
        IDirectSoundBuffer_Lock(buf, 0, 4, &a, &na, NULL, NULL, 0);
        *(unsigned *)a = 0xCAFEBABE;
        IDirectSoundBuffer_Unlock(buf, a, na, NULL, 0);
        IDirectSoundBuffer_Lock(dup, 0, 4, &b, &nb, NULL, NULL, 0);
        CHECK("duplicate_shares_data", b && *(unsigned *)b == 0xCAFEBABE);
        IDirectSoundBuffer_Unlock(dup, b, nb, NULL, 0);
        IDirectSoundBuffer_Release(dup);
    }

    /* DirectSoundBuffer without the matching CTRL flag: control unavailable, no notify interface */
    WAVEFORMATEX w3;
    DSBUFFERDESC d3;
    mk_desc(&d3, &w3, 0, 1000, 11025);
    IDirectSoundBuffer *plain = NULL;
    CHECKHR("CreateSoundBuffer_plain", IDirectSound8_CreateSoundBuffer(ds, &d3, &plain, NULL), DS_OK);
    if (plain) {
        CHECKHR("plain_SetVolume_unavailable", IDirectSoundBuffer_SetVolume(plain, -100), DSERR_CONTROLUNAVAIL);
        CHECKHR("plain_SetFrequency_unavailable", IDirectSoundBuffer_SetFrequency(plain, 8000), DSERR_CONTROLUNAVAIL);
        void *x = NULL;
        CHECKHR("plain_QI_notify_refused", IDirectSoundBuffer_QueryInterface(plain, &IID_IDirectSoundNotify, &x), E_NOINTERFACE);
        IDirectSoundBuffer_Release(plain);
    }
    WAVEFORMATEX w4;
    DSBUFFERDESC d4;
    mk_desc(&d4, &w4, DSBCAPS_CTRL3D, 1000, 22050);
    w4.nChannels = 2;
    w4.nBlockAlign = 4;
    w4.nAvgBytesPerSec = 22050 * 4;
    IDirectSoundBuffer *st3d = NULL;
    CHECKHR("CreateSoundBuffer_stereo_3d_refused", IDirectSound8_CreateSoundBuffer(ds, &d4, &st3d, NULL), E_INVALIDARG);
    w4.wFormatTag = 0x0002 /* WAVE_FORMAT_ADPCM */;
    d4.dwFlags = 0;
    CHECKHR("CreateSoundBuffer_adpcm_refused", IDirectSound8_CreateSoundBuffer(ds, &d4, &st3d, NULL), DSERR_BADFORMAT);

    /* an 8-bit stereo and a float buffer create and play */
    WAVEFORMATEX w8 = {WAVE_FORMAT_PCM, 2, 11025, 11025 * 2, 2, 8, 0};
    DSBUFFERDESC d8;
    memset(&d8, 0, sizeof d8);
    d8.dwSize = sizeof d8;
    d8.dwFlags = DSBCAPS_CTRLVOLUME;
    d8.dwBufferBytes = 2000;
    d8.lpwfxFormat = &w8;
    IDirectSoundBuffer *b8 = NULL;
    CHECKHR("CreateSoundBuffer_8bit_stereo", IDirectSound8_CreateSoundBuffer(ds, &d8, &b8, NULL), DS_OK);
    if (b8) {
        CHECKHR("Play_8bit_stereo", IDirectSoundBuffer_Play(b8, 0, 0, DSBPLAY_LOOPING), DS_OK);
        IDirectSoundBuffer_Stop(b8);
        IDirectSoundBuffer_Release(b8);
    }

    /* enumeration, capture, device ids */
    CHECKHR("DirectSoundEnumerateA", DirectSoundEnumerateA(enum_cb, NULL), DS_OK);
    CHECK("enumerate_primary_then_device", enum_count >= 2 && enum_first_null);
    CHECKHR("DirectSoundEnumerateW", DirectSoundEnumerateW(wenum_cb, NULL), DS_OK);
    CHECK("enumerate_w", wenum_count >= 2);
    GUID id;
    CHECKHR("GetDeviceID", GetDeviceID(&DSDEVID_DefaultPlayback, &id), DS_OK);
    LPDIRECTSOUNDCAPTURE cap = (LPDIRECTSOUNDCAPTURE)1;
    CHECKHR("DirectSoundCaptureCreate_no_driver", DirectSoundCaptureCreate(NULL, &cap, NULL), DSERR_NODRIVER);
    CHECK("DirectSoundCaptureCreate_null_out", cap == NULL);
    IDirectSound *ds1 = NULL;
    CHECKHR("DirectSoundCreate", DirectSoundCreate(NULL, &ds1, NULL), DS_OK);
    if (ds1)
        CHECK("DirectSoundCreate_release", IDirectSound_Release(ds1) == 0);

    /* the class through COM: uninitialized until Initialize */
    IDirectSound8 *com = NULL;
    hr = CoCreateInstance(&CLSID_DirectSound8, NULL, CLSCTX_INPROC_SERVER, &IID_IDirectSound8, (void **)&com);
    CHECKHR("CoCreateInstance_DirectSound8", hr, S_OK);
    if (com) {
        IDirectSoundBuffer *x = NULL;
        CHECKHR("com_uninitialized", IDirectSound8_CreateSoundBuffer(com, &d3, &x, NULL), DSERR_UNINITIALIZED);
        CHECKHR("com_Initialize", IDirectSound8_Initialize(com, NULL), DS_OK);
        CHECKHR("com_works_after_Initialize", IDirectSound8_CreateSoundBuffer(com, &d3, &x, NULL), DS_OK);
        if (x)
            IDirectSoundBuffer_Release(x);
        IDirectSound8_Release(com);
    }

    if (hold) {
        /* keep a looping buffer playing, so the sound server shows the stream */
        IDirectSoundBuffer_SetCurrentPosition(buf, 0);
        IDirectSoundBuffer_Play(buf, 0, 0, DSBPLAY_LOOPING);
        printf("playing\n");
        fflush(stdout);
        Sleep(3000);
        IDirectSoundBuffer_Stop(buf);
    }

    /* releasing in any order: the device stays until its last buffer is gone */
    CHECK("buffer_release_last", IDirectSoundBuffer_Release(buf) == 0);
    if (prim)
        IDirectSoundBuffer_Release(prim);
    CHECK("device_release_last", IDirectSound8_Release(ds) == 0);
    CloseHandle(ev1);
    CloseHandle(ev2);
    CloseHandle(evstop);
    printf("done fails=%d\n", fails);
    return fails != 0;
}
