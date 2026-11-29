#include "asio_host.h"
#include "asio_iface.h"
#include "config.h"
#include "log.h"

#define AMB_ASIO_SILENCE 0

#include <math.h>

typedef struct AsioState {
    IASIO* asio;
    AsioDriverInfo info;
    double rate;
    long channels;
    long buffer_frames;
    long sample_type;
    long min_buffer;
    long max_buffer;
    long preferred_buffer;
    long granularity;
    ASIOBufferInfo bufs[AMB_MAX_ASIO_OUT];
    ASIOChannelInfo chan[AMB_MAX_ASIO_OUT];
    ASIOCallbacks callbacks;
    volatile LONG running;
    volatile LONG have_buffers;
    volatile LONG rate_changed;
    volatile LONG64 frames_played;
    volatile LONG underruns;
    AsioConsumer consumer;
    uint8_t* scratch;
    size_t scratch_bytes;
    AsioFormatInfo last_format;
} AsioState;

static AsioState g_asio;
static SRWLOCK g_consumer_lock = SRWLOCK_INIT;
static uint32_t AsioBytesPerSample(long type);

static void ClearConsumer(void)
{
    AcquireSRWLockExclusive(&g_consumer_lock);
    ZeroMemory(&g_asio.consumer, sizeof(g_asio.consumer));
    ReleaseSRWLockExclusive(&g_consumer_lock);
}

static void ClearConsumerAndScratch(void)
{
    AcquireSRWLockExclusive(&g_consumer_lock);
    ZeroMemory(&g_asio.consumer, sizeof(g_asio.consumer));
    free(g_asio.scratch);
    g_asio.scratch = NULL;
    g_asio.scratch_bytes = 0;
    ReleaseSRWLockExclusive(&g_consumer_lock);
}

typedef struct CtlCallCtx {
    HRESULT (*fn)(void*);
    void* arg;
    HRESULT result;
    HANDLE done;
} CtlCallCtx;

static CRITICAL_SECTION g_ctl_call_cs;
static HANDLE g_ctl_cmd_event = NULL;
static HANDLE g_ctl_ready_event = NULL;
static HANDLE g_ctl_thread = NULL;
static HWND g_ctl_window = NULL;
static CtlCallCtx* volatile g_ctl_ctx = NULL;
static volatile LONG g_ctl_quit = 0;
static volatile LONG g_ctl_hung = 0;
static INIT_ONCE g_ctl_once = INIT_ONCE_STATIC_INIT;
#define AMB_ASIO_CTL_TIMEOUT_MS 10000

static void Asio_BufferSwitch(long index, ASIOBool direct);
static void Asio_SampleRateChanged(ASIOSampleRate rate);
static long Asio_Message(long selector, long value, void* message, double* opt);
static ASIOTime* Asio_BufferSwitchTimeInfo(ASIOTime* params, long index, ASIOBool direct);

const char* Asio_SampleTypeName(long type)
{
    switch (type) {
    case ASIOSTFloat32LSB: return "float32-le";
    case ASIOSTInt32LSB: return "int32-le";
    case ASIOSTInt32LSB24: return "int24-in-32-le";
    case ASIOSTInt32LSB20: return "int20-in-32-le";
    case ASIOSTInt32LSB18: return "int18-in-32-le";
    case ASIOSTInt32LSB16: return "int16-in-32-le";
    case ASIOSTInt24LSB: return "int24-packed-le";
    case ASIOSTInt16LSB: return "int16-le";
    case ASIOSTFloat64LSB: return "float64-le";
    case ASIOSTFloat32MSB: return "float32-be";
    case ASIOSTInt32MSB: return "int32-be";
    case ASIOSTInt24MSB: return "int24-packed-be";
    case ASIOSTInt16MSB: return "int16-be";
    default: return "unknown";
    }
}

int Asio_EnumDrivers(AsioDriverInfo* out, int max_count)
{
    if (!out || max_count <= 0) return 0;
    HKEY root = NULL;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0,
                      KEY_READ | KEY_WOW64_64KEY, &root) != ERROR_SUCCESS) {
        return 0;
    }

    int count = 0;
    for (DWORD i = 0; count < max_count; ++i) {
        wchar_t key[128];
        DWORD key_len = (DWORD)(sizeof(key) / sizeof(key[0]));
        LONG r = RegEnumKeyExW(root, i, key, &key_len, NULL, NULL, NULL, NULL);
        if (r != ERROR_SUCCESS) break;

        HKEY sub = NULL;
        if (RegOpenKeyExW(root, key, 0, KEY_READ | KEY_WOW64_64KEY, &sub) != ERROR_SUCCESS) {
            continue;
        }

        AsioDriverInfo* d = &out[count];
        ZeroMemory(d, sizeof(*d));
        wcsncpy_s(d->key, 128, key, _TRUNCATE);

        DWORD type = 0;
        DWORD size = (DWORD)sizeof(d->description);
        RegQueryValueExW(sub, L"Description", NULL, &type, (BYTE*)d->description, &size);
        size = (DWORD)sizeof(d->clsid);
        RegQueryValueExW(sub, L"CLSID", NULL, &type, (BYTE*)d->clsid, &size);
        RegCloseKey(sub);

        if (d->clsid[0]) ++count;
    }

    RegCloseKey(root);
    return count;
}

