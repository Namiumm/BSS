// Pure C11 Windows WASAPI Hardware I/O (IAudioClient3 + RAW + dataEvent_ Render,
// Physical Mic / Endpoint Loopback / Process Loopback Capture, App Discovery, and MMCSS RT Pacer).
// Compiled directly into Giga.exe via Clang -std=c11 (ZERO C++, ZERO BssAudioEngine.dll!).

#define COBJMACROS
#define CINTERFACE
#define WIN32_LEAN_AND_MEAN

#include "giga_os_internal.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <ksmedia.h>
#include <tlhelp32.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>

// Route COM calls through lazy-loaded ole32.dll helpers (zero ole32.dll at process boot!)
#define CoInitializeEx(a, b)           giga_co_init((a), (b))
#define CoUninitialize()               giga_co_uninit()
#define CoCreateInstance(a,b,c,d,e)    giga_co_create((a), (b), (c), (d), (e))
#define CoTaskMemFree(a)               giga_co_free((a))

// =========================================================================
// Explicit GUIDs for C11 COM (Zero missing SDK GUID symbols!)
// =========================================================================
static const CLSID W_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID W_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const IID W_IID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 }
};
static const IID W_IID_IAudioClient3 = {
    0x7ed4ee07, 0x8e67, 0x4cd4, { 0x8c, 0x1a, 0x2b, 0x7a, 0x59, 0x87, 0xad, 0x42 }
};
static const IID W_IID_IAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 }
};
static const IID W_IID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 }
};
static const IID W_IID_ISimpleAudioVolume = {
    0x87ce5498, 0x68d6, 0x44e5, { 0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8 }
};
static const IID W_IID_IUnknown = {
    0x00000000, 0x0000, 0x0000, { 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46 }
};
static const IID W_IID_IAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 }
};
static const IID W_IID_IActivateAudioInterfaceCompletionHandler = {
    0x41d949ab, 0x9862, 0x444a, { 0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb }
};
static const GUID W_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 }
};

static int is_wf_float(const WAVEFORMATEX *wf) {
    if (!wf) return 0;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return 1;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= 22) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wf;
        return memcmp(&ext->SubFormat, &W_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0;
    }
    return 0;
}

static inline float clamp_fin(float s) {
    uint32_t bits = 0;
    memcpy(&bits, &s, 4);
    if ((bits & 0x7F800000u) == 0x7F800000u) return 0.0f;
    if (s > 1.0f) return 1.0f;
    if (s < -1.0f) return -1.0f;
    return s;
}

// =========================================================================
// 0. Lazy-Loaded AVRT & MMDevAPI Entrypoints (Zero static avrt/mmdevapi DLL at boot!)
// =========================================================================
typedef HANDLE (WINAPI *PFN_AvSetMmThreadCharacteristicsW)(LPCWSTR, LPDWORD);
typedef BOOL   (WINAPI *PFN_AvSetMmThreadPriority)(HANDLE, AVRT_PRIORITY);
typedef BOOL   (WINAPI *PFN_AvRevertMmThreadCharacteristics)(HANDLE);
typedef HRESULT (WINAPI *PFN_ActivateAudioInterfaceAsync)(
    LPCWSTR, REFIID, PROPVARIANT *, IActivateAudioInterfaceCompletionHandler *,
    IActivateAudioInterfaceAsyncOperation **);

static PFN_AvSetMmThreadCharacteristicsW   g_pAvSet = NULL;
static PFN_AvSetMmThreadPriority           g_pAvPrio = NULL;
static PFN_AvRevertMmThreadCharacteristics g_pAvRev = NULL;
static volatile LONG                       g_avrt_init = 0;

static void ensure_avrt_procs(void) {
    if (InterlockedCompareExchange(&g_avrt_init, 0, 0) == 2) return;
    if (InterlockedCompareExchange(&g_avrt_init, 1, 0) == 0) {
        HMODULE h = LoadLibraryW(L"avrt.dll");
        if (h) {
            g_pAvSet  = (PFN_AvSetMmThreadCharacteristicsW)GetProcAddress(h, "AvSetMmThreadCharacteristicsW");
            g_pAvPrio = (PFN_AvSetMmThreadPriority)GetProcAddress(h, "AvSetMmThreadPriority");
            g_pAvRev  = (PFN_AvRevertMmThreadCharacteristics)GetProcAddress(h, "AvRevertMmThreadCharacteristics");
        }
        InterlockedExchange(&g_avrt_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_avrt_init, 2, 2) != 2) Sleep(0);
    }
}

HANDLE giga_avrt_enter(const wchar_t *task_name, DWORD *task_idx) {
    ensure_avrt_procs();
    return g_pAvSet ? g_pAvSet(task_name, task_idx) : NULL;
}
void giga_avrt_set_critical(HANDLE h) {
    if (h && g_pAvPrio) g_pAvPrio(h, AVRT_PRIORITY_CRITICAL);
}
void giga_avrt_leave(HANDLE h) {
    if (h && g_pAvRev) g_pAvRev(h);
}

static HRESULT lazy_activate_audio_interface_async(
    LPCWSTR dev_path, REFIID riid, PROPVARIANT *params,
    IActivateAudioInterfaceCompletionHandler *handler,
    IActivateAudioInterfaceAsyncOperation **op
) {
    static PFN_ActivateAudioInterfaceAsync pfn = NULL;
    static volatile LONG init = 0;
    if (InterlockedCompareExchange(&init, 0, 0) != 2) {
        if (InterlockedCompareExchange(&init, 1, 0) == 0) {
            HMODULE h = LoadLibraryW(L"mmdevapi.dll");
            if (h) pfn = (PFN_ActivateAudioInterfaceAsync)GetProcAddress(h, "ActivateAudioInterfaceAsync");
            InterlockedExchange(&init, 2);
        } else {
            while (InterlockedCompareExchange(&init, 2, 2) != 2) Sleep(0);
        }
    }
    return pfn ? pfn(dev_path, riid, params, handler, op) : E_NOTIMPL;
}

// =========================================================================
// 1. Real-Time MMCSS Pro Audio Pacer for the Pure-Blood Mixer Thread
// =========================================================================
static LARGE_INTEGER g_qpf;
static int64_t       g_rt_period_ticks = 0;
static int64_t       g_rt_next_tick = 0;
static HANDLE        g_rt_timer = NULL;
static HANDLE        g_rt_mmcss = NULL;
static volatile LONG g_rt_xruns = 0;

static void ensure_qpf(void) {
    if (g_qpf.QuadPart == 0) QueryPerformanceFrequency(&g_qpf);
}

uint64_t giga_os_qpc_now_us(void) {
    ensure_qpf();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)((double)now.QuadPart * 1e6 / (double)g_qpf.QuadPart);
}

void giga_os_rt_enter(int32_t sample_rate, int32_t buffer_frames) {
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
    ensure_qpf();
    if (sample_rate < 8000) sample_rate = 48000;
    if (buffer_frames < 32) buffer_frames = 96;
    g_rt_period_ticks = (int64_t)((double)g_qpf.QuadPart * (double)buffer_frames / (double)sample_rate);
    if (g_rt_period_ticks < 1) g_rt_period_ticks = 1;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    g_rt_next_tick = now.QuadPart + g_rt_period_ticks;
    InterlockedExchange(&g_rt_xruns, 0);

    DWORD task_idx = 0;
    giga_timer_1ms_begin();
    g_rt_mmcss = giga_avrt_enter(L"Pro Audio", &task_idx);
    if (g_rt_mmcss) giga_avrt_set_critical(g_rt_mmcss);

    g_rt_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_rt_timer) g_rt_timer = CreateWaitableTimerW(NULL, FALSE, NULL);
}

void giga_os_rt_leave(void) {
    if (g_rt_timer) { CloseHandle(g_rt_timer); g_rt_timer = NULL; }
    if (g_rt_mmcss) { giga_avrt_leave(g_rt_mmcss); g_rt_mmcss = NULL; }
    giga_timer_1ms_end();
}

uint32_t giga_os_rt_wait_tick(int32_t is_active) {
    ensure_qpf();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    int64_t rem = g_rt_next_tick - now.QuadPart;
    if (rem < -(g_rt_period_ticks * 2)) {
        // Missed more than 2 periods -> count XRun and re-anchor cleanly
        InterlockedIncrement(&g_rt_xruns);
        g_rt_next_tick = now.QuadPart + g_rt_period_ticks;
        return (uint32_t)InterlockedCompareExchange(&g_rt_xruns, 0, 0);
    }

    int64_t spin_guard = is_active ? (g_qpf.QuadPart / 3000) : 0; // ~333 us hybrid spin when active, 0 when idle
    if (rem > spin_guard && g_rt_timer) {
        int64_t sleep_ticks = rem - spin_guard;
        int64_t sleep_100ns = (int64_t)((double)sleep_ticks * 1e7 / (double)g_qpf.QuadPart);
        if (sleep_100ns > 500) {
            LARGE_INTEGER due;
            due.QuadPart = -sleep_100ns;
            SetWaitableTimer(g_rt_timer, &due, 0, NULL, NULL, FALSE);
            WaitForSingleObject(g_rt_timer, 50);
        }
    }

    if (is_active) {
        for (;;) {
            QueryPerformanceCounter(&now);
            if (now.QuadPart >= g_rt_next_tick) break;
            _mm_pause();
        }
    }

    g_rt_next_tick += g_rt_period_ticks;
    return (uint32_t)InterlockedCompareExchange(&g_rt_xruns, 0, 0);
}

