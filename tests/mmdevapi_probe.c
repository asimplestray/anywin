/* Core Audio (WASAPI) regression probe.
 *
 *   mmdevapi_probe static    the program is linked statically: the enumerator must exist and report
 *                            no endpoint (E_NOTFOUND, empty collections) without crashing.
 *   mmdevapi_probe dynamic   drives the default render endpoint end to end: formats, an event-driven
 *                            shared-mode stream with prefill, padding that drains, Stop/Reset and
 *                            release in either order. Exits 77 only when the enumerator reports that
 *                            no endpoint exists (no sound server).
 *
 * COM activation errors (wrong class context, aggregation, unknown IID) are checked in both modes. */
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <stdio.h>
#include <string.h>

/* the GUIDs locally, so the probe does not need libuuid at link time */
static const GUID my_CLSID_MMDeviceEnumerator = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID my_IID_IUnknown = {0, 0, 0, {0xc0, 0, 0, 0, 0, 0, 0, 0x46}};
static const GUID my_IID_IMMDeviceEnumerator = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
static const GUID my_IID_IAudioClient = {0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID my_IID_IAudioRenderClient = {0xf294acfc, 0x3146, 0x4483, {0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2}};
static const GUID my_IID_IMMEndpoint = {0x1be09788, 0x6894, 0x4089, {0x85, 0x86, 0x9a, 0x2a, 0x6c, 0x26, 0x5a, 0xc5}};
static const GUID my_IID_IMMDevice = {0xd666063f, 0x1587, 0x4e43, {0x81, 0xf1, 0xb9, 0x48, 0xe8, 0x07, 0x36, 0x3f}};

#define MY_E_NOTFOUND ((HRESULT)0x80070490)

static int fails;

static void check(int ok, const char *what, HRESULT hr)
{
    if (ok)
        printf("ok %s\n", what);
    else {
        printf("FAIL %s (hr=0x%08lx)\n", what, (unsigned long)hr);
        fails++;
    }
}

static int finish(void)
{
    if (fails) {
        printf("mmdevapi: %d failure(s)\n", fails);
        return 1;
    }
    printf("mmdevapi: ok\n");
    return 0;
}

static void activation_errors(void)
{
    void *p = (void *)1;
    HRESULT hr = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_LOCAL_SERVER, &my_IID_IMMDeviceEnumerator, &p);
    check(hr == REGDB_E_CLASSNOTREG && !p, "CoCreateInstance(LOCAL_SERVER only) -> REGDB_E_CLASSNOTREG", hr);
    p = (void *)1;
    hr = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, (IUnknown *)&p, CLSCTX_ALL, &my_IID_IUnknown, &p);
    check(hr == CLASS_E_NOAGGREGATION && !p, "CoCreateInstance(aggregated) -> CLASS_E_NOAGGREGATION", hr);
    p = (void *)1;
    hr = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &my_IID_IAudioClient, &p);
    check(hr == E_NOINTERFACE && !p, "CoCreateInstance(IID_IAudioClient) -> E_NOINTERFACE", hr);
    p = NULL;
    hr = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER, &my_IID_IUnknown, &p);
    check(hr == S_OK && p, "CoCreateInstance(IID_IUnknown)", hr);
    if (p)
        ((IUnknown *)p)->lpVtbl->Release((IUnknown *)p);
}

static UINT collection_count(IMMDeviceEnumerator *en, EDataFlow flow, DWORD mask)
{
    IMMDeviceCollection *col = NULL;
    UINT n = 99;
    HRESULT hr = en->lpVtbl->EnumAudioEndpoints(en, flow, mask, &col);
    if (FAILED(hr) || !col)
        return 99;
    if (FAILED(col->lpVtbl->GetCount(col, &n)))
        n = 99;
    col->lpVtbl->Release(col);
    return n;
}

static int run_static(IMMDeviceEnumerator *en)
{
    IMMDevice *dev = (IMMDevice *)1;
    HRESULT hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    check(hr == MY_E_NOTFOUND && !dev, "static: GetDefaultAudioEndpoint -> E_NOTFOUND", hr);
    check(collection_count(en, eRender, DEVICE_STATE_ACTIVE) == 0, "static: render collection is empty", 0);
    IMMDeviceCollection *col = NULL;
    hr = en->lpVtbl->EnumAudioEndpoints(en, eAll, DEVICE_STATEMASK_ALL, &col);
    if (col) {
        IMMDevice *d = (IMMDevice *)1;
        hr = col->lpVtbl->Item(col, 0, &d);
        check(hr == E_INVALIDARG && !d, "static: Item(0) of an empty collection -> E_INVALIDARG", hr);
        col->lpVtbl->Release(col);
    } else
        check(0, "static: EnumAudioEndpoints(eAll)", hr);
    return 0;
}