BOOL Asio_FindDriver(const wchar_t* wanted, AsioDriverInfo* out)
{
    AsioDriverInfo* list = (AsioDriverInfo*)calloc(32, sizeof(*list));
    if (!list) return FALSE;
    int n = Asio_EnumDrivers(list, 32);
    if (n <= 0) {
        free(list);
        return FALSE;
    }

    if (!wanted || !wanted[0] || !_wcsicmp(wanted, L"auto")) {
        if (out) *out = list[0];
        free(list);
        return TRUE;
    }

    for (int i = 0; i < n; ++i) {
        if (!_wcsicmp(list[i].key, wanted) ||
            !_wcsicmp(list[i].description, wanted) ||
            (wcsstr(list[i].key, wanted) != NULL) ||
            (wcsstr(list[i].description, wanted) != NULL)) {
            if (out) *out = list[i];
            free(list);
            return TRUE;
        }
    }
    free(list);
    return FALSE;
}

BOOL Asio_Available(const wchar_t* wanted)
{
    return Asio_FindDriver(wanted, NULL);
}

static HRESULT EnsureAsioObject(void)
{
    if (g_asio.asio) return S_OK;
    AsioDriverInfo di;
    if (!Asio_FindDriver(g_cfg.asio_driver, &di)) {
        LOGE("ASIO: no registered driver found (requested: %ls)", g_cfg.asio_driver);
        return E_FAIL;
    }

    CLSID clsid;
    HRESULT hr = CLSIDFromString(di.clsid, &clsid);
    if (FAILED(hr)) {
        LOGE("ASIO: invalid CLSID for %ls", di.description);
        return hr;
    }

    IASIO* asio = NULL;
    hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &clsid, (void**)&asio);
    if (FAILED(hr) || !asio) {
        hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown, (void**)&asio);
    }
    if (FAILED(hr) || !asio) {
        LOGE("ASIO: CoCreateInstance failed for %ls (hr=0x%08lx)",
             di.description, (unsigned long)hr);
        return hr;
    }

    if (IASIO_CALL(asio, init, g_ctl_window) != ASIOTrue) {
        LOGE("ASIO: driver init() failed for %ls", di.description);
        IASIO_CALLO(asio, Release);
        return E_FAIL;
    }

    char name[64] = {0};
    IASIO_CALL(asio, getDriverName, name);
    g_asio.asio = asio;
    g_asio.info = di;
    g_asio.rate = 0;
    g_asio.sample_type = 0;
    g_asio.have_buffers = 0;
    g_asio.running = 0;
    ClearConsumer();
    LOGI("ASIO: opened driver \"%s\" (%ls), version %ld", name, di.description,
         IASIO_CALLO(asio, getDriverVersion));
    return S_OK;
}

static BOOL SetExactSampleRate(double rate)
{
    if (rate <= 0) return FALSE;
    if (g_asio.rate == rate && !g_asio.rate_changed) {
        ASIOSampleRate actual = 0;
        if (IASIO_CALL(g_asio.asio, getSampleRate, &actual) == ASE_OK &&
            actual > 0 && fabs(actual - rate) < 1.0) {
            return TRUE;
        }
        g_asio.rate_changed = 1;
    }

    ASIOError e = IASIO_CALL(g_asio.asio, canSampleRate, rate);
    if (e != ASE_OK) {
        LOGE("ASIO: sample rate %.0f Hz not supported (canSampleRate=%ld)", rate, (long)e);
        return FALSE;
    }
    e = IASIO_CALL(g_asio.asio, setSampleRate, rate);
    if (e != ASE_OK && e != ASE_SUCCESS) {
        LOGE("ASIO: setSampleRate(%.0f) failed (%ld)", rate, (long)e);
        return FALSE;
    }
    ASIOSampleRate actual = 0;
    e = IASIO_CALL(g_asio.asio, getSampleRate, &actual);
    if (e == ASE_OK && actual > 0 && fabs(actual - rate) > 1.0) {
        LOGE("ASIO: driver switched to %.0f Hz instead of %.0f Hz", actual, rate);
        return FALSE;
    }
    g_asio.rate = rate;
    g_asio.rate_changed = 0;
    LOGI("ASIO: sample rate set to %.0f Hz", rate);
    return TRUE;
}

