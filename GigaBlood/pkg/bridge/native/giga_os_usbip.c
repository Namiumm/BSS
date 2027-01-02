// Pure C11 USB/IP v1.1.1 + UAC1 Virtual Audio Server (usbip-win2 loopback 127.0.0.1:32450).
// Creates native Windows virtual USB Microphones (1-1..1-15, VID 0x1209 PID 0xB501..0xB50F)
// and virtual USB Playback Channel Sinks (1-16..1-30, VID 0x1209 PID 0xB601..0xB60F)
// served by a SINGLE shared MMCSS Pro Audio high-res min-heap ISO pacer (0.0% idle CPU!).
// Compiled directly into Giga.exe via Clang -std=c11 (ZERO C++, ZERO BssAudioEngine.dll!).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "giga_os_internal.h"

#include <ctype.h>
#include <malloc.h>
#include <xmmintrin.h>
#include <pmmintrin.h>
#include <wctype.h>
#include <stdio.h>
#include <stdlib.h>

// Lazy-loaded ws2_32.dll entrypoints (zero ws2_32.dll static import at process boot!)
typedef int    (WSAAPI *PFN_WSAStartup)(WORD, LPWSADATA);
typedef int    (WSAAPI *PFN_WSACleanup)(void);
typedef SOCKET (WSAAPI *PFN_socket)(int, int, int);
typedef int    (WSAAPI *PFN_setsockopt)(SOCKET, int, int, const char *, int);
typedef int    (WSAAPI *PFN_bind)(SOCKET, const struct sockaddr *, int);
typedef int    (WSAAPI *PFN_listen)(SOCKET, int);
typedef SOCKET (WSAAPI *PFN_accept)(SOCKET, struct sockaddr *, int *);
typedef int    (WSAAPI *PFN_recv)(SOCKET, char *, int, int);
typedef int    (WSAAPI *PFN_send)(SOCKET, const char *, int, int);
typedef int    (WSAAPI *PFN_closesocket)(SOCKET);
typedef int    (WSAAPI *PFN_shutdown)(SOCKET, int);

static PFN_WSAStartup  g_ws_WSAStartup  = NULL;
static PFN_WSACleanup  g_ws_WSACleanup  = NULL;
static PFN_socket      g_ws_socket      = NULL;
static PFN_setsockopt  g_ws_setsockopt  = NULL;
static PFN_bind        g_ws_bind        = NULL;
static PFN_listen      g_ws_listen      = NULL;
static PFN_accept      g_ws_accept      = NULL;
static PFN_recv        g_ws_recv        = NULL;
static PFN_send        g_ws_send        = NULL;
static PFN_closesocket g_ws_closesocket = NULL;
static PFN_shutdown    g_ws_shutdown    = NULL;
static volatile LONG   g_ws_init        = 0;

static int ensure_ws2_procs(void) {
    if (InterlockedCompareExchange(&g_ws_init, 0, 0) == 2) return g_ws_socket != NULL;
    if (InterlockedCompareExchange(&g_ws_init, 1, 0) == 0) {
        HMODULE h = LoadLibraryW(L"ws2_32.dll");
        if (h) {
            g_ws_WSAStartup  = (PFN_WSAStartup)GetProcAddress(h, "WSAStartup");
            g_ws_WSACleanup  = (PFN_WSACleanup)GetProcAddress(h, "WSACleanup");
            g_ws_socket      = (PFN_socket)GetProcAddress(h, "socket");
            g_ws_setsockopt  = (PFN_setsockopt)GetProcAddress(h, "setsockopt");
            g_ws_bind        = (PFN_bind)GetProcAddress(h, "bind");
            g_ws_listen      = (PFN_listen)GetProcAddress(h, "listen");
            g_ws_accept      = (PFN_accept)GetProcAddress(h, "accept");
            g_ws_recv        = (PFN_recv)GetProcAddress(h, "recv");
            g_ws_send        = (PFN_send)GetProcAddress(h, "send");
            g_ws_closesocket = (PFN_closesocket)GetProcAddress(h, "closesocket");
            g_ws_shutdown    = (PFN_shutdown)GetProcAddress(h, "shutdown");
        }
        InterlockedExchange(&g_ws_init, 2);
    } else {
        while (InterlockedCompareExchange(&g_ws_init, 2, 2) != 2) Sleep(0);
    }
    return g_ws_WSAStartup && g_ws_socket && g_ws_bind && g_ws_listen && g_ws_accept && g_ws_recv && g_ws_send && g_ws_closesocket;
}

#define WSAStartup  g_ws_WSAStartup
#define WSACleanup  g_ws_WSACleanup
#define socket      g_ws_socket
#define setsockopt  g_ws_setsockopt
#define bind        g_ws_bind
#define listen      g_ws_listen
#define accept      g_ws_accept
#define recv        g_ws_recv
#define send        g_ws_send
#define closesocket g_ws_closesocket
#define shutdown    g_ws_shutdown
#define htons(x)    be16((uint16_t)(x))
#define htonl(x)    be32((uint32_t)(x))
#define AvSetMmThreadCharacteristicsW(t, i) giga_avrt_enter((t), (i))
#define AvRevertMmThreadCharacteristics(h)  giga_avrt_leave((h))

#define USBIP_PORT            32450
#define USBIP_MAX_SLOTS       30
#define USBIP_MAX_CTRL        65536u
#define USBIP_MAX_ISO_BUF     65536u
#define USBIP_MAX_ISO_PKTS    256u
#define USBIP_MAX_ISO_PKT_LEN 1024u
#define USBIP_PACER_CAP       256
#define USBIP_SINK_Q_CAP      4096u
#define USBIP_MAX_TRACKED_TH  128

static inline uint16_t be16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static inline uint32_t be32(uint32_t v) {
    return ((v & 0x000000FFu) << 24) | ((v & 0x0000FF00u) << 8) |
           ((v & 0x00FF0000u) >> 8)  | ((v & 0xFF000000u) >> 24);
}

static inline void sink_q_append(float *q, uint64_t *q_frames, uint64_t cap, const float *src, uint64_t n) {
    if (!q || !q_frames || !src || n == 0) return;
    uint64_t space = (cap > *q_frames) ? (cap - *q_frames) : 0u;
    if (n > space) n = space;
    if (n > 0) {
        memcpy(q + (*q_frames) * 2u, src, (size_t)n * 2u * sizeof(float));
        *q_frames += n;
    }
}

static inline void sink_q_consume(float *q, uint64_t *q_frames, uint64_t n) {
    if (!q || !q_frames || n == 0 || *q_frames == 0) return;
    if (n >= *q_frames) {
        *q_frames = 0;
    } else {
        uint64_t rem = *q_frames - n;
        memmove(q, q + n * 2u, (size_t)rem * 2u * sizeof(float));
        *q_frames = rem;
    }
}

