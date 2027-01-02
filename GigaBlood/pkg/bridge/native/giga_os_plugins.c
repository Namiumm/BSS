// Pure C11 Optional Plugin & Flight Recorder Telemetry Bridge for GigaBlood:
// 1. DeepFilterNet 3 (lazy-loaded bss_deepfilter.dll, async off-RT warmup, 480-sample crossfade,
//    arbitrary block sizes + non-48 kHz GigaResampler, mono-smart XLR weights & stereo latching)
// 2. VST3 Plugin Hosting (lazy-loaded BssVstHost.dll + out-of-process BssVstScanner.exe,
//    up to 32 channels x 4 slots with TryEnterCriticalSection zero-RT-blocking audio path)
// 3. Opt-In Local Flight Recorder Telemetry (strictly dormant unless telemetry.enabled or BSS_TELEMETRY=1;
//    rotating 5 MB JSONL with lock-safe append fallback + lock-free 64-slot SPSC spike ring)
//
// ZERO static link dependencies beyond kernel32 / user32 / psapi.
// Compiles cleanly with Clang -std=c11 -O3 -Wall -Wextra -Wno-unused-parameter.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "giga_os_internal.h"

#include <psapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>

// =========================================================================
// Shared Helpers: Executable Directory & Sibling DLL Loader
// =========================================================================

static int plg_get_exe_dir_w(wchar_t *out_dir, DWORD cap) {
    if (!out_dir || cap == 0) return 0;
    DWORD len = GetModuleFileNameW(NULL, out_dir, cap);
    if (len == 0 || len >= cap) {
        out_dir[0] = L'\0';
        return 0;
    }
    while (len > 0 && out_dir[len - 1] != L'\\' && out_dir[len - 1] != L'/') {
        len--;
    }
    out_dir[len] = L'\0';
    return (int)len;
}

static HMODULE plg_load_sibling_dll_w(const wchar_t *dll_name) {
    wchar_t path[MAX_PATH * 2];
    int dlen = plg_get_exe_dir_w(path, (DWORD)(sizeof(path) / sizeof(path[0])));
    if (dlen > 0) {
        size_t nlen = wcslen(dll_name);
        if ((size_t)dlen + nlen < (sizeof(path) / sizeof(path[0]))) {
            memcpy(path + dlen, dll_name, (nlen + 1) * sizeof(wchar_t));
            HMODULE h = LoadLibraryW(path);
            if (h) return h;
        }
    }
    return LoadLibraryW(dll_name);
}

static inline float plg_sanitize_f32(float v) {
    return giga_isfinite_f32(v) ? v : 0.0f;
}

// =========================================================================
// 1. DeepFilterNet 3 (Lazy-Loaded bss_deepfilter.dll)
// =========================================================================

#define DF3_FRAME_LEN  480u
#define DF3_FIFO_CAP   8192u
#define DF3_FIFO_MASK  (DF3_FIFO_CAP - 1u)
#define DF3_CHUNK_MAX  1024u

typedef void * (*PFN_bss_df_create)(float atten_lim_db, float post_filter_beta);
typedef size_t (*PFN_bss_df_get_frame_length)(const void *st);
typedef void   (*PFN_bss_df_set_params)(void *st, float atten_lim_db, float post_filter_beta);
typedef void   (*PFN_bss_df_reset)(void *st);
typedef float  (*PFN_bss_df_process_frame)(void *st, const float *input, float *output);
typedef void   (*PFN_bss_df_free)(void *st);

typedef struct {
    HMODULE                     mod;
    PFN_bss_df_create           create;
    PFN_bss_df_get_frame_length get_frame_length;
    PFN_bss_df_set_params       set_params;
    PFN_bss_df_reset            reset;
    PFN_bss_df_process_frame    process_frame;
    PFN_bss_df_free             free_state;
    volatile LONG               state; // 0=uninit, 1=loading, 2=ready, 3=unavailable
} Df3Api;

static Df3Api g_df3_api;

static int df3_ensure_api_loaded(void) {
    LONG st = InterlockedCompareExchange(&g_df3_api.state, 0, 0);
    if (st == 2) return 1;
    if (st == 3) return 0;
    if (InterlockedCompareExchange(&g_df3_api.state, 1, 0) == 0) {
        HMODULE h = plg_load_sibling_dll_w(L"bss_deepfilter.dll");
        int ok = 0;
        if (h) {
            g_df3_api.mod              = h;
            g_df3_api.create           = (PFN_bss_df_create)GetProcAddress(h, "bss_df_create");
            g_df3_api.get_frame_length = (PFN_bss_df_get_frame_length)GetProcAddress(h, "bss_df_get_frame_length");
            g_df3_api.set_params       = (PFN_bss_df_set_params)GetProcAddress(h, "bss_df_set_params");
            g_df3_api.reset            = (PFN_bss_df_reset)GetProcAddress(h, "bss_df_reset");
            g_df3_api.process_frame    = (PFN_bss_df_process_frame)GetProcAddress(h, "bss_df_process_frame");
            g_df3_api.free_state       = (PFN_bss_df_free)GetProcAddress(h, "bss_df_free");
            if (g_df3_api.create && g_df3_api.set_params &&
                g_df3_api.process_frame && g_df3_api.free_state) {
                ok = 1;
            }
        }
        InterlockedExchange(&g_df3_api.state, ok ? 2 : 3);
        return ok;
    }
    while ((st = InterlockedCompareExchange(&g_df3_api.state, 0, 0)) == 1) {
        Sleep(1);
    }
    return (st == 2) ? 1 : 0;
}

static void df3_map_strength(float strength, float *out_atten_db, float *out_pf_beta) {
    float s = giga_isfinite_f32(strength) ? giga_clamp_f32(strength, 0.0f, 1.0f) : 0.85f;
    if (s >= 0.92f) {
        *out_atten_db = 100.0f;
    } else {
        *out_atten_db = 4.0f + 76.0f * powf(s / 0.92f, 2.2f);
    }
    if (s <= 0.55f) {
        *out_pf_beta = 0.0f;
    } else {
        *out_pf_beta = 0.035f * powf((s - 0.55f) / 0.45f, 1.25f);
    }
}

typedef struct {
    float    data[DF3_FIFO_CAP];
    uint32_t head;
    uint32_t count;
} Df3Fifo;

static inline void df3_fifo_clear(Df3Fifo *f) {
    f->head = 0;
    f->count = 0;
}

static inline void df3_fifo_push(Df3Fifo *f, const float *src, uint32_t n) {
    if (n == 0) return;
    if (n >= DF3_FIFO_CAP) {
        memcpy(f->data, src + (n - DF3_FIFO_CAP), DF3_FIFO_CAP * sizeof(float));
        f->head = 0;
        f->count = DF3_FIFO_CAP;
        return;
    }
    uint32_t free_space = DF3_FIFO_CAP - f->count;
    if (n > free_space) {
        uint32_t drop = n - free_space;
        f->head = (f->head + drop) & DF3_FIFO_MASK;
        f->count -= drop;
    }
    uint32_t tail = (f->head + f->count) & DF3_FIFO_MASK;
    uint32_t first = DF3_FIFO_CAP - tail;
    if (first > n) first = n;
    memcpy(f->data + tail, src, first * sizeof(float));
    uint32_t second = n - first;
    if (second > 0) {
        memcpy(f->data, src + first, second * sizeof(float));
    }
    f->count += n;
}

static inline void df3_fifo_push_zeros(Df3Fifo *f, uint32_t n) {
    if (n == 0) return;
    if (n > DF3_FIFO_CAP) n = DF3_FIFO_CAP;
    uint32_t free_space = DF3_FIFO_CAP - f->count;
    if (n > free_space) {
        uint32_t drop = n - free_space;
        f->head = (f->head + drop) & DF3_FIFO_MASK;
        f->count -= drop;
    }
    uint32_t tail = (f->head + f->count) & DF3_FIFO_MASK;
    uint32_t first = DF3_FIFO_CAP - tail;
    if (first > n) first = n;
    memset(f->data + tail, 0, first * sizeof(float));
    uint32_t second = n - first;
    if (second > 0) {
        memset(f->data, 0, second * sizeof(float));
    }
    f->count += n;
}

static inline void df3_fifo_pop(Df3Fifo *f, float *dst, uint32_t n) {
    if (n == 0 || f->count < n) return;
    uint32_t first = DF3_FIFO_CAP - f->head;
    if (first > n) first = n;
    memcpy(dst, f->data + f->head, first * sizeof(float));
    uint32_t second = n - first;
    if (second > 0) {
        memcpy(dst + first, f->data, second * sizeof(float));
    }
    f->head = (f->head + n) & DF3_FIFO_MASK;
    f->count -= n;
}

typedef struct Df3ChannelSlot {
    volatile LONG  used;
    volatile LONG  ch_id;
    volatile LONG  destroying;
    volatile LONG  init_started_l;
    volatile LONG  init_started_r;
    void *volatile df_l;
    void *volatile df_r;
    HANDLE         init_thread_l;
    HANDLE         init_thread_r;
    float          init_atten;
    float          init_pf;

    CRITICAL_SECTION cs;

    int32_t       sample_rate;
    int           out_fifo_primed;
    int           stereo_latched;
    int           df_swapped_l;
    int           df_swapped_r;
    float         smooth_wl;
    float         smooth_wr;
    float         last_strength_l;
    float         last_strength_r;

    GigaResampler in_rs;
    GigaResampler out_rs;
    Df3Fifo       in_fifo_l;
    Df3Fifo       in_fifo_r;
    Df3Fifo       out_fifo_l;
    Df3Fifo       out_fifo_r;

    float         tmp_out_l[DF3_FRAME_LEN];
    float         tmp_out_r[DF3_FRAME_LEN];
    float         rs_in_buf[DF3_CHUNK_MAX * 4u * 2u];
    float         rs_out_buf[DF3_FRAME_LEN * 8u * 2u];
} Df3ChannelSlot;

typedef struct {
    Df3ChannelSlot *slot;
    int             is_right;
    float           atten_db;
    float           pf_beta;
} Df3InitArgs;

static Df3ChannelSlot *volatile g_df3_slots[GIGA_MAX_CHANNELS];
static CRITICAL_SECTION         g_df3_table_cs;
static INIT_ONCE                g_df3_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK df3_once_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    InitializeCriticalSectionAndSpinCount(&g_df3_table_cs, 1000);
    return TRUE;
}

static void df3_ensure_table(void) {
    InitOnceExecuteOnce(&g_df3_once, df3_once_init, NULL, NULL);
}

static DWORD WINAPI df3_init_worker(LPVOID arg) {
    Df3InitArgs *a = (Df3InitArgs *)arg;
    if (!a) return 0;
    Df3ChannelSlot *slot = a->slot;
    int is_right = a->is_right;
    float atten = a->atten_db;
    float pf = a->pf_beta;
    free(a);

    if (!slot || InterlockedCompareExchange(&slot->destroying, 0, 0) != 0) {
        return 0;
    }
    if (!df3_ensure_api_loaded()) {
        return 0;
    }
    if (InterlockedCompareExchange(&slot->destroying, 0, 0) != 0) {
        return 0;
    }

    void *st = g_df3_api.create(atten, pf);
    if (!st) return 0;

    // Warm 2 silent 480-sample frames off the RT audio thread
    float zeros[DF3_FRAME_LEN];
    float dummy[DF3_FRAME_LEN];
    memset(zeros, 0, sizeof(zeros));
    memset(dummy, 0, sizeof(dummy));
    g_df3_api.process_frame(st, zeros, dummy);
    g_df3_api.process_frame(st, zeros, dummy);

    if (InterlockedCompareExchange(&slot->destroying, 0, 0) != 0) {
        g_df3_api.free_state(st);
        return 0;
    }

    void *prev = InterlockedExchangePointer(is_right ? &slot->df_r : &slot->df_l, st);
    if (prev) {
        g_df3_api.free_state(prev);
    }
    return 0;
}