static long ChooseBufferSize(int requested)
{
    long lo = g_asio.min_buffer, hi = g_asio.max_buffer;
    long pref = g_asio.preferred_buffer > 0 ? g_asio.preferred_buffer : 512;
    long b = requested > 0 ? requested : pref;
    if (lo > 0 && b < lo) b = lo;
    if (hi > 0 && b > hi) b = hi;
    long gran = g_asio.granularity;
    if (gran > 0) {
        b = ((b + gran - 1) / gran) * gran;
        if (lo > 0 && b < lo) b = lo;
        if (hi > 0 && b > hi) b = hi;
    } else if (gran == -1) {
        long p = 1;
        while (p * 2 <= b) p *= 2;
        if (lo > 0 && p < lo) p = lo;
        if (hi > 0 && p > hi) p = hi;
        b = p;
    }
    if (b < 16) b = 16;
    return b;
}

static HRESULT QueryDriverShape(int channels_requested, AsioFormatInfo* out)
{
    long ins = 0, outs = 0;
    ASIOError e = IASIO_CALL(g_asio.asio, getChannels, &ins, &outs);
    if (e != ASE_OK || outs <= 0) {
        LOGE("ASIO: getChannels failed (%ld)", (long)e);
        return E_FAIL;
    }

    long use = channels_requested > 0 ? channels_requested : 2;
    if (use > outs) {
        LOGE("ASIO: requested %ld output channels, driver has %ld", use, outs);
        return E_FAIL;
    }
    if (use > AMB_MAX_ASIO_OUT) use = AMB_MAX_ASIO_OUT;

    e = IASIO_CALL(g_asio.asio, getBufferSize, &g_asio.min_buffer, &g_asio.max_buffer,
                   &g_asio.preferred_buffer, &g_asio.granularity);
    if (e != ASE_OK) {
        LOGE("ASIO: getBufferSize failed (%ld)", (long)e);
        return E_FAIL;
    }

    long type = -1;
    for (long c = 0; c < use; ++c) {
        ASIOChannelInfo ci;
        ZeroMemory(&ci, sizeof(ci));
        ci.channel = c;
        ci.isInput = ASIOFalse;
        e = IASIO_CALL(g_asio.asio, getChannelInfo, &ci);
        if (e != ASE_OK) {
            LOGE("ASIO: getChannelInfo(%ld) failed (%ld)", c, (long)e);
            return E_FAIL;
        }
        if (type < 0) {
            type = ci.type;
        } else if (ci.type != type) {
            LOGE("ASIO: mixed sample types on outputs (%ld vs %ld); bit-perfect routing refused",
                 type, ci.type);
            return E_FAIL;
        }
        g_asio.chan[c] = ci;
    }

    g_asio.channels = use;
    g_asio.sample_type = type;
    g_asio.buffer_frames = ChooseBufferSize(g_cfg.asio_buffer_frames);

    if (out) {
        out->rate = g_asio.rate;
        out->channels = use;
        out->buffer_frames = g_asio.buffer_frames;
        out->sample_type = type;
        char name[64] = {0};
        IASIO_CALL(g_asio.asio, getDriverName, name);
        strncpy_s(out->driver, sizeof(out->driver), name, _TRUNCATE);
    }
    return S_OK;
}

typedef struct OpenArgs {
    double rate;
    int channels;
    int buffer_frames;
    AsioFormatInfo* out;
} OpenArgs;