// =========================================================================
// 2. WASAPI Render Pool (IAudioClient3 + RAW + dataEvent_ Ultra-Low Latency)
// =========================================================================
#define GIGA_MAX_RENDERS 16
#define GIGA_MAX_MIX_OUTS 8

typedef struct {
    int            in_use;
    int            ref_count;
    wchar_t        device_id[BSS_MAX_ID_STR];
    int32_t        engine_sr;
    GigaRing       ring;
    HANDLE         data_event;
    HANDLE         thread;
    volatile LONG  waiting_for_data;
    volatile LONG  stop_req;
    volatile LONG  running;
    volatile LONG  failed;
} GigaRenderSlot;

typedef struct {
    int     in_use;
    int32_t mix_id;
    int     render_idxs[GIGA_MAX_MIX_OUTS];
    int     render_count;
} GigaMixRenderMap;

static CRITICAL_SECTION g_render_cs;
static int              g_render_cs_init = 0;
static GigaRenderSlot  *g_renders[GIGA_MAX_RENDERS];
static GigaMixRenderMap g_mix_maps[GIGA_MAX_MIXES];
static volatile LONG    g_mon_mix_id = 1;
static volatile LONG    g_mon_render_idx = -1;
static int32_t          g_engine_sr = 48000;
static int32_t          g_engine_bf = 96;

static void write_dev_fmt(const float *in_s, size_t frames, uint8_t *raw, uint16_t ch, uint16_t bps_bits, int is_flt) {
    if (is_flt && bps_bits == 32 && ch == 2) {
        float *dst = (float *)raw;
        size_t n = frames * 2;
        for (size_t i = 0; i < n; i++) dst[i] = clamp_fin(in_s[i]);
        return;
    }
    uint32_t bps = bps_bits / 8u;
    uint32_t stride = bps * ch;
    memset(raw, 0, frames * stride);
    for (size_t f = 0; f < frames; f++) {
        uint8_t *fp = raw + f * stride;
        float l = clamp_fin(in_s[f * 2]);
        float r = clamp_fin(in_s[f * 2 + 1]);
        float vals[2] = { (ch == 1) ? 0.5f * (l + r) : l, r };
        int nch = (ch == 1) ? 1 : 2;
        for (int c = 0; c < nch; c++) {
            uint8_t *p = fp + (size_t)c * bps;
            float s = vals[c];
            if (is_flt && bps_bits == 32) {
                memcpy(p, &s, 4);
            } else if (bps_bits == 16) {
                int16_t v = (int16_t)lrintf(s * 32767.0f);
                memcpy(p, &v, 2);
            } else if (bps_bits == 24) {
                int32_t v = (int32_t)lrintf(s * 8388607.0f);
                p[0] = (uint8_t)(v & 0xFF);
                p[1] = (uint8_t)((v >> 8) & 0xFF);
                p[2] = (uint8_t)((v >> 16) & 0xFF);
            } else if (bps_bits == 32) {
                int32_t v = (int32_t)((double)s * 2147483647.0);
                memcpy(p, &v, 4);
            }
        }
    }
}

static DWORD WINAPI render_thread_fn(LPVOID param) {
    GigaRenderSlot *slot = (GigaRenderSlot *)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    DWORD tidx = 0;
    HANDLE mmcss = giga_avrt_enter(L"Pro Audio", &tidx);
    if (mmcss) giga_avrt_set_critical(mmcss);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient3 *ac3 = NULL;
    IAudioClient *ac = NULL;
    IAudioRenderClient *rc = NULL;
    WAVEFORMATEX *mix_fmt = NULL;
    HANDLE ready_ev = CreateEventW(NULL, FALSE, FALSE, NULL);

    HRESULT hr = CoCreateInstance(&W_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &W_IID_IMMDeviceEnumerator, (void **)&en);
    if (SUCCEEDED(hr) && en) {
        if (slot->device_id[0]) {
            hr = IMMDeviceEnumerator_GetDevice(en, slot->device_id, &dev);
        } else {
            hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
        }
    }
    if (SUCCEEDED(hr) && dev) {
        if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient3, CLSCTX_ALL, NULL, (void **)&ac3)) && ac3) {
            ac = (IAudioClient *)ac3;
            IAudioClient_AddRef(ac);
        } else {
            hr = IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
        }
    }
    if (SUCCEEDED(hr) && ac) {
        hr = IAudioClient_GetMixFormat(ac, &mix_fmt);
    }

    int use_event = 1;
    int used_ac3 = 0;
    UINT32 chosen_period = 0;
    UINT32 buf_frames = 0;

    if (SUCCEEDED(hr) && ac && mix_fmt && ready_ev) {
        if (ac3) {
            AudioClientProperties props;
            memset(&props, 0, sizeof(props));
            props.cbSize = sizeof(props);
            props.bIsOffload = FALSE;
            props.eCategory = AudioCategory_Media;
            props.Options = AUDCLNT_STREAMOPTIONS_RAW;
            if (FAILED(IAudioClient3_SetClientProperties(ac3, &props))) {
                props.Options = AUDCLNT_STREAMOPTIONS_NONE;
                IAudioClient3_SetClientProperties(ac3, &props);
            }
            UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
            if (SUCCEEDED(IAudioClient3_GetSharedModeEnginePeriod(ac3, mix_fmt, &def_p, &fund_p, &min_p, &max_p)) && min_p > 0) {
                hr = IAudioClient3_InitializeSharedAudioStream(ac3, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, min_p, mix_fmt, NULL);
                if (SUCCEEDED(hr)) {
                    used_ac3 = 1;
                    chosen_period = min_p;
                } else {
                    IAudioClient3_Release(ac3); ac3 = NULL;
                    IAudioClient_Release(ac); ac = NULL;
                    IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
                }
            }
        }
        if (!used_ac3 && ac) {
            REFERENCE_TIME def_p = 0, min_p = 0;
            REFERENCE_TIME dur = 300000; // 30 ms
            if (SUCCEEDED(IAudioClient_GetDevicePeriod(ac, &def_p, &min_p)) && def_p > 0) {
                if (def_p * 3 > dur) dur = def_p * 3;
                chosen_period = (UINT32)((def_p * (REFERENCE_TIME)mix_fmt->nSamplesPerSec + 5000000) / 10000000);
            }
            hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, dur, 0, mix_fmt, NULL);
        }
        if (FAILED(hr) && dev) {
            if (ac3) { IAudioClient3_Release(ac3); ac3 = NULL; }
            if (ac)  { IAudioClient_Release(ac); ac = NULL; }
            use_event = 0;
            if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 0, 0, mix_fmt, NULL);
            }
        }
        if (SUCCEEDED(hr) && use_event) {
            hr = IAudioClient_SetEventHandle(ac, ready_ev);
        }
        if (SUCCEEDED(hr)) hr = IAudioClient_GetBufferSize(ac, &buf_frames);
        if (SUCCEEDED(hr)) hr = IAudioClient_GetService(ac, &W_IID_IAudioRenderClient, (void **)&rc);
        if (SUCCEEDED(hr) && rc) {
            // Self-heal own render session volume (1.0, unmuted)
            ISimpleAudioVolume *sv = NULL;
            if (SUCCEEDED(IAudioClient_GetService(ac, &W_IID_ISimpleAudioVolume, (void **)&sv)) && sv) {
                ISimpleAudioVolume_SetMute(sv, FALSE, NULL);
                ISimpleAudioVolume_SetMasterVolume(sv, 1.0f, NULL);
                ISimpleAudioVolume_Release(sv);
            }
            BYTE *init_buf = NULL;
            if (SUCCEEDED(IAudioRenderClient_GetBuffer(rc, buf_frames, &init_buf)) && init_buf) {
                IAudioRenderClient_ReleaseBuffer(rc, buf_frames, AUDCLNT_BUFFERFLAGS_SILENT);
            }
            hr = IAudioClient_Start(ac);
        }
    }

    if (FAILED(hr) || !rc || !mix_fmt || buf_frames == 0) {
        InterlockedExchange(&slot->failed, 1);
    } else {
        InterlockedExchange(&slot->running, 1);
        int dev_sr = (int)mix_fmt->nSamplesPerSec;
        uint16_t dev_ch = mix_fmt->nChannels;
        uint16_t dev_bps = mix_fmt->wBitsPerSample;
        int dev_flt = is_wf_float(mix_fmt);
        int eng_sr = slot->engine_sr > 0 ? slot->engine_sr : 48000;
        double base_ratio = (double)eng_sr / (double)(dev_sr > 0 ? dev_sr : 48000);

        GigaResampler rs;
        giga_rs_reset(&rs, (double)eng_sr, (double)dev_sr);

        float in_tmp[4096 * 2];
        float out_tmp[4096 * 2];
        int drift_active = 0;
        // Scale render ring cushion dynamically to device period (handles 10-20 ms Bluetooth A2DP bursts with 0 cutouts!)
        uint64_t period_eng = (chosen_period > 0 && dev_sr > 0)
            ? ((uint64_t)chosen_period * (uint64_t)eng_sr + (uint64_t)dev_sr - 1u) / (uint64_t)dev_sr
            : ((uint64_t)eng_sr * 10u / 1000u);
        uint64_t min_target = (uint64_t)eng_sr * (used_ac3 ? 8u : 12u) / 1000u;
        uint64_t target_fill = period_eng + ((uint64_t)eng_sr * 6u / 1000u);
        if (target_fill < min_target) target_fill = min_target;
        uint64_t low_thresh  = target_fill / 2u;
        uint64_t high_thresh = target_fill * 2u + ((uint64_t)eng_sr * 6u / 1000u);
        uint64_t max_keep    = target_fill * 4u;
        if (max_keep < (uint64_t)eng_sr * 60u / 1000u) max_keep = (uint64_t)eng_sr * 60u / 1000u;
        HANDLE wait_hs[2] = { ready_ev, slot->data_event };

        while (InterlockedCompareExchange(&slot->stop_req, 0, 0) == 0) {
            if (use_event) {
                InterlockedExchange(&slot->waiting_for_data, 1);
                WaitForMultipleObjects(slot->data_event ? 2 : 1, wait_hs, FALSE, 15);
                InterlockedExchange(&slot->waiting_for_data, 0);
            } else {
                Sleep(3);
            }
            if (InterlockedCompareExchange(&slot->stop_req, 0, 0) != 0) break;

            UINT32 pad = 0;
            HRESULT hr_p = IAudioClient_GetCurrentPadding(ac, &pad);
            if (FAILED(hr_p)) { InterlockedExchange(&slot->failed, 1); break; }
            if (pad >= buf_frames) continue;
            UINT32 avail_out = buf_frames - pad;
            if (avail_out > 2048) avail_out = 2048;

            uint64_t ring_avail = giga_ring_avail_read(&slot->ring);
            if (ring_avail > max_keep) {
                giga_ring_discard(&slot->ring, ring_avail - target_fill);
                ring_avail = giga_ring_avail_read(&slot->ring);
            }

            if (ring_avail == 0) {
                // Only emit minimal silence if hardware buffer is genuinely about to underrun
                UINT32 low_hw = (chosen_period > 0) ? (chosen_period / 2u) : (buf_frames / 4u);
                if (low_hw < 48u) low_hw = 48u;
                if (pad <= low_hw) {
                    UINT32 sil_n = (chosen_period > 0) ? chosen_period : ((UINT32)dev_sr * 4u / 1000u);
                    if (sil_n > avail_out) sil_n = avail_out;
                    if (sil_n > 0) {
                        BYTE *dst = NULL;
                        if (SUCCEEDED(IAudioRenderClient_GetBuffer(rc, sil_n, &dst)) && dst) {
                            IAudioRenderClient_ReleaseBuffer(rc, sil_n, AUDCLNT_BUFFERFLAGS_SILENT);
                        }
                    }
                }
                continue;
            }

            if (!drift_active && (ring_avail > high_thresh || ring_avail < low_thresh)) {
                drift_active = 1;
            } else if (drift_active && ring_avail >= (target_fill > 192 ? target_fill - 192 : 0) && ring_avail <= target_fill + 192) {
                drift_active = 0;
                giga_rs_set_ratio(&rs, base_ratio);
            }
            if (drift_active) {
                double err = (double)((int64_t)ring_avail - (int64_t)target_fill);
                double nudge = err / ((double)eng_sr * 4.0);
                if (nudge < -0.0025) nudge = -0.0025;
                if (nudge > 0.0025) nudge = 0.0025;
                giga_rs_set_ratio(&rs, base_ratio * (1.0 + nudge));
            }

            UINT32 to_write = avail_out;
            uint64_t got_out = 0;
            if (giga_rs_is_bypass(&rs)) {
                uint64_t take = (ring_avail < to_write) ? ring_avail : (uint64_t)to_write;
                got_out = giga_ring_read(&slot->ring, out_tmp, take);
                giga_rs_seed(&rs, out_tmp, got_out);
            } else {
                uint64_t need_in = (uint64_t)ceil((double)to_write * rs.ratio) + 4u;
                if (need_in > 4096u) need_in = 4096u;
                if (need_in > ring_avail) need_in = ring_avail;
                uint64_t got_in = giga_ring_read(&slot->ring, in_tmp, need_in);
                got_out = giga_rs_process(&rs, in_tmp, got_in, out_tmp, (uint64_t)to_write);
            }

            if (got_out > 0) {
                BYTE *dst = NULL;
                HRESULT hr_b = IAudioRenderClient_GetBuffer(rc, (UINT32)got_out, &dst);
                if (SUCCEEDED(hr_b) && dst) {
                    write_dev_fmt(out_tmp, (size_t)got_out, dst, dev_ch, dev_bps, dev_flt);
                    IAudioRenderClient_ReleaseBuffer(rc, (UINT32)got_out, 0);
                } else if (hr_b == AUDCLNT_E_DEVICE_INVALIDATED) {
                    InterlockedExchange(&slot->failed, 1);
                    break;
                }
            }
        }
        IAudioClient_Stop(ac);
        InterlockedExchange(&slot->running, 0);
    }

    if (rc) IAudioRenderClient_Release(rc);
    if (ac) IAudioClient_Release(ac);
    if (ac3) IAudioClient3_Release(ac3);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (mix_fmt) CoTaskMemFree(mix_fmt);
    if (ready_ev) CloseHandle(ready_ev);
    if (mmcss) giga_avrt_leave(mmcss);
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return 0;
}