static int sock_recv_all(SOCKET s, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    while (n > 0) {
        int chunk = (n > 65536u) ? 65536 : (int)n;
        int r = recv(s, (char *)p, chunk, 0);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static int sock_send_all(SOCKET s, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n > 0) {
        int chunk = (n > 65536u) ? 65536 : (int)n;
        int r = send(s, (const char *)p, chunk, 0);
        if (r <= 0) return 0;
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static size_t make_usb_str_desc(const wchar_t *s, uint8_t *out, size_t cap) {
    size_t chars = s ? wcslen(s) : 0;
    if (chars > 60) chars = 60;
    size_t sz = 2 + chars * 2;
    if (sz > cap) return 0;
    out[0] = (uint8_t)sz;
    out[1] = 0x03;
    for (size_t i = 0; i < chars; i++) {
        uint16_t c = (uint16_t)s[i];
        out[2 + i * 2] = (uint8_t)(c & 0xFF);
        out[2 + i * 2 + 1] = (uint8_t)(c >> 8);
    }
    return sz;
}

static int stristr_hit(const char *hay, const char *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

static int wcsistr_hit_u(const wchar_t *hay, const wchar_t *needle) {
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = wcslen(needle);
    for (const wchar_t *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] && towupper(p[i]) == towupper(needle[i])) i++;
        if (i == nlen) return 1;
    }
    return 0;
}

typedef struct {
    uint32_t offset;
    uint32_t length;
    uint32_t actual;
    int32_t  status;
} UsbIsoPkt;

typedef struct {
    SOCKET           sock;
    CRITICAL_SECTION send_cs;
    volatile LONG    alive;
    volatile LONG    ref_count;
} UsbConn;

static UsbConn *usb_conn_create(SOCKET s) {
    UsbConn *c = (UsbConn *)calloc(1, sizeof(UsbConn));
    if (!c) return NULL;
    c->sock = s;
    InitializeCriticalSection(&c->send_cs);
    c->alive = 1;
    c->ref_count = 1;
    return c;
}
static void usb_conn_addref(UsbConn *c) { if (c) InterlockedIncrement(&c->ref_count); }
static void usb_conn_release(UsbConn *c) {
    if (!c) return;
    if (InterlockedDecrement(&c->ref_count) == 0) {
        DeleteCriticalSection(&c->send_cs);
        free(c);
    }
}

typedef struct {
    int              in_use;
    int              cs_inited;
    int32_t          id;             // mix_id when !is_sink, ch_id when is_sink
    int32_t          slot_num;       // 1..15 mics, 16..30 playback sinks
    int              is_sink;
    char             bus_id[16];
    uint16_t         vid;
    uint16_t         pid;
    CRITICAL_SECTION meta_cs;
    wchar_t          display_name[128];
    wchar_t          endpoint_id[BSS_MAX_ID_STR];

    uint8_t          dev_desc[18];
    uint8_t          cfg_desc[128];
    size_t           cfg_desc_len;
    uint8_t          str0[4];
    uint8_t          str1[128]; size_t str1_len;
    uint8_t          str2[128]; size_t str2_len;
    uint8_t          str3[128]; size_t str3_len;

    // Heap-allocated once per slot and kept alive until giga_os_usb_stop (after all threads join -> ZERO UAF!)
    GigaRing        *ring;
    float           *sink_q;         // USBIP_SINK_Q_CAP * 2 floats
    float           *sink_raw_tmp;   // 2048 * 2 floats
    float           *sink_rs_tmp;    // USBIP_SINK_Q_CAP * 2 floats
    uint64_t         sink_q_frames;

    GigaResampler    rs_mic;
    GigaResampler    rs_sink;
    int              sink_primed;
    int              sink_fade_in;
    int              sink_drift_active;
    int              mic_primed;
    int              mic_fade_in;

    volatile LONG    sink_reset_pending;
    volatile LONG    mic_reset_pending;
    volatile LONG    config_val;
    volatile LONG    alt1;
    volatile LONG    usb_mute;
    volatile LONG    usb_vol;
    volatile LONG    active;
    volatile LONG    attached;
    volatile LONG    attach_in_flight;
    volatile LONG64  last_iso_out_ms;
    SOCKET           client_sock;
} UsbSlot;

typedef struct {
    UsbConn   *conn;
    UsbSlot   *slot;
    uint32_t   seq;
    uint32_t   start_frame;
    uint32_t   num_pkts;
    uint32_t   total_bytes;
    int        is_out;
    int64_t    complete_tick;
    UsbIsoPkt  pkts_inline[32];
    UsbIsoPkt *pkts_ext; // allocated only when num_pkts > 32
} PacerUrb;

static inline UsbIsoPkt *urb_pkts(PacerUrb *u) {
    return u->pkts_ext ? u->pkts_ext : u->pkts_inline;
}

static inline void urb_free_resources(PacerUrb *u) {
    if (u->pkts_ext) { free(u->pkts_ext); u->pkts_ext = NULL; }
    if (u->conn) { usb_conn_release(u->conn); u->conn = NULL; }
}

static CRITICAL_SECTION g_usb_cs;
static CRITICAL_SECTION g_attach_cs;
static CRITICAL_SECTION g_pacer_cs;
static CRITICAL_SECTION g_threads_cs;
static int              g_usb_cs_init = 0;
static UsbSlot          g_slots[USBIP_MAX_SLOTS];
static PacerUrb         g_pacer_heap[USBIP_PACER_CAP];
static int              g_pacer_len = 0;
static HANDLE           g_pacer_wake = NULL;
static HANDLE           g_pacer_thread = NULL;
static HANDLE           g_accept_thread = NULL;
static HANDLE           g_tracked_threads[USBIP_MAX_TRACKED_TH];
static int              g_tracked_th_cnt = 0;
static SOCKET           g_listen_sock = INVALID_SOCKET;
static volatile LONG    g_usb_running = 0;
static volatile LONG    g_usb_stop = 0;
static int32_t          g_usb_engine_sr = 48000;
static wchar_t          g_usbip_exe[MAX_PATH] = {0};
static wchar_t          g_saved_def_mic[BSS_MAX_ID_STR] = {0};
static wchar_t          g_saved_def_ren[BSS_MAX_ID_STR] = {0};

static void ensure_usb_cs(void) {
    if (!g_usb_cs_init) {
        InitializeCriticalSection(&g_usb_cs);
        InitializeCriticalSection(&g_attach_cs);
        InitializeCriticalSection(&g_pacer_cs);
        InitializeCriticalSection(&g_threads_cs);
        g_usb_cs_init = 1;
    }
}

static void reap_finished_threads_locked(void) {
    for (int i = g_tracked_th_cnt - 1; i >= 0; i--) {
        if (WaitForSingleObject(g_tracked_threads[i], 0) == WAIT_OBJECT_0) {
            CloseHandle(g_tracked_threads[i]);
            g_tracked_threads[i] = g_tracked_threads[--g_tracked_th_cnt];
        }
    }
}

static int spawn_tracked_thread(LPTHREAD_START_ROUTINE fn, LPVOID arg) {
    EnterCriticalSection(&g_threads_cs);
    reap_finished_threads_locked();
    if (InterlockedCompareExchange(&g_usb_stop, 0, 0) != 0) {
        LeaveCriticalSection(&g_threads_cs);
        return 0;
    }
    HANDLE th = CreateThread(NULL, 0, fn, arg, 0, NULL);
    if (!th) {
        LeaveCriticalSection(&g_threads_cs);
        return 0;
    }
    if (g_tracked_th_cnt < USBIP_MAX_TRACKED_TH) {
        g_tracked_threads[g_tracked_th_cnt++] = th;
    } else {
        CloseHandle(th);
    }
    LeaveCriticalSection(&g_threads_cs);
    return 1;
}

static void join_all_tracked_threads(void) {
    HANDLE copy[USBIP_MAX_TRACKED_TH];
    int cnt = 0;
    EnterCriticalSection(&g_threads_cs);
    for (int i = 0; i < g_tracked_th_cnt; i++) copy[cnt++] = g_tracked_threads[i];
    g_tracked_th_cnt = 0;
    LeaveCriticalSection(&g_threads_cs);

    for (int i = 0; i < cnt; i++) {
        WaitForSingleObject(copy[i], 3000);
        CloseHandle(copy[i]);
    }
}

static int file_exists_w(const wchar_t *p) {
    DWORD a = GetFileAttributesW(p);
    return (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY));
}

static int locate_usbip_exe(wchar_t *out, size_t cap) {
    // 1. App-bundled usbip.exe (<exe_dir>\usbip.exe and <exe_dir>\usbip\usbip.exe)
    wchar_t self[MAX_PATH] = {0};
    if (GetModuleFileNameW(NULL, self, MAX_PATH) > 0) {
        wchar_t *slash = wcsrchr(self, L'\\');
        if (slash) {
            *slash = L'\0';
            wchar_t sib[MAX_PATH];
            _snwprintf(sib, MAX_PATH, L"%ls\\usbip.exe", self);
            sib[MAX_PATH - 1] = L'\0';
            if (file_exists_w(sib)) {
                wcsncpy(out, sib, cap - 1);
                out[cap - 1] = L'\0';
                return 1;
            }
            _snwprintf(sib, MAX_PATH, L"%ls\\usbip\\usbip.exe", self);
            sib[MAX_PATH - 1] = L'\0';
            if (file_exists_w(sib)) {
                wcsncpy(out, sib, cap - 1);
                out[cap - 1] = L'\0';
                return 1;
            }
        }
    }
    const wchar_t *cands[] = {
        L"C:\\Program Files\\Giga\\usbip.exe",
        L"C:\\Program Files\\Giga\\usbip\\usbip.exe",
        L"C:\\Program Files\\Bettter Sound System\\usbip.exe",
        L"C:\\Program Files\\Bettter Sound System\\usbip\\usbip.exe",
        L"C:\\Program Files\\usbip-win2\\usbip.exe",
        L"C:\\Program Files (x86)\\usbip-win2\\usbip.exe",
        L"C:\\Program Files\\USBip\\usbip.exe",
        L"C:\\Program Files (x86)\\USBip\\usbip.exe",
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (file_exists_w(cands[i])) {
            wcsncpy(out, cands[i], cap - 1);
            out[cap - 1] = L'\0';
            return 1;
        }
    }
    DWORD n = SearchPathW(NULL, L"usbip.exe", NULL, (DWORD)cap, out, NULL);
    return n > 0 && n < cap;
}

static uint32_t run_hidden_cmd_out(
    const wchar_t *cmd, DWORD timeout_ms,
    char *out_buf, size_t out_cap
) {
    if (out_buf && out_cap > 0) out_buf[0] = '\0';
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE h_read = NULL, h_write = NULL;
    if (!CreatePipe(&h_read, &h_write, &sa, 0)) return 1u;
    SetHandleInformation(h_read, HANDLE_FLAG_INHERIT, 0);

    wchar_t buf[1024];
    wcsncpy(buf, cmd, 1023);
    buf[1023] = L'\0';

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdOutput = h_write;
    si.hStdError = h_write;

    BOOL ok = CreateProcessW(NULL, buf, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(h_write);

    uint32_t ec = 1u;
    size_t out_len = 0;
    if (ok) {
        char tmp[1024];
        DWORD start_ms = GetTickCount();
        for (;;) {
            DWORD avail = 0;
            if (PeekNamedPipe(h_read, NULL, 0, NULL, &avail, NULL) && avail > 0) {
                DWORD got = 0;
                if (ReadFile(h_read, tmp, sizeof(tmp), &got, NULL) && got > 0) {
                    if (out_buf && out_cap > 1 && out_len + 1 < out_cap) {
                        size_t copy = got;
                        if (out_len + copy >= out_cap) copy = out_cap - 1 - out_len;
                        memcpy(out_buf + out_len, tmp, copy);
                        out_len += copy;
                        out_buf[out_len] = '\0';
                    }
                }
            } else {
                if (WaitForSingleObject(pi.hProcess, 15) == WAIT_OBJECT_0) {
                    DWORD got = 0;
                    while (ReadFile(h_read, tmp, sizeof(tmp), &got, NULL) && got > 0) {
                        if (out_buf && out_cap > 1 && out_len + 1 < out_cap) {
                            size_t copy = got;
                            if (out_len + copy >= out_cap) copy = out_cap - 1 - out_len;
                            memcpy(out_buf + out_len, tmp, copy);
                            out_len += copy;
                            out_buf[out_len] = '\0';
                        }
                    }
                    break;
                }
                if (GetTickCount() - start_ms > timeout_ms) {
                    TerminateProcess(pi.hProcess, 1);
                    break;
                }
            }
        }
        DWORD exit_code = 1;
        if (GetExitCodeProcess(pi.hProcess, &exit_code)) ec = (uint32_t)exit_code;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(h_read);
    return ec;
}

int32_t giga_os_usb_driver_available(void) {
    wchar_t exe[MAX_PATH] = {0};
    if (!locate_usbip_exe(exe, MAX_PATH)) return 0;
    wchar_t cmd[512];
    _snwprintf(cmd, 512, L"\"%ls\" port", exe);
    cmd[511] = L'\0';
    char out[4096];
    uint32_t ec = run_hidden_cmd_out(cmd, 2500, out, sizeof(out));
    if (ec != 0) return 0;
    if (stristr_hit(out, "error") || stristr_hit(out, "failed")) return 0;
    return 1;
}

// =========================================================================
// BSS-Only USB/IP Port Detachment (NEVER detaches non-BSS USB/IP devices!)
// =========================================================================
static void detach_stale_bss_ports(const wchar_t *usbip_exe) {
    if (!usbip_exe || !usbip_exe[0]) return;
    wchar_t cmd[512];
    _snwprintf(cmd, 512, L"\"%ls\" port", usbip_exe);
    cmd[511] = L'\0';
    char listing[16384];
    run_hidden_cmd_out(cmd, 2500, listing, sizeof(listing));

    int cur_port = -1;
    int detached_any = 0;
    const char *p = listing;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[512];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        p = nl ? (nl + 1) : (p + strlen(p));

        if (strncmp(line, "Port ", 5) == 0) {
            cur_port = atoi(line + 5);
        } else if (cur_port >= 0 && strstr(line, "127.0.0.1:32450/") != NULL) {
            wchar_t dcmd[512];
            _snwprintf(dcmd, 512, L"\"%ls\" detach -p %d", usbip_exe, cur_port);
            dcmd[511] = L'\0';
            run_hidden_cmd_out(dcmd, 2500, NULL, 0);
            detached_any = 1;
            cur_port = -1;
        }
    }
    if (detached_any) {
        Sleep(300);
    }
}

static int find_attached_port_for_bus_id(const wchar_t *usbip_exe, const char *bus_id) {
    if (!usbip_exe || !usbip_exe[0] || !bus_id || !bus_id[0]) return -1;
    wchar_t cmd[512];
    _snwprintf(cmd, 512, L"\"%ls\" port", usbip_exe);
    cmd[511] = L'\0';
    char listing[16384];
    run_hidden_cmd_out(cmd, 2500, listing, sizeof(listing));

    char needle[64];
    snprintf(needle, sizeof(needle), "127.0.0.1:32450/%s", bus_id);
    size_t nlen = strlen(needle);

    int cur_port = -1;
    const char *p = listing;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char line[512];
        if (len >= sizeof(line)) len = sizeof(line) - 1;
        memcpy(line, p, len);
        line[len] = '\0';
        p = nl ? (nl + 1) : (p + strlen(p));

        if (strncmp(line, "Port ", 5) == 0) {
            cur_port = atoi(line + 5);
        } else if (cur_port >= 0) {
            const char *hit = strstr(line, needle);
            if (hit) {
                // Exact busId boundary check so "1-1" NEVER matches "1-16" or "1-10"!
                unsigned char after = (unsigned char)hit[nlen];
                if (after == '\0' || !isdigit(after)) {
                    return cur_port;
                }
            }
        }
    }
    return -1;
}

static void build_slot_descriptors(UsbSlot *sl) {
    const uint8_t dev[18] = {
        18, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, 64,
        (uint8_t)(sl->vid & 0xFF), (uint8_t)(sl->vid >> 8),
        (uint8_t)(sl->pid & 0xFF), (uint8_t)(sl->pid >> 8),
        0x00, 0x01, 1, 2, 3, 1
    };
    memcpy(sl->dev_desc, dev, 18);

    if (!sl->is_sink) {
        static const uint8_t mic_cfg[] = {
            9, 0x02, 0, 0, 2, 1, 0, 0x80, 50,
            9, 0x04, 0, 0, 0, 0x01, 0x01, 0x00, 0,
            9, 0x24, 0x01, 0x00, 0x01, 40, 0, 1, 1,
            12, 0x24, 0x02, 1, 0x01, 0x02, 0, 2, 0x03, 0x00, 0, 0,
            10, 0x24, 0x06, 2, 1, 1, 0x03, 0x00, 0x00, 0,
            9, 0x24, 0x03, 3, 0x01, 0x01, 0, 2, 0,
            9, 0x04, 1, 0, 0, 0x01, 0x02, 0x00, 0,
            9, 0x04, 1, 1, 1, 0x01, 0x02, 0x00, 0,
            7, 0x24, 0x01, 3, 1, 0x01, 0x00,
            11, 0x24, 0x02, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 0x05, 0x81, 0x0D, 0xC0, 0x00, 1, 0, 0,
            7, 0x25, 0x01, 0, 0, 0, 0
        };
        sl->cfg_desc_len = sizeof(mic_cfg);
        memcpy(sl->cfg_desc, mic_cfg, sl->cfg_desc_len);
    } else {
        static const uint8_t sink_cfg[] = {
            9, 0x02, 0, 0, 2, 1, 0, 0x80, 50,
            9, 0x04, 0, 0, 0, 0x01, 0x01, 0x00, 0,
            9, 0x24, 0x01, 0x00, 0x01, 40, 0, 1, 1,
            12, 0x24, 0x02, 1, 0x01, 0x01, 0, 2, 0x03, 0x00, 0, 0,
            10, 0x24, 0x06, 2, 1, 1, 0x03, 0x00, 0x00, 0,
            9, 0x24, 0x03, 3, 0x01, 0x03, 0, 2, 0,
            9, 0x04, 1, 0, 0, 0x01, 0x02, 0x00, 0,
            9, 0x04, 1, 1, 1, 0x01, 0x02, 0x00, 0,
            7, 0x24, 0x01, 1, 1, 0x01, 0x00,
            11, 0x24, 0x02, 1, 2, 2, 16, 1, 0x80, 0xBB, 0x00,
            9, 0x05, 0x01, 0x09, 0xC0, 0x00, 1, 0, 0,
            7, 0x25, 0x01, 0, 0, 0, 0
        };
        sl->cfg_desc_len = sizeof(sink_cfg);
        memcpy(sl->cfg_desc, sink_cfg, sl->cfg_desc_len);
    }
    sl->cfg_desc[2] = (uint8_t)(sl->cfg_desc_len & 0xFF);
    sl->cfg_desc[3] = (uint8_t)(sl->cfg_desc_len >> 8);
    sl->str0[0] = 4; sl->str0[1] = 0x03; sl->str0[2] = 0x09; sl->str0[3] = 0x04;
    sl->str1_len = make_usb_str_desc(L"BSS Virtual Audio", sl->str1, sizeof(sl->str1));
    sl->str2_len = make_usb_str_desc(L"BSS Virtual Audio", sl->str2, sizeof(sl->str2));
    wchar_t ser[32];
    _snwprintf(ser, 32, sl->is_sink ? L"BSS-CH-%04d" : L"BSS-MIC-%04d", sl->id);
    ser[31] = L'\0';
    sl->str3_len = make_usb_str_desc(ser, sl->str3, sizeof(sl->str3));
}

static int send_ret_submit(
    UsbConn *conn, uint32_t seq, int32_t status, uint32_t actual_len,
    int is_iso, uint32_t start_frame,
    const uint8_t *payload, size_t payload_len,
    const UsbIsoPkt *pkts, size_t pkt_cnt,
    uint8_t *frame_buf, size_t frame_cap
) {
    if (payload_len > USBIP_MAX_ISO_BUF || pkt_cnt > USBIP_MAX_ISO_PKTS) return 0;
    size_t need = 48u + payload_len + pkt_cnt * 16u;
    if (need > frame_cap) return 0;
    memset(frame_buf, 0, 48u);
    uint32_t b;
    b = be32(0x00000003u); memcpy(frame_buf + 0, &b, 4);
    b = be32(seq);         memcpy(frame_buf + 4, &b, 4);
    b = be32((uint32_t)status); memcpy(frame_buf + 20, &b, 4);
    b = be32(actual_len);  memcpy(frame_buf + 24, &b, 4);
    b = be32(is_iso ? start_frame : 0u); memcpy(frame_buf + 28, &b, 4);
    b = be32(is_iso ? (uint32_t)pkt_cnt : 0xFFFFFFFFu); memcpy(frame_buf + 32, &b, 4);
    if (payload && payload_len > 0) memcpy(frame_buf + 48u, payload, payload_len);
    size_t off = 48u + payload_len;
    for (size_t i = 0; i < pkt_cnt; i++) {
        b = be32(pkts[i].offset);           memcpy(frame_buf + off, &b, 4);
        b = be32(pkts[i].length);           memcpy(frame_buf + off + 4, &b, 4);
        b = be32(pkts[i].actual);           memcpy(frame_buf + off + 8, &b, 4);
        b = be32((uint32_t)pkts[i].status); memcpy(frame_buf + off + 12, &b, 4);
        off += 16u;
    }
    EnterCriticalSection(&conn->send_cs);
    int ok = 0;
    if (InterlockedCompareExchange(&conn->alive, 0, 0) != 0) {
        ok = sock_send_all(conn->sock, frame_buf, need);
        if (!ok) {
            InterlockedExchange(&conn->alive, 0);
            shutdown(conn->sock, SD_BOTH);
        }
    }
    LeaveCriticalSection(&conn->send_cs);
    return ok;
}

// =========================================================================
// Single Shared MMCSS High-Res Min-Heap ISO Pacer (0.0% Idle CPU!)
// =========================================================================
static void pacer_heap_reheapify_locked(void) {
    for (int k = g_pacer_len / 2 - 1; k >= 0; k--) {
        int j = k;
        for (;;) {
            int l = 2 * j + 1, r = 2 * j + 2, best = j;
            if (l < g_pacer_len && g_pacer_heap[l].complete_tick < g_pacer_heap[best].complete_tick) best = l;
            if (r < g_pacer_len && g_pacer_heap[r].complete_tick < g_pacer_heap[best].complete_tick) best = r;
            if (best == j) break;
            PacerUrb t = g_pacer_heap[j]; g_pacer_heap[j] = g_pacer_heap[best]; g_pacer_heap[best] = t;
            j = best;
        }
    }
}

static void pacer_heap_push_locked(PacerUrb *u) {
    if (g_pacer_len >= USBIP_PACER_CAP) {
        urb_free_resources(u);
        return;
    }
    int i = g_pacer_len++;
    g_pacer_heap[i] = *u;
    while (i > 0) {
        int p = (i - 1) / 2;
        if (g_pacer_heap[p].complete_tick <= g_pacer_heap[i].complete_tick) break;
        PacerUrb tmp = g_pacer_heap[p]; g_pacer_heap[p] = g_pacer_heap[i]; g_pacer_heap[i] = tmp;
        i = p;
    }
}

static PacerUrb pacer_heap_pop_locked(void) {
    PacerUrb top = g_pacer_heap[0];
    g_pacer_len--;
    if (g_pacer_len > 0) {
        g_pacer_heap[0] = g_pacer_heap[g_pacer_len];
        int i = 0;
        for (;;) {
            int l = 2 * i + 1, r = 2 * i + 2, best = i;
            if (l < g_pacer_len && g_pacer_heap[l].complete_tick < g_pacer_heap[best].complete_tick) best = l;
            if (r < g_pacer_len && g_pacer_heap[r].complete_tick < g_pacer_heap[best].complete_tick) best = r;
            if (best == i) break;
            PacerUrb tmp = g_pacer_heap[i]; g_pacer_heap[i] = g_pacer_heap[best]; g_pacer_heap[best] = tmp;
            i = best;
        }
    }
    return top;
}

static void slot_read_pcm16(UsbSlot *sl, uint8_t *out, uint32_t bytes, float *fbuf, uint64_t fbuf_frames) {
    memset(out, 0, bytes);
    if (!sl || !sl->ring) return;
    if (InterlockedExchange(&sl->mic_reset_pending, 0) != 0) {
        giga_ring_clear_consumer(sl->ring);
        sl->mic_primed = 0;
        sl->mic_fade_in = 1;
    }
    uint64_t frames = bytes / 4u;
    if (frames == 0 || frames > fbuf_frames) return;
    if (InterlockedCompareExchange(&sl->usb_mute, 0, 0) != 0) {
        giga_ring_discard(sl->ring, frames);
        return;
    }

    uint64_t avail = giga_ring_avail_read(sl->ring);
    if (avail == 0) {
        sl->mic_primed = 0;
        sl->mic_fade_in = 1;
        return;
    }

    // Prime cushion (URB size + 8 ms = 864 frames for 10 ms ISO IN URBs) so virtual USB mics
    // (Discord Mix / Stream Mic) never partial-underrun-chop on startup or 2ms/10ms phase jitter!
    uint64_t mic_min_prime = frames + 384u;
    if (!sl->mic_primed) {
        if (avail < mic_min_prime) return;
        sl->mic_primed = 1;
        sl->mic_fade_in = 1;
    }

    // Excess latency trim (>2800 frames -> 960 frames) with smooth 64-sample overlap crossfade!
    float fade_tail[64 * 2];
    uint64_t crossfade_len = 0;
    if (avail > 2800u) {
        uint64_t excess = avail - 960u;
        crossfade_len = (excess < 64u) ? excess : 64u;
        if (crossfade_len > 0) {
            giga_ring_read(sl->ring, fade_tail, crossfade_len);
            if (excess > crossfade_len) giga_ring_discard(sl->ring, excess - crossfade_len);
        }
    }

    uint64_t got = giga_ring_read(sl->ring, fbuf, frames);
    if (got == 0) {
        sl->mic_fade_in = 1;
        return;
    }
    if (crossfade_len > 0) {
        uint64_t n = (crossfade_len < got) ? crossfade_len : got;
        for (uint64_t i = 0; i < n; i++) {
            float alpha = (float)i / (float)n;
            fbuf[i * 2u]      = fade_tail[i * 2u]      * (1.0f - alpha) + fbuf[i * 2u]      * alpha;
            fbuf[i * 2u + 1u] = fade_tail[i * 2u + 1u] * (1.0f - alpha) + fbuf[i * 2u + 1u] * alpha;
        }
    }
    if (sl->mic_fade_in) {
        uint64_t fade = (got < 48u) ? got : 48u;
        for (uint64_t i = 0; i < fade; i++) {
            float g = (float)i / (float)fade;
            fbuf[i * 2u] *= g;
            fbuf[i * 2u + 1u] *= g;
        }
        sl->mic_fade_in = 0;
    }
    if (got < frames) {
        // Smooth 48-sample fade-out on partial underrun + re-prime cleanly
        uint64_t fade = (got < 48u) ? got : 48u;
        for (uint64_t i = 0; i < fade; i++) {
            uint64_t idx = got - fade + i;
            float g = 1.0f - (float)i / (float)fade;
            fbuf[idx * 2u] *= g;
            fbuf[idx * 2u + 1u] *= g;
        }
        sl->mic_primed = 0;
        sl->mic_fade_in = 1;
    }

    int16_t *dst = (int16_t *)out;
    for (uint64_t i = 0; i < got * 2u; i++) {
        float s = giga_clamp_f32(fbuf[i], -1.0f, 1.0f);
        dst[i] = (int16_t)lrintf(s * 32767.0f);
    }
}

static DWORD WINAPI pacer_thread_fn(LPVOID param) {
    (void)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    DWORD tidx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &tidx);
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(NULL, FALSE, NULL);
    LARGE_INTEGER qpf;
    QueryPerformanceFrequency(&qpf);
    int64_t tol = qpf.QuadPart / 20000;
    if (tol < 1) tol = 1;

    uint8_t *pcm_buf   = (uint8_t *)malloc(USBIP_MAX_ISO_BUF);
    float   *f_buf     = (float *)malloc((USBIP_MAX_ISO_BUF / 4u) * 2u * sizeof(float));
    size_t   frame_cap = 48u + USBIP_MAX_ISO_BUF + USBIP_MAX_ISO_PKTS * 16u;
    uint8_t *frame_buf = (uint8_t *)malloc(frame_cap);
    HANDLE hs[2] = { g_pacer_wake, timer };

    if (pcm_buf && f_buf && frame_buf) {
        while (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
            PacerUrb due;
            int has_due = 0;
            int64_t wait_100ns = -1;

            EnterCriticalSection(&g_pacer_cs);
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            while (g_pacer_len > 0) {
                if (!g_pacer_heap[0].conn || InterlockedCompareExchange(&g_pacer_heap[0].conn->alive, 0, 0) == 0) {
                    PacerUrb dead = pacer_heap_pop_locked();
                    urb_free_resources(&dead);
                    continue;
                }
                int64_t rem = g_pacer_heap[0].complete_tick - now.QuadPart;
                if (rem <= tol) {
                    due = pacer_heap_pop_locked();
                    has_due = 1;
                    break;
                }
                wait_100ns = (int64_t)((double)rem * 1e7 / (double)qpf.QuadPart);
                break;
            }
            LeaveCriticalSection(&g_pacer_cs);

            if (has_due) {
                if (InterlockedCompareExchange(&due.conn->alive, 0, 0) != 0 &&
                    due.total_bytes <= USBIP_MAX_ISO_BUF && due.num_pkts <= USBIP_MAX_ISO_PKTS) {
                    UsbIsoPkt *pkts = urb_pkts(&due);
                    uint32_t rem = due.total_bytes;
                    for (uint32_t i = 0; i < due.num_pkts; i++) {
                        pkts[i].status = 0;
                        pkts[i].actual = (pkts[i].length < rem) ? pkts[i].length : rem;
                        rem -= pkts[i].actual;
                    }
                    if (due.is_out) {
                        send_ret_submit(due.conn, due.seq, 0, due.total_bytes, 1, due.start_frame,
                                        NULL, 0, pkts, due.num_pkts, frame_buf, frame_cap);
                    } else {
                        slot_read_pcm16(due.slot, pcm_buf, due.total_bytes, f_buf, USBIP_MAX_ISO_BUF / 4u);
                        send_ret_submit(due.conn, due.seq, 0, due.total_bytes, 1, due.start_frame,
                                        pcm_buf, due.total_bytes, pkts, due.num_pkts, frame_buf, frame_cap);
                    }
                }
                urb_free_resources(&due);
                continue;
            }

            if (wait_100ns < 0) {
                WaitForSingleObject(g_pacer_wake, 250);
            } else if (timer && wait_100ns > 500) {
                LARGE_INTEGER d;
                d.QuadPart = -(wait_100ns > 1500000 ? 1500000 : wait_100ns);
                SetWaitableTimer(timer, &d, 0, NULL, NULL, FALSE);
                WaitForMultipleObjects(2, hs, FALSE, 150);
            } else {
                SwitchToThread();
            }
        }
    }

    EnterCriticalSection(&g_pacer_cs);
    while (g_pacer_len > 0) {
        PacerUrb u = pacer_heap_pop_locked();
        urb_free_resources(&u);
    }
    LeaveCriticalSection(&g_pacer_cs);

    free(pcm_buf);
    free(f_buf);
    free(frame_buf);
    if (timer) CloseHandle(timer);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

// =========================================================================
// USB/IP v1.1.1 TCP Client Handler
// =========================================================================
static int send_dev_summary(SOCKET s, const UsbSlot *sl) {
    uint8_t buf[312];
    memset(buf, 0, sizeof(buf));
    snprintf((char *)buf, 256, "/sys/devices/platform/bss-usb-audio/%s", sl->bus_id);
    snprintf((char *)buf + 256, 32, "%s", sl->bus_id);
    uint32_t b32; uint16_t b16;
    b32 = be32(1u);                     memcpy(buf + 288, &b32, 4);
    b32 = be32((uint32_t)sl->slot_num); memcpy(buf + 292, &b32, 4);
    b32 = be32(2u);                     memcpy(buf + 296, &b32, 4); // USB_SPEED_FULL
    b16 = be16(sl->vid);                memcpy(buf + 300, &b16, 2);
    b16 = be16(sl->pid);                memcpy(buf + 302, &b16, 2);
    b16 = be16(0x0100u);                memcpy(buf + 304, &b16, 2);
    buf[309] = 1; buf[310] = 1; buf[311] = 2;
    return sock_send_all(s, buf, sizeof(buf));
}

static DWORD WINAPI usb_client_thread_fn(LPVOID param) {
    SOCKET s = (SOCKET)(uintptr_t)param;
    _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);

    DWORD tidx = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &tidx);

    BOOL one = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    int sbuf = 65536;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&sbuf, sizeof(sbuf));
    setsockopt(s, SOL_SOCKET, SO_SNDBUF, (const char *)&sbuf, sizeof(sbuf));
    DWORD hto = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&hto, sizeof(hto));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&hto, sizeof(hto));

    uint8_t op_hdr[8];
    if (!sock_recv_all(s, op_hdr, 8)) goto done;
    uint16_t code_be = 0;
    memcpy(&code_be, op_hdr + 2, 2);
    uint16_t code = be16(code_be);

    if (code == 0x8005u) { // OP_REQ_DEVLIST
        UsbSlot *list[USBIP_MAX_SLOTS];
        int cnt = 0;
        EnterCriticalSection(&g_usb_cs);
        for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
            if (g_slots[i].in_use && InterlockedCompareExchange(&g_slots[i].active, 0, 0) != 0) {
                list[cnt++] = &g_slots[i];
            }
        }
        uint8_t rep[12] = { 0x01, 0x11, 0x00, 0x05, 0, 0, 0, 0, 0, 0, 0, 0 };
        uint32_t cbe = be32((uint32_t)cnt);
        memcpy(rep + 8, &cbe, 4);
        sock_send_all(s, rep, 12);
        for (int i = 0; i < cnt; i++) {
            send_dev_summary(s, list[i]);
            uint8_t ifaces[8] = { 0x01, 0x01, 0, 0, 0x01, 0x02, 0, 0 };
            sock_send_all(s, ifaces, 8);
        }
        LeaveCriticalSection(&g_usb_cs);
        goto done;
    }
    if (code != 0x8003u) goto done; // OP_REQ_IMPORT

    char bus_raw[33];
    memset(bus_raw, 0, sizeof(bus_raw));
    if (!sock_recv_all(s, bus_raw, 32)) goto done;

    UsbSlot *slot = NULL;
    EnterCriticalSection(&g_usb_cs);
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        if (g_slots[i].in_use && strcmp(g_slots[i].bus_id, bus_raw) == 0) {
            slot = &g_slots[i];
            break;
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (!slot || InterlockedCompareExchange(&slot->active, 0, 0) == 0 ||
        InterlockedExchange(&slot->attached, 1) != 0) {
        uint8_t rep[8] = { 0x01, 0x11, 0x00, 0x03, 0, 0, 0, 1 };
        sock_send_all(s, rep, 8);
        goto done;
    }

    uint8_t ok_rep[8] = { 0x01, 0x11, 0x00, 0x03, 0, 0, 0, 0 };
    if (!sock_send_all(s, ok_rep, 8) || !send_dev_summary(s, slot)) {
        InterlockedExchange(&slot->attached, 0);
        goto done;
    }

    DWORD zero_to = 0;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&zero_to, sizeof(zero_to));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&zero_to, sizeof(zero_to));
    slot->client_sock = s;

    UsbConn *conn = usb_conn_create(s);
    if (!conn) { InterlockedExchange(&slot->attached, 0); goto done; }

    LARGE_INTEGER qpf;
    QueryPerformanceFrequency(&qpf);
    int64_t next_iso_tick = 0;
    int iso_init = 0;

    uint8_t   *out_pay    = (uint8_t *)malloc(USBIP_MAX_ISO_BUF);
    size_t     ctrl_cap   = 48u + USBIP_MAX_ISO_PKTS * 16u + 512u;
    uint8_t   *ctrl_frame = (uint8_t *)malloc(ctrl_cap);
    float     *out_flt    = (float *)malloc((USBIP_MAX_ISO_PKT_LEN / 4u) * 2u * sizeof(float));
    UsbIsoPkt *rx_pkts    = (UsbIsoPkt *)malloc(USBIP_MAX_ISO_PKTS * sizeof(UsbIsoPkt));
    if (!out_pay || !ctrl_frame || !out_flt || !rx_pkts) {
        free(out_pay); free(ctrl_frame); free(out_flt); free(rx_pkts);
        usb_conn_release(conn);
        InterlockedExchange(&slot->attached, 0);
        goto done;
    }

    while (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0 &&
           InterlockedCompareExchange(&slot->active, 0, 0) != 0 &&
           InterlockedCompareExchange(&conn->alive, 0, 0) != 0) {
        uint32_t basic[5];
        if (!sock_recv_all(s, basic, 20)) break;
        uint32_t cmd = be32(basic[0]);
        uint32_t seq = be32(basic[1]);
        uint32_t dir = be32(basic[3]);
        uint32_t ep  = be32(basic[4]);

        if (cmd == 0x00000002u) { // CMD_UNLINK
            uint8_t rest[28];
            if (!sock_recv_all(s, rest, 28)) break;
            uint32_t u_be = 0; memcpy(&u_be, rest, 4);
            uint32_t u_seq = be32(u_be);
            int found = 0;
            EnterCriticalSection(&g_pacer_cs);
            for (int i = 0; i < g_pacer_len; i++) {
                if (g_pacer_heap[i].conn == conn && g_pacer_heap[i].seq == u_seq) {
                    urb_free_resources(&g_pacer_heap[i]);
                    g_pacer_heap[i] = g_pacer_heap[--g_pacer_len];
                    pacer_heap_reheapify_locked();
                    found = 1;
                    break;
                }
            }
            LeaveCriticalSection(&g_pacer_cs);

            uint8_t ret[48];
            memset(ret, 0, sizeof(ret));
            uint32_t c_be = be32(0x00000004u), s_be = be32(seq), st_be = be32((uint32_t)(found ? -104 : 0));
            memcpy(ret, &c_be, 4); memcpy(ret + 4, &s_be, 4); memcpy(ret + 20, &st_be, 4);
            EnterCriticalSection(&conn->send_cs);
            int ok = 0;
            if (InterlockedCompareExchange(&conn->alive, 0, 0) != 0) {
                ok = sock_send_all(s, ret, 48);
                if (!ok) {
                    InterlockedExchange(&conn->alive, 0);
                    shutdown(s, SD_BOTH);
                }
            }
            LeaveCriticalSection(&conn->send_cs);
            if (!ok) break;
            continue;
        }
        if (cmd != 0x00000001u) break; // CMD_SUBMIT

        uint8_t sub[28];
        if (!sock_recv_all(s, sub, 28)) break;
        uint32_t t32;
        memcpy(&t32, sub + 4, 4);  uint32_t buf_len = be32(t32);
        memcpy(&t32, sub + 8, 4);  uint32_t start_frame = be32(t32);
        memcpy(&t32, sub + 12, 4); uint32_t num_pkts = be32(t32);
        const uint8_t *setup = sub + 20;

        int is_iso = (num_pkts != 0xFFFFFFFFu && num_pkts > 0);
        if (buf_len > (is_iso ? USBIP_MAX_ISO_BUF : USBIP_MAX_CTRL)) break;
        if (is_iso && num_pkts > USBIP_MAX_ISO_PKTS) break;

        if (dir == 0 && buf_len > 0) {
            if (!sock_recv_all(s, out_pay, buf_len)) break;
        }
        uint64_t total_iso_bytes = 0;
        if (is_iso) {
            int pkt_ok = 1;
            for (uint32_t i = 0; i < num_pkts; i++) {
                uint32_t raw[4];
                if (!sock_recv_all(s, raw, 16)) { pkt_ok = 0; break; }
                uint32_t pkt_len = be32(raw[1]);
                if (pkt_len > USBIP_MAX_ISO_PKT_LEN) { pkt_ok = 0; break; }
                total_iso_bytes += pkt_len;
                if (total_iso_bytes > USBIP_MAX_ISO_BUF) { pkt_ok = 0; break; }
                rx_pkts[i].offset = be32(raw[0]);
                rx_pkts[i].length = pkt_len;
                rx_pkts[i].actual = be32(raw[2]);
                rx_pkts[i].status = (int32_t)be32(raw[3]);
            }
            if (!pkt_ok) break;
        }

        if (ep == 0) {
            int32_t status = 0;
            uint8_t in_pay[256];
            size_t in_len = 0;
            uint8_t bm = setup[0], br = setup[1];
            uint16_t wv = (uint16_t)(setup[2] | (setup[3] << 8));
            uint16_t wi = (uint16_t)(setup[4] | (setup[5] << 8));
            uint16_t wl = (uint16_t)(setup[6] | (setup[7] << 8));

            if ((bm & 0x60) == 0x00) {
                switch (br) {
                    case 0x06: {
                        uint8_t dt = (uint8_t)(wv >> 8), di = (uint8_t)(wv & 0xFF);
                        EnterCriticalSection(&slot->meta_cs);
                        const uint8_t *src = NULL; size_t slen = 0;
                        if (dt == 1 && di == 0) { src = slot->dev_desc; slen = 18; }
                        else if (dt == 2 && di == 0) { src = slot->cfg_desc; slen = slot->cfg_desc_len; }
                        else if (dt == 3 && di == 0) { src = slot->str0; slen = 4; }
                        else if (dt == 3 && di == 1) { src = slot->str1; slen = slot->str1_len; }
                        else if (dt == 3 && di == 2) { src = slot->str2; slen = slot->str2_len; }
                        else if (dt == 3 && di == 3) { src = slot->str3; slen = slot->str3_len; }
                        if (!src) status = -32;
                        else {
                            in_len = (slen < wl) ? slen : wl;
                            if (in_len > sizeof(in_pay)) in_len = sizeof(in_pay);
                            memcpy(in_pay, src, in_len);
                        }
                        LeaveCriticalSection(&slot->meta_cs);
                        break;
                    }
                    case 0x09: // SET_CONFIGURATION
                        InterlockedExchange(&slot->config_val, (LONG)(wv & 0xFF));
                        InterlockedExchange(&slot->alt1, 0);
                        if (slot->is_sink) InterlockedExchange(&slot->sink_reset_pending, 1);
                        else InterlockedExchange(&slot->mic_reset_pending, 1);
                        iso_init = 0;
                        break;
                    case 0x08:
                        in_pay[0] = (uint8_t)InterlockedCompareExchange(&slot->config_val, 0, 0);
                        in_len = 1;
                        break;
                    case 0x0B: // SET_INTERFACE
                        if ((wi & 0xFF) == 1) {
                            LONG new_alt = (LONG)(wv & 0xFF);
                            LONG old_alt = InterlockedExchange(&slot->alt1, new_alt);
                            if (new_alt == 0) {
                                if (slot->is_sink) InterlockedExchange(&slot->sink_reset_pending, 1);
                                else InterlockedExchange(&slot->mic_reset_pending, 1);
                            } else if (slot->is_sink) {
                                if (slot->ring && giga_ring_avail_read(slot->ring) == 0) {
                                    InterlockedExchange(&slot->sink_reset_pending, 0);
                                }
                                InterlockedExchange64(&slot->last_iso_out_ms, (LONG64)GetTickCount64());
                                if (old_alt == 0) giga_os_notify_usb_sink_changed();
                            } else {
                                if (slot->ring && giga_ring_avail_read(slot->ring) == 0) {
                                    InterlockedExchange(&slot->mic_reset_pending, 0);
                                }
                            }
                            iso_init = 0;
                        }
                        break;
                    case 0x0A:
                        in_pay[0] = ((wi & 0xFF) == 1) ? (uint8_t)InterlockedCompareExchange(&slot->alt1, 0, 0) : 0;
                        in_len = 1;
                        break;
                    case 0x00:
                    case 0x0C:
                        in_pay[0] = 0; in_pay[1] = 0; in_len = 2;
                        break;
                    default: break;
                }
            } else {
                uint8_t recip = bm & 0x1F;
                uint8_t cs = (uint8_t)(wv >> 8);
                if (recip == 0x02 && cs == 0x01) {
                    if (br == 0x01) status = 0;
                    else if (br == 0x81 || br == 0x82 || br == 0x83) { in_pay[0] = 0x80; in_pay[1] = 0xBB; in_pay[2] = 0x00; in_len = 3; }
                    else if (br == 0x84) { in_pay[0] = 0x01; in_pay[1] = 0x00; in_pay[2] = 0x00; in_len = 3; }
                    else status = -32;
                } else if (recip == 0x01 && (wi >> 8) == 2) {
                    if (cs == 0x01) {
                        if (br == 0x01 && buf_len >= 1) InterlockedExchange(&slot->usb_mute, out_pay[0] ? 1 : 0);
                        else if (br == 0x81) { in_pay[0] = InterlockedCompareExchange(&slot->usb_mute, 0, 0) ? 1 : 0; in_len = 1; }
                        else status = -32;
                    } else if (cs == 0x02) {
                        if (br == 0x01 && buf_len >= 2) {
                            int16_t v = (int16_t)(out_pay[0] | (out_pay[1] << 8));
                            InterlockedExchange(&slot->usb_vol, (LONG)v);
                        } else if (br == 0x81) {
                            int16_t v = (int16_t)InterlockedCompareExchange(&slot->usb_vol, 0, 0);
                            in_pay[0] = (uint8_t)(v & 0xFF); in_pay[1] = (uint8_t)((v >> 8) & 0xFF); in_len = 2;
                        } else if (br == 0x82) {
                            int16_t v = -12288;
                            in_pay[0] = (uint8_t)(v & 0xFF); in_pay[1] = (uint8_t)((v >> 8) & 0xFF); in_len = 2;
                        } else if (br == 0x83) { in_pay[0] = 0; in_pay[1] = 0; in_len = 2; }
                        else if (br == 0x84) { in_pay[0] = 0; in_pay[1] = 1; in_len = 2; }
                        else status = -32;
                    } else status = -32;
                } else {
                    status = -32;
                }
            }
            if (in_len > wl) in_len = wl;
            uint32_t actual = (dir == 0 && status == 0) ? buf_len : (uint32_t)in_len;
            if (dir == 0) in_len = 0;
            if (!send_ret_submit(conn, seq, status, actual, 0, 0, in_pay, in_len, NULL, 0, ctrl_frame, ctrl_cap)) break;
        } else if (ep == 1 && is_iso && ((dir == 1 && !slot->is_sink) || (dir == 0 && slot->is_sink))) {
            LONG prev_alt = InterlockedExchange(&slot->alt1, 1);
            if (dir == 0 && slot->is_sink) {
                InterlockedExchange64(&slot->last_iso_out_ms, (LONG64)GetTickCount64());
                if (prev_alt == 0) giga_os_notify_usb_sink_changed();
                // Ingest 48 kHz 16-bit stereo PCM straight into lock-free ring (never discard from producer!)
                const float inv = 1.0f / 32768.0f;
                for (uint32_t p = 0; p < num_pkts; p++) {
                    if (rx_pkts[p].length >= 4 && (uint64_t)rx_pkts[p].offset + rx_pkts[p].length <= buf_len) {
                        uint64_t frames = rx_pkts[p].length / 4u;
                        if (frames > (USBIP_MAX_ISO_PKT_LEN / 4u)) frames = (USBIP_MAX_ISO_PKT_LEN / 4u);
                        const int16_t *in16 = (const int16_t *)(out_pay + rx_pkts[p].offset);
                        for (uint64_t k = 0; k < frames * 2u; k++) out_flt[k] = (float)in16[k] * inv;
                        if (slot->ring) giga_ring_write(slot->ring, out_flt, frames);
                    }
                }
            }
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            int64_t dur = (int64_t)((double)num_pkts * 0.001 * (double)qpf.QuadPart);
            if (!iso_init || (now.QuadPart - next_iso_tick) > (qpf.QuadPart / 8) || (next_iso_tick - now.QuadPart) > (qpf.QuadPart / 4)) {
                next_iso_tick = now.QuadPart + dur;
                iso_init = 1;
            } else {
                next_iso_tick += dur;
            }

            PacerUrb urb;
            memset(&urb, 0, sizeof(urb));
            urb.conn = conn;
            usb_conn_addref(conn);
            urb.slot = slot;
            urb.seq = seq;
            urb.start_frame = start_frame;
            urb.num_pkts = num_pkts;
            urb.total_bytes = (total_iso_bytes > 0) ? (uint32_t)total_iso_bytes : buf_len;
            urb.is_out = (dir == 0);
            urb.complete_tick = next_iso_tick;
            if (num_pkts <= 32u) {
                memcpy(urb.pkts_inline, rx_pkts, num_pkts * sizeof(UsbIsoPkt));
            } else {
                urb.pkts_ext = (UsbIsoPkt *)malloc(num_pkts * sizeof(UsbIsoPkt));
                if (!urb.pkts_ext) {
                    urb_free_resources(&urb);
                    break;
                }
                memcpy(urb.pkts_ext, rx_pkts, num_pkts * sizeof(UsbIsoPkt));
            }

            EnterCriticalSection(&g_pacer_cs);
            int wake = (g_pacer_len == 0) || (urb.complete_tick < g_pacer_heap[0].complete_tick);
            pacer_heap_push_locked(&urb);
            LeaveCriticalSection(&g_pacer_cs);
            if (wake && g_pacer_wake) SetEvent(g_pacer_wake);
        } else {
            if (!send_ret_submit(conn, seq, -32, 0, is_iso, start_frame, NULL, 0, rx_pkts, is_iso ? num_pkts : 0, ctrl_frame, ctrl_cap)) break;
        }
    }

    // Safe race-free disconnect: mark dead -> unblock sends -> purge dead URBs -> drain send_cs -> close socket!
    InterlockedExchange(&conn->alive, 0);
    shutdown(s, SD_BOTH);

    EnterCriticalSection(&g_pacer_cs);
    int purged = 0;
    for (int i = g_pacer_len - 1; i >= 0; i--) {
        if (g_pacer_heap[i].conn == conn) {
            urb_free_resources(&g_pacer_heap[i]);
            g_pacer_heap[i] = g_pacer_heap[--g_pacer_len];
            purged = 1;
        }
    }
    if (purged) pacer_heap_reheapify_locked();
    LeaveCriticalSection(&g_pacer_cs);

    EnterCriticalSection(&conn->send_cs);
    LeaveCriticalSection(&conn->send_cs);
    usb_conn_release(conn);
    free(out_pay); free(ctrl_frame); free(out_flt); free(rx_pkts);
    InterlockedExchange(&slot->attached, 0);
    if (slot->client_sock == s) slot->client_sock = INVALID_SOCKET;