static HRESULT OpenStreamTask(void* param)
{
    OpenArgs* a = (OpenArgs*)param;
    HRESULT hr = EnsureAsioObject();
    if (FAILED(hr)) return hr;

    long want_buffer = a->buffer_frames > 0
        ? ChooseBufferSize(a->buffer_frames)
        : g_asio.buffer_frames;
    if (g_asio.have_buffers && !g_asio.rate_changed &&
        fabs(g_asio.rate - a->rate) < 0.5 &&
        a->channels <= g_asio.channels &&
        (a->buffer_frames <= 0 || want_buffer == g_asio.buffer_frames)) {
        if (a->out) {
            a->out->rate = g_asio.rate;
            a->out->channels = g_asio.channels;
            a->out->buffer_frames = g_asio.buffer_frames;
            a->out->sample_type = g_asio.sample_type;
            char name[64] = {0};
            IASIO_CALL(g_asio.asio, getDriverName, name);
            strncpy_s(a->out->driver, sizeof(a->out->driver), name, _TRUNCATE);
        }
        LOGI("ASIO: reusing running stream (%ld frames, %ld ch)",
             g_asio.buffer_frames, g_asio.channels);
        return S_OK;
    }

    if (g_asio.running) {
        InterlockedExchange(&g_asio.running, 0);
        IASIO_CALLO(g_asio.asio, stop);
    }
    if (g_asio.have_buffers) {
        IASIO_CALLO(g_asio.asio, disposeBuffers);
        g_asio.have_buffers = 0;
    }
    ClearConsumerAndScratch();

    if (!SetExactSampleRate(a->rate)) return E_FAIL;

    hr = QueryDriverShape(a->channels, NULL);
    if (FAILED(hr)) return hr;
    if (a->buffer_frames > 0) {
        g_asio.buffer_frames = ChooseBufferSize(a->buffer_frames);
    }

    long use = g_asio.channels;
    ZeroMemory(g_asio.bufs, sizeof(g_asio.bufs));
    for (long c = 0; c < use; ++c) {
        g_asio.bufs[c].isInput = ASIOFalse;
        g_asio.bufs[c].channelNum = c;
        g_asio.bufs[c].buffers[0] = NULL;
        g_asio.bufs[c].buffers[1] = NULL;
    }

    g_asio.callbacks.bufferSwitch = Asio_BufferSwitch;
    g_asio.callbacks.sampleRateDidChange = Asio_SampleRateChanged;
    g_asio.callbacks.asioMessage = Asio_Message;
    g_asio.callbacks.bufferSwitchTimeInfo = Asio_BufferSwitchTimeInfo;

    ASIOError e = IASIO_CALL(g_asio.asio, createBuffers, g_asio.bufs, use,
                             g_asio.buffer_frames, &g_asio.callbacks);
    if (e != ASE_OK) {
        LOGE("ASIO: createBuffers(%ld frames, %ld ch) failed (%ld)",
             g_asio.buffer_frames, use, (long)e);
        return E_FAIL;
    }

    ASIOSampleRate actual = 0;
    IASIO_CALL(g_asio.asio, getSampleRate, &actual);
    LOGI("ASIO: stream ready: %.0f Hz, %ld ch, %ld frames (%.2f ms), %s",
         actual > 0 ? actual : g_asio.rate, use, g_asio.buffer_frames,
         (double)g_asio.buffer_frames * 1000.0 / (actual > 0 ? actual : g_asio.rate),
         Asio_SampleTypeName(g_asio.sample_type));

    g_asio.have_buffers = 1;
    g_asio.running = 0;
    g_asio.rate_changed = 0;
    g_asio.underruns = 0;
    g_asio.frames_played = 0;

    if (a->out) {
        a->out->rate = actual > 0 ? actual : g_asio.rate;
        a->out->channels = use;
        a->out->buffer_frames = g_asio.buffer_frames;
        a->out->sample_type = g_asio.sample_type;
        char name[64] = {0};
        IASIO_CALL(g_asio.asio, getDriverName, name);
        strncpy_s(a->out->driver, sizeof(a->out->driver), name, _TRUNCATE);
    }
    return S_OK;
}

static HRESULT StartTask(void* param)
{
    AMB_UNUSED(param);
    if (!g_asio.asio || !g_asio.have_buffers) return E_FAIL;
    if (g_asio.running) return S_OK;
    AcquireSRWLockShared(&g_consumer_lock);
    BOOL have_consumer = g_asio.consumer.ring && g_asio.consumer.ring->data;
    ReleaseSRWLockShared(&g_consumer_lock);
    if (!have_consumer) {
        LOGE("ASIO: start requested before consumer was attached");
        return E_FAIL;
    }
    InterlockedExchange(&g_asio.running, 1);
    ASIOError e = IASIO_CALLO(g_asio.asio, start);
    if (e != ASE_OK) {
        InterlockedExchange(&g_asio.running, 0);
        LOGE("ASIO: start() failed (%ld)", (long)e);
        return E_FAIL;
    }
    LOGI("ASIO: streaming");
    return S_OK;
}