static void df3_request_init(Df3ChannelSlot *slot, int need_right, float strength) {
    if (!slot || InterlockedCompareExchange(&slot->destroying, 0, 0) != 0) return;
    if (InterlockedCompareExchange(&g_df3_api.state, 0, 0) == 3) return;

    float atten = 100.0f, pf = 0.03f;
    df3_map_strength(strength, &atten, &pf);

    if (InterlockedCompareExchange(&slot->init_started_l, 1, 0) == 0) {
        Df3InitArgs *args = (Df3InitArgs *)malloc(sizeof(Df3InitArgs));
        if (args) {
            args->slot = slot;
            args->is_right = 0;
            args->atten_db = atten;
            args->pf_beta = pf;
            HANDLE h = CreateThread(NULL, 0, df3_init_worker, args, 0, NULL);
            if (h) {
                slot->init_thread_l = h;
            } else {
                free(args);
                InterlockedExchange(&slot->init_started_l, 0);
            }
        } else {
            InterlockedExchange(&slot->init_started_l, 0);
        }
    }

    if (need_right && InterlockedCompareExchange(&slot->init_started_r, 1, 0) == 0) {
        Df3InitArgs *args = (Df3InitArgs *)malloc(sizeof(Df3InitArgs));
        if (args) {
            args->slot = slot;
            args->is_right = 1;
            args->atten_db = atten;
            args->pf_beta = pf;
            HANDLE h = CreateThread(NULL, 0, df3_init_worker, args, 0, NULL);
            if (h) {
                slot->init_thread_r = h;
            } else {
                free(args);
                InterlockedExchange(&slot->init_started_r, 0);
            }
        } else {
            InterlockedExchange(&slot->init_started_r, 0);
        }
    }
}

static Df3ChannelSlot *df3_find_slot_lockfree(int32_t ch_id) {
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        Df3ChannelSlot *s = (Df3ChannelSlot *)InterlockedCompareExchangePointer(
            (PVOID volatile *)&g_df3_slots[i], NULL, NULL);
        if (s && InterlockedCompareExchange(&s->used, 0, 0) != 0 &&
            InterlockedCompareExchange(&s->ch_id, 0, 0) == ch_id) {
            return s;
        }
    }
    return NULL;
}

static Df3ChannelSlot *df3_find_or_create_slot(int32_t ch_id) {
    Df3ChannelSlot *s = df3_find_slot_lockfree(ch_id);
    if (s) return s;

    df3_ensure_table();
    if (!TryEnterCriticalSection(&g_df3_table_cs)) {
        return NULL;
    }

    // Re-check under table lock
    int free_idx = -1;
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        Df3ChannelSlot *cur = g_df3_slots[i];
        if (cur) {
            if (cur->used && cur->ch_id == ch_id) {
                LeaveCriticalSection(&g_df3_table_cs);
                return cur;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    if (free_idx < 0) {
        LeaveCriticalSection(&g_df3_table_cs);
        return NULL;
    }

    Df3ChannelSlot *ns = (Df3ChannelSlot *)calloc(1, sizeof(Df3ChannelSlot));
    if (!ns) {
        LeaveCriticalSection(&g_df3_table_cs);
        return NULL;
    }
    InitializeCriticalSectionAndSpinCount(&ns->cs, 500);
    ns->ch_id = ch_id;
    ns->sample_rate = 48000;
    ns->smooth_wl = 0.5f;
    ns->smooth_wr = 0.5f;
    ns->last_strength_l = -1.0f;
    ns->last_strength_r = -1.0f;
    giga_rs_reset(&ns->in_rs, 48000.0, 48000.0);
    giga_rs_reset(&ns->out_rs, 48000.0, 48000.0);
    InterlockedExchange(&ns->used, 1);
    MemoryBarrier();
    InterlockedExchangePointer((PVOID volatile *)&g_df3_slots[free_idx], ns);

    LeaveCriticalSection(&g_df3_table_cs);
    return ns;
}

static void df3_reset_slot_locked(Df3ChannelSlot *slot, int32_t sample_rate) {
    if (sample_rate < 8000) sample_rate = 48000;
    slot->sample_rate = sample_rate;
    df3_fifo_clear(&slot->in_fifo_l);
    df3_fifo_clear(&slot->in_fifo_r);
    df3_fifo_clear(&slot->out_fifo_l);
    df3_fifo_clear(&slot->out_fifo_r);
    slot->out_fifo_primed = 0;
    slot->stereo_latched = 0;
    slot->df_swapped_l = 0;
    slot->df_swapped_r = 0;
    slot->smooth_wl = 0.5f;
    slot->smooth_wr = 0.5f;
    giga_rs_reset(&slot->in_rs, (double)sample_rate, 48000.0);
    giga_rs_reset(&slot->out_rs, 48000.0, (double)sample_rate);
    if (g_df3_api.reset) {
        void *pl = InterlockedCompareExchangePointer(&slot->df_l, NULL, NULL);
        void *pr = InterlockedCompareExchangePointer(&slot->df_r, NULL, NULL);
        if (pl) g_df3_api.reset(pl);
        if (pr) g_df3_api.reset(pr);
    }
}

static void df3_destroy_slot(Df3ChannelSlot *slot) {
    if (!slot) return;
    InterlockedExchange(&slot->destroying, 1);

    if (slot->init_thread_l) {
        WaitForSingleObject(slot->init_thread_l, INFINITE);
        CloseHandle(slot->init_thread_l);
        slot->init_thread_l = NULL;
    }
    if (slot->init_thread_r) {
        WaitForSingleObject(slot->init_thread_r, INFINITE);
        CloseHandle(slot->init_thread_r);
        slot->init_thread_r = NULL;
    }

    EnterCriticalSection(&slot->cs);
    void *pl = InterlockedExchangePointer(&slot->df_l, NULL);
    void *pr = InterlockedExchangePointer(&slot->df_r, NULL);
    if (pl && g_df3_api.free_state) g_df3_api.free_state(pl);
    if (pr && g_df3_api.free_state) g_df3_api.free_state(pr);
    LeaveCriticalSection(&slot->cs);

    DeleteCriticalSection(&slot->cs);
    free(slot);
}

static int df3_process_480_mono(Df3ChannelSlot *slot, float *mono, float strength) {
    void *df = InterlockedCompareExchangePointer(&slot->df_l, NULL, NULL);
    if (!df) return 0;

    if (fabsf(strength - slot->last_strength_l) > 0.003f) {
        float atten = 100.0f, pf = 0.03f;
        df3_map_strength(strength, &atten, &pf);
        g_df3_api.set_params(df, atten, pf);
        slot->last_strength_l = strength;
    }

    for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
        mono[i] = plg_sanitize_f32(mono[i]);
    }
    g_df3_api.process_frame(df, mono, slot->tmp_out_l);

    if (!slot->df_swapped_l) {
        slot->df_swapped_l = 1;
        for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
            float t = (float)i / (float)DF3_FRAME_LEN;
            float w = plg_sanitize_f32(slot->tmp_out_l[i]);
            mono[i] = mono[i] * (1.0f - t) + w * t;
        }
    } else {
        for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
            mono[i] = plg_sanitize_f32(slot->tmp_out_l[i]);
        }
    }
    return 1;
}

static int df3_process_480_stereo(Df3ChannelSlot *slot, float *left, float *right, float strength) {
    void *df_l = InterlockedCompareExchangePointer(&slot->df_l, NULL, NULL);
    void *df_r = InterlockedCompareExchangePointer(&slot->df_r, NULL, NULL);
    if (!df_l || !df_r) return 0;

    if (fabsf(strength - slot->last_strength_l) > 0.003f) {
        float atten = 100.0f, pf = 0.03f;
        df3_map_strength(strength, &atten, &pf);
        g_df3_api.set_params(df_l, atten, pf);
        slot->last_strength_l = strength;
    }
    if (fabsf(strength - slot->last_strength_r) > 0.003f) {
        float atten = 100.0f, pf = 0.03f;
        df3_map_strength(strength, &atten, &pf);
        g_df3_api.set_params(df_r, atten, pf);
        slot->last_strength_r = strength;
    }

    for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
        left[i]  = plg_sanitize_f32(left[i]);
        right[i] = plg_sanitize_f32(right[i]);
    }
    g_df3_api.process_frame(df_l, left, slot->tmp_out_l);
    g_df3_api.process_frame(df_r, right, slot->tmp_out_r);

    if (!slot->df_swapped_r) {
        slot->df_swapped_r = 1;
        slot->df_swapped_l = 1;
        for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
            float t = (float)i / (float)DF3_FRAME_LEN;
            float wl = plg_sanitize_f32(slot->tmp_out_l[i]);
            float wr = plg_sanitize_f32(slot->tmp_out_r[i]);
            left[i]  = left[i]  * (1.0f - t) + wl * t;
            right[i] = right[i] * (1.0f - t) + wr * t;
        }
    } else {
        for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
            left[i]  = plg_sanitize_f32(slot->tmp_out_l[i]);
            right[i] = plg_sanitize_f32(slot->tmp_out_r[i]);
        }
    }
    return 1;
}