static int run_dynamic(IMMDeviceEnumerator *en)
{
    IMMDevice *dev = NULL;
    HRESULT hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    if (hr == MY_E_NOTFOUND) {
        printf("mmdevapi: no render endpoint (no sound server)\n");
        return 77;
    }
    check(SUCCEEDED(hr) && dev, "GetDefaultAudioEndpoint(eRender)", hr);
    if (!dev)
        return 1;

    IMMDevice *cap = (IMMDevice *)1;
    hr = en->lpVtbl->GetDefaultAudioEndpoint(en, eCapture, eConsole, &cap);
    check(hr == MY_E_NOTFOUND && !cap, "GetDefaultAudioEndpoint(eCapture) -> E_NOTFOUND", hr);
    check(collection_count(en, eRender, DEVICE_STATE_ACTIVE) == 1, "render collection has one endpoint", 0);
    check(collection_count(en, eCapture, DEVICE_STATEMASK_ALL) == 0, "capture collection is empty", 0);
    check(collection_count(en, eRender, DEVICE_STATE_DISABLED) == 0, "disabled-only collection is empty", 0);

    /* IMMEndpoint: a second interface of the same object, reporting the data flow */
    IMMEndpoint *ep = NULL;
    hr = dev->lpVtbl->QueryInterface(dev, &my_IID_IMMEndpoint, (void **)&ep);
    check(SUCCEEDED(hr) && ep, "IMMDevice -> IMMEndpoint", hr);
    if (ep) {
        EDataFlow flow = eAll;
        hr = ep->lpVtbl->GetDataFlow(ep, &flow);
        check(SUCCEEDED(hr) && flow == eRender, "IMMEndpoint::GetDataFlow -> eRender", hr);
        IMMDevice *back = NULL;
        hr = ep->lpVtbl->QueryInterface(ep, &my_IID_IMMDevice, (void **)&back);
        check(SUCCEEDED(hr) && back == dev, "IMMEndpoint -> the same IMMDevice", hr);
        if (back)
            back->lpVtbl->Release(back);
        ep->lpVtbl->Release(ep);
    }

    LPWSTR id = NULL;
    hr = dev->lpVtbl->GetId(dev, &id);
    check(SUCCEEDED(hr) && id, "IMMDevice::GetId", hr);
    if (id) {
        IMMDevice *again = NULL;
        hr = en->lpVtbl->GetDevice(en, id, &again);
        check(SUCCEEDED(hr) && again, "GetDevice(own id)", hr);
        if (again)
            again->lpVtbl->Release(again);
        CoTaskMemFree(id);
    }
    IMMDevice *bad = (IMMDevice *)1;
    hr = en->lpVtbl->GetDevice(en, L"{0.0.0.00000000}.{stale}", &bad);
    check(hr == MY_E_NOTFOUND && !bad, "GetDevice(unknown id) -> E_NOTFOUND", hr);

    IPropertyStore *ps = NULL;
    hr = dev->lpVtbl->OpenPropertyStore(dev, STGM_READ, &ps);
    check(SUCCEEDED(hr) && ps, "OpenPropertyStore(STGM_READ)", hr);
    if (ps) {
        DWORD n = 0;
        check(SUCCEEDED(ps->lpVtbl->GetCount(ps, &n)) && n > 0, "IPropertyStore::GetCount", 0);
        PROPERTYKEY key;
        PROPVARIANT pv;
        if (n && SUCCEEDED(ps->lpVtbl->GetAt(ps, 0, &key))) {
            hr = ps->lpVtbl->GetValue(ps, &key, &pv);
            check(SUCCEEDED(hr) && pv.vt == VT_LPWSTR && pv.pwszVal && pv.pwszVal[0], "friendly name", hr);
            PropVariantClear(&pv);
            hr = ps->lpVtbl->SetValue(ps, &key, &pv);
            check(FAILED(hr), "IPropertyStore::SetValue is refused", hr);
        }
        ps->lpVtbl->Release(ps);
    }

    IAudioClient *ac = NULL;
    hr = dev->lpVtbl->Activate(dev, &my_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    check(SUCCEEDED(hr) && ac, "IMMDevice::Activate(IAudioClient)", hr);
    if (!ac)
        return 1;

    UINT32 pad = 0;
    hr = ac->lpVtbl->GetCurrentPadding(ac, &pad);
    check(hr == AUDCLNT_E_NOT_INITIALIZED, "GetCurrentPadding before Initialize", hr);

    WAVEFORMATEX *fmt = NULL;
    hr = ac->lpVtbl->GetMixFormat(ac, &fmt);
    check(SUCCEEDED(hr) && fmt && fmt->nChannels > 0 && fmt->nSamplesPerSec > 0 && fmt->nBlockAlign > 0, "GetMixFormat", hr);
    if (!fmt)
        return 1;
    WAVEFORMATEX *closest = (WAVEFORMATEX *)1;
    hr = ac->lpVtbl->IsFormatSupported(ac, AUDCLNT_SHAREMODE_SHARED, fmt, &closest);
    check(hr == S_OK && !closest, "IsFormatSupported(mix format) -> S_OK", hr);

    /* A-law: the probe and Initialize must agree that it is not playable */
    WAVEFORMATEX alaw = {WAVE_FORMAT_ALAW, 1, 8000, 8000, 1, 8, 0};
    closest = NULL;
    hr = ac->lpVtbl->IsFormatSupported(ac, AUDCLNT_SHAREMODE_SHARED, &alaw, &closest);
    check(hr == S_FALSE && closest, "IsFormatSupported(A-law) -> S_FALSE with a closest match", hr);
    CoTaskMemFree(closest);
    hr = ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, &alaw, NULL);
    check(hr == AUDCLNT_E_UNSUPPORTED_FORMAT, "Initialize(A-law) -> AUDCLNT_E_UNSUPPORTED_FORMAT", hr);
    hr = ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_EXCLUSIVE, 0, 1000000, 1000000, fmt, NULL);
    check(FAILED(hr), "Initialize(exclusive) is refused", hr);

    /* 100 ms, event driven */
    hr = ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 1000000, 0, fmt, NULL);
    check(SUCCEEDED(hr), "Initialize(shared, event callback, 100 ms)", hr);
    hr = ac->lpVtbl->Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 1000000, 0, fmt, NULL);
    check(hr == AUDCLNT_E_ALREADY_INITIALIZED, "second Initialize -> AUDCLNT_E_ALREADY_INITIALIZED", hr);

    UINT32 frames = 0;
    hr = ac->lpVtbl->GetBufferSize(ac, &frames);
    check(SUCCEEDED(hr) && frames >= fmt->nSamplesPerSec / 10, "GetBufferSize covers the requested 100 ms", hr);

    IAudioRenderClient *rc = NULL;
    hr = ac->lpVtbl->GetService(ac, &my_IID_IAudioRenderClient, (void **)&rc);
    check(SUCCEEDED(hr) && rc, "GetService(IAudioRenderClient)", hr);
    if (!rc || !frames)
        return 1;

    hr = ac->lpVtbl->Start(ac);
    check(hr == AUDCLNT_E_EVENTHANDLE_NOT_SET, "Start without an event -> AUDCLNT_E_EVENTHANDLE_NOT_SET", hr);
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    hr = ac->lpVtbl->SetEventHandle(ac, ev);
    check(SUCCEEDED(hr), "SetEventHandle", hr);

    BYTE *data = NULL;
    hr = rc->lpVtbl->ReleaseBuffer(rc, 1, 0);
    check(hr == AUDCLNT_E_OUT_OF_ORDER, "ReleaseBuffer without GetBuffer -> AUDCLNT_E_OUT_OF_ORDER", hr);
    hr = rc->lpVtbl->GetBuffer(rc, frames + 1, &data);
    check(hr == AUDCLNT_E_BUFFER_TOO_LARGE && !data, "GetBuffer(capacity + 1) -> AUDCLNT_E_BUFFER_TOO_LARGE", hr);

    /* prefill the whole buffer with silence before Start */
    hr = rc->lpVtbl->GetBuffer(rc, frames, &data);
    check(SUCCEEDED(hr) && data, "GetBuffer(prefill) before Start", hr);
    if (data) {
        memset(data, 0, (size_t)frames * fmt->nBlockAlign);
        hr = rc->lpVtbl->ReleaseBuffer(rc, frames + 1, 0);
        check(hr == AUDCLNT_E_INVALID_SIZE, "ReleaseBuffer(more than granted) -> AUDCLNT_E_INVALID_SIZE", hr);
        hr = rc->lpVtbl->ReleaseBuffer(rc, frames, 0);
        check(SUCCEEDED(hr), "ReleaseBuffer(prefill)", hr);
    }
    hr = ac->lpVtbl->GetCurrentPadding(ac, &pad);
    check(SUCCEEDED(hr) && pad == frames, "padding equals the prefilled frames", hr);
    hr = rc->lpVtbl->GetBuffer(rc, 1, &data);
    check(hr == AUDCLNT_E_BUFFER_TOO_LARGE, "GetBuffer on a full buffer -> AUDCLNT_E_BUFFER_TOO_LARGE", hr);

    hr = ac->lpVtbl->Start(ac);
    check(SUCCEEDED(hr), "Start", hr);
    hr = ac->lpVtbl->Start(ac);
    check(hr == AUDCLNT_E_NOT_STOPPED, "second Start -> AUDCLNT_E_NOT_STOPPED", hr);

    /* the event fires once a period, and the queue drains as the server plays it */
    int signaled = 0, written = 0;
    ULONGLONG t0 = GetTickCount64();
    for (int i = 0; i < 20; i++) {
        if (WaitForSingleObject(ev, 1000) != WAIT_OBJECT_0)
            break;
        signaled++;
        if (FAILED(ac->lpVtbl->GetCurrentPadding(ac, &pad)))
            break;
        UINT32 avail = frames - pad;
        if (avail && SUCCEEDED(rc->lpVtbl->GetBuffer(rc, avail, &data))) {
            hr = rc->lpVtbl->ReleaseBuffer(rc, avail, AUDCLNT_BUFFERFLAGS_SILENT);
            if (SUCCEEDED(hr))
                written += avail;
        }
    }
    ULONGLONG ms = GetTickCount64() - t0;
    check(signaled == 20, "event signaled every period", 0);
    /* 20 periods of 10 ms, less what the prefill and the server queue absorb: paced, not free-running */
    printf("20 periods in %llu ms\n", (unsigned long long)ms);
    check(ms >= 80 && ms < 2000, "the sound server paces the stream", 0);
    check(written > 0, "padding drained and refilled (silent packets)", 0);

    hr = ac->lpVtbl->Stop(ac);
    check(hr == S_OK, "Stop", hr);
    hr = ac->lpVtbl->Stop(ac);
    check(hr == S_FALSE, "second Stop -> S_FALSE", hr);
    ResetEvent(ev);
    check(WaitForSingleObject(ev, 100) == WAIT_TIMEOUT, "no event after Stop", 0);
    hr = ac->lpVtbl->Reset(ac);
    check(SUCCEEDED(hr), "Reset", hr);
    hr = ac->lpVtbl->GetCurrentPadding(ac, &pad);
    check(SUCCEEDED(hr) && pad == 0, "Reset empties the buffer", hr);

    /* restart after Stop/Reset, then release the client before the render client */
    hr = rc->lpVtbl->GetBuffer(rc, frames / 2, &data);
    if (SUCCEEDED(hr))
        hr = rc->lpVtbl->ReleaseBuffer(rc, frames / 2, AUDCLNT_BUFFERFLAGS_SILENT);
    check(SUCCEEDED(hr), "refill after Reset", hr);
    hr = ac->lpVtbl->Start(ac);
    check(SUCCEEDED(hr), "Start again", hr);
    check(WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0, "event after restart", 0);
    ac->lpVtbl->Release(ac);
    rc->lpVtbl->Release(rc); /* the last reference: tears the stream down while it runs */

    CloseHandle(ev);
    dev->lpVtbl->Release(dev);
    CoTaskMemFree(fmt);
    return 0;
}

int main(int argc, char **argv)
{
    int dynamic = argc > 1 && !strcmp(argv[1], "dynamic");
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    check(SUCCEEDED(hr), "CoInitializeEx", hr);
    activation_errors();

    IMMDeviceEnumerator *en = NULL;
    hr = CoCreateInstance(&my_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &my_IID_IMMDeviceEnumerator, (void **)&en);
    check(SUCCEEDED(hr) && en, "CoCreateInstance(MMDeviceEnumerator)", hr);
    if (!en)
        return finish();

    int rc = dynamic ? run_dynamic(en) : run_static(en);
    en->lpVtbl->Release(en);
    CoUninitialize();
    if (rc == 77 && !fails)
        return 77;
    return finish();
}