static void ZeroAsioOutputs(void)
{
    if (!g_asio.have_buffers) return;
    size_t bytes = (size_t)g_asio.buffer_frames * AsioBytesPerSample(g_asio.sample_type);
    AcquireSRWLockExclusive(&g_consumer_lock);
    for (long c = 0; c < g_asio.channels; ++c) {
        for (int b = 0; b < 2; ++b) {
            if (g_asio.bufs[c].buffers[b]) {
                memset(g_asio.bufs[c].buffers[b], 0, bytes);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_consumer_lock);
}

static HRESULT SilenceTask(void* param)
{
    AMB_UNUSED(param);
    ZeroAsioOutputs();
    return S_OK;
}

static HRESULT DetachTask(void* param)
{
    AmbRing* ring = (AmbRing*)param;
    AcquireSRWLockExclusive(&g_consumer_lock);
    if (g_asio.consumer.ring == ring) {
        ZeroMemory(&g_asio.consumer, sizeof(g_asio.consumer));
    }
    ReleaseSRWLockExclusive(&g_consumer_lock);
    return S_OK;
}

static HRESULT StopTask(void* param)
{
    AMB_UNUSED(param);
    if (!g_asio.asio) return S_OK;
    InterlockedExchange(&g_asio.running, 0);
    if (g_asio.have_buffers) {
        /* ASIO stop can block for several seconds.  Clear the hardware
           buffers first so the driver cannot keep replaying the last track
           while it is being shut down. */
        ZeroAsioOutputs();
        IASIO_CALLO(g_asio.asio, stop);
    }
    return S_OK;
}

static HRESULT SetConsumerTask(void* param)
{
    const AsioConsumer* c = (const AsioConsumer*)param;
    if (!g_asio.have_buffers || !c) return E_FAIL;

    size_t need = (size_t)g_asio.buffer_frames * c->frame_bytes;
    if (need == 0) return E_INVALIDARG;

    AcquireSRWLockExclusive(&g_consumer_lock);
    if (!g_asio.scratch || g_asio.scratch_bytes < need) {
        uint8_t* p = (uint8_t*)realloc(g_asio.scratch, need);
        if (!p) {
            ReleaseSRWLockExclusive(&g_consumer_lock);
            return E_OUTOFMEMORY;
        }
        g_asio.scratch = p;
        g_asio.scratch_bytes = need;
    }
    g_asio.consumer = *c;
    ReleaseSRWLockExclusive(&g_consumer_lock);
    return S_OK;
}

static HRESULT CloseStreamTask(void* param)
{
    AMB_UNUSED(param);
    if (!g_asio.asio) return S_OK;
    InterlockedExchange(&g_asio.running, 0);
    if (g_asio.have_buffers) {
        ZeroAsioOutputs();
        IASIO_CALLO(g_asio.asio, stop);
        IASIO_CALLO(g_asio.asio, disposeBuffers);
        g_asio.have_buffers = 0;
    }
    ClearConsumerAndScratch();
    return S_OK;
}

static HRESULT CloseAllTask(void* param)
{
    AMB_UNUSED(param);
    CloseStreamTask(NULL);
    if (g_asio.asio) {
        LOGD("ASIO: closing driver \"%ls\"", g_asio.info.description);
        IASIO_CALLO(g_asio.asio, Release);
        g_asio.asio = NULL;
    }
    g_asio.rate = 0;
    return S_OK;
}

static HRESULT CloseIfIdleTask(void* param)
{
    AMB_UNUSED(param);
    if (g_asio.have_buffers || g_asio.running) return S_OK;
    return CloseAllTask(NULL);
}

static HRESULT RebuildStreamTask(void* param)
{
    AMB_UNUSED(param);
    if (!g_asio.asio || !g_asio.have_buffers) return S_OK;

    AsioConsumer saved;
    ZeroMemory(&saved, sizeof(saved));
    AcquireSRWLockShared(&g_consumer_lock);
    saved = g_asio.consumer;
    ReleaseSRWLockShared(&g_consumer_lock);

    BOOL was_running = g_asio.running != 0;
    double rate = g_asio.rate;
    long channels = g_asio.channels;
    InterlockedExchange(&g_asio.running, 0);
    ZeroAsioOutputs();
    IASIO_CALLO(g_asio.asio, stop);
    IASIO_CALLO(g_asio.asio, disposeBuffers);
    g_asio.have_buffers = 0;
    ClearConsumerAndScratch();

    OpenArgs args;
    ZeroMemory(&args, sizeof(args));
    args.rate = rate;
    args.channels = (int)channels;
    args.out = NULL;
    HRESULT hr = OpenStreamTask(&args);
    if (SUCCEEDED(hr) && saved.ring) {
        hr = SetConsumerTask(&saved);
        if (SUCCEEDED(hr) && was_running) hr = StartTask(NULL);
    }
    if (FAILED(hr)) {
        g_asio.rate_changed = 1;
        LOGE("ASIO: stream rebuild failed (hr=0x%08lx); waiting for the next open",
             (unsigned long)hr);
    } else {
        LOGI("ASIO: stream rebuilt at %.0f Hz", g_asio.rate);
    }
    return hr;
}

static void RequestRebuild(void)
{
    if (g_ctl_window) PostMessageW(g_ctl_window, WM_APP + 1, 0, 0);
}

static LRESULT CALLBACK AsioCtlWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    AMB_UNUSED(hwnd);
    AMB_UNUSED(wp);
    AMB_UNUSED(lp);
    if (msg == WM_APP + 1) {
        RebuildStreamTask(NULL);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, 0, 0);
}

static DWORD WINAPI AsioCtlThread(void* param)
{
    AMB_UNUSED(param);
    HRESULT co_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(co_hr)) return 0;

    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = AsioCtlWndProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"AppleMusicASIOAsioCtl";
    RegisterClassExW(&wc);
    g_ctl_window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0,
                                   HWND_MESSAGE, NULL, wc.hInstance, NULL);

    g_asio.callbacks.bufferSwitch = Asio_BufferSwitch;
    g_asio.callbacks.sampleRateDidChange = Asio_SampleRateChanged;
    g_asio.callbacks.asioMessage = Asio_Message;
    g_asio.callbacks.bufferSwitchTimeInfo = Asio_BufferSwitchTimeInfo;

    SetEvent(g_ctl_ready_event);

    for (;;) {
        DWORD wait = MsgWaitForMultipleObjects(1, &g_ctl_cmd_event, FALSE,
                                               INFINITE, QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0 + 1) {
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            continue;
        }
        if (wait != WAIT_OBJECT_0) break;
        if (g_ctl_quit) break;
        CtlCallCtx* ctx = (CtlCallCtx*)InterlockedCompareExchangePointer(
            (PVOID volatile*)&g_ctl_ctx, NULL, NULL);
        HRESULT hr = ctx && ctx->fn ? ctx->fn(ctx->arg) : E_FAIL;
        if (ctx) {
            ctx->result = hr;
            InterlockedExchangePointer((PVOID volatile*)&g_ctl_ctx, NULL);
            SetEvent(ctx->done);
        }
    }

    if (g_ctl_window) DestroyWindow(g_ctl_window);
    CoUninitialize();
    return 0;
}