int32_t giga_os_df3_process_channel(
    int32_t ch_id,
    float *stereo,
    uint64_t frames,
    int32_t sample_rate,
    float strength,
    int32_t prefer_mono
) {
    if (!stereo || frames == 0) return 0;
    float s = giga_isfinite_f32(strength) ? giga_clamp_f32(strength, 0.0f, 1.0f) : 0.0f;
    if (s <= 0.01f) return 0;

    // Fast exit if bss_deepfilter.dll was already probed and unavailable
    if (InterlockedCompareExchange(&g_df3_api.state, 0, 0) == 3) {
        return 0;
    }

    if (sample_rate < 8000) sample_rate = 48000;

    Df3ChannelSlot *slot = df3_find_or_create_slot(ch_id);
    if (!slot) return 0;

    if (!TryEnterCriticalSection(&slot->cs)) {
        return 0;
    }
    if (InterlockedCompareExchange(&slot->destroying, 0, 0) != 0) {
        LeaveCriticalSection(&slot->cs);
        return 0;
    }

    if (slot->sample_rate != sample_rate) {
        df3_reset_slot_locked(slot, sample_rate);
    }

    // Sanitize input and measure L/R & Mid/Side RMS
    double sum_l2 = 0.0, sum_r2 = 0.0, sum_mid2 = 0.0, sum_side2 = 0.0;
    uint64_t meas_n = 0;
    uint64_t stride = (frames >= 4u) ? 2u : 1u;
    for (uint64_t i = 0; i < frames; i++) {
        float l = plg_sanitize_f32(stereo[i * 2u]);
        float r = plg_sanitize_f32(stereo[i * 2u + 1u]);
        stereo[i * 2u]      = l;
        stereo[i * 2u + 1u] = r;
        if ((i % stride) == 0u) {
            float m = 0.5f * (l + r);
            float d = 0.5f * (l - r);
            sum_l2    += (double)l * (double)l;
            sum_r2    += (double)r * (double)r;
            sum_mid2  += (double)m * (double)m;
            sum_side2 += (double)d * (double)d;
            meas_n++;
        }
    }
    double inv_n = (meas_n > 0) ? (1.0 / (double)meas_n) : 1.0;
    float l_rms    = (float)sqrt(sum_l2 * inv_n);
    float r_rms    = (float)sqrt(sum_r2 * inv_n);
    float mid_rms  = (float)sqrt(sum_mid2 * inv_n);
    float side_rms = (float)sqrt(sum_side2 * inv_n);

    if (prefer_mono == 0 && side_rms >= 0.008f && side_rms >= 0.18f * mid_rms) {
        slot->stereo_latched = 1;
    }
    int is_mono = (prefer_mono != 0) || !slot->stereo_latched;

    // Trigger async background init if not yet started
    df3_request_init(slot, !is_mono, s);

    // Check readiness: if still warming up or DLL unavailable, return 0 so Blood falls back cleanly!
    void *df_l = InterlockedCompareExchangePointer(&slot->df_l, NULL, NULL);
    void *df_r = InterlockedCompareExchangePointer(&slot->df_r, NULL, NULL);
    if (!df_l || (!is_mono && !df_r)) {
        LeaveCriticalSection(&slot->cs);
        return 0;
    }

    // Choose target mono downmix weights (avoids -6 dB drop on 1-sided XLR interfaces)
    float tgt_wl = 0.5f, tgt_wr = 0.5f;
    if (is_mono) {
        if (l_rms > 1e-5f && r_rms < 0.05f * l_rms) {
            tgt_wl = 1.0f;
            tgt_wr = 0.0f;
        } else if (r_rms > 1e-5f && l_rms < 0.05f * r_rms) {
            tgt_wl = 0.0f;
            tgt_wr = 1.0f;
        }
    }

    int is_48k = (sample_rate == 48000);

    // Zero-overhead direct fast path for exact 48 kHz + 480-frame blocks
    if (is_48k && frames == DF3_FRAME_LEN &&
        slot->in_fifo_l.count == 0 && slot->out_fifo_l.count == 0) {
        if (is_mono) {
            float mono[DF3_FRAME_LEN];
            float step_l = (tgt_wl - slot->smooth_wl) / (float)DF3_FRAME_LEN;
            float step_r = (tgt_wr - slot->smooth_wr) / (float)DF3_FRAME_LEN;
            for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
                slot->smooth_wl += step_l;
                slot->smooth_wr += step_r;
                mono[i] = slot->smooth_wl * stereo[i * 2u] + slot->smooth_wr * stereo[i * 2u + 1u];
            }
            slot->smooth_wl = tgt_wl;
            slot->smooth_wr = tgt_wr;
            df3_process_480_mono(slot, mono, s);
            for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
                float v = plg_sanitize_f32(mono[i]);
                stereo[i * 2u]      = v;
                stereo[i * 2u + 1u] = v;
            }
        } else {
            float l_buf[DF3_FRAME_LEN], r_buf[DF3_FRAME_LEN];
            for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
                l_buf[i] = stereo[i * 2u];
                r_buf[i] = stereo[i * 2u + 1u];
            }
            df3_process_480_stereo(slot, l_buf, r_buf, s);
            for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
                stereo[i * 2u]      = plg_sanitize_f32(l_buf[i]);
                stereo[i * 2u + 1u] = plg_sanitize_f32(r_buf[i]);
            }
        }
        LeaveCriticalSection(&slot->cs);
        return 1;
    }

    // General path for arbitrary block sizes (96f @ 2ms, 128, 256, 512, 960) & non-48 kHz rates
    uint64_t done = 0;
    while (done < frames) {
        uint64_t chunk = frames - done;
        if (chunk > DF3_CHUNK_MAX) chunk = DF3_CHUNK_MAX;
        float *chunk_ptr = stereo + done * 2u;

        // 1. Resample input to 48 kHz if needed & enqueue into in_fifo_l/r
        const float *src_ptr = chunk_ptr;
        uint64_t src_frames = chunk;
        if (!is_48k) {
            src_frames = giga_rs_process(
                &slot->in_rs, chunk_ptr, chunk,
                slot->rs_in_buf, (uint64_t)(sizeof(slot->rs_in_buf) / (2u * sizeof(float))));
            src_ptr = slot->rs_in_buf;
        }

        // De-interleave & push into input FIFOs
        float deint_l[DF3_CHUNK_MAX * 4u];
        float deint_r[DF3_CHUNK_MAX * 4u];
        uint64_t pushed = 0;
        while (pushed < src_frames) {
            uint32_t n = (uint32_t)((src_frames - pushed > (uint64_t)(DF3_CHUNK_MAX * 4u))
                ? (uint64_t)(DF3_CHUNK_MAX * 4u)
                : (src_frames - pushed));
            for (uint32_t i = 0; i < n; i++) {
                deint_l[i] = plg_sanitize_f32(src_ptr[(pushed + i) * 2u]);
                deint_r[i] = plg_sanitize_f32(src_ptr[(pushed + i) * 2u + 1u]);
            }
            df3_fifo_push(&slot->in_fifo_l, deint_l, n);
            df3_fifo_push(&slot->in_fifo_r, deint_r, n);
            pushed += n;
        }

        // Pre-prime output FIFO by 1 hop (480 samples @ <=48kHz, scaled at >48kHz) on first block
        if (!slot->out_fifo_primed) {
            slot->out_fifo_primed = 1;
            if (frames != DF3_FRAME_LEN || !is_48k) {
                uint32_t prime = (sample_rate > 48000)
                    ? (uint32_t)(((uint64_t)DF3_FRAME_LEN * (uint64_t)sample_rate + 47999u) / 48000u)
                    : DF3_FRAME_LEN;
                df3_fifo_push_zeros(&slot->out_fifo_l, prime);
                df3_fifo_push_zeros(&slot->out_fifo_r, prime);
            }
        }

        // 2. Process all available 480-sample hops
        while (slot->in_fifo_l.count >= DF3_FRAME_LEN && slot->in_fifo_r.count >= DF3_FRAME_LEN) {
            float l_buf[DF3_FRAME_LEN], r_buf[DF3_FRAME_LEN];
            df3_fifo_pop(&slot->in_fifo_l, l_buf, DF3_FRAME_LEN);
            df3_fifo_pop(&slot->in_fifo_r, r_buf, DF3_FRAME_LEN);

            if (is_mono) {
                float step_l = (tgt_wl - slot->smooth_wl) / (float)DF3_FRAME_LEN;
                float step_r = (tgt_wr - slot->smooth_wr) / (float)DF3_FRAME_LEN;
                for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
                    slot->smooth_wl += step_l;
                    slot->smooth_wr += step_r;
                    l_buf[i] = slot->smooth_wl * l_buf[i] + slot->smooth_wr * r_buf[i];
                }
                slot->smooth_wl = tgt_wl;
                slot->smooth_wr = tgt_wr;
                df3_process_480_mono(slot, l_buf, s);
                memcpy(r_buf, l_buf, DF3_FRAME_LEN * sizeof(float));
            } else {
                df3_process_480_stereo(slot, l_buf, r_buf, s);
            }

            if (is_48k) {
                df3_fifo_push(&slot->out_fifo_l, l_buf, DF3_FRAME_LEN);
                df3_fifo_push(&slot->out_fifo_r, r_buf, DF3_FRAME_LEN);
            } else {
                float interleaved48[DF3_FRAME_LEN * 2u];
                for (uint32_t i = 0; i < DF3_FRAME_LEN; i++) {
                    interleaved48[i * 2u]      = l_buf[i];
                    interleaved48[i * 2u + 1u] = r_buf[i];
                }
                uint64_t out_rs_n = giga_rs_process(
                    &slot->out_rs, interleaved48, DF3_FRAME_LEN,
                    slot->rs_out_buf, (uint64_t)(sizeof(slot->rs_out_buf) / (2u * sizeof(float))));
                uint64_t out_pushed = 0;
                while (out_pushed < out_rs_n) {
                    uint32_t n = (uint32_t)((out_rs_n - out_pushed > (uint64_t)(DF3_CHUNK_MAX * 4u))
                        ? (uint64_t)(DF3_CHUNK_MAX * 4u)
                        : (out_rs_n - out_pushed));
                    for (uint32_t i = 0; i < n; i++) {
                        deint_l[i] = plg_sanitize_f32(slot->rs_out_buf[(out_pushed + i) * 2u]);
                        deint_r[i] = plg_sanitize_f32(slot->rs_out_buf[(out_pushed + i) * 2u + 1u]);
                    }
                    df3_fifo_push(&slot->out_fifo_l, deint_l, n);
                    df3_fifo_push(&slot->out_fifo_r, deint_r, n);
                    out_pushed += n;
                }
            }
        }

        // 3. Pop chunk frames from output FIFO
        uint32_t chunk32 = (uint32_t)chunk;
        if (slot->out_fifo_l.count >= chunk32 && slot->out_fifo_r.count >= chunk32) {
            float out_l[DF3_CHUNK_MAX], out_r[DF3_CHUNK_MAX];
            df3_fifo_pop(&slot->out_fifo_l, out_l, chunk32);
            df3_fifo_pop(&slot->out_fifo_r, out_r, chunk32);
            for (uint32_t i = 0; i < chunk32; i++) {
                chunk_ptr[i * 2u]      = plg_sanitize_f32(out_l[i]);
                chunk_ptr[i * 2u + 1u] = plg_sanitize_f32(out_r[i]);
            }
        } else {
            memset(chunk_ptr, 0, chunk * 2u * sizeof(float));
        }

        done += chunk;
    }

    LeaveCriticalSection(&slot->cs);
    return 1;
}

void giga_os_df3_reset_channel(int32_t ch_id) {
    Df3ChannelSlot *slot = df3_find_slot_lockfree(ch_id);
    if (!slot) return;
    EnterCriticalSection(&slot->cs);
    if (InterlockedCompareExchange(&slot->destroying, 0, 0) == 0) {
        df3_reset_slot_locked(slot, slot->sample_rate);
    }
    LeaveCriticalSection(&slot->cs);
}

void giga_os_df3_free_channel(int32_t ch_id) {
    df3_ensure_table();
    Df3ChannelSlot *removed = NULL;
    EnterCriticalSection(&g_df3_table_cs);
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        Df3ChannelSlot *s = g_df3_slots[i];
        if (s && s->used && s->ch_id == ch_id) {
            InterlockedExchange(&s->used, 0);
            InterlockedExchangePointer((PVOID volatile *)&g_df3_slots[i], NULL);
            removed = s;
            break;
        }
    }
    LeaveCriticalSection(&g_df3_table_cs);

    if (removed) {
        df3_destroy_slot(removed);
    }
}

int32_t giga_os_df3_is_active(int32_t ch_id) {
    Df3ChannelSlot *slot = df3_find_slot_lockfree(ch_id);
    if (!slot) return 0;
    return (InterlockedCompareExchangePointer(&slot->df_l, NULL, NULL) != NULL) ? 1 : 0;
}

void giga_os_df3_shutdown(void) {
    df3_ensure_table();
    Df3ChannelSlot *to_free[GIGA_MAX_CHANNELS];
    memset(to_free, 0, sizeof(to_free));

    EnterCriticalSection(&g_df3_table_cs);
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        Df3ChannelSlot *s = g_df3_slots[i];
        if (s) {
            InterlockedExchange(&s->used, 0);
            InterlockedExchangePointer((PVOID volatile *)&g_df3_slots[i], NULL);
            to_free[i] = s;
        }
    }
    LeaveCriticalSection(&g_df3_table_cs);

    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (to_free[i]) {
            df3_destroy_slot(to_free[i]);
        }
    }
}

// =========================================================================
// 2. VST3 Host (Lazy-Loaded BssVstHost.dll + BssVstScanner.exe)
// =========================================================================

#define VST3_MAX_SLOTS 4