done:
    closesocket(s);
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    return 0;
}

static DWORD WINAPI usb_accept_thread_fn(LPVOID param) {
    (void)param;
    while (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
        SOCKET ls = g_listen_sock;
        if (ls == INVALID_SOCKET) break;
        SOCKET c = accept(ls, NULL, NULL);
        if (c == INVALID_SOCKET) break;
        if (!spawn_tracked_thread(usb_client_thread_fn, (LPVOID)(uintptr_t)c)) {
            closesocket(c);
        }
    }
    return 0;
}

// =========================================================================
// Endpoint Resolution, Branding & usbip.exe Attach / Detach Workers
// =========================================================================
static int match_vid_pid(const wchar_t *parent, uint16_t vid, uint16_t pid) {
    wchar_t needle[32];
    _snwprintf(needle, 32, L"VID_%04X&PID_%04X", vid, pid);
    needle[31] = L'\0';
    return wcsistr_hit_u(parent, needle);
}

static void resolve_slot_endpoint(UsbSlot *sl, int max_attempts) {
    BssAudioDeviceInfo devs[64];
    int want_cap = sl->is_sink ? 0 : 1;
    for (int att = 0; att < max_attempts && InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                      InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0; att++) {
        int32_t n = giga_os_enum_devices(devs, 64);
        for (int32_t i = 0; i < n; i++) {
            if (devs[i].isCapture != want_cap) continue;
            if (match_vid_pid(devs[i].parentId, sl->vid, sl->pid)) {
                wchar_t name[128];
                EnterCriticalSection(&sl->meta_cs);
                wcsncpy(sl->endpoint_id, devs[i].id, BSS_MAX_ID_STR - 1);
                sl->endpoint_id[BSS_MAX_ID_STR - 1] = L'\0';
                wcsncpy(name, sl->display_name, 127);
                name[127] = L'\0';
                LeaveCriticalSection(&sl->meta_cs);

                if (sl->is_sink) {
                    InterlockedExchange(&sl->usb_mute, 0);
                    InterlockedExchange(&sl->usb_vol, 0);
                    giga_os_ensure_endpoint_unmuted(devs[i].id);
                    giga_os_notify_usb_sink_changed();
                }
                if (name[0]) {
                    giga_os_rename_endpoint(devs[i].id, name, L"BSS Virtual Audio");
                    if (max_attempts > 1) {
                        // Windows usbaudio.sys PnP can overwrite PKEY_DeviceInterface_FriendlyName ~200-400ms
                        // after first appearance; re-stamp once after PnP settles (on background attach worker!).
                        Sleep(450);
                        if (InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                            InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
                            giga_os_rename_endpoint(devs[i].id, name, L"BSS Virtual Audio");
                            if (sl->is_sink) {
                                giga_os_ensure_endpoint_unmuted(devs[i].id);
                            }
                        }
                    }
                }
                return;
            }
        }
        if (max_attempts > 1) Sleep(150);
    }
}