static int acquire_render_slot_locked(const wchar_t *dev_id) {
    if (!dev_id || !dev_id[0]) return -1;
    // Reuse existing active slot for the same device_id
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        if (g_renders[i] && g_renders[i]->in_use && _wcsicmp(g_renders[i]->device_id, dev_id) == 0) {
            if (InterlockedCompareExchange(&g_renders[i]->failed, 0, 0) == 0) {
                g_renders[i]->ref_count++;
                return i;
            }
        }
    }
    // Allocate a new slot
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        if (!g_renders[i] || !g_renders[i]->in_use) {
            GigaRenderSlot *s = (GigaRenderSlot *)calloc(1, sizeof(GigaRenderSlot));
            if (!s) return -1;
            s->in_use = 1;
            s->ref_count = 1;
            s->engine_sr = g_engine_sr;
            wcsncpy(s->device_id, dev_id, BSS_MAX_ID_STR - 1);
            s->device_id[BSS_MAX_ID_STR - 1] = L'\0';
            giga_ring_reset(&s->ring);
            s->data_event = CreateEventW(NULL, FALSE, FALSE, NULL);
            s->thread = CreateThread(NULL, 65536, render_thread_fn, s, 0, NULL);
            g_renders[i] = s;
            return i;
        }
    }
    return -1;
}

static void release_render_slot_locked(int idx) {
    if (idx < 0 || idx >= GIGA_MAX_RENDERS || !g_renders[idx] || !g_renders[idx]->in_use) return;
    GigaRenderSlot *s = g_renders[idx];
    s->ref_count--;
    if (s->ref_count > 0) return;
    InterlockedExchange(&s->stop_req, 1);
    if (s->data_event) SetEvent(s->data_event);
    HANDLE th = s->thread;
    s->in_use = 0;
    g_renders[idx] = NULL;
    LeaveCriticalSection(&g_render_cs);
    if (th) { WaitForSingleObject(th, 1500); CloseHandle(th); }
    if (s->data_event) CloseHandle(s->data_event);
    free(s);
    EnterCriticalSection(&g_render_cs);
}

int32_t giga_os_render_sync_mix(int32_t mix_id, const uint8_t *outs, uint64_t outs_len) {
    if (!g_render_cs_init) return -1;
    wchar_t wouts[2048];
    giga_utf8_to_wide(outs, outs_len, wouts, 2048);

    EnterCriticalSection(&g_render_cs);
    int mi = -1;
    for (int i = 0; i < GIGA_MAX_MIXES; i++) {
        if (g_mix_maps[i].in_use && g_mix_maps[i].mix_id == mix_id) { mi = i; break; }
    }
    if (mi < 0) {
        for (int i = 0; i < GIGA_MAX_MIXES; i++) {
            if (!g_mix_maps[i].in_use) { mi = i; g_mix_maps[i].in_use = 1; g_mix_maps[i].mix_id = mix_id; g_mix_maps[i].render_count = 0; break; }
        }
    }
    if (mi < 0) { LeaveCriticalSection(&g_render_cs); return -1; }

    // Acquire new list first so unchanged endpoints stay open seamlessly (zero glitch!)
    int new_idxs[GIGA_MAX_MIX_OUTS];
    int new_cnt = 0;
    wchar_t *ctx = NULL;
    wchar_t *tok = wcstok_s(wouts, L";", &ctx);
    while (tok && new_cnt < GIGA_MAX_MIX_OUTS) {
        while (*tok == L' ') tok++;
        if (tok[0]) {
            int idx = acquire_render_slot_locked(tok);
            if (idx >= 0) new_idxs[new_cnt++] = idx;
        }
        tok = wcstok_s(NULL, L";", &ctx);
    }

    int old_idxs[GIGA_MAX_MIX_OUTS];
    int old_cnt = g_mix_maps[mi].render_count;
    for (int i = 0; i < old_cnt; i++) old_idxs[i] = g_mix_maps[mi].render_idxs[i];

    g_mix_maps[mi].render_count = new_cnt;
    for (int i = 0; i < new_cnt; i++) g_mix_maps[mi].render_idxs[i] = new_idxs[i];

    for (int i = 0; i < old_cnt; i++) release_render_slot_locked(old_idxs[i]);
    LeaveCriticalSection(&g_render_cs);
    return 0;
}