typedef void *  (*PFN_bss_vst_create)(void);
typedef void    (*PFN_bss_vst_destroy)(void *inst);
typedef int32_t (*PFN_bss_vst_load)(void *inst, const wchar_t *path, const char *cid, double sr, int32_t max_blk);
typedef void    (*PFN_bss_vst_unload)(void *inst);
typedef void    (*PFN_bss_vst_set_bypass)(void *inst, int32_t bypassed);
typedef int32_t (*PFN_bss_vst_is_bypassed)(void *inst);
typedef int32_t (*PFN_bss_vst_is_loaded)(void *inst);
typedef void    (*PFN_bss_vst_process_stereo)(void *inst, float *stereo, int32_t frames);
typedef int32_t (*PFN_bss_vst_open_editor)(void *inst, const wchar_t *title);
typedef void    (*PFN_bss_vst_close_editor)(void *inst);
typedef int32_t (*PFN_bss_vst_get_state)(void *inst, char *out_b64, int32_t max_len);
typedef int32_t (*PFN_bss_vst_set_state)(void *inst, const char *b64);

typedef struct {
    HMODULE                    mod;
    PFN_bss_vst_create         create;
    PFN_bss_vst_destroy        destroy;
    PFN_bss_vst_load           load;
    PFN_bss_vst_unload         unload;
    PFN_bss_vst_set_bypass     set_bypass;
    PFN_bss_vst_is_bypassed    is_bypassed;
    PFN_bss_vst_is_loaded      is_loaded;
    PFN_bss_vst_process_stereo process_stereo;
    PFN_bss_vst_open_editor    open_editor;
    PFN_bss_vst_close_editor   close_editor;
    PFN_bss_vst_get_state      get_state;
    PFN_bss_vst_set_state      set_state;
    volatile LONG              state; // 0=uninit, 1=loading, 2=ready, 3=unavailable
} Vst3HostApi;

static Vst3HostApi g_vst_api;

static int vst3_ensure_api_loaded(void) {
    LONG st = InterlockedCompareExchange(&g_vst_api.state, 0, 0);
    if (st == 2) return 1;
    if (st == 3) return 0;
    if (InterlockedCompareExchange(&g_vst_api.state, 1, 0) == 0) {
        HMODULE h = plg_load_sibling_dll_w(L"BssVstHost.dll");
        int ok = 0;
        if (h) {
            g_vst_api.mod            = h;
            g_vst_api.create         = (PFN_bss_vst_create)GetProcAddress(h, "bss_vst_create");
            g_vst_api.destroy        = (PFN_bss_vst_destroy)GetProcAddress(h, "bss_vst_destroy");
            g_vst_api.load           = (PFN_bss_vst_load)GetProcAddress(h, "bss_vst_load");
            g_vst_api.unload         = (PFN_bss_vst_unload)GetProcAddress(h, "bss_vst_unload");
            g_vst_api.set_bypass     = (PFN_bss_vst_set_bypass)GetProcAddress(h, "bss_vst_set_bypass");
            g_vst_api.is_bypassed    = (PFN_bss_vst_is_bypassed)GetProcAddress(h, "bss_vst_is_bypassed");
            g_vst_api.is_loaded      = (PFN_bss_vst_is_loaded)GetProcAddress(h, "bss_vst_is_loaded");
            g_vst_api.process_stereo = (PFN_bss_vst_process_stereo)GetProcAddress(h, "bss_vst_process_stereo");
            g_vst_api.open_editor    = (PFN_bss_vst_open_editor)GetProcAddress(h, "bss_vst_open_editor");
            g_vst_api.close_editor   = (PFN_bss_vst_close_editor)GetProcAddress(h, "bss_vst_close_editor");
            g_vst_api.get_state      = (PFN_bss_vst_get_state)GetProcAddress(h, "bss_vst_get_state");
            g_vst_api.set_state      = (PFN_bss_vst_set_state)GetProcAddress(h, "bss_vst_set_state");
            if (g_vst_api.create && g_vst_api.destroy && g_vst_api.load &&
                g_vst_api.unload && g_vst_api.set_bypass && g_vst_api.is_bypassed &&
                g_vst_api.is_loaded && g_vst_api.process_stereo && g_vst_api.open_editor &&
                g_vst_api.close_editor && g_vst_api.get_state && g_vst_api.set_state) {
                ok = 1;
            }
        }
        InterlockedExchange(&g_vst_api.state, ok ? 2 : 3);
        return ok;
    }
    while ((st = InterlockedCompareExchange(&g_vst_api.state, 0, 0)) == 1) {
        Sleep(1);
    }
    return (st == 2) ? 1 : 0;
}

typedef struct {
    CRITICAL_SECTION cs;
    void            *inst;
    volatile LONG    active;
    volatile LONG    bypassed;
} Vst3Slot;

typedef struct {
    volatile LONG used;
    volatile LONG ch_id;
    Vst3Slot      slots[VST3_MAX_SLOTS];
} Vst3Channel;

static Vst3Channel      g_vst_channels[GIGA_MAX_CHANNELS];
static CRITICAL_SECTION g_vst_table_cs;
static INIT_ONCE        g_vst_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK vst3_once_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    InitializeCriticalSectionAndSpinCount(&g_vst_table_cs, 1000);
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        g_vst_channels[i].used = 0;
        g_vst_channels[i].ch_id = -1;
        for (int s = 0; s < VST3_MAX_SLOTS; s++) {
            InitializeCriticalSectionAndSpinCount(&g_vst_channels[i].slots[s].cs, 500);
            g_vst_channels[i].slots[s].inst = NULL;
            g_vst_channels[i].slots[s].active = 0;
            g_vst_channels[i].slots[s].bypassed = 0;
        }
    }
    return TRUE;
}

static void vst3_ensure_table(void) {
    InitOnceExecuteOnce(&g_vst_once, vst3_once_init, NULL, NULL);
}

static Vst3Channel *vst3_find_channel_lockfree(int32_t ch_id) {
    vst3_ensure_table();
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (InterlockedCompareExchange(&g_vst_channels[i].used, 0, 0) != 0 &&
            InterlockedCompareExchange(&g_vst_channels[i].ch_id, 0, 0) == ch_id) {
            return &g_vst_channels[i];
        }
    }
    return NULL;
}

static Vst3Channel *vst3_find_or_create_channel(int32_t ch_id) {
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (ch) return ch;

    EnterCriticalSection(&g_vst_table_cs);
    int free_idx = -1;
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (g_vst_channels[i].used) {
            if (g_vst_channels[i].ch_id == ch_id) {
                LeaveCriticalSection(&g_vst_table_cs);
                return &g_vst_channels[i];
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }
    if (free_idx >= 0) {
        InterlockedExchange(&g_vst_channels[free_idx].ch_id, ch_id);
        MemoryBarrier();
        InterlockedExchange(&g_vst_channels[free_idx].used, 1);
        ch = &g_vst_channels[free_idx];
    }
    LeaveCriticalSection(&g_vst_table_cs);
    return ch;
}

// JSON helper for VST3 scanner and Flight Recorder telemetry
typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
    int    overflow;
} PlgJsonBuf;

static void pjb_raw(PlgJsonBuf *jb, const char *s, size_t n) {
    if (jb->overflow) return;
    if (jb->len + n >= jb->cap) {
        jb->overflow = 1;
        return;
    }
    memcpy(jb->buf + jb->len, s, n);
    jb->len += n;
    jb->buf[jb->len] = '\0';
}

static void pjb_str(PlgJsonBuf *jb, const char *s) {
    pjb_raw(jb, s, strlen(s));
}

static void pjb_escape_str_n(PlgJsonBuf *jb, const char *s, size_t slen) {
    pjb_raw(jb, "\"", 1);
    for (size_t i = 0; i < slen && !jb->overflow; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"')       pjb_raw(jb, "\\\"", 2);
        else if (c == '\\') pjb_raw(jb, "\\\\", 2);
        else if (c == '\b') pjb_raw(jb, "\\b", 2);
        else if (c == '\f') pjb_raw(jb, "\\f", 2);
        else if (c == '\n') pjb_raw(jb, "\\n", 2);
        else if (c == '\r') pjb_raw(jb, "\\r", 2);
        else if (c == '\t') pjb_raw(jb, "\\t", 2);
        else if (c < 0x20u) {
            char esc[8];
            int n = snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
            if (n > 0) pjb_raw(jb, esc, (size_t)n);
        } else {
            pjb_raw(jb, (const char *)&c, 1);
        }
    }
    pjb_raw(jb, "\"", 1);
}