void giga_os_usb_refresh_unresolved(void) {
    if (InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return;
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        if (!g_slots[i].in_use || !g_slots[i].cs_inited ||
            InterlockedCompareExchange(&g_slots[i].active, 0, 0) == 0) continue;
        EnterCriticalSection(&g_slots[i].meta_cs);
        int empty = (g_slots[i].endpoint_id[0] == L'\0');
        LeaveCriticalSection(&g_slots[i].meta_cs);
        if (empty) resolve_slot_endpoint(&g_slots[i], 1);
    }
}

static DWORD WINAPI attach_worker_fn(LPVOID param) {
    UsbSlot *sl = (UsbSlot *)param;
    if (!sl || !g_usbip_exe[0]) goto out;

    EnterCriticalSection(&g_attach_cs);
    if (InterlockedCompareExchange(&sl->active, 0, 0) == 0 ||
        InterlockedCompareExchange(&sl->attached, 0, 0) != 0 ||
        InterlockedCompareExchange(&g_usb_stop, 0, 0) != 0) {
        LeaveCriticalSection(&g_attach_cs);
        goto out;
    }

    // Snapshot physical default endpoints BEFORE attaching so Windows PnP cannot hijack them!
    if (!g_saved_def_mic[0] || !g_saved_def_ren[0]) {
        BssAudioDeviceInfo devs[64];
        int32_t n = giga_os_enum_devices(devs, 64);
        if (!g_saved_def_mic[0]) {
            for (int32_t i = 0; i < n; i++) {
                if (devs[i].isCapture && devs[i].isDefault && !devs[i].isVirtual) {
                    wcsncpy(g_saved_def_mic, devs[i].id, BSS_MAX_ID_STR - 1);
                    g_saved_def_mic[BSS_MAX_ID_STR - 1] = L'\0';
                    break;
                }
            }
            if (!g_saved_def_mic[0]) {
                for (int32_t i = 0; i < n; i++) {
                    if (devs[i].isCapture && !devs[i].isVirtual) {
                        wcsncpy(g_saved_def_mic, devs[i].id, BSS_MAX_ID_STR - 1);
                        g_saved_def_mic[BSS_MAX_ID_STR - 1] = L'\0';
                        break;
                    }
                }
            }
        }
        if (!g_saved_def_ren[0]) {
            for (int32_t i = 0; i < n; i++) {
                if (!devs[i].isCapture && devs[i].isDefault && !devs[i].isVirtual) {
                    wcsncpy(g_saved_def_ren, devs[i].id, BSS_MAX_ID_STR - 1);
                    g_saved_def_ren[BSS_MAX_ID_STR - 1] = L'\0';
                    break;
                }
            }
            if (!g_saved_def_ren[0]) {
                wchar_t cur_def[BSS_MAX_ID_STR] = {0};
                int is_dead_cable = 0;
                if (giga_os_get_default_endpoint_id(0, cur_def, BSS_MAX_ID_STR) && cur_def[0]) {
                    for (int32_t i = 0; i < n; i++) {
                        if (!devs[i].isCapture && _wcsicmp(cur_def, devs[i].id) == 0) {
                            if (wcsistr_hit_u(devs[i].name, L"CABLE INPUT") ||
                                wcsistr_hit_u(devs[i].name, L"VB-AUDIO") ||
                                wcsistr_hit_u(devs[i].name, L"VIRTUAL AUDIO CABLE") ||
                                wcsistr_hit_u(devs[i].name, L"BSS VIRTUAL")) {
                                is_dead_cable = 1;
                            }
                            break;
                        }
                    }
                }
                if (cur_def[0] && !is_dead_cable) {
                    wcsncpy(g_saved_def_ren, cur_def, BSS_MAX_ID_STR - 1);
                    g_saved_def_ren[BSS_MAX_ID_STR - 1] = L'\0';
                } else {
                    for (int32_t i = 0; i < n; i++) {
                        if (!devs[i].isCapture && !devs[i].isVirtual) {
                            wcsncpy(g_saved_def_ren, devs[i].id, BSS_MAX_ID_STR - 1);
                            g_saved_def_ren[BSS_MAX_ID_STR - 1] = L'\0';
                            break;
                        }
                    }
                }
            }
        }
    }

    wchar_t bid_w[32];
    MultiByteToWideChar(CP_UTF8, 0, sl->bus_id, -1, bid_w, 32);
    wchar_t cmd[512];
    _snwprintf(cmd, 512, L"\"%ls\" -t %d attach --once -r 127.0.0.1 -b %ls", g_usbip_exe, USBIP_PORT, bid_w);
    cmd[511] = L'\0';
    char out_buf[1024];
    uint32_t ec = run_hidden_cmd_out(cmd, 6000, out_buf, sizeof(out_buf));
    if (ec == 0) {
        for (int w = 0; w < 60 && InterlockedCompareExchange(&sl->attached, 0, 0) == 0 &&
                        InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                        InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0; w++) {
            Sleep(50);
        }
    } else {
        for (int retry = 0; retry < 2 && ec != 0 &&
                            InterlockedCompareExchange(&sl->attached, 0, 0) == 0 &&
                            InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                            InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0; retry++) {
            Sleep(500);
            if (InterlockedCompareExchange(&sl->attached, 0, 0) == 0) {
                ec = run_hidden_cmd_out(cmd, 6000, out_buf, sizeof(out_buf));
                if (ec == 0) {
                    for (int w = 0; w < 60 && InterlockedCompareExchange(&sl->attached, 0, 0) == 0 &&
                                    InterlockedCompareExchange(&sl->active, 0, 0) != 0 &&
                                    InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0; w++) {
                        Sleep(50);
                    }
                }
            }
        }
    }
    LeaveCriticalSection(&g_attach_cs);

    resolve_slot_endpoint(sl, 140);

    // Restore physical default if Windows PnP hijacked it
    if (InterlockedCompareExchange(&g_usb_stop, 0, 0) == 0) {
        wchar_t my_ep[BSS_MAX_ID_STR] = {0}, cur_def[BSS_MAX_ID_STR] = {0};
        EnterCriticalSection(&sl->meta_cs);
        wcsncpy(my_ep, sl->endpoint_id, BSS_MAX_ID_STR - 1);
        LeaveCriticalSection(&sl->meta_cs);
        if (!sl->is_sink && g_saved_def_mic[0] && my_ep[0]) {
            if (giga_os_get_default_endpoint_id(1, cur_def, BSS_MAX_ID_STR) &&
                _wcsicmp(cur_def, my_ep) == 0 && _wcsicmp(cur_def, g_saved_def_mic) != 0) {
                giga_os_set_default_endpoint(1, g_saved_def_mic);
            }
        } else if (sl->is_sink && g_saved_def_ren[0] && my_ep[0]) {
            if (giga_os_get_default_endpoint_id(0, cur_def, BSS_MAX_ID_STR) &&
                _wcsicmp(cur_def, my_ep) == 0 && _wcsicmp(cur_def, g_saved_def_ren) != 0) {
                giga_os_set_default_endpoint(0, g_saved_def_ren);
            }
        }
    }

out:
    if (sl) InterlockedExchange(&sl->attach_in_flight, 0);
    return 0;
}