int32_t giga_os_render_remove_mix(int32_t mix_id) {
    if (!g_render_cs_init) return -1;
    EnterCriticalSection(&g_render_cs);
    for (int i = 0; i < GIGA_MAX_MIXES; i++) {
        if (g_mix_maps[i].in_use && g_mix_maps[i].mix_id == mix_id) {
            int old_idxs[GIGA_MAX_MIX_OUTS];
            int old_cnt = g_mix_maps[i].render_count;
            for (int k = 0; k < old_cnt; k++) old_idxs[k] = g_mix_maps[i].render_idxs[k];
            g_mix_maps[i].in_use = 0;
            g_mix_maps[i].render_count = 0;
            for (int k = 0; k < old_cnt; k++) release_render_slot_locked(old_idxs[k]);
            break;
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return 0;
}

int32_t giga_os_render_sync_monitor(int32_t mix_id, const uint8_t *dev_id, uint64_t dev_len) {
    if (!g_render_cs_init) return -1;
    wchar_t wd[BSS_MAX_ID_STR];
    giga_utf8_to_wide(dev_id, dev_len, wd, BSS_MAX_ID_STR);

    EnterCriticalSection(&g_render_cs);
    int new_idx = wd[0] ? acquire_render_slot_locked(wd) : -1;
    int old_idx = (int)InterlockedExchange(&g_mon_render_idx, (LONG)new_idx);
    InterlockedExchange(&g_mon_mix_id, (LONG)mix_id);
    if (old_idx >= 0) release_render_slot_locked(old_idx);
    LeaveCriticalSection(&g_render_cs);
    return 0;
}

static void push_to_render_idx(int idx, const float *stereo, uint64_t frames) {
    if (idx < 0 || idx >= GIGA_MAX_RENDERS) return;
    GigaRenderSlot *s = g_renders[idx];
    if (!s || !s->in_use) return;
    if (giga_ring_avail_write(&s->ring) >= frames) {
        giga_ring_write(&s->ring, stereo, frames);
        if (s->data_event && InterlockedCompareExchange(&s->waiting_for_data, 0, 0) != 0) {
            SetEvent(s->data_event);
        }
    }
}

void giga_os_render_push_mix(int32_t mix_id, const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0 || !g_render_cs_init) return;
    if (!TryEnterCriticalSection(&g_render_cs)) return;
    int mon_idx = (int)InterlockedCompareExchange(&g_mon_render_idx, 0, 0);
    for (int i = 0; i < GIGA_MAX_MIXES; i++) {
        if (g_mix_maps[i].in_use && g_mix_maps[i].mix_id == mix_id) {
            for (int k = 0; k < g_mix_maps[i].render_count; k++) {
                int ridx = g_mix_maps[i].render_idxs[k];
                // Monitor path exclusively owns the monitor DAC regardless of which mix is monitored!
                // Pushing another mix to mon_idx interleaves 2x frames into GigaRing -> severe 500Hz distortion.
                if (ridx == mon_idx) continue;
                push_to_render_idx(ridx, stereo, frames);
            }
            break;
        }
    }
    LeaveCriticalSection(&g_render_cs);
}

void giga_os_render_push_monitor(const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0 || !g_render_cs_init) return;
    if (!TryEnterCriticalSection(&g_render_cs)) return;
    int mon_idx = (int)InterlockedCompareExchange(&g_mon_render_idx, 0, 0);
    if (mon_idx >= 0) push_to_render_idx(mon_idx, stereo, frames);
    LeaveCriticalSection(&g_render_cs);
}

int32_t giga_os_render_active_count(void) {
    if (!g_render_cs_init) return 0;
    int32_t cnt = 0;
    if (!TryEnterCriticalSection(&g_render_cs)) return 0;
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        if (g_renders[i] && g_renders[i]->in_use && InterlockedCompareExchange(&g_renders[i]->running, 0, 0) != 0) {
            cnt++;
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return cnt;
}

// =========================================================================
// 3. WASAPI Capture Pool (Physical Mic + Endpoint Loopback + Process Loopback)
// =========================================================================
#define CAP_KIND_MIC      0
#define CAP_KIND_LOOPBACK 1
#define CAP_KIND_PROCESS  2
#define GIGA_MAX_CAP_PER_CH 32
#define GIGA_MAX_PROC_NAMES 120

// C11 COM Process Loopback Completion Handler (IActivateAudioInterfaceCompletionHandler + IAgileObject)
typedef struct {
    const IActivateAudioInterfaceCompletionHandlerVtbl *lpVtbl;
    const IAgileObjectVtbl *lpVtblAgile;
    volatile LONG ref_count;
    HANDLE        done_ev;
    volatile LONG hr_res;
    IAudioClient *client;
} GigaProcLoopbackHandler;

static HRESULT STDMETHODCALLTYPE plh_qi(IActivateAudioInterfaceCompletionHandler *This, REFIID riid, void **ppv) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &W_IID_IUnknown) || IsEqualIID(riid, &W_IID_IActivateAudioInterfaceCompletionHandler)) {
        *ppv = This;
        InterlockedIncrement(&h->ref_count);
        return S_OK;
    }
    if (IsEqualIID(riid, &W_IID_IAgileObject)) {
        *ppv = &h->lpVtblAgile;
        InterlockedIncrement(&h->ref_count);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE plh_addref(IActivateAudioInterfaceCompletionHandler *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    return (ULONG)InterlockedIncrement(&h->ref_count);
}
static ULONG STDMETHODCALLTYPE plh_release(IActivateAudioInterfaceCompletionHandler *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    ULONG r = (ULONG)InterlockedDecrement(&h->ref_count);
    if (r == 0) {
        if (h->client) IAudioClient_Release(h->client);
        if (h->done_ev) CloseHandle(h->done_ev);
        free(h);
    }
    return r;
}
static HRESULT STDMETHODCALLTYPE plh_completed(IActivateAudioInterfaceCompletionHandler *This, IActivateAudioInterfaceAsyncOperation *op) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)This;
    HRESULT hr_act = E_FAIL;
    IUnknown *unk = NULL;
    HRESULT res = E_FAIL;
    if (op && SUCCEEDED(IActivateAudioInterfaceAsyncOperation_GetActivateResult(op, &hr_act, &unk)) && SUCCEEDED(hr_act) && unk) {
        res = IUnknown_QueryInterface(unk, &W_IID_IAudioClient, (void **)&h->client);
        IUnknown_Release(unk);
    } else if (FAILED(hr_act)) {
        res = hr_act;
    }
    InterlockedExchange(&h->hr_res, (LONG)res);
    if (h->done_ev) SetEvent(h->done_ev);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE plh_agile_qi(IAgileObject *This, REFIID riid, void **ppv) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)((char *)This - offsetof(GigaProcLoopbackHandler, lpVtblAgile));
    return plh_qi((IActivateAudioInterfaceCompletionHandler *)h, riid, ppv);
}
static ULONG STDMETHODCALLTYPE plh_agile_addref(IAgileObject *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)((char *)This - offsetof(GigaProcLoopbackHandler, lpVtblAgile));
    return plh_addref((IActivateAudioInterfaceCompletionHandler *)h);
}
static ULONG STDMETHODCALLTYPE plh_agile_release(IAgileObject *This) {
    GigaProcLoopbackHandler *h = (GigaProcLoopbackHandler *)((char *)This - offsetof(GigaProcLoopbackHandler, lpVtblAgile));
    return plh_release((IActivateAudioInterfaceCompletionHandler *)h);
}

static const IActivateAudioInterfaceCompletionHandlerVtbl g_plh_vtbl = {
    plh_qi, plh_addref, plh_release, plh_completed
};
static const IAgileObjectVtbl g_plh_agile_vtbl = {
    plh_agile_qi, plh_agile_addref, plh_agile_release
};

typedef struct {
    int            kind;
    wchar_t        device_id[BSS_MAX_ID_STR];
    uint32_t       target_pid;
    int32_t        engine_sr;
    GigaRing       ring;
    HANDLE         thread;
    volatile LONG  stop_req;
    volatile LONG  running;
    volatile LONG  failed;
    int            primed;
    int            needs_fade_in;
} GigaCapStream;

static void read_dev_fmt(const uint8_t *raw, uint32_t frames, uint16_t ch, uint16_t bps_bits, int is_flt, float *out_stereo) {
    if (is_flt && bps_bits == 32 && ch == 2) {
        const float *src = (const float *)raw;
        for (uint32_t i = 0; i < frames * 2u; i++) out_stereo[i] = clamp_fin(src[i]);
        return;
    }
    uint32_t bps = bps_bits / 8u;
    uint32_t stride = bps * ch;
    for (uint32_t f = 0; f < frames; f++) {
        const uint8_t *fp = raw + (size_t)f * stride;
        float l = 0.0f, r = 0.0f;
        for (int c = 0; c < (ch == 1 ? 1 : 2); c++) {
            const uint8_t *p = fp + (size_t)c * bps;
            float s = 0.0f;
            if (is_flt && bps_bits == 32) {
                memcpy(&s, p, 4);
                s = clamp_fin(s);
            } else if (bps_bits == 16) {
                int16_t v = 0; memcpy(&v, p, 2);
                s = (float)v / 32768.0f;
            } else if (bps_bits == 24) {
                int32_t v = ((int32_t)p[0]) | ((int32_t)p[1] << 8) | ((int32_t)(int8_t)p[2] << 16);
                s = (float)v / 8388608.0f;
            } else if (bps_bits == 32) {
                int32_t v = 0; memcpy(&v, p, 4);
                s = (float)((double)v / 2147483648.0);
            }
            if (c == 0) l = s; else r = s;
        }
        if (ch == 1) r = l;
        out_stereo[f * 2u] = l;
        out_stereo[f * 2u + 1u] = r;
    }
}