int32_t giga_os_vst3_scan_json(
    const uint8_t *extra_dirs,
    uint64_t extra_len,
    uint8_t *out_buf,
    uint64_t out_cap
) {
    if (!out_buf || out_cap < 3u) return 0;
    out_buf[0] = '[';
    out_buf[1] = ']';
    out_buf[2] = '\0';

    wchar_t scanner_path[MAX_PATH * 2];
    int dlen = plg_get_exe_dir_w(scanner_path, (DWORD)(sizeof(scanner_path) / sizeof(scanner_path[0])));
    if (dlen <= 0) return 2;

    const wchar_t *exe_name = L"BssVstScanner.exe";
    size_t nlen = wcslen(exe_name);
    if ((size_t)dlen + nlen >= (sizeof(scanner_path) / sizeof(scanner_path[0]))) return 2;
    memcpy(scanner_path + dlen, exe_name, (nlen + 1) * sizeof(wchar_t));

    if (GetFileAttributesW(scanner_path) == INVALID_FILE_ATTRIBUTES) {
        return 2;
    }

    wchar_t extra_w[1024];
    extra_w[0] = L'\0';
    if (extra_dirs && extra_len > 0) {
        giga_utf8_to_wide(extra_dirs, extra_len, extra_w, (int)(sizeof(extra_w) / sizeof(extra_w[0])));
        for (size_t i = 0; extra_w[i]; i++) {
            if (extra_w[i] == L'"') extra_w[i] = L' ';
        }
    }

    wchar_t cmdline[2048];
    if (extra_w[0] != L'\0') {
        _snwprintf(cmdline, sizeof(cmdline) / sizeof(cmdline[0]) - 1, L"\"%ls\" \"%ls\"", scanner_path, extra_w);
    } else {
        _snwprintf(cmdline, sizeof(cmdline) / sizeof(cmdline[0]) - 1, L"\"%ls\"", scanner_path);
    }
    cmdline[sizeof(cmdline) / sizeof(cmdline[0]) - 1] = L'\0';

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE h_read = NULL, h_write = NULL;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) {
        return 2;
    }
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = h_write;
    si.hStdError = NULL;
    si.hStdInput = NULL;

    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));

    BOOL ok = CreateProcessW(
        scanner_path, cmdline, NULL, NULL, TRUE,
        CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(h_write);

    if (!ok) {
        CloseHandle(h_read);
        return 2;
    }

    // Read pipe output with 30-second watchdog so a hanging 3rd-party plugin can never stall us
    size_t raw_cap = 16384u;
    size_t raw_len = 0;
    char *raw = (char *)malloc(raw_cap);
    ULONGLONG start_ms = GetTickCount64();

    if (raw) {
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(h_read, NULL, 0, NULL, &avail, NULL)) {
                break;
            }
            if (avail > 0) {
                if (raw_len + avail + 1u > raw_cap) {
                    size_t next_cap = raw_cap * 2u;
                    while (next_cap < raw_len + avail + 1u) next_cap *= 2u;
                    if (next_cap > 4u * 1024u * 1024u) {
                        avail = (DWORD)((4u * 1024u * 1024u) - 1u - raw_len);
                        if (avail == 0) break;
                        next_cap = 4u * 1024u * 1024u;
                    }
                    char *grown = (char *)realloc(raw, next_cap);
                    if (!grown) break;
                    raw = grown;
                    raw_cap = next_cap;
                }
                DWORD got = 0;
                if (!ReadFile(h_read, raw + raw_len, avail, &got, NULL) || got == 0) {
                    break;
                }
                raw_len += (size_t)got;
                if (raw_len >= 4u * 1024u * 1024u - 1u) break;
            } else {
                DWORD wait_res = WaitForSingleObject(pi.hProcess, 25);
                if (wait_res == WAIT_OBJECT_0) {
                    // Drain any final buffered bytes after exit
                    for (;;) {
                        DWORD rem = 0;
                        if (!PeekNamedPipe(h_read, NULL, 0, NULL, &rem, NULL) || rem == 0) break;
                        if (raw_len + rem + 1u > raw_cap) {
                            size_t next_cap = raw_len + rem + 1u;
                            if (next_cap > 4u * 1024u * 1024u) break;
                            char *grown = (char *)realloc(raw, next_cap);
                            if (!grown) break;
                            raw = grown;
                            raw_cap = next_cap;
                        }
                        DWORD got = 0;
                        if (!ReadFile(h_read, raw + raw_len, rem, &got, NULL) || got == 0) break;
                        raw_len += (size_t)got;
                    }
                    break;
                }
                if (GetTickCount64() - start_ms > 30000ULL) {
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
            }
        }
        raw[raw_len] = '\0';
    }

    WaitForSingleObject(pi.hProcess, 200);
    CloseHandle(h_read);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (!raw || raw_len == 0) {
        free(raw);
        return 2;
    }

    PlgJsonBuf jb;
    jb.buf = (char *)out_buf;
    jb.len = 0;
    jb.cap = (size_t)out_cap;
    jb.overflow = 0;
    jb.buf[0] = '\0';

    pjb_raw(&jb, "[", 1);
    int item_count = 0;

    char *cur = raw;
    char *end = raw + raw_len;
    while (cur < end) {
        char *nl = (char *)memchr(cur, '\n', (size_t)(end - cur));
        char *line_end = nl ? nl : end;
        size_t line_len = (size_t)(line_end - cur);
        while (line_len > 0 && (cur[line_len - 1] == '\r' || cur[line_len - 1] == '\n')) {
            line_len--;
        }

        if (line_len > 0) {
            char *t1 = (char *)memchr(cur, '\t', line_len);
            char *t2 = t1 ? (char *)memchr(t1 + 1, '\t', (size_t)((cur + line_len) - (t1 + 1))) : NULL;
            char *t3 = t2 ? (char *)memchr(t2 + 1, '\t', (size_t)((cur + line_len) - (t2 + 1))) : NULL;
            if (t1 && t2 && t3) {
                const char *name = cur;
                size_t name_len = (size_t)(t1 - cur);
                const char *vendor = t1 + 1;
                size_t vendor_len = (size_t)(t2 - vendor);
                const char *path = t2 + 1;
                size_t path_len = (size_t)(t3 - path);
                const char *cid = t3 + 1;
                size_t cid_len = (size_t)((cur + line_len) - cid);

                if (name_len > 0 && path_len > 0 && cid_len > 0) {
                    size_t saved_len = jb.len;
                    if (item_count > 0) pjb_raw(&jb, ",", 1);
                    pjb_str(&jb, "{\"Name\":");
                    pjb_escape_str_n(&jb, name, name_len);
                    pjb_str(&jb, ",\"Vendor\":");
                    pjb_escape_str_n(&jb, vendor, vendor_len);
                    pjb_str(&jb, ",\"Path\":");
                    pjb_escape_str_n(&jb, path, path_len);
                    pjb_str(&jb, ",\"ClassIdHex\":");
                    pjb_escape_str_n(&jb, cid, cid_len);
                    pjb_raw(&jb, "}", 1);

                    // Reserve 2 bytes for closing ']' + '\0'
                    if (jb.overflow || jb.len + 2u > jb.cap) {
                        jb.len = saved_len;
                        jb.buf[jb.len] = '\0';
                        jb.overflow = 0;
                        break;
                    }
                    item_count++;
                }
            }
        }
        cur = nl ? (nl + 1) : end;
    }

    pjb_raw(&jb, "]", 1);
    free(raw);
    return (int32_t)jb.len;
}

int32_t giga_os_vst3_add(
    int32_t ch_id,
    int32_t slot_idx,
    const uint8_t *path,
    uint64_t path_len,
    const uint8_t *cid,
    uint64_t cid_len,
    int32_t sample_rate,
    int32_t max_block
) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    if (!path || path_len == 0) return 0;
    if (!vst3_ensure_api_loaded()) return 0;

    if (sample_rate < 8000) sample_rate = 48000;
    if (max_block < 32) max_block = 480;

    wchar_t wpath[1024];
    giga_utf8_to_wide(path, path_len, wpath, (int)(sizeof(wpath) / sizeof(wpath[0])));
    if (wpath[0] == L'\0') return 0;

    char cid_str[128];
    cid_str[0] = '\0';
    if (cid && cid_len > 0) {
        size_t n = (cid_len < sizeof(cid_str) - 1u) ? (size_t)cid_len : (sizeof(cid_str) - 1u);
        memcpy(cid_str, cid, n);
        cid_str[n] = '\0';
    }

    // Load outside slot CS so slow third-party VST3 init NEVER blocks RT audio!
    void *new_inst = g_vst_api.create();
    if (!new_inst) return 0;
    if (!g_vst_api.load(new_inst, wpath, cid_str, (double)sample_rate, max_block)) {
        g_vst_api.destroy(new_inst);
        return 0;
    }

    Vst3Channel *ch = vst3_find_or_create_channel(ch_id);
    if (!ch) {
        g_vst_api.destroy(new_inst);
        return 0;
    }

    Vst3Slot *slot = &ch->slots[slot_idx];
    EnterCriticalSection(&slot->cs);
    void *old_inst = slot->inst;
    slot->inst = new_inst;
    InterlockedExchange(&slot->bypassed, 0);
    InterlockedExchange(&slot->active, 1);
    LeaveCriticalSection(&slot->cs);

    if (old_inst) {
        g_vst_api.destroy(old_inst);
    }
    return 1;
}

int32_t giga_os_vst3_remove(int32_t ch_id, int32_t slot_idx) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    Vst3Slot *slot = &ch->slots[slot_idx];
    EnterCriticalSection(&slot->cs);
    void *old_inst = slot->inst;
    slot->inst = NULL;
    InterlockedExchange(&slot->active, 0);
    InterlockedExchange(&slot->bypassed, 0);
    LeaveCriticalSection(&slot->cs);

    if (old_inst && g_vst_api.destroy) {
        g_vst_api.destroy(old_inst);
    }
    return 1;
}

int32_t giga_os_vst3_set_bypass(int32_t ch_id, int32_t slot_idx, int32_t bypassed) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    Vst3Slot *slot = &ch->slots[slot_idx];
    int32_t res = 0;
    EnterCriticalSection(&slot->cs);
    if (slot->inst && g_vst_api.set_bypass) {
        g_vst_api.set_bypass(slot->inst, bypassed ? 1 : 0);
        InterlockedExchange(&slot->bypassed, bypassed ? 1 : 0);
        res = 1;
    }
    LeaveCriticalSection(&slot->cs);
    return res;
}

int32_t giga_os_vst3_open_editor(int32_t ch_id, int32_t slot_idx, const uint8_t *title, uint64_t title_len) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    wchar_t wtitle[256];
    wtitle[0] = L'\0';
    if (title && title_len > 0) {
        giga_utf8_to_wide(title, title_len, wtitle, (int)(sizeof(wtitle) / sizeof(wtitle[0])));
    }

    Vst3Slot *slot = &ch->slots[slot_idx];
    int32_t res = 0;
    EnterCriticalSection(&slot->cs);
    if (slot->inst && g_vst_api.open_editor) {
        res = g_vst_api.open_editor(slot->inst, wtitle[0] ? wtitle : L"VST3 Plugin");
    }
    LeaveCriticalSection(&slot->cs);
    return res;
}

int32_t giga_os_vst3_close_editor(int32_t ch_id, int32_t slot_idx) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    Vst3Slot *slot = &ch->slots[slot_idx];
    int32_t res = 0;
    EnterCriticalSection(&slot->cs);
    if (slot->inst && g_vst_api.close_editor) {
        g_vst_api.close_editor(slot->inst);
        res = 1;
    }
    LeaveCriticalSection(&slot->cs);
    return res;
}

int32_t giga_os_vst3_get_state(int32_t ch_id, int32_t slot_idx, uint8_t *out_buf, uint64_t out_cap) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    if (!out_buf || out_cap == 0) return 0;
    out_buf[0] = '\0';

    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    int32_t cap32 = (out_cap > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (int32_t)out_cap;
    Vst3Slot *slot = &ch->slots[slot_idx];
    int32_t res = 0;
    EnterCriticalSection(&slot->cs);
    if (slot->inst && g_vst_api.get_state) {
        res = g_vst_api.get_state(slot->inst, (char *)out_buf, cap32);
    }
    LeaveCriticalSection(&slot->cs);
    return res;
}

int32_t giga_os_vst3_set_state(int32_t ch_id, int32_t slot_idx, const uint8_t *b64, uint64_t b64_len) {
    if (slot_idx < 0 || slot_idx >= VST3_MAX_SLOTS) return 0;
    if (!b64 || b64_len == 0) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    char stack_buf[4096];
    char *buf = stack_buf;
    if (b64_len >= sizeof(stack_buf)) {
        buf = (char *)malloc((size_t)b64_len + 1u);
        if (!buf) return 0;
    }
    memcpy(buf, b64, (size_t)b64_len);
    buf[b64_len] = '\0';

    Vst3Slot *slot = &ch->slots[slot_idx];
    int32_t res = 0;
    EnterCriticalSection(&slot->cs);
    if (slot->inst && g_vst_api.set_state) {
        res = g_vst_api.set_state(slot->inst, buf);
    }
    LeaveCriticalSection(&slot->cs);

    if (buf != stack_buf) free(buf);
    return res;
}

int32_t giga_os_vst3_reorder(int32_t ch_id, int32_t slot_a, int32_t slot_b) {
    if (slot_a < 0 || slot_a >= VST3_MAX_SLOTS || slot_b < 0 || slot_b >= VST3_MAX_SLOTS) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;
    if (slot_a == slot_b) return 1;

    int lo = (slot_a < slot_b) ? slot_a : slot_b;
    int hi = (slot_a < slot_b) ? slot_b : slot_a;
    Vst3Slot *sa = &ch->slots[lo];
    Vst3Slot *sb = &ch->slots[hi];

    // Lock in canonical order (lo -> hi) to guarantee deadlock freedom
    EnterCriticalSection(&sa->cs);
    EnterCriticalSection(&sb->cs);

    void *tmp_inst = sa->inst;
    LONG tmp_active = sa->active;
    LONG tmp_bypass = sa->bypassed;

    sa->inst = sb->inst;
    InterlockedExchange(&sa->active, sb->active);
    InterlockedExchange(&sa->bypassed, sb->bypassed);

    sb->inst = tmp_inst;
    InterlockedExchange(&sb->active, tmp_active);
    InterlockedExchange(&sb->bypassed, tmp_bypass);

    LeaveCriticalSection(&sb->cs);
    LeaveCriticalSection(&sa->cs);
    return 1;
}