typedef struct {
    wchar_t exe[MAX_PATH];
    char    bus_id[16];
    UsbSlot *slot;
} DetachJob;

static DWORD WINAPI detach_worker_fn(LPVOID param) {
    DetachJob *job = (DetachJob *)param;
    if (!job) return 0;
    int port = find_attached_port_for_bus_id(job->exe, job->bus_id);
    if (port >= 0) {
        wchar_t cmd[512];
        _snwprintf(cmd, 512, L"\"%ls\" detach -p %d", job->exe, port);
        cmd[511] = L'\0';
        run_hidden_cmd_out(cmd, 2500, NULL, 0);
    }
    if (job->slot) {
        SOCKET cs = job->slot->client_sock;
        if (cs != INVALID_SOCKET) shutdown(cs, SD_BOTH);
    }
    free(job);
    return 0;
}

// =========================================================================
// Public USB/IP Virtual Audio API
// =========================================================================
int32_t giga_os_usb_start(int32_t sample_rate) {
    ensure_usb_cs();
    if (InterlockedCompareExchange(&g_usb_running, 1, 0) != 0) return 1;
    g_usb_engine_sr = (sample_rate >= 8000 && sample_rate <= 384000) ? sample_rate : 48000;
    InterlockedExchange(&g_usb_stop, 0);

    if (!locate_usbip_exe(g_usbip_exe, MAX_PATH) || !giga_os_usb_driver_available()) {
        InterlockedExchange(&g_usb_running, 0);
        return 0;
    }

    // Detach ONLY stale BSS 127.0.0.1:32450/ ports left behind by a prior unexpected kill
    detach_stale_bss_ports(g_usbip_exe);

    if (!ensure_ws2_procs()) { InterlockedExchange(&g_usb_running, 0); return 0; }
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) {
        WSACleanup();
        InterlockedExchange(&g_usb_running, 0);
        return 0;
    }
    BOOL reuse = TRUE;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(USBIP_PORT);
    if (bind(ls, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(ls, 32) != 0) {
        closesocket(ls);
        WSACleanup();
        InterlockedExchange(&g_usb_running, 0);
        return 0;
    }

    g_listen_sock = ls;
    if (!g_pacer_wake) g_pacer_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_pacer_thread  = CreateThread(NULL, 0, pacer_thread_fn, NULL, 0, NULL);
    g_accept_thread = CreateThread(NULL, 0, usb_accept_thread_fn, NULL, 0, NULL);
    return 1;
}

