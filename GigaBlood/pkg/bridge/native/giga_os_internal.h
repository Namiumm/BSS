// Internal C11 OS hardware I/O definitions shared across giga_win.c, giga_os_devices.c,
// giga_os_wasapi.c, and giga_os_usbip.c.
// ZERO C++, ZERO CMake, ZERO Rust, ZERO external BssAudioEngine.dll!
// All audio mixing, DSP, denoising, soundboard, routing, and metering run in PURE BLOOD (giga_core)!
#ifndef GIGA_OS_INTERNAL_H
#define GIGA_OS_INTERNAL_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

#define BSS_MAX_EQ_BANDS 8
#define BSS_MAX_STR 260
#define BSS_MAX_ID_STR 128

#define GIGA_MAX_CHANNELS 32
#define GIGA_MAX_MIXES 16
#define GIGA_MAX_PADS 64
#define GIGA_SPEC_BINS 64

#pragma pack(push, 8)
typedef struct {
    wchar_t id[BSS_MAX_ID_STR];
    wchar_t name[BSS_MAX_STR];
    wchar_t parentId[BSS_MAX_ID_STR];
    int32_t isCapture;
    int32_t isDefault;
    int32_t isVirtual;
    int32_t sampleRate;
    int32_t channels;
} BssAudioDeviceInfo;

typedef struct {
    uint32_t processId;
    wchar_t processName[BSS_MAX_STR];
    wchar_t displayName[BSS_MAX_STR];
    wchar_t exePath[BSS_MAX_STR];
    wchar_t endpointId[BSS_MAX_ID_STR];
    float peakLevel;
    float sessionVolume;
    int32_t isMuted;
    int32_t isActive;
} BssAudioSessionInfo;

typedef struct {
    int32_t channelId;
    float prePeakL;
    float prePeakR;
    float postPeakL;
    float postPeakR;
    float rms;
    float gateGainDb;
    float compGainRedDb;
    float compInputDb;
    float deEsserGainRedDb;
    float limiterGainRedDb;
    int32_t gateOpen;
    int32_t isClipping;
    int32_t activeAppCount;
} BssChannelMeters;

typedef struct {
    int32_t mixId;
    float peakL;
    float peakR;
    float rms;
} BssMixMeters;

typedef struct {
    float cpuLoadPercent;
    float audioLatencyMs;
    int32_t sampleRate;
    int32_t bufferFrames;
    uint64_t totalBlocks;
    uint32_t xrunCount;
    int32_t activeCaptureStreams;
    int32_t activeRenderStreams;
    int32_t activeSoundboardVoices;
    int32_t isRunning;
} BssEngineTelemetry;

typedef struct {
    int32_t padId;
    int32_t isPlaying;
    float progress;
    float durationSec;
} BssSoundPadState;
#pragma pack(pop)

// =========================================================================
// Lock-Free Single-Producer Single-Consumer Stereo Ring Buffer (Power-of-2)
// 4096 frames @ 48 kHz = 85.3 ms cushion (42x our 2.0 ms quantum!), 32 KB/ring!
// =========================================================================
#define GIGA_RING_FRAMES 4096u
#define GIGA_RING_MASK   (GIGA_RING_FRAMES - 1u)

typedef struct {
    __declspec(align(64)) volatile LONG64 write_pos;
    __declspec(align(64)) volatile LONG64 read_pos;
    __declspec(align(64)) float data[GIGA_RING_FRAMES * 2u];
} GigaRing;

static inline void giga_ring_reset(GigaRing *r) {
    InterlockedExchange64(&r->write_pos, 0);
    InterlockedExchange64(&r->read_pos, 0);
}

static inline uint64_t giga_ring_avail_read(const GigaRing *r) {
    uint64_t w = (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&r->write_pos, 0, 0);
    uint64_t rd = (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)&r->read_pos, 0, 0);
    return (w >= rd) ? (w - rd) : 0u;
}

static inline uint64_t giga_ring_avail_write(const GigaRing *r) {
    uint64_t used = giga_ring_avail_read(r);
    return (used < GIGA_RING_FRAMES) ? (GIGA_RING_FRAMES - used) : 0u;
}