static DWORD WINAPI cap_thread_fn(LPVOID param) {
    GigaCapStream *st = (GigaCapStream *)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    HRESULT hr_com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    DWORD tidx = 0;
    HANDLE mmcss = giga_avrt_enter(L"Pro Audio", &tidx);
    if (mmcss) giga_avrt_set_critical(mmcss);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient3 *ac3 = NULL;
    IAudioClient *ac = NULL;
    IAudioCaptureClient *cc = NULL;
    WAVEFORMATEX *mix_fmt = NULL;
    WAVEFORMATEX proc_fmt;
    int free_fmt = 0;
    HANDLE ready_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    HRESULT hr = E_FAIL;

    if (st->kind == CAP_KIND_PROCESS) {
        AUDIOCLIENT_ACTIVATION_PARAMS ap;
        memset(&ap, 0, sizeof(ap));
        ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        ap.ProcessLoopbackParams.TargetProcessId = st->target_pid;

        PROPVARIANT pv;
        memset(&pv, 0, sizeof(pv));
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(ap);
        pv.blob.pBlobData = (BYTE *)&ap;

        GigaProcLoopbackHandler *handler = (GigaProcLoopbackHandler *)calloc(1, sizeof(GigaProcLoopbackHandler));
        if (handler) {
            handler->lpVtbl = &g_plh_vtbl;
            handler->lpVtblAgile = &g_plh_agile_vtbl;
            handler->ref_count = 1;
            handler->done_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
            handler->hr_res = (LONG)E_FAIL;

            IActivateAudioInterfaceAsyncOperation *op = NULL;
            hr = lazy_activate_audio_interface_async(
                VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                &W_IID_IAudioClient, &pv,
                (IActivateAudioInterfaceCompletionHandler *)handler, &op);
            if (SUCCEEDED(hr) && handler->done_ev) {
                for (int w = 0; w < 80 && InterlockedCompareExchange(&st->stop_req, 0, 0) == 0; w++) {
                    if (WaitForSingleObject(handler->done_ev, 25) == WAIT_OBJECT_0) break;
                }
                hr = (HRESULT)InterlockedCompareExchange(&handler->hr_res, 0, 0);
                if (SUCCEEDED(hr) && handler->client) {
                    ac = handler->client;
                    IAudioClient_AddRef(ac);
                }
            }
            if (op) IActivateAudioInterfaceAsyncOperation_Release(op);
            plh_release((IActivateAudioInterfaceCompletionHandler *)handler);
        }
        if (SUCCEEDED(hr) && ac) {
            memset(&proc_fmt, 0, sizeof(proc_fmt));
            proc_fmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            proc_fmt.nChannels = 2;
            proc_fmt.nSamplesPerSec = (DWORD)(st->engine_sr > 0 ? st->engine_sr : 48000);
            proc_fmt.wBitsPerSample = 32;
            proc_fmt.nBlockAlign = 8;
            proc_fmt.nAvgBytesPerSec = proc_fmt.nSamplesPerSec * 8u;
            mix_fmt = &proc_fmt;
            hr = IAudioClient_Initialize(
                ac, AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                200000, 0, mix_fmt, NULL);
            if (SUCCEEDED(hr) && ready_ev) IAudioClient_SetEventHandle(ac, ready_ev);
        }
    } else {
        hr = CoCreateInstance(&W_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, &W_IID_IMMDeviceEnumerator, (void **)&en);
        if (SUCCEEDED(hr) && en) {
            if (st->device_id[0]) {
                hr = IMMDeviceEnumerator_GetDevice(en, st->device_id, &dev);
            } else {
                hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(
                    en, (st->kind == CAP_KIND_MIC) ? eCapture : eRender, eConsole, &dev);
            }
        }
        if (SUCCEEDED(hr) && dev) {
            if (st->kind == CAP_KIND_MIC && SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient3, CLSCTX_ALL, NULL, (void **)&ac3)) && ac3) {
                ac = (IAudioClient *)ac3;
                IAudioClient_AddRef(ac);
            } else {
                hr = IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
            }
        }
        if (SUCCEEDED(hr) && ac) {
            hr = IAudioClient_GetMixFormat(ac, &mix_fmt);
            free_fmt = (mix_fmt != NULL);
        }
        if (SUCCEEDED(hr) && ac && mix_fmt) {
            int used_ac3 = 0;
            if (st->kind == CAP_KIND_MIC && ac3) {
                AudioClientProperties props;
                memset(&props, 0, sizeof(props));
                props.cbSize = sizeof(props);
                props.eCategory = AudioCategory_Communications;
                props.Options = AUDCLNT_STREAMOPTIONS_RAW;
                if (FAILED(IAudioClient3_SetClientProperties(ac3, &props))) {
                    props.Options = AUDCLNT_STREAMOPTIONS_NONE;
                    IAudioClient3_SetClientProperties(ac3, &props);
                }
                UINT32 def_p = 0, fund_p = 0, min_p = 0, max_p = 0;
                if (SUCCEEDED(IAudioClient3_GetSharedModeEnginePeriod(ac3, mix_fmt, &def_p, &fund_p, &min_p, &max_p)) && min_p > 0) {
                    hr = IAudioClient3_InitializeSharedAudioStream(ac3, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, min_p, mix_fmt, NULL);
                    if (SUCCEEDED(hr)) used_ac3 = 1;
                    else {
                        IAudioClient3_Release(ac3); ac3 = NULL;
                        IAudioClient_Release(ac); ac = NULL;
                        IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
                    }
                }
            }
            if (!used_ac3 && ac) {
                DWORD flags = (st->kind == CAP_KIND_LOOPBACK) ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
                hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, flags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 300000, 0, mix_fmt, NULL);
                if (FAILED(hr) && dev) {
                    IAudioClient_Release(ac); ac = NULL;
                    if (SUCCEEDED(IMMDevice_Activate(dev, &W_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac)) && ac) {
                        hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, flags, 300000, 0, mix_fmt, NULL);
                    }
                }
            }
            if (SUCCEEDED(hr) && ready_ev) IAudioClient_SetEventHandle(ac, ready_ev);
        }
    }

    if (SUCCEEDED(hr) && ac) hr = IAudioClient_GetService(ac, &W_IID_IAudioCaptureClient, (void **)&cc);
    if (SUCCEEDED(hr) && cc) hr = IAudioClient_Start(ac);

    if (FAILED(hr) || !cc || !mix_fmt) {
        InterlockedExchange(&st->failed, 1);
    } else {
        InterlockedExchange(&st->running, 1);
        int dev_sr = (int)mix_fmt->nSamplesPerSec;
        uint16_t dev_ch = mix_fmt->nChannels;
        uint16_t dev_bps = mix_fmt->wBitsPerSample;
        int dev_flt = is_wf_float(mix_fmt);
        int eng_sr = st->engine_sr > 0 ? st->engine_sr : 48000;

        GigaResampler rs;
        giga_rs_reset(&rs, (double)dev_sr, (double)eng_sr);
        float raw_s[4096 * 2];
        float rs_s[4096 * 2];

        while (InterlockedCompareExchange(&st->stop_req, 0, 0) == 0) {
            if (ready_ev) WaitForSingleObject(ready_ev, 12);
            else Sleep(4);
            if (InterlockedCompareExchange(&st->stop_req, 0, 0) != 0) break;

            UINT32 pkt = 0;
            while (SUCCEEDED(IAudioCaptureClient_GetNextPacketSize(cc, &pkt)) && pkt > 0) {
                BYTE *data = NULL;
                UINT32 nf = 0;
                DWORD flags = 0;
                HRESULT hb = IAudioCaptureClient_GetBuffer(cc, &data, &nf, &flags, NULL, NULL);
                if (FAILED(hb)) { InterlockedExchange(&st->failed, 1); break; }
                if (nf > 0) {
                    uint32_t take = (nf > 4096u) ? 4096u : nf;
                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                        memset(raw_s, 0, (size_t)take * 2u * sizeof(float));
                    } else {
                        read_dev_fmt(data, take, dev_ch, dev_bps, dev_flt, raw_s);
                    }
                    if (giga_rs_is_bypass(&rs)) {
                        giga_ring_write(&st->ring, raw_s, take);
                    } else {
                        uint64_t out_n = giga_rs_process(&rs, raw_s, take, rs_s, 4096u);
                        if (out_n > 0) giga_ring_write(&st->ring, rs_s, out_n);
                    }
                }
                IAudioCaptureClient_ReleaseBuffer(cc, nf);
            }
        }
        IAudioClient_Stop(ac);
        InterlockedExchange(&st->running, 0);
    }

    if (cc) IAudioCaptureClient_Release(cc);
    if (ac) IAudioClient_Release(ac);
    if (ac3) IAudioClient3_Release(ac3);
    if (dev) IMMDevice_Release(dev);
    if (en) IMMDeviceEnumerator_Release(en);
    if (free_fmt && mix_fmt) CoTaskMemFree(mix_fmt);
    if (ready_ev) CloseHandle(ready_ev);
    if (mmcss) giga_avrt_leave(mmcss);
    if (SUCCEEDED(hr_com)) CoUninitialize();
    return 0;
}

static GigaCapStream *start_cap_stream(int kind, const wchar_t *dev_id, uint32_t pid) {
    GigaCapStream *s = (GigaCapStream *)calloc(1, sizeof(GigaCapStream));
    if (!s) return NULL;
    s->kind = kind;
    s->target_pid = pid;
    s->engine_sr = g_engine_sr;
    s->needs_fade_in = 1;
    if (dev_id && dev_id[0]) {
        wcsncpy(s->device_id, dev_id, BSS_MAX_ID_STR - 1);
        s->device_id[BSS_MAX_ID_STR - 1] = L'\0';
    }
    giga_ring_reset(&s->ring);
    s->thread = CreateThread(NULL, 65536, cap_thread_fn, s, 0, NULL);
    return s;
}