int32_t giga_os_vst3_process_channel(int32_t ch_id, float *stereo, uint64_t frames) {
    if (!stereo || frames == 0) return 0;
    if (InterlockedCompareExchange(&g_vst_api.state, 0, 0) != 2) return 0;

    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    int32_t processed = 0;
    int32_t frames32 = (frames > 0x7FFFFFFFULL) ? 0x7FFFFFFF : (int32_t)frames;

    for (int s = 0; s < VST3_MAX_SLOTS; s++) {
        Vst3Slot *slot = &ch->slots[s];
        if (InterlockedCompareExchange(&slot->active, 0, 0) == 0) continue;
        if (InterlockedCompareExchange(&slot->bypassed, 0, 0) != 0) continue;

        // Zero RT blocking: skip slot for this block if control thread is mutating it
        if (!TryEnterCriticalSection(&slot->cs)) continue;

        if (slot->inst && g_vst_api.is_loaded(slot->inst) && !g_vst_api.is_bypassed(slot->inst)) {
            g_vst_api.process_stereo(slot->inst, stereo, frames32);
            processed = 1;
        }
        LeaveCriticalSection(&slot->cs);
    }

    if (processed) {
        uint64_t total_samples = frames * 2u;
        for (uint64_t i = 0; i < total_samples; i++) {
            stereo[i] = plg_sanitize_f32(stereo[i]);
        }
    }
    return processed;
}

int32_t giga_os_vst3_channel_has_active(int32_t ch_id) {
    if (InterlockedCompareExchange(&g_vst_api.state, 0, 0) != 2) return 0;
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return 0;

    for (int s = 0; s < VST3_MAX_SLOTS; s++) {
        if (InterlockedCompareExchange(&ch->slots[s].active, 0, 0) != 0 &&
            InterlockedCompareExchange(&ch->slots[s].bypassed, 0, 0) == 0) {
            return 1;
        }
    }
    return 0;
}

void giga_os_vst3_remove_channel(int32_t ch_id) {
    Vst3Channel *ch = vst3_find_channel_lockfree(ch_id);
    if (!ch) return;

    void *to_destroy[VST3_MAX_SLOTS];
    memset(to_destroy, 0, sizeof(to_destroy));

    for (int s = 0; s < VST3_MAX_SLOTS; s++) {
        Vst3Slot *slot = &ch->slots[s];
        EnterCriticalSection(&slot->cs);
        to_destroy[s] = slot->inst;
        slot->inst = NULL;
        InterlockedExchange(&slot->active, 0);
        InterlockedExchange(&slot->bypassed, 0);
        LeaveCriticalSection(&slot->cs);
    }

    EnterCriticalSection(&g_vst_table_cs);
    InterlockedExchange(&ch->used, 0);
    InterlockedExchange(&ch->ch_id, -1);
    LeaveCriticalSection(&g_vst_table_cs);

    if (g_vst_api.destroy) {
        for (int s = 0; s < VST3_MAX_SLOTS; s++) {
            if (to_destroy[s]) g_vst_api.destroy(to_destroy[s]);
        }
    }
}

void giga_os_vst3_shutdown(void) {
    vst3_ensure_table();
    for (int i = 0; i < GIGA_MAX_CHANNELS; i++) {
        if (InterlockedCompareExchange(&g_vst_channels[i].used, 0, 0) != 0) {
            int32_t cid = InterlockedCompareExchange(&g_vst_channels[i].ch_id, 0, 0);
            giga_os_vst3_remove_channel(cid);
        }
    }
}

// =========================================================================
// 3. Opt-In Local Flight Recorder Telemetry (telemetry.enabled / BSS_TELEMETRY=1)
// =========================================================================

#define TEL_MAX_FILE_BYTES  (5ULL * 1024ULL * 1024ULL)
#define TEL_ROTATED_COUNT   4
#define TEL_SPIKE_RING_CAP  64u
#define TEL_SPIKE_RING_MASK (TEL_SPIKE_RING_CAP - 1u)
#define TEL_WIN_SAMPLES_CAP 4096u
#define TEL_TICK_INTERVAL_MS 5000ULL

typedef struct {
    uint64_t ts_ms;
    uint64_t block_idx;
    uint32_t reason_mask;
    uint32_t xrun_delta;
    float    total_us;
    float    jitter_us;
    float    cap_us;
    float    dsp_us;
    float    vst_us;
    float    mix_us;
    float    ren_us;
    int32_t  slowest_ch_id;
    float    slowest_ch_us;
} TelSpikeEvent;

typedef struct {
    float    totals[TEL_WIN_SAMPLES_CAP];
    uint32_t sample_count;
    uint32_t blocks_in_window;
    float    total_max_us;
    float    cap_max_us;
    float    dsp_max_us;
    float    vst_max_us;
    float    mix_max_us;
    float    ren_max_us;
    float    jit_max_us;
    int32_t  slowest_ch_id;
    float    slowest_ch_max_us;
    uint32_t xruns_in_window;
    uint32_t xruns_total;
} TelAudioBank;

typedef struct {
    volatile LONG enabled;

    // File rotation state (owned by init/tick/shutdown)
    wchar_t   dir_path[MAX_PATH * 2];
    wchar_t   cur_path[MAX_PATH * 2];
    HANDLE    file_handle;
    uint64_t  bytes_written;
    uint64_t  next_rotate_at;

    // Session & process baseline
    ULONGLONG start_tick_ms;
    ULONGLONG last_tick_ms;
    uint32_t  tick_count;
    uint32_t  logical_cores;
    uint64_t  prev_cpu_100ns;
    double    prev_ws_mb;
    double    prev_priv_mb;
    uint32_t  prev_handles;
    uint32_t  last_threads;

    // RT-owned xrun tracker
    uint32_t  rt_prev_xruns;

    // Lock-free SPSC spike ring (RT writes spike_w, tick reads spike_r)
    __declspec(align(64)) volatile LONG64 spike_w;
    __declspec(align(64)) volatile LONG64 spike_r;
    TelSpikeEvent spikes[TEL_SPIKE_RING_CAP];

    // Lock-free double-buffered 5-second audio window stats
    volatile LONG active_bank;
    volatile LONG bank_busy[2];
    TelAudioBank  banks[2];
} TelState;

static TelState         g_tel;
static CRITICAL_SECTION g_tel_io_cs;
static INIT_ONCE        g_tel_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK tel_once_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    InitializeCriticalSectionAndSpinCount(&g_tel_io_cs, 500);
    g_tel.file_handle = INVALID_HANDLE_VALUE;
    return TRUE;
}

static uint64_t tel_unix_ms_now(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t100ns = (((uint64_t)ft.dwHighDateTime) << 32) | (uint64_t)ft.dwLowDateTime;
    const uint64_t kEpochDiff = 116444736000000000ULL;
    return (t100ns > kEpochDiff) ? ((t100ns - kEpochDiff) / 10000ULL) : 0ULL;
}

static uint64_t tel_ft_to_100ns(FILETIME ft) {
    return (((uint64_t)ft.dwHighDateTime) << 32) | (uint64_t)ft.dwLowDateTime;
}

static int tel_build_appdata_root(wchar_t *out, DWORD cap) {
    wchar_t base[MAX_PATH];
    DWORD len = GetEnvironmentVariableW(L"APPDATA", base, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        wcscpy(base, L".");
    }
    int n = _snwprintf(out, cap - 1, L"%ls\\BettterSoundSystem", base);
    if (n <= 0 || (DWORD)n >= cap) {
        out[0] = L'\0';
        return 0;
    }
    out[n] = L'\0';
    return 1;
}

static int tel_check_opt_in(const wchar_t *root_dir) {
    wchar_t env[32];
    DWORD elen = GetEnvironmentVariableW(L"BSS_TELEMETRY", env, (DWORD)(sizeof(env) / sizeof(env[0])));
    if (elen > 0 && elen < (DWORD)(sizeof(env) / sizeof(env[0]))) {
        if (wcscmp(env, L"1") == 0 || _wcsicmp(env, L"true") == 0) {
            return 1;
        }
    }
    if (root_dir && root_dir[0]) {
        wchar_t marker[MAX_PATH * 2];
        _snwprintf(marker, sizeof(marker) / sizeof(marker[0]) - 1, L"%ls\\telemetry.enabled", root_dir);
        marker[sizeof(marker) / sizeof(marker[0]) - 1] = L'\0';
        if (GetFileAttributesW(marker) != INVALID_FILE_ATTRIBUTES) {
            return 1;
        }
    }
    return 0;
}

static uint64_t tel_get_file_size(const wchar_t *path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fad)) return 0ULL;
    return (((uint64_t)fad.nFileSizeHigh) << 32) | (uint64_t)fad.nFileSizeLow;
}

static void tel_open_append(void) {
    g_tel.file_handle = CreateFileW(
        g_tel.cur_path,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        NULL);
    if (g_tel.file_handle != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz;
        if (GetFileSizeEx(g_tel.file_handle, &sz) && sz.QuadPart >= 0) {
            g_tel.bytes_written = (uint64_t)sz.QuadPart;
        }
    }
}

static void tel_rotate_if_needed(void) {
    if (g_tel.bytes_written < g_tel.next_rotate_at) return;

    if (g_tel.file_handle != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_tel.file_handle);
        CloseHandle(g_tel.file_handle);
        g_tel.file_handle = INVALID_HANDLE_VALUE;
    }

    int rotated_current = 1;
    wchar_t src[MAX_PATH * 2];
    wchar_t dst[MAX_PATH * 2];

    for (int i = TEL_ROTATED_COUNT; i >= 1; i--) {
        _snwprintf(dst, sizeof(dst) / sizeof(dst[0]) - 1, L"%ls\\flight.%d.jsonl", g_tel.dir_path, i);
        dst[sizeof(dst) / sizeof(dst[0]) - 1] = L'\0';
        if (i == TEL_ROTATED_COUNT) {
            DeleteFileW(dst);
        }
        if (i == 1) {
            wcscpy(src, g_tel.cur_path);
        } else {
            _snwprintf(src, sizeof(src) / sizeof(src[0]) - 1, L"%ls\\flight.%d.jsonl", g_tel.dir_path, i - 1);
            src[sizeof(src) / sizeof(src[0]) - 1] = L'\0';
        }
        if (GetFileAttributesW(src) != INVALID_FILE_ATTRIBUTES) {
            if (!MoveFileExW(src, dst, MOVEFILE_REPLACE_EXISTING) && i == 1) {
                rotated_current = 0;
            }
        }
    }

    if (rotated_current) {
        g_tel.file_handle = CreateFileW(
            g_tel.cur_path,
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            NULL,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            NULL);
        g_tel.bytes_written = 0;
        g_tel.next_rotate_at = TEL_MAX_FILE_BYTES;
    } else {
        // Rename failed (e.g. file locked by viewer/AV): append safely so logs are NEVER wiped!
        uint64_t existing = tel_get_file_size(g_tel.cur_path);
        tel_open_append();
        if (existing > g_tel.bytes_written) g_tel.bytes_written = existing;
        g_tel.next_rotate_at = g_tel.bytes_written + (64ULL * 1024ULL);
    }
}

static void tel_write_line(const char *line, size_t len) {
    if (len == 0) return;
    tel_rotate_if_needed();
    if (g_tel.file_handle == INVALID_HANDLE_VALUE) {
        tel_open_append();
        if (g_tel.file_handle == INVALID_HANDLE_VALUE) return;
    }
    DWORD written = 0;
    if (WriteFile(g_tel.file_handle, line, (DWORD)len, &written, NULL)) {
        g_tel.bytes_written += (uint64_t)written;
    }
}

static uint32_t tel_count_process_threads(void) {
    DWORD pid = GetCurrentProcessId();
    uint32_t count = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te;
        memset(&te, 0, sizeof(te));
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == pid) count++;
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }
    return count;
}