static inline uint64_t giga_ring_write(GigaRing *r, const float *stereo, uint64_t frames) {
    uint64_t avail = giga_ring_avail_write(r);
    uint64_t n = (frames < avail) ? frames : avail;
    if (n == 0) return 0;
    uint64_t w = (uint64_t)InterlockedCompareExchange64(&r->write_pos, 0, 0);
    uint64_t idx = w & GIGA_RING_MASK;
    uint64_t first = GIGA_RING_FRAMES - idx;
    if (first > n) first = n;
    memcpy(r->data + idx * 2u, stereo, first * 2u * sizeof(float));
    uint64_t second = n - first;
    if (second > 0) {
        memcpy(r->data, stereo + first * 2u, second * 2u * sizeof(float));
    }
    MemoryBarrier();
    InterlockedExchange64(&r->write_pos, (LONG64)(w + n));
    return n;
}

static inline uint64_t giga_ring_read(GigaRing *r, float *stereo, uint64_t frames) {
    uint64_t avail = giga_ring_avail_read(r);
    uint64_t n = (frames < avail) ? frames : avail;
    if (n == 0) return 0;
    uint64_t rd = (uint64_t)InterlockedCompareExchange64(&r->read_pos, 0, 0);
    uint64_t idx = rd & GIGA_RING_MASK;
    uint64_t first = GIGA_RING_FRAMES - idx;
    if (first > n) first = n;
    memcpy(stereo, r->data + idx * 2u, first * 2u * sizeof(float));
    uint64_t second = n - first;
    if (second > 0) {
        memcpy(stereo + first * 2u, r->data, second * 2u * sizeof(float));
    }
    MemoryBarrier();
    InterlockedExchange64(&r->read_pos, (LONG64)(rd + n));
    return n;
}

static inline void giga_ring_discard(GigaRing *r, uint64_t frames) {
    uint64_t avail = giga_ring_avail_read(r);
    uint64_t n = (frames < avail) ? frames : avail;
    if (n == 0) return;
    uint64_t rd = (uint64_t)InterlockedCompareExchange64(&r->read_pos, 0, 0);
    MemoryBarrier();
    InterlockedExchange64(&r->read_pos, (LONG64)(rd + n));
}

// =========================================================================
// Minimal 4-Point Cubic Hermite Resampler for Hardware Clock/Rate Matching
// =========================================================================
typedef struct {
    double ratio;
    double frac;
    float h_l[4];
    float h_r[4];
    int primed;
} GigaResampler;

static inline void giga_rs_reset(GigaResampler *rs, double in_rate, double out_rate) {
    rs->ratio = (in_rate > 0.0 && out_rate > 0.0) ? (in_rate / out_rate) : 1.0;
    rs->frac = 0.0;
    memset(rs->h_l, 0, sizeof(rs->h_l));
    memset(rs->h_r, 0, sizeof(rs->h_r));
    rs->primed = 0;
}

static inline void giga_rs_set_ratio(GigaResampler *rs, double r) {
    if (r < 0.25) r = 0.25;
    if (r > 4.0) r = 4.0;
    rs->ratio = r;
}

static inline int giga_rs_is_bypass(const GigaResampler *rs) {
    return fabs(rs->ratio - 1.0) < 1e-6;
}

static inline float giga_hermite4(float y0, float y1, float y2, float y3, float t) {
    float c0 = y1;
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * t + c2) * t + c1) * t + c0;
}

static inline void giga_rs_seed(GigaResampler *rs, const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0) return;
    if (frames >= 4) {
        for (int i = 0; i < 4; i++) {
            rs->h_l[i] = stereo[(frames - 4 + (uint64_t)i) * 2u];
            rs->h_r[i] = stereo[(frames - 4 + (uint64_t)i) * 2u + 1u];
        }
    } else {
        for (uint64_t k = 0; k < frames; k++) {
            rs->h_l[0] = rs->h_l[1]; rs->h_l[1] = rs->h_l[2]; rs->h_l[2] = rs->h_l[3]; rs->h_l[3] = stereo[k * 2u];
            rs->h_r[0] = rs->h_r[1]; rs->h_r[1] = rs->h_r[2]; rs->h_r[2] = rs->h_r[3]; rs->h_r[3] = stereo[k * 2u + 1u];
        }
    }
    rs->primed = 1;
}