static BOOL CALLBACK InitControlOnce(PINIT_ONCE once, PVOID param, PVOID* ctx)
{
    AMB_UNUSED(once);
    AMB_UNUSED(param);
    AMB_UNUSED(ctx);

    InitializeCriticalSection(&g_ctl_call_cs);
    g_ctl_cmd_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_ctl_ready_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_ctl_cmd_event || !g_ctl_ready_event) return FALSE;

    g_ctl_thread = CreateThread(NULL, 0, AsioCtlThread, NULL, 0, NULL);
    if (!g_ctl_thread) return FALSE;

    if (WaitForSingleObject(g_ctl_ready_event, 5000) != WAIT_OBJECT_0) {
        CloseHandle(g_ctl_thread);
        g_ctl_thread = NULL;
        return FALSE;
    }
    return TRUE;
}

static HRESULT CtlCall(HRESULT (*fn)(void*), const void* arg, size_t arg_size)
{
    if (InterlockedCompareExchange(&g_ctl_hung, 0, 0)) return E_FAIL;
    if (!InitOnceExecuteOnce(&g_ctl_once, InitControlOnce, NULL, NULL)) return E_FAIL;
    if (!g_ctl_thread) return E_FAIL;

    CtlCallCtx* ctx = (CtlCallCtx*)calloc(1, sizeof(*ctx));
    if (!ctx) return E_OUTOFMEMORY;
    ctx->fn = fn;
    ctx->done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!ctx->done) {
        free(ctx);
        return E_FAIL;
    }
    if (arg && arg_size) {
        ctx->arg = malloc(arg_size);
        if (!ctx->arg) {
            CloseHandle(ctx->done);
            free(ctx);
            return E_OUTOFMEMORY;
        }
        memcpy(ctx->arg, arg, arg_size);
    }

    EnterCriticalSection(&g_ctl_call_cs);
    if (InterlockedCompareExchange(&g_ctl_hung, 0, 0)) {
        LeaveCriticalSection(&g_ctl_call_cs);
        if (ctx->arg) free(ctx->arg);
        CloseHandle(ctx->done);
        free(ctx);
        return E_FAIL;
    }
    InterlockedExchangePointer((PVOID volatile*)&g_ctl_ctx, ctx);
    SetEvent(g_ctl_cmd_event);
    DWORD wait = WaitForSingleObject(ctx->done, AMB_ASIO_CTL_TIMEOUT_MS);
    if (wait == WAIT_OBJECT_0) {
        HRESULT hr = ctx->result;
        InterlockedExchangePointer((PVOID volatile*)&g_ctl_ctx, NULL);
        LeaveCriticalSection(&g_ctl_call_cs);
        if (ctx->arg) free(ctx->arg);
        CloseHandle(ctx->done);
        free(ctx);
        return hr;
    }

    if (WaitForSingleObject(ctx->done, 0) == WAIT_OBJECT_0) {
        HRESULT hr = ctx->result;
        InterlockedExchangePointer((PVOID volatile*)&g_ctl_ctx, NULL);
        LeaveCriticalSection(&g_ctl_call_cs);
        if (ctx->arg) free(ctx->arg);
        CloseHandle(ctx->done);
        free(ctx);
        return hr;
    }

    InterlockedExchange(&g_ctl_hung, 1);
    LOGE("ASIO: control call timed out; ASIO backend disabled for this process");
    LeaveCriticalSection(&g_ctl_call_cs);
    return E_FAIL;
}

HRESULT AsioHost_OpenStream(double rate, int channels, int buffer_frames, AsioFormatInfo* out)
{
    OpenArgs args;
    ZeroMemory(&args, sizeof(args));
    args.rate = rate;
    args.channels = channels;
    args.buffer_frames = buffer_frames;
    args.out = &g_asio.last_format;
    if (out) ZeroMemory(out, sizeof(*out));
    HRESULT hr = CtlCall(OpenStreamTask, &args, sizeof(args));
    if (SUCCEEDED(hr) && out) *out = g_asio.last_format;
    if (FAILED(hr)) LOGE("ASIO: open stream failed (hr=0x%08lx)", (unsigned long)hr);
    return hr;
}