static void tel_sample_process(uint64_t *cpu_100ns, double *ws_mb, double *priv_mb, uint32_t *handles) {
    HANDLE proc = GetCurrentProcess();

    FILETIME ft_c, ft_e, ft_k, ft_u;
    if (GetProcessTimes(proc, &ft_c, &ft_e, &ft_k, &ft_u)) {
        *cpu_100ns = tel_ft_to_100ns(ft_k) + tel_ft_to_100ns(ft_u);
    } else {
        *cpu_100ns = 0;
    }

    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(proc, (PROCESS_MEMORY_COUNTERS *)&pmc, pmc.cb)) {
        *ws_mb   = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
        *priv_mb = (double)pmc.PrivateUsage / (1024.0 * 1024.0);
    } else {
        *ws_mb = 0.0;
        *priv_mb = 0.0;
    }

    DWORD hcnt = 0;
    if (GetProcessHandleCount(proc, &hcnt)) {
        *handles = (uint32_t)hcnt;
    } else {
        *handles = 0;
    }
}

static int tel_cmp_f32(const void *a, const void *b) {
    float fa = *(const float *)a;
    float fb = *(const float *)b;
    if (fa < fb) return -1;
    if (fa > fb) return 1;
    return 0;
}

static float tel_percentile(const float *sorted, uint32_t n, double p) {
    if (n == 0) return 0.0f;
    uint32_t idx = (uint32_t)(p * (double)n);
    if (idx >= n) idx = n - 1u;
    return sorted[idx];
}

static void tel_drain_spikes_locked(uint64_t uptime_s) {
    char line[1024];
    for (;;) {
        LONG64 r = InterlockedCompareExchange64(&g_tel.spike_r, 0, 0);
        LONG64 w = InterlockedCompareExchange64(&g_tel.spike_w, 0, 0);
        if (r >= w) break;
        MemoryBarrier();

        TelSpikeEvent ev = g_tel.spikes[(uint64_t)r & TEL_SPIKE_RING_MASK];
        MemoryBarrier();
        InterlockedExchange64(&g_tel.spike_r, r + 1);

        char reasons[160];
        size_t rpos = 0;
        reasons[rpos++] = '[';
        static const struct { uint32_t bit; const char *name; } kReasons[] = {
            { 1u << 0, "audio_overrun" },
            { 1u << 2, "timer_jitter"  },
            { 1u << 3, "xrun"          },
            { 1u << 4, "dsp_hot"       },
            { 1u << 5, "vst_hot"       }
        };
        int rcnt = 0;
        for (size_t i = 0; i < sizeof(kReasons) / sizeof(kReasons[0]); i++) {
            if (ev.reason_mask & kReasons[i].bit) {
                int n = snprintf(reasons + rpos, sizeof(reasons) - rpos - 2u,
                                 "%s\"%s\"", rcnt ? "," : "", kReasons[i].name);
                if (n > 0) rpos += (size_t)n;
                rcnt++;
            }
        }
        reasons[rpos++] = ']';
        reasons[rpos] = '\0';

        char ch_label[32];
        if (ev.slowest_ch_id >= 0) {
            snprintf(ch_label, sizeof(ch_label), "ch#%d", ev.slowest_ch_id);
        } else {
            ch_label[0] = '\0';
        }

        int n = snprintf(
            line, sizeof(line),
            "{\"type\":\"spike\",\"kind\":\"audio\",\"ts_ms\":%llu,\"uptime_s\":%llu,"
            "\"block\":%llu,\"reasons\":%s,\"total_us\":%.1f,\"lock_wait_us\":0.0,"
            "\"capture_us\":%.1f,\"dsp_us\":%.1f,\"vst_us\":%.1f,\"mix_us\":%.1f,"
            "\"render_us\":%.1f,\"jitter_us\":%.1f,\"xrun_delta\":%u,"
            "\"slowest_ch_id\":%d,\"slowest_ch\":\"%s\",\"slowest_ch_us\":%.1f}\n",
            (unsigned long long)ev.ts_ms,
            (unsigned long long)uptime_s,
            (unsigned long long)ev.block_idx,
            reasons,
            (double)ev.total_us,
            (double)ev.cap_us,
            (double)ev.dsp_us,
            (double)ev.vst_us,
            (double)ev.mix_us,
            (double)ev.ren_us,
            (double)ev.jitter_us,
            (unsigned)ev.xrun_delta,
            (int)ev.slowest_ch_id,
            ch_label,
            (double)ev.slowest_ch_us);
        if (n > 0 && (size_t)n < sizeof(line)) {
            tel_write_line(line, (size_t)n);
        }
    }
}

void giga_os_telemetry_init(int32_t sample_rate, int32_t buffer_frames) {
    InitOnceExecuteOnce(&g_tel_once, tel_once_init, NULL, NULL);

    wchar_t root_dir[MAX_PATH * 2];
    if (!tel_build_appdata_root(root_dir, (DWORD)(sizeof(root_dir) / sizeof(root_dir[0])))) {
        InterlockedExchange(&g_tel.enabled, 0);
        return;
    }

    if (!tel_check_opt_in(root_dir)) {
        InterlockedExchange(&g_tel.enabled, 0);
        return;
    }

    EnterCriticalSection(&g_tel_io_cs);
    if (InterlockedCompareExchange(&g_tel.enabled, 0, 0) != 0) {
        LeaveCriticalSection(&g_tel_io_cs);
        return;
    }

    CreateDirectoryW(root_dir, NULL);
    _snwprintf(g_tel.dir_path, sizeof(g_tel.dir_path) / sizeof(g_tel.dir_path[0]) - 1,
               L"%ls\\telemetry", root_dir);
    g_tel.dir_path[sizeof(g_tel.dir_path) / sizeof(g_tel.dir_path[0]) - 1] = L'\0';
    CreateDirectoryW(g_tel.dir_path, NULL);

    _snwprintf(g_tel.cur_path, sizeof(g_tel.cur_path) / sizeof(g_tel.cur_path[0]) - 1,
               L"%ls\\flight.jsonl", g_tel.dir_path);
    g_tel.cur_path[sizeof(g_tel.cur_path) / sizeof(g_tel.cur_path[0]) - 1] = L'\0';

    g_tel.bytes_written = 0;
    g_tel.next_rotate_at = TEL_MAX_FILE_BYTES;
    tel_open_append();

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    g_tel.logical_cores = (si.dwNumberOfProcessors > 0) ? (uint32_t)si.dwNumberOfProcessors : 1u;

    g_tel.start_tick_ms = GetTickCount64();
    g_tel.last_tick_ms = g_tel.start_tick_ms;
    g_tel.tick_count = 0;
    g_tel.rt_prev_xruns = 0;

    InterlockedExchange64(&g_tel.spike_w, 0);
    InterlockedExchange64(&g_tel.spike_r, 0);
    InterlockedExchange(&g_tel.active_bank, 0);
    InterlockedExchange(&g_tel.bank_busy[0], 0);
    InterlockedExchange(&g_tel.bank_busy[1], 0);
    memset(g_tel.banks, 0, sizeof(g_tel.banks));
    g_tel.banks[0].slowest_ch_id = -1;
    g_tel.banks[1].slowest_ch_id = -1;

    tel_sample_process(&g_tel.prev_cpu_100ns, &g_tel.prev_ws_mb, &g_tel.prev_priv_mb, &g_tel.prev_handles);
    g_tel.last_threads = tel_count_process_threads();

    char host[128];
    DWORD hlen = GetEnvironmentVariableA("COMPUTERNAME", host, (DWORD)sizeof(host));
    if (hlen == 0 || hlen >= sizeof(host)) {
        strcpy(host, "unknown");
    }

    char esc_host[256];
    PlgJsonBuf hjb = { esc_host, 0, sizeof(esc_host), 0 };
    esc_host[0] = '\0';
    pjb_escape_str_n(&hjb, host, strlen(host));

    char line[512];
    int n = snprintf(
        line, sizeof(line),
        "{\"type\":\"session_start\",\"ts_ms\":%llu,\"version\":\"3.5-blood\","
        "\"pid\":%lu,\"host\":%s,\"logical_cores\":%u,\"sample_rate\":%d,\"buffer_frames\":%d}\n",
        (unsigned long long)tel_unix_ms_now(),
        (unsigned long)GetCurrentProcessId(),
        esc_host,
        (unsigned)g_tel.logical_cores,
        (int)sample_rate,
        (int)buffer_frames);
    if (n > 0 && (size_t)n < sizeof(line)) {
        tel_write_line(line, (size_t)n);
    }

    InterlockedExchange(&g_tel.enabled, 1);
    LeaveCriticalSection(&g_tel_io_cs);
}

void giga_os_telemetry_record_block(
    uint64_t block_idx,
    float total_us,
    float jitter_us,
    float cap_us,
    float dsp_us,
    float vst_us,
    float mix_us,
    float ren_us,
    int32_t slowest_ch_id,
    float slowest_ch_us,
    uint32_t xruns_total
) {
    // Instant zero-overhead no-op when disabled!
    if (InterlockedCompareExchange(&g_tel.enabled, 0, 0) == 0) return;

    total_us      = plg_sanitize_f32(total_us);
    jitter_us     = plg_sanitize_f32(jitter_us);
    cap_us        = plg_sanitize_f32(cap_us);
    dsp_us        = plg_sanitize_f32(dsp_us);
    vst_us        = plg_sanitize_f32(vst_us);
    mix_us        = plg_sanitize_f32(mix_us);
    ren_us        = plg_sanitize_f32(ren_us);
    slowest_ch_us = plg_sanitize_f32(slowest_ch_us);

    uint32_t xrun_delta = (xruns_total >= g_tel.rt_prev_xruns)
        ? (xruns_total - g_tel.rt_prev_xruns)
        : 0u;
    g_tel.rt_prev_xruns = xruns_total;

    // 1. Update lock-free double-buffered 5-second audio window accumulator
    LONG b = InterlockedCompareExchange(&g_tel.active_bank, 0, 0) & 1;
    InterlockedIncrement(&g_tel.bank_busy[b]);
    TelAudioBank *bank = &g_tel.banks[b];

    uint32_t idx = bank->blocks_in_window & (TEL_WIN_SAMPLES_CAP - 1u);
    bank->totals[idx] = total_us;
    bank->blocks_in_window++;
    if (bank->sample_count < TEL_WIN_SAMPLES_CAP) {
        bank->sample_count++;
    }
    if (total_us  > bank->total_max_us) bank->total_max_us = total_us;
    if (cap_us    > bank->cap_max_us)   bank->cap_max_us   = cap_us;
    if (dsp_us    > bank->dsp_max_us)   bank->dsp_max_us   = dsp_us;
    if (vst_us    > bank->vst_max_us)   bank->vst_max_us   = vst_us;
    if (mix_us    > bank->mix_max_us)   bank->mix_max_us   = mix_us;
    if (ren_us    > bank->ren_max_us)   bank->ren_max_us   = ren_us;
    if (jitter_us > bank->jit_max_us)   bank->jit_max_us   = jitter_us;
    if (slowest_ch_us > bank->slowest_ch_max_us) {
        bank->slowest_ch_max_us = slowest_ch_us;
        bank->slowest_ch_id = slowest_ch_id;
    }
    bank->xruns_in_window += xrun_delta;
    bank->xruns_total = xruns_total;
    InterlockedDecrement(&g_tel.bank_busy[b]);

    // 2. Push audio spike to lock-free 64-slot SPSC ring if any threshold exceeded
    uint32_t reason_mask = 0;
    if (total_us > 2500.0f)  reason_mask |= (1u << 0);
    if (jitter_us > 3000.0f) reason_mask |= (1u << 2);
    if (xrun_delta > 0u)     reason_mask |= (1u << 3);
    if (dsp_us > 1500.0f)    reason_mask |= (1u << 4);
    if (vst_us > 1500.0f)    reason_mask |= (1u << 5);

    if (reason_mask != 0u) {
        LONG64 w = InterlockedCompareExchange64(&g_tel.spike_w, 0, 0);
        LONG64 r = InterlockedCompareExchange64(&g_tel.spike_r, 0, 0);
        if ((uint64_t)(w - r) < TEL_SPIKE_RING_CAP) {
            TelSpikeEvent *ev = &g_tel.spikes[(uint64_t)w & TEL_SPIKE_RING_MASK];
            ev->ts_ms         = tel_unix_ms_now();
            ev->block_idx     = block_idx;
            ev->reason_mask   = reason_mask;
            ev->xrun_delta    = xrun_delta;
            ev->total_us      = total_us;
            ev->jitter_us     = jitter_us;
            ev->cap_us        = cap_us;
            ev->dsp_us        = dsp_us;
            ev->vst_us        = vst_us;
            ev->mix_us        = mix_us;
            ev->ren_us        = ren_us;
            ev->slowest_ch_id = slowest_ch_id;
            ev->slowest_ch_us = slowest_ch_us;
            MemoryBarrier();
            InterlockedExchange64(&g_tel.spike_w, w + 1);
        }
    }
}