static inline uint64_t giga_rs_process(GigaResampler *rs, const float *in_s, uint64_t in_frames, float *out_s, uint64_t max_out) {
    if (in_frames == 0 || max_out == 0) return 0;
    if (giga_rs_is_bypass(rs)) {
        uint64_t n = (in_frames < max_out) ? in_frames : max_out;
        memcpy(out_s, in_s, n * 2u * sizeof(float));
        giga_rs_seed(rs, in_s, n);
        return n;
    }
    if (!rs->primed) {
        for (int i = 0; i < 4; i++) {
            rs->h_l[i] = in_s[0];
            rs->h_r[i] = in_s[1];
        }
        rs->primed = 1;
    }
    uint64_t out_n = 0;
    double pos = rs->frac;
    while (out_n < max_out) {
        int64_t idx = (int64_t)floor(pos);
        if (idx + 2 >= (int64_t)in_frames) break;
        float t = (float)(pos - (double)idx);
        float yL[4], yR[4];
        for (int k = -1; k <= 2; k++) {
            int64_t s = idx + k;
            if (s < 0) {
                int hi = 4 + (int)s;
                if (hi < 0) hi = 0;
                if (hi > 3) hi = 3;
                yL[k + 1] = rs->h_l[hi];
                yR[k + 1] = rs->h_r[hi];
            } else {
                yL[k + 1] = in_s[(uint64_t)s * 2u];
                yR[k + 1] = in_s[(uint64_t)s * 2u + 1u];
            }
        }
        out_s[out_n * 2u]      = giga_hermite4(yL[0], yL[1], yL[2], yL[3], t);
        out_s[out_n * 2u + 1u] = giga_hermite4(yR[0], yR[1], yR[2], yR[3], t);
        out_n++;
        pos += rs->ratio;
    }
    rs->frac = pos - (double)in_frames;
    if (rs->frac < -3.0) rs->frac = 0.0;
    giga_rs_seed(rs, in_s, in_frames);
    return out_n;
}

// =========================================================================
// Shared UTF-8 / UTF-16 Helper
// =========================================================================
static inline void giga_utf8_to_wide(const uint8_t *src, uint64_t len, wchar_t *dst, int dst_cap) {
    if (!dst || dst_cap <= 0) return;
    dst[0] = L'\0';
    if (!src || len == 0) return;
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, dst, dst_cap - 1);
    if (n < 0) n = 0;
    dst[n] = L'\0';
}

// =========================================================================
// Cross-File Pure-C11 OS I/O Declarations
// =========================================================================

// giga_os_devices.c
void     giga_os_dev_init(void);
void     giga_os_dev_shutdown(void);
int32_t  giga_os_enum_devices(BssAudioDeviceInfo *out, int32_t max_count);
int32_t  giga_os_enum_sessions(BssAudioSessionInfo *out, int32_t max_count);
int32_t  giga_os_route_process_to_endpoint(uint32_t pid, const wchar_t *ep_id);
int32_t  giga_os_restore_all_routes(void);
int32_t  giga_os_rename_endpoint(const wchar_t *ep_id, const wchar_t *friendly_name, const wchar_t *brand);
int32_t  giga_os_ensure_endpoint_unmuted(const wchar_t *ep_id);
int32_t  giga_os_get_default_endpoint_id(int is_capture, wchar_t *out, int cap);
int32_t  giga_os_set_default_endpoint(int is_capture, const wchar_t *ep_id);
int32_t  giga_os_set_sidetone_muted_w(const wchar_t *ep_id, int32_t muted);
uint64_t giga_os_device_change_seq(void);
int32_t  giga_os_mf_decode_file(const uint8_t *path_utf8, uint64_t path_len, float *out_pcm, uint64_t max_floats, int32_t *out_sr);

// giga_os_wasapi.c
int32_t  giga_os_audio_init(int32_t sample_rate, int32_t buffer_frames);
void     giga_os_audio_shutdown(void);
void     giga_os_rt_enter(int32_t sample_rate, int32_t buffer_frames);
void     giga_os_rt_leave(void);
uint32_t giga_os_rt_wait_tick(int32_t is_active);
uint64_t giga_os_qpc_now_us(void);
int32_t  giga_os_set_silent_sink_w(const wchar_t *dev_id);
void     giga_os_notify_usb_sink_changed(void);