static void stop_cap_stream(GigaCapStream *s) {
    if (!s) return;
    InterlockedExchange(&s->stop_req, 1);
    if (s->thread) { WaitForSingleObject(s->thread, 1500); CloseHandle(s->thread); }
    free(s);
}

typedef struct {
    int            in_use;
    int32_t        ch_id;
    int32_t        source_type;
    wchar_t        device_id[BSS_MAX_ID_STR];
    wchar_t        proc_names[GIGA_MAX_PROC_NAMES][64];
    int            proc_count;
    GigaCapStream *caps[GIGA_MAX_CAP_PER_CH];
    int            cap_count;
    volatile LONG  active_app_count;
} GigaChanBinding;

static CRITICAL_SECTION g_cap_cs;
static int              g_cap_cs_init = 0;
static GigaChanBinding  g_chans[GIGA_MAX_CHANNELS];
static wchar_t          g_silent_sink[BSS_MAX_ID_STR] = {0};
static HANDLE           g_disc_thread = NULL;
static HANDLE           g_disc_wake = NULL;
static volatile LONG    g_disc_stop = 0;

static void stop_channel_caps_locked(GigaChanBinding *b) {
    GigaCapStream *to_stop[GIGA_MAX_CAP_PER_CH];
    int n = b->cap_count;
    for (int i = 0; i < n; i++) { to_stop[i] = b->caps[i]; b->caps[i] = NULL; }
    b->cap_count = 0;
    LeaveCriticalSection(&g_cap_cs);
    for (int i = 0; i < n; i++) stop_cap_stream(to_stop[i]);
    EnterCriticalSection(&g_cap_cs);
}

static int proc_name_matches(const wchar_t *exe, const wchar_t *pat) {
    if (!exe || !pat || !pat[0]) return 0;
    if (_wcsicmp(exe, pat) == 0) return 1;
    // Also match without ".exe" suffix
    wchar_t with_ext[80];
    _snwprintf(with_ext, 80, L"%ls.exe", pat);
    with_ext[79] = L'\0';
    return _wcsicmp(exe, with_ext) == 0;
}

static wchar_t g_sys_prev_def_ren[BSS_MAX_ID_STR] = {0};
static wchar_t g_sys_managed_ep[BSS_MAX_ID_STR] = {0};