void AsioHost_SetConsumer(const AsioConsumer* consumer)
{
    if (!consumer) return;
    CtlCall(SetConsumerTask, consumer, sizeof(*consumer));
}

HRESULT AsioHost_Start(void)
{
    return CtlCall(StartTask, NULL, 0);
}

void AsioHost_Stop(void)
{
    CtlCall(StopTask, NULL, 0);
}

void AsioHost_SilenceOutputs(void)
{
    CtlCall(SilenceTask, NULL, 0);
}

void AsioHost_DetachConsumer(AmbRing* ring)
{
    if (ring) CtlCall(DetachTask, &ring, sizeof(ring));
}

void AsioHost_CloseStream(void)
{
    CtlCall(CloseStreamTask, NULL, 0);
}

void AsioHost_Close(void)
{
    CtlCall(CloseAllTask, NULL, 0);
}

void AsioHost_CloseIfIdle(void)
{
    CtlCall(CloseIfIdleTask, NULL, 0);
}

void AsioHost_GetStats(LONG64* frames, LONG* underruns)
{
    if (frames) *frames = g_asio.frames_played;
    if (underruns) *underruns = g_asio.underruns;
}

static uint32_t AsioBytesPerSample(long type)
{
    switch (type) {
    case ASIOSTInt16LSB:
    case ASIOSTInt16MSB:
        return 2;
    case ASIOSTInt24LSB:
    case ASIOSTInt24MSB:
        return 3;
    case ASIOSTFloat64LSB:
    case ASIOSTFloat64MSB:
        return 8;
    default:
        return 4;
    }
}

/* Invert the conventional integer -> float mapping (s / 2^(bits-1)) exactly.
   This keeps 16/24-bit content bit-transparent when a float32 stream has to be
   packed into an integer ASIO buffer. */
static int32_t FloatToSigned(float v, int bits)
{
    double scale = ldexp(1.0, bits - 1);
    double x = (double)v * scale;
    if (x >= scale - 1.0) return (int32_t)(scale - 1.0);
    if (x <= -scale) return (int32_t)(-scale);
    return (int32_t)llrint(x);
}

static void WritePacked24(uint8_t* dst, int32_t s)
{
    uint32_t u = (uint32_t)s & 0x00FFFFFFu;
    dst[0] = (uint8_t)u;
    dst[1] = (uint8_t)(u >> 8);
    dst[2] = (uint8_t)(u >> 16);
}