int32_t  giga_os_cap_upsert_channel(int32_t ch_id, int32_t source_type, const uint8_t *dev_id, uint64_t dev_len, const uint8_t *procs, uint64_t procs_len);
int32_t  giga_os_cap_remove_channel(int32_t ch_id);
int32_t  giga_os_cap_pull_channel(int32_t ch_id, float *out_stereo, uint64_t frames);
int32_t  giga_os_cap_active_count(void);
int32_t  giga_os_cap_app_count(int32_t ch_id);

int32_t  giga_os_render_sync_mix(int32_t mix_id, const uint8_t *outs, uint64_t outs_len);
int32_t  giga_os_render_remove_mix(int32_t mix_id);
int32_t  giga_os_render_sync_monitor(int32_t mix_id, const uint8_t *dev_id, uint64_t dev_len);
void     giga_os_render_push_mix(int32_t mix_id, const float *stereo, uint64_t frames);
void     giga_os_render_push_monitor(const float *stereo, uint64_t frames);
int32_t  giga_os_render_active_count(void);

// giga_os_usbip.c
int32_t  giga_os_usb_start(int32_t sample_rate);
void     giga_os_usb_stop(void);
int32_t  giga_os_usb_driver_available(void);
int32_t  giga_os_usb_mic_enable_w(int32_t mix_id, const wchar_t *name);
int32_t  giga_os_usb_mic_disable(int32_t mix_id);
int32_t  giga_os_usb_mic_active_count(void);
void     giga_os_usb_mic_push(int32_t mix_id, const float *stereo, uint64_t frames);
int32_t  giga_os_usb_ch_enable_w(int32_t ch_id, const wchar_t *name);
int32_t  giga_os_usb_ch_disable(int32_t ch_id);
int32_t  giga_os_usb_ch_active_count(void);
int32_t  giga_os_usb_ch_pull(int32_t ch_id, float *out_stereo, uint64_t frames);
int32_t  giga_os_usb_ch_get_endpoint_id(int32_t ch_id, wchar_t *out, int cap);
int32_t  giga_os_usb_ch_is_streaming(int32_t ch_id);
void     giga_os_usb_refresh_unresolved(void);

// giga_win.c — Lock-Free Pure-Blood Snapshot Publishing & Fast Control Ring
void     giga_os_publish_telemetry(
    float cpu_load_pct, float latency_ms, int32_t sample_rate, int32_t buffer_frames,
    uint64_t total_blocks, uint32_t xrun_count, int32_t cap_streams, int32_t ren_streams,
    int32_t sb_voices, int32_t is_running, uint64_t idle_blocks);
void     giga_os_publish_ch_meter(
    int32_t idx, int32_t count, int32_t ch_id,
    float pre_l, float pre_r, float post_l, float post_r, float rms,
    float gate_db, float comp_gr, float comp_in, float deess_gr, float lim_gr,
    int32_t gate_open, int32_t clipping, int32_t active_apps);
void     giga_os_publish_mix_meter(int32_t idx, int32_t count, int32_t mix_id, float peak_l, float peak_r, float rms);
void     giga_os_publish_pad_state(int32_t idx, int32_t count, int32_t pad_id, int32_t playing, float progress, float duration_sec);
void     giga_os_publish_spectrum(int32_t ch_id, const float *bins, uint64_t count);
int32_t  giga_os_wanted_spectrum_ch(void);

// Lock-free fast-command ring (IPC thread -> Pure-Blood audio thread, <15 us latency!)
int32_t  giga_os_fastcmd_pop(int32_t *out_op, int32_t *out_a, int32_t *out_b, float *out_f, int32_t *out_flags);

// Lazy-loaded AVRT MMCSS helpers (zero avrt.dll static import at process load!)
HANDLE   giga_avrt_enter(const wchar_t *task_name, DWORD *task_idx);
void     giga_avrt_set_critical(HANDLE h);
void     giga_avrt_leave(HANDLE h);

// Lazy-loaded OLE32 COM & WINMM timer helpers (zero ole32.dll / winmm.dll at process load!)
HRESULT  giga_co_init(LPVOID pvReserved, DWORD dwCoInit);
void     giga_co_uninit(void);
HRESULT  giga_co_create(const void *rclsid, void *pUnkOuter, DWORD dwClsContext, const void *riid, void **ppv);
void     giga_co_free(LPVOID pv);
HRESULT  giga_propvariant_clear(void *pvar);
void     giga_timer_1ms_begin(void);
void     giga_timer_1ms_end(void);

#endif // GIGA_OS_INTERNAL_H