// Hard positive-feedback circuit-breaker: NEVER allow loopback capture on an empty/default
// output endpoint OR on any active render/monitor output endpoint currently being driven by Giga!
static int is_feedback_render_target(const wchar_t *dev_id) {
    if (!dev_id || !dev_id[0]) return 1;
    if (!g_render_cs_init) return 0;
    int hit = 0;
    EnterCriticalSection(&g_render_cs);
    for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
        GigaRenderSlot *r = g_renders[i];
        if (r && r->in_use && r->device_id[0] && _wcsicmp(r->device_id, dev_id) == 0) {
            hit = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return hit;
}

static int has_active_monitor_output(void) {
    if (!g_render_cs_init) return 0;
    int ok = 0;
    EnterCriticalSection(&g_render_cs);
    int mon = (int)InterlockedCompareExchange(&g_mon_render_idx, -1, -1);
    if (mon >= 0 && mon < GIGA_MAX_RENDERS && g_renders[mon] && g_renders[mon]->in_use &&
        InterlockedCompareExchange(&g_renders[mon]->failed, 0, 0) == 0) {
        ok = 1;
    } else {
        for (int i = 0; i < GIGA_MAX_RENDERS; i++) {
            if (g_renders[i] && g_renders[i]->in_use &&
                InterlockedCompareExchange(&g_renders[i]->failed, 0, 0) == 0) {
                ok = 1;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_render_cs);
    return ok;
}

static int is_name_claimed_by_app_channel_locked(const wchar_t *exe) {
    if (!exe || !exe[0]) return 0;
    for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
        GigaChanBinding *b = &g_chans[ci];
        if (!b->in_use || b->source_type != 0) continue;
        for (int pi = 0; pi < b->proc_count; pi++) {
            if (proc_name_matches(exe, b->proc_names[pi])) return 1;
        }
    }
    return 0;
}

static void save_physical_default_playback_if_needed(const wchar_t *cur_def) {
    if (!cur_def || !cur_def[0]) return;
    BssAudioDeviceInfo devs[64];
    int32_t n = giga_os_enum_devices(devs, 64);
    for (int32_t i = 0; i < n; i++) {
        if (!devs[i].isCapture && _wcsicmp(devs[i].id, cur_def) == 0) {
            if (!devs[i].isVirtual) {
                wcsncpy(g_sys_prev_def_ren, cur_def, BSS_MAX_ID_STR - 1);
                g_sys_prev_def_ren[BSS_MAX_ID_STR - 1] = L'\0';
            }
            return;
        }
    }
}

static void run_discovery_pass(void) {
    giga_os_usb_refresh_unresolved();

    // Snapshot running processes (with parent PID for process-tree deduplication!)
    typedef struct { uint32_t pid; uint32_t ppid; wchar_t name[64]; } ProcSnap;
    ProcSnap snaps[512];
    int snap_cnt = 0;
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe;
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(hSnap, &pe)) {
            DWORD self_pid = GetCurrentProcessId();
            do {
                if (pe.th32ProcessID != 0 && pe.th32ProcessID != self_pid && snap_cnt < 512) {
                    snaps[snap_cnt].pid = pe.th32ProcessID;
                    snaps[snap_cnt].ppid = pe.th32ParentProcessID;
                    wcsncpy(snaps[snap_cnt].name, pe.szExeFile, 63);
                    snaps[snap_cnt].name[63] = L'\0';
                    snap_cnt++;
                }
            } while (Process32NextW(hSnap, &pe));
        }
        CloseHandle(hSnap);
    }

    uint32_t claimed_pids[256];
    int claimed_cnt = 0;
    wchar_t sys_usb_ep[BSS_MAX_ID_STR] = {0};
    int sys_ch_idx = -1;
    int32_t sys_ch_id = -1;
    int has_sys_usb = 0;

    EnterCriticalSection(&g_cap_cs);
    for (int ci = 0; ci < GIGA_MAX_CHANNELS; ci++) {
        GigaChanBinding *b = &g_chans[ci];
        if (!b->in_use) continue;

        if (b->source_type == 3) {
            // SourceType 3 = Soundboard: Pure-Blood in-process synth/PCM only, NEVER capture any OS device!
            if (b->cap_count > 0) stop_channel_caps_locked(b);
            InterlockedExchange(&b->active_app_count, 0);
        } else if (b->source_type == 1) {
            // SourceType 1 = Physical Microphone
            int need_start = (b->cap_count == 0);
            if (!need_start && b->caps[0]) {
                if (InterlockedCompareExchange(&b->caps[0]->failed, 0, 0) != 0 ||
                    _wcsicmp(b->caps[0]->device_id, b->device_id) != 0) {
                    stop_channel_caps_locked(b);
                    need_start = 1;
                }
            }
            if (need_start && b->in_use) {
                GigaCapStream *s = start_cap_stream(CAP_KIND_MIC, b->device_id, 0);
                if (s) { b->caps[0] = s; b->cap_count = 1; }
            }
            InterlockedExchange(&b->active_app_count, b->cap_count > 0 ? 1 : 0);
        } else if (b->source_type == 2) {
            // SourceType 2 = Virtual Loopback: require explicit non-feedback endpoint (never active render/monitor!)
            if (is_feedback_render_target(b->device_id)) {
                if (b->cap_count > 0) stop_channel_caps_locked(b);
                InterlockedExchange(&b->active_app_count, 0);
            } else {
                int need_start = (b->cap_count == 0);
                if (!need_start && b->caps[0] && (InterlockedCompareExchange(&b->caps[0]->failed, 0, 0) != 0 ||
                    _wcsicmp(b->caps[0]->device_id, b->device_id) != 0)) {
                    stop_channel_caps_locked(b);
                    need_start = 1;
                }
                if (need_start && b->in_use) {
                    GigaCapStream *s = start_cap_stream(CAP_KIND_LOOPBACK, b->device_id, 0);
                    if (s) { b->caps[0] = s; b->cap_count = 1; }
                }
                InterlockedExchange(&b->active_app_count, b->cap_count > 0 ? 1 : 0);
            }
        } else if (b->source_type == 4) {
            // SourceType 4 = System Catch-All: prefer Virtual USB playback sink; NEVER loopback monitor DAC!
            wchar_t usb_ep[BSS_MAX_ID_STR] = {0};
            int has_usb = giga_os_usb_ch_get_endpoint_id(b->ch_id, usb_ep, BSS_MAX_ID_STR);
            if (has_usb && usb_ep[0] && !is_feedback_render_target(usb_ep)) {
                if (b->cap_count > 0) stop_channel_caps_locked(b);
                if (!has_sys_usb) {
                    wcsncpy(sys_usb_ep, usb_ep, BSS_MAX_ID_STR - 1);
                    sys_usb_ep[BSS_MAX_ID_STR - 1] = L'\0';
                    sys_ch_idx = ci;
                    sys_ch_id = b->ch_id;
                    has_sys_usb = 1;
                }
                InterlockedExchange(&b->active_app_count, giga_os_usb_ch_is_streaming(b->ch_id) ? 1 : 0);
            } else if (!is_feedback_render_target(b->device_id)) {
                int need_start = (b->cap_count == 0);
                if (!need_start && b->caps[0] && (InterlockedCompareExchange(&b->caps[0]->failed, 0, 0) != 0 ||
                    _wcsicmp(b->caps[0]->device_id, b->device_id) != 0)) {
                    stop_channel_caps_locked(b);
                    need_start = 1;
                }
                if (need_start && b->in_use) {
                    GigaCapStream *s = start_cap_stream(CAP_KIND_LOOPBACK, b->device_id, 0);
                    if (s) { b->caps[0] = s; b->cap_count = 1; }
                }
                InterlockedExchange(&b->active_app_count, b->cap_count > 0 ? 1 : 0);
            } else {
                // No USB sink resolved yet & device_id empty or matches monitor/render -> stay silent (zero feedback!)
                if (b->cap_count > 0) stop_channel_caps_locked(b);
                InterlockedExchange(&b->active_app_count, 0);
            }
        } else if (b->source_type == 0) {
            // SourceType 0 = Application Capture: match running processes
            uint32_t all_matched[GIGA_MAX_CAP_PER_CH];
            uint32_t all_ppids[GIGA_MAX_CAP_PER_CH];
            int all_cnt = 0;
            for (int si = 0; si < snap_cnt && all_cnt < GIGA_MAX_CAP_PER_CH; si++) {
                for (int pi = 0; pi < b->proc_count; pi++) {
                    if (proc_name_matches(snaps[si].name, b->proc_names[pi])) {
                        all_matched[all_cnt] = snaps[si].pid;
                        all_ppids[all_cnt] = snaps[si].ppid;
                        all_cnt++;
                        if (claimed_cnt < 256) claimed_pids[claimed_cnt++] = snaps[si].pid;
                        break;
                    }
                }
            }
            InterlockedExchange(&b->active_app_count, all_cnt);

            wchar_t usb_ep[BSS_MAX_ID_STR] = {0};
            int has_usb = giga_os_usb_ch_get_endpoint_id(b->ch_id, usb_ep, BSS_MAX_ID_STR);
            if (has_usb) {
                // Virtual USB playback sink active -> route ALL matched PIDs directly to USB sink (zero Process Loopback!)
                if (b->cap_count > 0) stop_channel_caps_locked(b);
                LeaveCriticalSection(&g_cap_cs);
                for (int m = 0; m < all_cnt; m++) {
                    giga_os_route_process_to_endpoint(all_matched[m], usb_ep);
                }
                EnterCriticalSection(&g_cap_cs);
            } else if (g_silent_sink[0] != L'\0') {
                // Process Loopback fallback ONLY when a silent sink exists (prevents double-play!)
                // Deduplicate process trees so child processes aren't captured & summed alongside their root parent!
                uint32_t roots[GIGA_MAX_CAP_PER_CH];
                int rcnt = 0;
                for (int m = 0; m < all_cnt; m++) {
                    int has_matched_ancestor = 0;
                    uint32_t cur_ppid = all_ppids[m];
                    for (int depth = 0; depth < 8 && cur_ppid != 0; depth++) {
                        int found_in_matched = 0;
                        for (int j = 0; j < all_cnt; j++) {
                            if (all_matched[j] == cur_ppid && j != m) { found_in_matched = 1; break; }
                        }
                        if (found_in_matched) { has_matched_ancestor = 1; break; }
                        uint32_t next_ppid = 0;
                        for (int si = 0; si < snap_cnt; si++) {
                            if (snaps[si].pid == cur_ppid) { next_ppid = snaps[si].ppid; break; }
                        }
                        if (next_ppid == cur_ppid) break;
                        cur_ppid = next_ppid;
                    }
                    if (!has_matched_ancestor) roots[rcnt++] = all_matched[m];
                }
                // Remove streams for exited, failed, or non-root PIDs
                for (int k = b->cap_count - 1; k >= 0; k--) {
                    GigaCapStream *cs = b->caps[k];
                    int keep = 0;
                    if (cs && InterlockedCompareExchange(&cs->failed, 0, 0) == 0) {
                        for (int m = 0; m < rcnt; m++) {
                            if (roots[m] == cs->target_pid) { keep = 1; break; }
                        }
                    }
                    if (!keep) {
                        b->caps[k] = b->caps[b->cap_count - 1];
                        b->caps[b->cap_count - 1] = NULL;
                        b->cap_count--;
                        LeaveCriticalSection(&g_cap_cs);
                        stop_cap_stream(cs);
                        EnterCriticalSection(&g_cap_cs);
                    }
                }
                // Start Process Loopback for newly matched root PIDs + route all matched PIDs to silent sink
                wchar_t ss[BSS_MAX_ID_STR];
                wcsncpy(ss, g_silent_sink, BSS_MAX_ID_STR - 1);
                ss[BSS_MAX_ID_STR - 1] = L'\0';
                for (int m = 0; m < rcnt && b->cap_count < GIGA_MAX_CAP_PER_CH; m++) {
                    int exists = 0;
                    for (int k = 0; k < b->cap_count; k++) {
                        if (b->caps[k] && b->caps[k]->target_pid == roots[m]) { exists = 1; break; }
                    }
                    if (!exists) {
                        GigaCapStream *ns = start_cap_stream(CAP_KIND_PROCESS, NULL, roots[m]);
                        if (ns) b->caps[b->cap_count++] = ns;
                    }
                }
                LeaveCriticalSection(&g_cap_cs);
                for (int m = 0; m < all_cnt; m++) {
                    giga_os_route_process_to_endpoint(all_matched[m], ss);
                }
                EnterCriticalSection(&g_cap_cs);
            } else {
                // Neither Virtual USB sink nor silent sink is ready yet -> do NOT double-play via process loopback!
                if (b->cap_count > 0) stop_channel_caps_locked(b);
            }
        }
    }
    LeaveCriticalSection(&g_cap_cs);

    // True Catch-All System Audio enforcement (outside g_cap_cs!):
    // 1. Ensure System Virtual USB sink is Windows Default Playback while monitor output is live.
    // 2. Actively route ALL uncategorized live audio sessions (already-running apps, stale Windows
    //    per-app overrides, or apps removed from explicit categories) into System Virtual USB sink!
    if (has_sys_usb && has_active_monitor_output()) {
        wchar_t cur_def[BSS_MAX_ID_STR] = {0};
        if (giga_os_get_default_endpoint_id(0, cur_def, BSS_MAX_ID_STR) && _wcsicmp(cur_def, sys_usb_ep) != 0) {
            save_physical_default_playback_if_needed(cur_def);
            if (giga_os_set_default_endpoint(0, sys_usb_ep)) {
                wcsncpy(g_sys_managed_ep, sys_usb_ep, BSS_MAX_ID_STR - 1);
                g_sys_managed_ep[BSS_MAX_ID_STR - 1] = L'\0';
            }
        } else if (cur_def[0] && _wcsicmp(cur_def, sys_usb_ep) == 0 && !g_sys_managed_ep[0]) {
            wcsncpy(g_sys_managed_ep, sys_usb_ep, BSS_MAX_ID_STR - 1);
            g_sys_managed_ep[BSS_MAX_ID_STR - 1] = L'\0';
        }

        BssAudioSessionInfo sess[64];
        int32_t scnt = giga_os_enum_sessions(sess, 64);
        int32_t uncat_cnt = 0;
        for (int32_t si = 0; si < scnt; si++) {
            uint32_t pid = sess[si].processId;
            if (pid == 0) continue;
            int claimed = 0;
            for (int c = 0; c < claimed_cnt; c++) {
                if (claimed_pids[c] == pid) { claimed = 1; break; }
            }
            if (!claimed) {
                EnterCriticalSection(&g_cap_cs);
                claimed = is_name_claimed_by_app_channel_locked(sess[si].processName);
                LeaveCriticalSection(&g_cap_cs);
            }
            if (claimed) continue;

            uncat_cnt++;
            if (_wcsicmp(sess[si].endpointId, sys_usb_ep) != 0) {
                giga_os_route_process_to_endpoint(pid, sys_usb_ep);
            }
        }
        if (sys_ch_idx >= 0 && sys_ch_idx < GIGA_MAX_CHANNELS) {
            int32_t act = uncat_cnt > 0 ? uncat_cnt : (giga_os_usb_ch_is_streaming(sys_ch_id) ? 1 : 0);
            InterlockedExchange(&g_chans[sys_ch_idx].active_app_count, act);
        }
    }
}

static DWORD WINAPI discovery_thread_fn(LPVOID param) {
    (void)param;
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    while (InterlockedCompareExchange(&g_disc_stop, 0, 0) == 0) {
        run_discovery_pass();
        if (g_disc_wake) WaitForSingleObject(g_disc_wake, 600);
        else Sleep(600);
    }
    CoUninitialize();
    return 0;
}

void giga_os_notify_usb_sink_changed(void) {
    if (g_disc_wake) SetEvent(g_disc_wake);
}

int32_t giga_os_set_silent_sink_w(const wchar_t *dev_id) {
    if (!g_cap_cs_init) return 0;
    EnterCriticalSection(&g_cap_cs);
    if (dev_id && dev_id[0]) {
        wcsncpy(g_silent_sink, dev_id, BSS_MAX_ID_STR - 1);
        g_silent_sink[BSS_MAX_ID_STR - 1] = L'\0';
    } else {
        g_silent_sink[0] = L'\0';
    }
    LeaveCriticalSection(&g_cap_cs);
    if (g_disc_wake) SetEvent(g_disc_wake);
    return 0;
}