static void Asio_BufferSwitch(long index, ASIOBool direct)
{
    AMB_UNUSED(direct);
    if (index < 0 || index > 1) return;

    AcquireSRWLockShared(&g_consumer_lock);
    AsioConsumer* c = &g_asio.consumer;
    long frames = g_asio.buffer_frames;
    long channels = g_asio.channels;
    uint32_t asio_bytes = AsioBytesPerSample(g_asio.sample_type);

    if (!g_asio.running || !g_asio.have_buffers || !c->ring || !c->ring->data ||
        !g_asio.scratch || channels <= 0) {
        for (long ch = 0; ch < channels; ++ch) {
            if (g_asio.bufs[ch].buffers[index]) {
                memset(g_asio.bufs[ch].buffers[index], 0,
                       (size_t)frames * (size_t)asio_bytes);
            }
        }
        ReleaseSRWLockShared(&g_consumer_lock);
        return;
    }

    uint32_t frame_bytes = c->frame_bytes;
    uint32_t app_channels = c->channels;
    if (frame_bytes == 0 || app_channels == 0) {
        ReleaseSRWLockShared(&g_consumer_lock);
        return;
    }
    uint32_t app_bytes = frame_bytes / app_channels;
    if (app_bytes == 0) {
        ReleaseSRWLockShared(&g_consumer_lock);
        return;
    }

    uint32_t fill = Ring_Fill(c->ring);
    uint32_t want = (uint32_t)frames;
    uint32_t take = fill < want ? fill : want;
    uint32_t got = Ring_Read(c->ring, g_asio.scratch, take);
    if (got < want) {
        memset(g_asio.scratch + (size_t)got * frame_bytes, 0,
               (size_t)(want - got) * frame_bytes);
        if (fill < want) InterlockedIncrement(&g_asio.underruns);
    }

    BOOL gated = c->gate ? (*c->gate != FALSE) : FALSE;
    BOOL mute = gated || (AMB_ASIO_SILENCE ? TRUE : (c->mute ? *c->mute : FALSE));
    float gain = c->gain ? *c->gain : 1.0f;
    BOOL apply_gain = c->volume_enabled && c->is_float &&
                      (mute || fabsf(gain - 1.0f) > 1e-7f);
    BOOL convert = c->is_float && c->asio_type != ASIOSTFloat32LSB;

    long copy_channels = channels < (long)app_channels ? channels : (long)app_channels;
    for (long ch = 0; ch < copy_channels; ++ch) {
        uint8_t* dst = (uint8_t*)g_asio.bufs[ch].buffers[index];
        if (!dst) continue;

        if (mute) {
            memset(dst, 0, (size_t)frames * (size_t)asio_bytes);
            continue;
        }

        if (convert) {
            if (app_bytes != 4) {
                memset(dst, 0, (size_t)frames * (size_t)asio_bytes);
                continue;
            }
            for (long i = 0; i < frames; ++i) {
                float v = ((const float*)(g_asio.scratch + (size_t)i * frame_bytes))[ch];
                if (apply_gain) v *= gain;
                switch (c->asio_type) {
                case ASIOSTInt32LSB:
                    ((int32_t*)dst)[i] = FloatToSigned(v, 32);
                    break;
                case ASIOSTInt32LSB24:
                    ((int32_t*)dst)[i] = (int32_t)((uint32_t)FloatToSigned(v, 24) << 8);
                    break;
                case ASIOSTInt32LSB20:
                    ((int32_t*)dst)[i] = (int32_t)((uint32_t)FloatToSigned(v, 20) << 12);
                    break;
                case ASIOSTInt32LSB18:
                    ((int32_t*)dst)[i] = (int32_t)((uint32_t)FloatToSigned(v, 18) << 14);
                    break;
                case ASIOSTInt32LSB16:
                    ((int32_t*)dst)[i] = (int32_t)((uint32_t)FloatToSigned(v, 16) << 16);
                    break;
                case ASIOSTInt24LSB:
                    WritePacked24(dst + (size_t)i * 3, FloatToSigned(v, 24));
                    break;
                case ASIOSTInt16LSB:
                    ((int16_t*)dst)[i] = (int16_t)FloatToSigned(v, 16);
                    break;
                default:
                    memset(dst + (size_t)i * asio_bytes, 0, asio_bytes);
                    break;
                }
            }
        } else if (app_bytes == asio_bytes) {
            const uint8_t* src = g_asio.scratch + (size_t)ch * app_bytes;
            for (long i = 0; i < frames; ++i) {
                memcpy(dst + (size_t)i * asio_bytes,
                       src + (size_t)i * frame_bytes, asio_bytes);
            }
            if (apply_gain) {
                float* d = (float*)dst;
                for (long i = 0; i < frames; ++i) d[i] *= gain;
            }
        } else {
            memset(dst, 0, (size_t)frames * (size_t)asio_bytes);
        }
    }

    for (long ch = copy_channels; ch < channels; ++ch) {
        if (g_asio.bufs[ch].buffers[index]) {
            memset(g_asio.bufs[ch].buffers[index], 0,
                   (size_t)frames * (size_t)asio_bytes);
        }
    }

    /* The hardware clock advances for every ASIO buffer, including buffers
       that had to be zero-filled.  Pacing must never depend on ring data:
       otherwise an underrun stalls the producer that is supposed to refill it. */
    if (c->frames_played) {
        InterlockedExchangeAdd64(c->frames_played, (LONG64)frames);
    }
    InterlockedExchangeAdd64(&g_asio.frames_played, (LONG64)frames);
    if (c->pace_event && *c->pace_event) {
        SetEvent(*c->pace_event);
    }
    if (c->event && *c->event) {
        SetEvent(*c->event);
    }
    ReleaseSRWLockShared(&g_consumer_lock);
}

static void Asio_SampleRateChanged(ASIOSampleRate rate)
{
    if (rate > 0.0) g_asio.rate = rate;
    g_asio.rate_changed = 1;
    LOGW("ASIO: driver changed sample rate to %.0f Hz; scheduling rebuild", rate);
    RequestRebuild();
}

static long Asio_Message(long selector, long value, void* message, double* opt)
{
    AMB_UNUSED(message);
    AMB_UNUSED(opt);
    switch (selector) {
    case kAsioSelectorSupported:
        switch (value) {
        case kAsioEngineVersion:
        case kAsioResetRequest:
        case kAsioResyncRequest:
        case kAsioLatenciesChanged:
            return 1;
        default:
            return 0;
        }
    case kAsioEngineVersion:
        return 2;
    case kAsioSupportsTimeInfo:
        return 0;
    case kAsioResetRequest:
    case kAsioResyncRequest:
        g_asio.rate_changed = 1;
        LOGW("ASIO: driver requested a stream reset/resync; scheduling rebuild");
        RequestRebuild();
        return 1;
    default:
        return 0;
    }
}

static ASIOTime* Asio_BufferSwitchTimeInfo(ASIOTime* params, long index, ASIOBool direct)
{
    Asio_BufferSwitch(index, direct);
    return params;
}