static void restore_default_endpoints_before_detach(void) {
    // Before detaching BSS virtual USB sinks, hand Windows Default Playback back to saved physical speakers
    // so Windows NEVER falls back to a silent dead virtual cable when our USB sinks unplug!
    wchar_t cur_ren[BSS_MAX_ID_STR] = {0};
    if (giga_os_get_default_endpoint_id(0, cur_ren, BSS_MAX_ID_STR) && cur_ren[0]) {
        int cur_is_bss_sink = 0;
        EnterCriticalSection(&g_usb_cs);
        for (int i = 15; i < 30; i++) {
            if (!g_slots[i].cs_inited) continue;
            EnterCriticalSection(&g_slots[i].meta_cs);
            if (g_slots[i].endpoint_id[0] && _wcsicmp(cur_ren, g_slots[i].endpoint_id) == 0) {
                cur_is_bss_sink = 1;
            }
            LeaveCriticalSection(&g_slots[i].meta_cs);
            if (cur_is_bss_sink) break;
        }
        LeaveCriticalSection(&g_usb_cs);

        if (cur_is_bss_sink) {
            wchar_t target[BSS_MAX_ID_STR] = {0};
            if (g_saved_def_ren[0]) {
                wcsncpy(target, g_saved_def_ren, BSS_MAX_ID_STR - 1);
            } else {
                BssAudioDeviceInfo devs[64];
                int32_t n = giga_os_enum_devices(devs, 64);
                for (int32_t i = 0; i < n; i++) {
                    if (!devs[i].isCapture && !devs[i].isVirtual) {
                        wcsncpy(target, devs[i].id, BSS_MAX_ID_STR - 1);
                        break;
                    }
                }
            }
            if (target[0] && _wcsicmp(target, cur_ren) != 0) {
                giga_os_set_default_endpoint(0, target);
            }
        }
    }

    // Also restore default capture mic if Windows Default Mic is one of our BSS virtual mics
    wchar_t cur_mic[BSS_MAX_ID_STR] = {0};
    if (g_saved_def_mic[0] && giga_os_get_default_endpoint_id(1, cur_mic, BSS_MAX_ID_STR) && cur_mic[0]) {
        int cur_is_bss_mic = 0;
        EnterCriticalSection(&g_usb_cs);
        for (int i = 0; i < 15; i++) {
            if (!g_slots[i].cs_inited) continue;
            EnterCriticalSection(&g_slots[i].meta_cs);
            if (g_slots[i].endpoint_id[0] && _wcsicmp(cur_mic, g_slots[i].endpoint_id) == 0) {
                cur_is_bss_mic = 1;
            }
            LeaveCriticalSection(&g_slots[i].meta_cs);
            if (cur_is_bss_mic) break;
        }
        LeaveCriticalSection(&g_usb_cs);
        if (cur_is_bss_mic && _wcsicmp(g_saved_def_mic, cur_mic) != 0) {
            giga_os_set_default_endpoint(1, g_saved_def_mic);
        }
    }

    // Restore persisted per-app routes so running apps follow cleanly to real speakers
    giga_os_restore_all_routes();
}