int32_t giga_os_cap_upsert_channel(
    int32_t ch_id, int32_t source_type,
    const uint8_t *dev_id, uint64_t dev_len,
    const uint8_t *procs, uint64_t procs_len
) {
    if (!g_cap_cs_init) return -1;
    wchar_t wd[BSS_MAX_ID_STR];
    giga_utf8_to_wide(dev_id, dev_len, wd, BSS_MAX_ID_STR);
    size_t wp_cap = (procs_len + 2u > 256u) ? (size_t)(procs_len + 2u) : 256u;
    if (wp_cap > 16384u) wp_cap = 16384u;
    wchar_t *wp = (wchar_t *)malloc(wp_cap * sizeof(wchar_t));
    if (!wp) return -1;
    giga_utf8_to_wide(procs, procs_len, wp, (int)wp_cap);

    EnterCriticalSection(&g_cap_cs);
    int idx = -1;
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) { idx = i; break; }
    }
    if (idx < 0) {
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (!g_chans[i].in_use) {
                idx = i;
                memset(&g_chans[i], 0, sizeof(g_chans[i]));
                g_chans[i].in_use = 1;
                g_chans[i].ch_id = ch_id;
                break;
            }
        }
    }
    if (idx < 0) { LeaveCriticalSection(&g_cap_cs); free(wp); return -1; }

    GigaChanBinding *b = &g_chans[idx];
    if (b->source_type != source_type) {
        stop_channel_caps_locked(b);
    }
    b->source_type = source_type;
    wcsncpy(b->device_id, wd, BSS_MAX_ID_STR - 1);
    b->device_id[BSS_MAX_ID_STR - 1] = L'\0';
    b->proc_count = 0;
    wchar_t *ctx = NULL;
    wchar_t *tok = wcstok_s(wp, L";", &ctx);
    while (tok && b->proc_count < GIGA_MAX_PROC_NAMES) {
        while (*tok == L' ') tok++;
        if (tok[0]) {
            wcsncpy(b->proc_names[b->proc_count], tok, 63);
            b->proc_names[b->proc_count][63] = L'\0';
            b->proc_count++;
        }
        tok = wcstok_s(NULL, L";", &ctx);
    }
    LeaveCriticalSection(&g_cap_cs);
    free(wp);
    if (g_disc_wake) SetEvent(g_disc_wake);
    return 0;
}

int32_t giga_os_cap_remove_channel(int32_t ch_id) {
    if (!g_cap_cs_init) return -1;
    EnterCriticalSection(&g_cap_cs);
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
            stop_channel_caps_locked(&g_chans[i]);
            g_chans[i].in_use = 0;
            break;
        }
    }
    LeaveCriticalSection(&g_cap_cs);
    return 0;
}

static uint64_t pull_one_cap(GigaCapStream *s, float *dst, uint64_t frames) {
    uint64_t avail = giga_ring_avail_read(&s->ring);
    if (avail == 0) { s->primed = 0; s->needs_fade_in = 1; return 0; }
    uint64_t target = (uint64_t)(s->engine_sr > 0 ? s->engine_sr : 48000) * 10u / 1000u;
    if (target < frames * 2u) target = frames * 2u;
    if (!s->primed) {
        if (avail < target) return 0;
        s->primed = 1;
        s->needs_fade_in = 1;
    }
    uint64_t max_keep = (uint64_t)(s->engine_sr > 0 ? s->engine_sr : 48000) * 50u / 1000u;
    if (avail > max_keep + frames) {
        giga_ring_discard(&s->ring, avail - target);
    }
    uint64_t got = giga_ring_read(&s->ring, dst, frames);
    if (got == 0) { s->primed = 0; s->needs_fade_in = 1; return 0; }
    if (s->needs_fade_in) {
        uint64_t fade = (got < 48u) ? got : 48u;
        for (uint64_t i = 0; i < fade; i++) {
            float g = (float)i / (float)fade;
            dst[i * 2u] *= g;
            dst[i * 2u + 1u] *= g;
        }
        s->needs_fade_in = 0;
    }
    if (got < frames) {
        uint64_t fo = (got < 24u) ? got : 24u;
        for (uint64_t i = 0; i < fo; i++) {
            float g = (float)(fo - i) / (float)fo;
            uint64_t idx = (got - fo + i) * 2u;
            dst[idx] *= g;
            dst[idx + 1u] *= g;
        }
        memset(dst + got * 2u, 0, (frames - got) * 2u * sizeof(float));
        s->needs_fade_in = 1;
    }
    return got;
}

int32_t giga_os_cap_pull_channel(int32_t ch_id, float *out_stereo, uint64_t frames) {
    if (!out_stereo || frames == 0) return 0;
    if (frames > 2048u) frames = 2048u;
    memset(out_stereo, 0, frames * 2u * sizeof(float));

    // 1. Pull from Virtual USB Playback Channel Sink first (lock-free!)
    int32_t got_any = giga_os_usb_ch_pull(ch_id, out_stereo, frames);

    // 2. Pull & sum from any active WASAPI capture streams on this channel (never Soundboard source_type==3!)
    if (g_cap_cs_init && TryEnterCriticalSection(&g_cap_cs)) {
        float tmp[2048 * 2];
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
                if (g_chans[i].source_type == 3) {
                    memset(out_stereo, 0, frames * 2u * sizeof(float));
                    got_any = 0;
                    break;
                }
                for (int k = 0; k < g_chans[i].cap_count; k++) {
                    GigaCapStream *cs = g_chans[i].caps[k];
                    if (!cs) continue;
                    if (pull_one_cap(cs, tmp, frames) > 0) {
                        for (uint64_t s = 0; s < frames * 2u; s++) out_stereo[s] += tmp[s];
                        got_any = 1;
                    }
                }
                break;
            }
        }
        LeaveCriticalSection(&g_cap_cs);
    }
    return got_any;
}

int32_t giga_os_cap_active_count(void) {
    int32_t cnt = giga_os_usb_ch_active_count();
    if (g_cap_cs_init && TryEnterCriticalSection(&g_cap_cs)) {
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (!g_chans[i].in_use) continue;
            for (int k = 0; k < g_chans[i].cap_count; k++) {
                if (g_chans[i].caps[k] && InterlockedCompareExchange(&g_chans[i].caps[k]->running, 0, 0) != 0) cnt++;
            }
        }
        LeaveCriticalSection(&g_cap_cs);
    }
    return cnt;
}

int32_t giga_os_cap_app_count(int32_t ch_id) {
    if (!g_cap_cs_init || !TryEnterCriticalSection(&g_cap_cs)) return 0;
    int32_t cnt = 0;
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_chans[i].in_use && g_chans[i].ch_id == ch_id) {
            cnt = (int32_t)InterlockedCompareExchange(&g_chans[i].active_app_count, 0, 0);
            break;
        }
    }
    LeaveCriticalSection(&g_cap_cs);
    return cnt;
}

// =========================================================================
// 4. Lifecycle Init / Shutdown
// =========================================================================
int32_t giga_os_audio_init(int32_t sample_rate, int32_t buffer_frames) {
    g_engine_sr = (sample_rate >= 8000 && sample_rate <= 384000) ? sample_rate : 48000;
    g_engine_bf = (buffer_frames >= 32 && buffer_frames <= 2048) ? buffer_frames : 96;
    if (!g_render_cs_init) { InitializeCriticalSection(&g_render_cs); g_render_cs_init = 1; }
    if (!g_cap_cs_init)    { InitializeCriticalSection(&g_cap_cs);    g_cap_cs_init = 1; }
    giga_os_dev_init();

    InterlockedExchange(&g_disc_stop, 0);
    if (!g_disc_wake) g_disc_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_disc_thread) g_disc_thread = CreateThread(NULL, 65536, discovery_thread_fn, NULL, 0, NULL);
    return 0;
}

void giga_os_audio_shutdown(void) {
    InterlockedExchange(&g_disc_stop, 1);
    if (g_disc_wake) SetEvent(g_disc_wake);
    if (g_disc_thread) { WaitForSingleObject(g_disc_thread, 2000); CloseHandle(g_disc_thread); g_disc_thread = NULL; }
    if (g_disc_wake) { CloseHandle(g_disc_wake); g_disc_wake = NULL; }

    if (g_cap_cs_init) {
        EnterCriticalSection(&g_cap_cs);
        for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
            if (g_chans[i].in_use) {
                stop_channel_caps_locked(&g_chans[i]);
                g_chans[i].in_use = 0;
            }
        }
        LeaveCriticalSection(&g_cap_cs);
    }

    if (g_render_cs_init) {
        EnterCriticalSection(&g_render_cs);
        int mon = (int)InterlockedExchange(&g_mon_render_idx, -1);
        if (mon >= 0) release_render_slot_locked(mon);
        for (int i = 0; i < GIGA_MAX_MIXES; i++) {
            if (g_mix_maps[i].in_use) {
                int old_idxs[GIGA_MAX_MIX_OUTS];
                int n = g_mix_maps[i].render_count;
                for (int k = 0; k < n; k++) old_idxs[k] = g_mix_maps[i].render_idxs[k];
                g_mix_maps[i].in_use = 0;
                g_mix_maps[i].render_count = 0;
                for (int k = 0; k < n; k++) release_render_slot_locked(old_idxs[k]);
            }
        }
        LeaveCriticalSection(&g_render_cs);
    }

    // Restore user's physical default playback device cleanly if we managed System catch-all
    if (g_sys_prev_def_ren[0] && g_sys_managed_ep[0]) {
        wchar_t cur_def[BSS_MAX_ID_STR] = {0};
        if (giga_os_get_default_endpoint_id(0, cur_def, BSS_MAX_ID_STR) &&
            _wcsicmp(cur_def, g_sys_managed_ep) == 0) {
            giga_os_set_default_endpoint(0, g_sys_prev_def_ren);
        }
        g_sys_managed_ep[0] = L'\0';
    }

    giga_os_usb_stop();
    giga_os_dev_shutdown();
}