void giga_os_telemetry_tick(int32_t caps, int32_t rens, int32_t usb_mics, int32_t usb_sinks) {
    // Instant zero-overhead no-op when disabled!
    if (InterlockedCompareExchange(&g_tel.enabled, 0, 0) == 0) return;

    ULONGLONG now_tick = GetTickCount64();
    if (now_tick - g_tel.last_tick_ms < TEL_TICK_INTERVAL_MS) return;

    EnterCriticalSection(&g_tel_io_cs);
    if (InterlockedCompareExchange(&g_tel.enabled, 0, 0) == 0) {
        LeaveCriticalSection(&g_tel_io_cs);
        return;
    }

    now_tick = GetTickCount64();
    ULONGLONG dt_ms = now_tick - g_tel.last_tick_ms;
    if (dt_ms < TEL_TICK_INTERVAL_MS) {
        LeaveCriticalSection(&g_tel_io_cs);
        return;
    }
    g_tel.last_tick_ms = now_tick;
    g_tel.tick_count++;

    double dt_s = (double)dt_ms / 1000.0;
    if (dt_s < 0.1) dt_s = 0.1;
    uint64_t uptime_s = (uint64_t)((now_tick - g_tel.start_tick_ms) / 1000ULL);
    uint64_t now_ms = tel_unix_ms_now();

    // 1. Drain any pending audio spikes from lock-free SPSC ring
    tel_drain_spikes_locked(uptime_s);

    // 2. Atomically flip double-buffered audio window & compute exact p50/p95/p99/max
    LONG old_b = InterlockedCompareExchange(&g_tel.active_bank, 0, 0) & 1;
    LONG new_b = old_b ^ 1;
    memset(&g_tel.banks[new_b], 0, sizeof(g_tel.banks[new_b]));
    g_tel.banks[new_b].slowest_ch_id = -1;
    InterlockedExchange(&g_tel.active_bank, new_b);
    while (InterlockedCompareExchange(&g_tel.bank_busy[old_b], 0, 0) > 0) {
        Sleep(0);
    }

    TelAudioBank *win = &g_tel.banks[old_b];
    float p50 = 0.0f, p95 = 0.0f, p99 = 0.0f;
    if (win->sample_count > 0) {
        qsort(win->totals, win->sample_count, sizeof(float), tel_cmp_f32);
        p50 = tel_percentile(win->totals, win->sample_count, 0.50);
        p95 = tel_percentile(win->totals, win->sample_count, 0.95);
        p99 = tel_percentile(win->totals, win->sample_count, 0.99);
    }

    // 3. Sample process CPU, RAM, handles (and thread count on spikes or every 60s)
    uint64_t cur_cpu_100ns = 0;
    double cur_ws_mb = 0.0, cur_priv_mb = 0.0;
    uint32_t cur_handles = 0;
    tel_sample_process(&cur_cpu_100ns, &cur_ws_mb, &cur_priv_mb, &cur_handles);

    uint64_t d_cpu_100ns = (cur_cpu_100ns >= g_tel.prev_cpu_100ns)
        ? (cur_cpu_100ns - g_tel.prev_cpu_100ns)
        : 0ULL;
    double cpu_1core_pct = ((double)d_cpu_100ns / 1e7 / dt_s) * 100.0;
    double cpu_total_pct = cpu_1core_pct / (double)(g_tel.logical_cores ? g_tel.logical_cores : 1u);
    double ws_delta_mb   = cur_ws_mb - g_tel.prev_ws_mb;
    double priv_delta_mb = cur_priv_mb - g_tel.prev_priv_mb;
    int64_t handle_delta = (int64_t)cur_handles - (int64_t)g_tel.prev_handles;

    int proc_spike = (cpu_1core_pct > 10.0) || (ws_delta_mb > 15.0) ||
                     (priv_delta_mb > 15.0) || (handle_delta > 40);

    if (proc_spike || (g_tel.tick_count % 12u == 0u)) {
        g_tel.last_threads = tel_count_process_threads();
    }

    g_tel.prev_cpu_100ns = cur_cpu_100ns;
    g_tel.prev_ws_mb     = cur_ws_mb;
    g_tel.prev_priv_mb   = cur_priv_mb;
    g_tel.prev_handles   = cur_handles;

    // 4. Emit process anomaly spike if detected
    char line[1024];
    if (proc_spike) {
        char reasons[128];
        size_t rpos = 0;
        reasons[rpos++] = '[';
        int rcnt = 0;
        if (cpu_1core_pct > 10.0) {
            int n = snprintf(reasons + rpos, sizeof(reasons) - rpos - 2u, "%s\"cpu_spike\"", rcnt ? "," : "");
            if (n > 0) rpos += (size_t)n;
            rcnt++;
        }
        if (ws_delta_mb > 15.0 || priv_delta_mb > 15.0) {
            int n = snprintf(reasons + rpos, sizeof(reasons) - rpos - 2u, "%s\"ram_jump\"", rcnt ? "," : "");
            if (n > 0) rpos += (size_t)n;
            rcnt++;
        }
        if (handle_delta > 40) {
            int n = snprintf(reasons + rpos, sizeof(reasons) - rpos - 2u, "%s\"handle_jump\"", rcnt ? "," : "");
            if (n > 0) rpos += (size_t)n;
            rcnt++;
        }
        reasons[rpos++] = ']';
        reasons[rpos] = '\0';

        int n = snprintf(
            line, sizeof(line),
            "{\"type\":\"spike\",\"kind\":\"process\",\"ts_ms\":%llu,\"uptime_s\":%llu,"
            "\"reasons\":%s,\"cpu_1core_pct\":%.2f,\"cpu_total_pct\":%.3f,"
            "\"ws_mb\":%.2f,\"ws_delta_mb\":%.2f,\"private_mb\":%.2f,\"priv_delta_mb\":%.2f,"
            "\"handles\":%u,\"handle_delta\":%lld,\"ui_max_ms\":0.0,\"ui_visible\":false,"
            "\"top_threads\":[]}\n",
            (unsigned long long)now_ms,
            (unsigned long long)uptime_s,
            reasons,
            cpu_1core_pct,
            cpu_total_pct,
            cur_ws_mb,
            ws_delta_mb,
            cur_priv_mb,
            priv_delta_mb,
            (unsigned)cur_handles,
            (long long)handle_delta);
        if (n > 0 && (size_t)n < sizeof(line)) {
            tel_write_line(line, (size_t)n);
        }
    }

    // 5. Emit 5-second heartbeat sample (schema compatible with tools/analyze_telemetry.ps1)
    char slow_ch[32];
    if (win->slowest_ch_id >= 0) {
        snprintf(slow_ch, sizeof(slow_ch), "ch#%d", win->slowest_ch_id);
    } else {
        slow_ch[0] = '\0';
    }

    int n = snprintf(
        line, sizeof(line),
        "{\"type\":\"sample\",\"ts_ms\":%llu,\"uptime_s\":%llu,"
        "\"cpu_total_pct\":%.3f,\"cpu_1core_pct\":%.2f,"
        "\"ws_mb\":%.2f,\"private_mb\":%.2f,\"threads\":%u,\"handles\":%u,"
        "\"ui_vis\":false,\"ui_frames\":0,\"ui_avg_ms\":0.00,\"ui_max_ms\":0.00,"
        "\"aud_blocks\":%u,\"aud_p50_us\":%.1f,\"aud_p95_us\":%.1f,\"aud_p99_us\":%.1f,"
        "\"aud_max_us\":%.1f,\"lock_max_us\":0.0,\"cap_max_us\":%.1f,\"dsp_max_us\":%.1f,"
        "\"vst_max_us\":%.1f,\"mix_max_us\":%.1f,\"ren_max_us\":%.1f,\"jit_max_us\":%.1f,"
        "\"slow_ch\":\"%s\",\"slow_ch_us\":%.1f,\"xruns_win\":%u,\"xruns_tot\":%u,"
        "\"caps\":%d,\"rens\":%d,\"usb_mics\":%d,\"usb_sinks\":%d}\n",
        (unsigned long long)now_ms,
        (unsigned long long)uptime_s,
        cpu_total_pct,
        cpu_1core_pct,
        cur_ws_mb,
        cur_priv_mb,
        (unsigned)g_tel.last_threads,
        (unsigned)cur_handles,
        (unsigned)win->blocks_in_window,
        (double)p50,
        (double)p95,
        (double)p99,
        (double)win->total_max_us,
        (double)win->cap_max_us,
        (double)win->dsp_max_us,
        (double)win->vst_max_us,
        (double)win->mix_max_us,
        (double)win->ren_max_us,
        (double)win->jit_max_us,
        slow_ch,
        (double)win->slowest_ch_max_us,
        (unsigned)win->xruns_in_window,
        (unsigned)win->xruns_total,
        (int)caps,
        (int)rens,
        (int)usb_mics,
        (int)usb_sinks);
    if (n > 0 && (size_t)n < sizeof(line)) {
        tel_write_line(line, (size_t)n);
    }

    LeaveCriticalSection(&g_tel_io_cs);
}

void giga_os_telemetry_shutdown(void) {
    if (InterlockedCompareExchange(&g_tel.enabled, 0, 0) == 0) return;

    EnterCriticalSection(&g_tel_io_cs);
    if (InterlockedExchange(&g_tel.enabled, 0) == 0) {
        LeaveCriticalSection(&g_tel_io_cs);
        return;
    }

    uint64_t uptime_s = (uint64_t)((GetTickCount64() - g_tel.start_tick_ms) / 1000ULL);
    tel_drain_spikes_locked(uptime_s);

    char line[256];
    int n = snprintf(
        line, sizeof(line),
        "{\"type\":\"session_end\",\"ts_ms\":%llu,\"uptime_s\":%llu}\n",
        (unsigned long long)tel_unix_ms_now(),
        (unsigned long long)uptime_s);
    if (n > 0 && (size_t)n < sizeof(line)) {
        tel_write_line(line, (size_t)n);
    }

    if (g_tel.file_handle != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(g_tel.file_handle);
        CloseHandle(g_tel.file_handle);
        g_tel.file_handle = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_tel_io_cs);
}