void giga_os_usb_stop(void) {
    if (InterlockedExchange(&g_usb_running, 0) == 0) return;
    InterlockedExchange(&g_usb_stop, 1);

    restore_default_endpoints_before_detach();
    detach_stale_bss_ports(g_usbip_exe);

    if (g_listen_sock != INVALID_SOCKET) {
        closesocket(g_listen_sock);
        g_listen_sock = INVALID_SOCKET;
    }
    EnterCriticalSection(&g_usb_cs);
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        InterlockedExchange(&g_slots[i].active, 0);
        if (g_slots[i].client_sock != INVALID_SOCKET) {
            shutdown(g_slots[i].client_sock, SD_BOTH);
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (g_accept_thread) { WaitForSingleObject(g_accept_thread, 2000); CloseHandle(g_accept_thread); g_accept_thread = NULL; }

    // Join ALL tracked client, attach, and detach threads BEFORE freeing any slot memory or CS!
    join_all_tracked_threads();

    if (g_pacer_wake) SetEvent(g_pacer_wake);
    if (g_pacer_thread)  { WaitForSingleObject(g_pacer_thread, 2000);  CloseHandle(g_pacer_thread);  g_pacer_thread = NULL; }
    if (g_pacer_wake) { CloseHandle(g_pacer_wake); g_pacer_wake = NULL; }

    EnterCriticalSection(&g_usb_cs);
    for (int i = 0; i < USBIP_MAX_SLOTS; i++) {
        g_slots[i].in_use = 0;
        g_slots[i].active = 0;
        g_slots[i].attached = 0;
        g_slots[i].attach_in_flight = 0;
        g_slots[i].client_sock = INVALID_SOCKET;
        if (g_slots[i].ring)         { _aligned_free(g_slots[i].ring); g_slots[i].ring = NULL; }
        if (g_slots[i].sink_q)       { free(g_slots[i].sink_q);        g_slots[i].sink_q = NULL; }
        if (g_slots[i].sink_raw_tmp) { free(g_slots[i].sink_raw_tmp);  g_slots[i].sink_raw_tmp = NULL; }
        if (g_slots[i].sink_rs_tmp)  { free(g_slots[i].sink_rs_tmp);   g_slots[i].sink_rs_tmp = NULL; }
        g_slots[i].sink_q_frames = 0;
        if (g_slots[i].cs_inited) {
            DeleteCriticalSection(&g_slots[i].meta_cs);
            g_slots[i].cs_inited = 0;
        }
    }
    LeaveCriticalSection(&g_usb_cs);
    WSACleanup();
}

static int32_t rename_slot_common(int is_sink, int32_t id, const wchar_t *name) {
    if (!g_usb_cs_init || !name || !name[0]) return -1;
    int start_idx = is_sink ? 15 : 0;
    int end_idx   = is_sink ? 30 : 15;
    wchar_t ep[BSS_MAX_ID_STR] = {0};
    int found = 0;

    EnterCriticalSection(&g_usb_cs);
    for (int i = start_idx; i < end_idx; i++) {
        if (g_slots[i].in_use && g_slots[i].id == id && g_slots[i].cs_inited) {
            EnterCriticalSection(&g_slots[i].meta_cs);
            wcsncpy(g_slots[i].display_name, name, 127);
            g_slots[i].display_name[127] = L'\0';
            build_slot_descriptors(&g_slots[i]);
            wcsncpy(ep, g_slots[i].endpoint_id, BSS_MAX_ID_STR - 1);
            ep[BSS_MAX_ID_STR - 1] = L'\0';
            LeaveCriticalSection(&g_slots[i].meta_cs);
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (!found) return -1;
    if (ep[0]) {
        giga_os_rename_endpoint(ep, name, L"BSS Virtual Audio");
    }
    return 0;
}

static int32_t enable_slot_common(int is_sink, int32_t id, const wchar_t *name) {
    ensure_usb_cs();
    if (InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) {
        if (!giga_os_usb_start(g_usb_engine_sr)) return -1;
    }

    int start_idx = is_sink ? 15 : 0;
    int end_idx   = is_sink ? 30 : 15;
    UsbSlot *slot = NULL;
    int need_attach = 0;
    int already_attached = 0;

    EnterCriticalSection(&g_usb_cs);
    for (int i = start_idx; i < end_idx; i++) {
        if (g_slots[i].in_use && g_slots[i].id == id) {
            slot = &g_slots[i];
            EnterCriticalSection(&slot->meta_cs);
            if (name && name[0]) {
                wcsncpy(slot->display_name, name, 127);
                slot->display_name[127] = L'\0';
                build_slot_descriptors(slot);
            }
            LeaveCriticalSection(&slot->meta_cs);
            if (InterlockedCompareExchange(&slot->attached, 0, 0) == 0) {
                if (InterlockedExchange(&slot->attach_in_flight, 1) == 0) {
                    need_attach = 1;
                }
            } else {
                already_attached = 1;
            }
            break;
        }
    }
    if (!slot) {
        for (int i = start_idx; i < end_idx; i++) {
            if (!g_slots[i].in_use &&
                InterlockedCompareExchange(&g_slots[i].attached, 0, 0) == 0 &&
                InterlockedCompareExchange(&g_slots[i].attach_in_flight, 0, 0) == 0) {
                slot = &g_slots[i];
                if (!slot->cs_inited) {
                    InitializeCriticalSection(&slot->meta_cs);
                    slot->cs_inited = 1;
                }
                if (!slot->ring) {
                    slot->ring = (GigaRing *)_aligned_malloc(sizeof(GigaRing), 64);
                    if (!slot->ring) { slot = NULL; break; }
                }
                if (is_sink) {
                    if (!slot->sink_q)       slot->sink_q       = (float *)malloc(USBIP_SINK_Q_CAP * 2u * sizeof(float));
                    if (!slot->sink_raw_tmp) slot->sink_raw_tmp = (float *)malloc(2048u * 2u * sizeof(float));
                    if (!slot->sink_rs_tmp)  slot->sink_rs_tmp  = (float *)malloc(USBIP_SINK_Q_CAP * 2u * sizeof(float));
                    if (!slot->sink_q || !slot->sink_raw_tmp || !slot->sink_rs_tmp) { slot = NULL; break; }
                }
                memset(slot->ring, 0, sizeof(GigaRing));
                giga_ring_reset(slot->ring);

                EnterCriticalSection(&slot->meta_cs);
                slot->id = id;
                slot->is_sink = is_sink;
                slot->slot_num = i + 1;
                snprintf(slot->bus_id, sizeof(slot->bus_id), "1-%d", slot->slot_num);
                slot->vid = 0x1209;
                slot->pid = is_sink ? (uint16_t)(0xB601 + (i - 15)) : (uint16_t)(0xB501 + i);
                slot->endpoint_id[0] = L'\0';
                slot->display_name[0] = L'\0';
                if (name && name[0]) {
                    wcsncpy(slot->display_name, name, 127);
                    slot->display_name[127] = L'\0';
                }
                build_slot_descriptors(slot);
                LeaveCriticalSection(&slot->meta_cs);

                slot->sink_q_frames = 0;
                slot->sink_primed = 0;
                slot->sink_fade_in = 1;
                slot->sink_drift_active = 0;
                slot->mic_primed = 0;
                slot->mic_fade_in = 1;
                slot->sink_reset_pending = 0;
                slot->mic_reset_pending = 0;
                slot->config_val = 0;
                slot->alt1 = 0;
                slot->usb_mute = 0;
                slot->usb_vol = 0;
                slot->last_iso_out_ms = 0;
                slot->client_sock = INVALID_SOCKET;
                giga_rs_reset(&slot->rs_mic, (double)g_usb_engine_sr, 48000.0);
                giga_rs_reset(&slot->rs_sink, 48000.0, (double)g_usb_engine_sr);

                InterlockedExchange(&slot->active, 1);
                InterlockedExchange(&slot->attach_in_flight, 1);
                slot->in_use = 1;
                need_attach = 1;
                break;
            }
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (!slot) return -1;
    if (need_attach) {
        if (!spawn_tracked_thread(attach_worker_fn, slot)) {
            InterlockedExchange(&slot->attach_in_flight, 0);
        }
    } else if (already_attached && name && name[0]) {
        rename_slot_common(is_sink, id, name);
    }
    return 0;
}

static int32_t disable_slot_common(int is_sink, int32_t id) {
    if (!g_usb_cs_init) return 0;
    int start_idx = is_sink ? 15 : 0;
    int end_idx   = is_sink ? 30 : 15;
    DetachJob *job = NULL;

    EnterCriticalSection(&g_usb_cs);
    for (int i = start_idx; i < end_idx; i++) {
        if (g_slots[i].in_use && g_slots[i].id == id) {
            // NEVER free ring/sink_q or DeleteCriticalSection here while client/pacer/attach threads can access slot!
            // Keep pooled slot memory alive until giga_os_usb_stop (after all threads join).
            InterlockedExchange(&g_slots[i].active, 0);
            g_slots[i].in_use = 0;
            job = (DetachJob *)calloc(1, sizeof(DetachJob));
            if (job) {
                wcsncpy(job->exe, g_usbip_exe, MAX_PATH - 1);
                job->exe[MAX_PATH - 1] = L'\0';
                strncpy(job->bus_id, g_slots[i].bus_id, sizeof(job->bus_id) - 1);
                job->bus_id[sizeof(job->bus_id) - 1] = '\0';
                job->slot = &g_slots[i];
            } else if (g_slots[i].client_sock != INVALID_SOCKET) {
                shutdown(g_slots[i].client_sock, SD_BOTH);
            }
            break;
        }
    }
    LeaveCriticalSection(&g_usb_cs);

    if (job) {
        if (!spawn_tracked_thread(detach_worker_fn, job)) {
            if (job->slot && job->slot->client_sock != INVALID_SOCKET) {
                shutdown(job->slot->client_sock, SD_BOTH);
            }
            free(job);
        }
    }
    return 0;
}

int32_t giga_os_usb_mic_enable_w(int32_t mix_id, const wchar_t *name) { return enable_slot_common(0, mix_id, name); }
int32_t giga_os_usb_mic_disable(int32_t mix_id)                       { return disable_slot_common(0, mix_id); }
int32_t giga_os_usb_mic_rename_w(int32_t mix_id, const wchar_t *name) { return rename_slot_common(0, mix_id, name); }
int32_t giga_os_usb_ch_enable_w(int32_t ch_id, const wchar_t *name)   { return enable_slot_common(1, ch_id, name); }
int32_t giga_os_usb_ch_disable(int32_t ch_id)                         { return disable_slot_common(1, ch_id); }
int32_t giga_os_usb_ch_rename_w(int32_t ch_id, const wchar_t *name)   { return rename_slot_common(1, ch_id, name); }

int32_t giga_os_usb_mic_get_endpoint_id(int32_t mix_id, wchar_t *out, int cap) {
    if (!out || cap <= 0 || !g_usb_cs_init) return 0;
    out[0] = L'\0';
    for (int i = 0; i < 15; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || !sl->cs_inited || sl->id != mix_id) continue;
        EnterCriticalSection(&sl->meta_cs);
        if (sl->endpoint_id[0]) {
            wcsncpy(out, sl->endpoint_id, (size_t)(cap - 1));
            out[cap - 1] = L'\0';
        }
        LeaveCriticalSection(&sl->meta_cs);
        return out[0] != L'\0' ? 1 : 0;
    }
    return 0;
}

int32_t giga_os_usb_mic_active_count(void) {
    if (!g_usb_cs_init) return 0;
    int32_t c = 0;
    for (int i = 0; i < 15; i++) if (g_slots[i].in_use && InterlockedCompareExchange(&g_slots[i].active, 0, 0) != 0) c++;
    return c;
}

int32_t giga_os_usb_ch_active_count(void) {
    if (!g_usb_cs_init) return 0;
    int32_t c = 0;
    for (int i = 15; i < 30; i++) if (g_slots[i].in_use && InterlockedCompareExchange(&g_slots[i].active, 0, 0) != 0) c++;
    return c;
}

void giga_os_usb_mic_push(int32_t mix_id, const float *stereo, uint64_t frames) {
    if (!stereo || frames == 0 || InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return;
    for (int i = 0; i < 15; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || !sl->ring || sl->id != mix_id) continue;
        if (InterlockedCompareExchange(&sl->active, 0, 0) == 0) return;
        if (InterlockedCompareExchange(&sl->attached, 0, 0) == 0) return;
        if (InterlockedCompareExchange(&sl->alt1, 0, 0) == 0) return; // Zero-cost skip when no app captures!
        if (giga_rs_is_bypass(&sl->rs_mic)) {
            if (giga_ring_avail_write(sl->ring) >= frames) giga_ring_write(sl->ring, stereo, frames);
        } else {
            float tmp[2048 * 2];
            uint64_t n = giga_rs_process(&sl->rs_mic, stereo, frames, tmp, 2048u);
            if (n > 0 && giga_ring_avail_write(sl->ring) >= n) giga_ring_write(sl->ring, tmp, n);
        }
        return;
    }
}

int32_t giga_os_usb_ch_pull(int32_t ch_id, float *out_stereo, uint64_t frames) {
    if (!out_stereo || frames == 0 || InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return 0;
    int32_t eng_sr = (g_usb_engine_sr >= 8000) ? g_usb_engine_sr : 48000;

    for (int i = 15; i < 30; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || !sl->ring || !sl->sink_q || !sl->sink_raw_tmp || !sl->sink_rs_tmp || sl->id != ch_id) continue;
        if (InterlockedCompareExchange(&sl->active, 0, 0) == 0) return 0;
        if (InterlockedCompareExchange(&sl->attached, 0, 0) == 0) return 0;

        if (InterlockedExchange(&sl->sink_reset_pending, 0) != 0) {
            giga_ring_clear_consumer(sl->ring);
            sl->sink_primed = 0;
            sl->sink_fade_in = 1;
            sl->sink_drift_active = 0;
            sl->sink_q_frames = 0;
            giga_rs_reset(&sl->rs_sink, 48000.0, (double)eng_sr);
        }

        uint64_t avail = giga_ring_avail_read(sl->ring);
        int alt_active = (InterlockedCompareExchange(&sl->alt1, 0, 0) != 0);
        if (avail == 0 && sl->sink_q_frames == 0 && !alt_active) {
            sl->sink_primed = 0;
            sl->sink_fade_in = 1;
            sl->sink_drift_active = 0;
            return 0;
        }

        // Safe prime cushion for usbaudio.sys 10ms ISO OUT URB bursts (ZERO 100 Hz ASRC chatter & ZERO underrun-chops!):
        // target = 1200 (25ms), low = 336 (7ms, well below 10ms sawtooth floor), high = 2160 (45ms), min_prime >= 960 (20ms)
        const uint64_t target_fill = 1200u;
        const uint64_t low_drift   = 336u;
        const uint64_t high_drift  = 2160u;
        uint64_t min_prime = (eng_sr == 48000)
            ? (frames * 2u + 144u)
            : ((uint64_t)ceil((double)frames * (48000.0 / (double)eng_sr)) * 2u + 144u);
        if (min_prime < 960u) min_prime = 960u;

        if (!sl->sink_primed) {
            if (alt_active && avail < min_prime) {
                memset(out_stereo, 0, (size_t)frames * 2u * sizeof(float));
                return 0;
            }
            if (avail == 0 && sl->sink_q_frames == 0) {
                memset(out_stereo, 0, (size_t)frames * 2u * sizeof(float));
                return 0;
            }
            sl->sink_primed = 1;
            sl->sink_fade_in = 1;
            sl->sink_drift_active = 0;
            sl->sink_q_frames = 0;
            giga_rs_reset(&sl->rs_sink, 48000.0, (double)eng_sr);
        }

        if (avail == 0 && sl->sink_q_frames == 0) {
            sl->sink_primed = 0;
            sl->sink_fade_in = 1;
            sl->sink_drift_active = 0;
            sl->sink_q_frames = 0;
            giga_rs_reset(&sl->rs_sink, 48000.0, (double)eng_sr);
            memset(out_stereo, 0, (size_t)frames * 2u * sizeof(float));
            return 0;
        }

        // Extreme safety trim (>4080 frames = 85ms) with smooth 64-sample overlap crossfade!
        float fade_tail[64 * 2];
        uint64_t crossfade_len = 0;
        if (avail > 4080u) {
            uint64_t excess = avail - target_fill;
            if (eng_sr == 48000) {
                crossfade_len = (excess < 64u) ? excess : 64u;
                if (crossfade_len > 0) {
                    giga_ring_read(sl->ring, fade_tail, crossfade_len);
                    if (excess > crossfade_len) giga_ring_discard(sl->ring, excess - crossfade_len);
                }
            } else {
                giga_ring_discard(sl->ring, excess);
                sl->sink_fade_in = 1;
            }
            sl->sink_q_frames = 0;
            giga_rs_reset(&sl->rs_sink, 48000.0, (double)eng_sr);
            sl->sink_drift_active = 0;
            avail = giga_ring_avail_read(sl->ring);
        }

        // +-0.25% hysteresis ASRC clock-drift tracking with clean giga_rs_flush_to_bypass()!
        double base_ratio = 48000.0 / (double)eng_sr;
        int rates_match = (eng_sr == 48000);
        if (!sl->sink_drift_active && (avail > high_drift || (alt_active && avail < low_drift))) {
            sl->sink_drift_active = 1;
        } else if (sl->sink_drift_active && rates_match && avail >= (target_fill - 192u) && avail <= (target_fill + 192u)) {
            sl->sink_drift_active = 0;
            uint64_t fl = giga_rs_flush_to_bypass(&sl->rs_sink, sl->sink_rs_tmp, 16u);
            if (fl > 0) {
                sink_q_append(sl->sink_q, &sl->sink_q_frames, USBIP_SINK_Q_CAP, sl->sink_rs_tmp, fl);
            }
        }
        if (sl->sink_drift_active || !rates_match) {
            double err = (double)((int64_t)avail - (int64_t)target_fill);
            double nudge = err / (48000.0 * 4.0);
            if (nudge < -0.0025) nudge = -0.0025;
            if (nudge > 0.0025) nudge = 0.0025;
            giga_rs_set_ratio(&sl->rs_sink, base_ratio * (1.0 + nudge));
        }

        uint64_t out_valid = 0;
        if (giga_rs_is_bypass(&sl->rs_sink) && sl->sink_q_frames == 0) {
            uint64_t got = giga_ring_read(sl->ring, out_stereo, frames);
            if (got < frames) {
                memset(out_stereo + got * 2u, 0, (size_t)(frames - got) * 2u * sizeof(float));
                sl->sink_primed = 0;
            }
            if (got > 0) {
                giga_rs_seed(&sl->rs_sink, out_stereo, got);
            }
            out_valid = got;
        } else {
            if (sl->sink_q_frames < frames) {
                uint64_t need_out = frames - sl->sink_q_frames;
                uint64_t q_space = (USBIP_SINK_Q_CAP > sl->sink_q_frames) ? (USBIP_SINK_Q_CAP - sl->sink_q_frames) : 0u;
                uint64_t cur_avail = giga_ring_avail_read(sl->ring);
                uint64_t need_in = giga_rs_is_bypass(&sl->rs_sink)
                    ? need_out
                    : ((uint64_t)ceil((double)need_out * sl->rs_sink.ratio) + 6u);
                if (need_in > 2048u) need_in = 2048u;
                if (need_in > cur_avail) need_in = cur_avail;
                if (giga_rs_is_bypass(&sl->rs_sink) && need_in > q_space) need_in = q_space;
                if (need_in > 0 && q_space > 0) {
                    uint64_t got_in = giga_ring_read(sl->ring, sl->sink_raw_tmp, need_in);
                    if (got_in > 0) {
                        if (giga_rs_is_bypass(&sl->rs_sink)) {
                            sink_q_append(sl->sink_q, &sl->sink_q_frames, USBIP_SINK_Q_CAP, sl->sink_raw_tmp, got_in);
                            giga_rs_seed(&sl->rs_sink, sl->sink_raw_tmp, got_in);
                        } else {
                            uint64_t rf = giga_rs_process(&sl->rs_sink, sl->sink_raw_tmp, got_in, sl->sink_rs_tmp, q_space);
                            if (rf > 0) {
                                sink_q_append(sl->sink_q, &sl->sink_q_frames, USBIP_SINK_Q_CAP, sl->sink_rs_tmp, rf);
                            }
                        }
                    }
                }
            }
            uint64_t take = (frames < sl->sink_q_frames) ? frames : sl->sink_q_frames;
            if (take > 0) {
                memcpy(out_stereo, sl->sink_q, (size_t)take * 2u * sizeof(float));
                sink_q_consume(sl->sink_q, &sl->sink_q_frames, take);
            }
            if (take < frames) {
                memset(out_stereo + take * 2u, 0, (size_t)(frames - take) * 2u * sizeof(float));
                sl->sink_primed = 0;
            }
            out_valid = take;
        }

        if (crossfade_len > 0 && out_valid > 0) {
            uint64_t n = (crossfade_len < out_valid) ? crossfade_len : out_valid;
            for (uint64_t k = 0; k < n; k++) {
                float alpha = (float)k / (float)n;
                out_stereo[k * 2u]      = fade_tail[k * 2u]      * (1.0f - alpha) + out_stereo[k * 2u]      * alpha;
                out_stereo[k * 2u + 1u] = fade_tail[k * 2u + 1u] * (1.0f - alpha) + out_stereo[k * 2u + 1u] * alpha;
            }
        }

        if (sl->sink_fade_in && out_valid > 0) {
            uint64_t fade = (out_valid < 48u) ? out_valid : 48u;
            for (uint64_t k = 0; k < fade; k++) {
                float g = (float)k / (float)fade;
                out_stereo[k * 2u] *= g;
                out_stereo[k * 2u + 1u] *= g;
            }
            sl->sink_fade_in = 0;
        }
        if (!sl->sink_primed && out_valid > 0) {
            uint64_t fade = (out_valid < 48u) ? out_valid : 48u;
            for (uint64_t k = 0; k < fade; k++) {
                uint64_t idx = out_valid - fade + k;
                float g = 1.0f - (float)k / (float)fade;
                out_stereo[idx * 2u] *= g;
                out_stereo[idx * 2u + 1u] *= g;
            }
            sl->sink_fade_in = 1;
            sl->sink_drift_active = 0;
            sl->sink_q_frames = 0;
            giga_rs_reset(&sl->rs_sink, 48000.0, (double)eng_sr);
        }
        return out_valid > 0 ? 1 : 0;
    }
    return 0;
}

int32_t giga_os_usb_ch_get_endpoint_id(int32_t ch_id, wchar_t *out, int cap) {
    if (!out || cap <= 0 || !g_usb_cs_init) return 0;
    out[0] = L'\0';
    for (int i = 15; i < 30; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || !sl->cs_inited || sl->id != ch_id) continue;
        EnterCriticalSection(&sl->meta_cs);
        if (sl->endpoint_id[0]) {
            wcsncpy(out, sl->endpoint_id, (size_t)(cap - 1));
            out[cap - 1] = L'\0';
        }
        LeaveCriticalSection(&sl->meta_cs);
        return out[0] != L'\0' ? 1 : 0;
    }
    return 0;
}

int32_t giga_os_usb_ch_is_streaming(int32_t ch_id) {
    if (InterlockedCompareExchange(&g_usb_running, 0, 0) == 0) return 0;
    for (int i = 15; i < 30; i++) {
        UsbSlot *sl = &g_slots[i];
        if (!sl->in_use || sl->id != ch_id) continue;
        if (InterlockedCompareExchange(&sl->active, 0, 0) == 0) return 0;
        if (InterlockedCompareExchange(&sl->attached, 0, 0) == 0) return 0;
        if (InterlockedCompareExchange(&sl->alt1, 0, 0) != 0) return 1;
        uint64_t last_ms = (uint64_t)InterlockedCompareExchange64(&sl->last_iso_out_ms, 0, 0);
        uint64_t now_ms = GetTickCount64();
        return (last_ms > 0 && now_ms >= last_ms && (now_ms - last_ms) <= 1500u) ? 1 : 0;
    }
    return 0;
}
