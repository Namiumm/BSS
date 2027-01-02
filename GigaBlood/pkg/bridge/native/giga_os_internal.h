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
// Bit-level /fp:fast-safe finiteness helpers
// =========================================================================
static inline int giga_isfinite_f32(float v) {
    uint32_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7F800000u) != 0x7F800000u;
}

static inline int giga_isfinite_f64(double v) {
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(bits));
    return (bits & 0x7FF0000000000000ULL) != 0x7FF0000000000000ULL;
}

static inline float giga_clamp_f32(float v, float lo, float hi) {
    if (!giga_isfinite_f32(v)) return 0.0f;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// =========================================================================
// Lock-Free Single-Producer Single-Consumer Stereo Ring Buffer (Power-of-2)
// 16384 frames @ 48 kHz = 341.3 ms cushion, 128 KB/ring!
// =========================================================================
#define GIGA_RING_FRAMES 16384u
#define GIGA_RING_MASK   (GIGA_RING_FRAMES - 1u)

typedef struct {
    __declspec(align(64)) volatile LONG64 write_pos;
    __declspec(align(64)) volatile LONG64 read_pos;
    __declspec(align(64)) float data[GIGA_RING_FRAMES * 2u];
} GigaRing;

// Consumer-safe clear: advances read_pos to write_pos without mutating write_pos
static inline void giga_ring_clear_consumer(GigaRing *r) {
    LONG64 w = InterlockedCompareExchange64(&r->write_pos, 0, 0);
    MemoryBarrier();
    InterlockedExchange64(&r->read_pos, w);
}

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
// Continuous 4-Point Cubic Hermite Resampler (Anti-Static Issue #3 Safe!)
// - Never silently flips bypass=1 when crossing ratio==1.0 while interpolating
// - Callers return cleanly to zero-copy bypass via giga_rs_flush_to_bypass()
// =========================================================================
typedef struct {
    double ratio;
    double frac; // virtual stream position in S[0..2]=hist[0..2], S[3..]=in[0..]
    float h_l[3];
    float h_r[3];
    int has_history;
    int bypass;
} GigaResampler;

static inline void giga_rs_reset(GigaResampler *rs, double in_rate, double out_rate) {
    double sr = (giga_isfinite_f64(in_rate) && in_rate > 100.0) ? in_rate : 48000.0;
    double dr = (giga_isfinite_f64(out_rate) && out_rate > 100.0) ? out_rate : 48000.0;
    double r = sr / dr;
    if (!giga_isfinite_f64(r)) r = 1.0;
    if (r < 0.05) r = 0.05;
    if (r > 20.0) r = 20.0;
    rs->ratio = r;
    rs->frac = 1.0;
    memset(rs->h_l, 0, sizeof(rs->h_l));
    memset(rs->h_r, 0, sizeof(rs->h_r));
    rs->has_history = 0;
    rs->bypass = (fabs(r - 1.0) < 1e-6) ? 1 : 0;
}

static inline void giga_rs_set_ratio(GigaResampler *rs, double r) {
    if (!giga_isfinite_f64(r)) r = 1.0;
    if (r < 0.05) r = 0.05;
    if (r > 20.0) r = 20.0;
    rs->ratio = r;
    if (!rs->has_history) {
        rs->bypass = (fabs(r - 1.0) < 1e-6) ? 1 : 0;
    } else if (fabs(r - 1.0) >= 1e-6) {
        rs->bypass = 0;
    }
}

static inline int giga_rs_is_bypass(const GigaResampler *rs) {
    return rs->bypass;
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
    for (int i = 0; i < 3; i++) {
        int64_t idx = (int64_t)frames - 3 + i;
        if (idx < 0) idx = 0;
        rs->h_l[i] = stereo[(uint64_t)idx * 2u];
        rs->h_r[i] = stereo[(uint64_t)idx * 2u + 1u];
    }
    rs->has_history = 1;
    rs->frac = 3.0;
}

static inline uint64_t giga_rs_flush_to_bypass(GigaResampler *rs, float *out_s, uint64_t max_out) {
    uint64_t out_n = 0;
    if (rs->has_history && out_s && max_out > 0) {
        double pos = rs->frac;
        // Stop at <= 2.50 so we never emit a duplicated h[2] sample when the next bypass sample (3.0) is closer!
        while (pos <= 2.50 && out_n < max_out) {
            int64_t i1 = (int64_t)floor(pos);
            if (i1 < 0) i1 = 0;
            if (i1 > 2) i1 = 2;
            int64_t i2 = (i1 + 1 <= 2) ? (i1 + 1) : 2;
            float t = (float)(pos - (double)i1);
            out_s[out_n * 2u]      = rs->h_l[i1] + (rs->h_l[i2] - rs->h_l[i1]) * t;
            out_s[out_n * 2u + 1u] = rs->h_r[i1] + (rs->h_r[i2] - rs->h_r[i1]) * t;
            out_n++;
            pos += 1.0;
        }
    }
    rs->ratio = 1.0;
    rs->bypass = 1;
    rs->has_history = 0;
    rs->frac = 1.0;
    return out_n;
}

static inline uint64_t giga_rs_process(GigaResampler *rs, const float *in_s, uint64_t in_frames, float *out_s, uint64_t max_out) {
    if (!in_s || !out_s || in_frames == 0 || max_out == 0) return 0;
    if (rs->bypass) {
        uint64_t n = (in_frames < max_out) ? in_frames : max_out;
        memcpy(out_s, in_s, n * 2u * sizeof(float));
        giga_rs_seed(rs, in_s, n);
        return n;
    }
    if (!rs->has_history) {
        for (int i = 0; i < 3; i++) {
            rs->h_l[i] = in_s[0];
            rs->h_r[i] = in_s[1];
        }
        rs->frac = 1.0;
        rs->has_history = 1;
    }
    int64_t total_len = 3 + (int64_t)in_frames;
    double limit = (double)(total_len - 2);
    double pos = rs->frac;
    uint64_t out_n = 0;
    while (pos < limit && out_n < max_out) {
        int64_t i1 = (int64_t)pos;
        float t = (float)(pos - (double)i1);
        float yL[4], yR[4];
        for (int k = -1; k <= 2; k++) {
            int64_t s = i1 + k;
            if (s < 3) {
                int hi = (int)s;
                if (hi < 0) hi = 0;
                if (hi > 2) hi = 2;
                yL[k + 1] = rs->h_l[hi];
                yR[k + 1] = rs->h_r[hi];
            } else {
                int64_t ii = s - 3;
                if (ii >= (int64_t)in_frames) ii = (int64_t)in_frames - 1;
                yL[k + 1] = in_s[(uint64_t)ii * 2u];
                yR[k + 1] = in_s[(uint64_t)ii * 2u + 1u];
            }
        }
        out_s[out_n * 2u]      = giga_hermite4(yL[0], yL[1], yL[2], yL[3], t);
        out_s[out_n * 2u + 1u] = giga_hermite4(yR[0], yR[1], yR[2], yR[3], t);
        out_n++;
        pos += rs->ratio;
    }
    rs->frac = pos - (double)in_frames;
    if (rs->frac < 1.0) rs->frac = 1.0;
    float nhL[3], nhR[3];
    for (int i = 0; i < 3; i++) {
        int64_t src_idx = total_len - 3 + i;
        if (src_idx < 3) {
            int hi = (int)src_idx;
            if (hi < 0) hi = 0;
            if (hi > 2) hi = 2;
            nhL[i] = rs->h_l[hi];
            nhR[i] = rs->h_r[hi];
        } else {
            int64_t ii = src_idx - 3;
            if (ii >= (int64_t)in_frames) ii = (int64_t)in_frames - 1;
            nhL[i] = in_s[(uint64_t)ii * 2u];
            nhR[i] = in_s[(uint64_t)ii * 2u + 1u];
        }
    }
    memcpy(rs->h_l, nhL, sizeof(nhL));
    memcpy(rs->h_r, nhR, sizeof(nhR));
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
int32_t  giga_os_test_policy_config(void);
int32_t  giga_os_apply_session_volume(uint32_t pid, const wchar_t *ep_id, float volume, int32_t muted);
int32_t  giga_os_rename_endpoint(const wchar_t *ep_id, const wchar_t *friendly_name, const wchar_t *brand);
int32_t  giga_os_ensure_endpoint_unmuted(const wchar_t *ep_id);
int32_t  giga_os_get_default_endpoint_id(int is_capture, wchar_t *out, int cap);
int32_t  giga_os_set_default_endpoint(int is_capture, const wchar_t *ep_id);
int32_t  giga_os_set_sidetone_muted_w(const wchar_t *ep_id, int32_t muted);
int32_t  giga_os_get_sidetone_state_w(const wchar_t *ep_id);
uint64_t giga_os_device_change_seq(void);
int32_t  giga_os_mf_decode_file(const uint8_t *path_utf8, uint64_t path_len, float *out_pcm, uint64_t max_floats, int32_t *out_sr);
int32_t  giga_os_scan_installed_apps_json(uint8_t *out_buf, uint64_t out_cap);
int32_t  giga_os_install_usb_driver_elevated(void);
int32_t  giga_os_open_config_folder(void);

// giga_os_wasapi.c
int32_t  giga_os_audio_init(int32_t sample_rate, int32_t buffer_frames);
void     giga_os_audio_shutdown(void);
void     giga_os_rt_enter(int32_t sample_rate, int32_t buffer_frames);
void     giga_os_rt_leave(void);
uint32_t giga_os_rt_wait_tick(int32_t is_active);
uint64_t giga_os_qpc_now_us(void);
int32_t  giga_os_set_silent_sink_w(const wchar_t *dev_id);
void     giga_os_notify_usb_sink_changed(void);
uint32_t giga_os_render_xrun_count(void);
int32_t  giga_os_render_get_monitor_ok(void);

int32_t  giga_os_cap_upsert_channel(int32_t ch_id, int32_t source_type, const uint8_t *dev_id, uint64_t dev_len, const uint8_t *procs, uint64_t procs_len);
int32_t  giga_os_cap_remove_channel(int32_t ch_id);
int32_t  giga_os_cap_pull_channel(int32_t ch_id, float *out_stereo, uint64_t frames);
int32_t  giga_os_cap_active_count(void);
int32_t  giga_os_cap_app_count(int32_t ch_id);
void     giga_os_cap_set_direct_vol(int32_t ch_id, float eff_vol, int32_t eff_muted);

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
int32_t  giga_os_usb_mic_rename_w(int32_t mix_id, const wchar_t *name);
int32_t  giga_os_usb_mic_get_endpoint_id(int32_t mix_id, wchar_t *out, int cap);
int32_t  giga_os_usb_mic_active_count(void);
void     giga_os_usb_mic_push(int32_t mix_id, const float *stereo, uint64_t frames);
int32_t  giga_os_usb_ch_enable_w(int32_t ch_id, const wchar_t *name);
int32_t  giga_os_usb_ch_disable(int32_t ch_id);
int32_t  giga_os_usb_ch_rename_w(int32_t ch_id, const wchar_t *name);
int32_t  giga_os_usb_ch_active_count(void);
int32_t  giga_os_usb_ch_pull(int32_t ch_id, float *out_stereo, uint64_t frames);
int32_t  giga_os_usb_ch_get_endpoint_id(int32_t ch_id, wchar_t *out, int cap);
int32_t  giga_os_usb_ch_is_streaming(int32_t ch_id);
void     giga_os_usb_refresh_unresolved(void);

// giga_os_plugins.c — DeepFilterNet 3 (bss_deepfilter.dll), VST3 (BssVstHost.dll + BssVstScanner.exe),
// and Opt-In Local Flight Recorder Telemetry (telemetry.enabled / BSS_TELEMETRY=1)
int32_t  giga_os_df3_process_channel(int32_t ch_id, float *stereo, uint64_t frames, int32_t sample_rate, float strength, int32_t prefer_mono);
void     giga_os_df3_reset_channel(int32_t ch_id);
void     giga_os_df3_free_channel(int32_t ch_id);
int32_t  giga_os_df3_is_active(int32_t ch_id);
void     giga_os_df3_shutdown(void);

int32_t  giga_os_vst3_scan_json(const uint8_t *extra_dirs, uint64_t extra_len, uint8_t *out_buf, uint64_t out_cap);
int32_t  giga_os_vst3_add(int32_t ch_id, int32_t slot_idx, const uint8_t *path, uint64_t path_len, const uint8_t *cid, uint64_t cid_len, int32_t sample_rate, int32_t max_block);
int32_t  giga_os_vst3_remove(int32_t ch_id, int32_t slot_idx);
int32_t  giga_os_vst3_set_bypass(int32_t ch_id, int32_t slot_idx, int32_t bypassed);
int32_t  giga_os_vst3_open_editor(int32_t ch_id, int32_t slot_idx, const uint8_t *title, uint64_t title_len);
int32_t  giga_os_vst3_close_editor(int32_t ch_id, int32_t slot_idx);
int32_t  giga_os_vst3_get_state(int32_t ch_id, int32_t slot_idx, uint8_t *out_buf, uint64_t out_cap);
int32_t  giga_os_vst3_set_state(int32_t ch_id, int32_t slot_idx, const uint8_t *b64, uint64_t b64_len);
int32_t  giga_os_vst3_reorder(int32_t ch_id, int32_t slot_a, int32_t slot_b);
int32_t  giga_os_vst3_process_channel(int32_t ch_id, float *stereo, uint64_t frames);
int32_t  giga_os_vst3_channel_has_active(int32_t ch_id);
void     giga_os_vst3_remove_channel(int32_t ch_id);
void     giga_os_vst3_shutdown(void);

void     giga_os_telemetry_init(int32_t sample_rate, int32_t buffer_frames);
void     giga_os_telemetry_record_block(uint64_t block_idx, float total_us, float jitter_us, float cap_us, float dsp_us, float vst_us, float mix_us, float ren_us, int32_t slowest_ch_id, float slowest_ch_us, uint32_t xruns_total);
void     giga_os_telemetry_tick(int32_t caps, int32_t rens, int32_t usb_mics, int32_t usb_sinks);
void     giga_os_telemetry_shutdown(void);

// giga_win.c — Lock-Free Pure-Blood Snapshot Publishing & Fast Control Ring
void     giga_os_publish_telemetry(
    float cpu_load_pct, float latency_ms, int32_t sample_rate, int32_t buffer_frames,
    uint64_t total_blocks, uint32_t xrun_count, int32_t cap_streams, int32_t ren_streams,
    int32_t sb_voices, int32_t is_running, uint64_t idle_blocks);
void     giga_win_refresh_proc_stats(void);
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
