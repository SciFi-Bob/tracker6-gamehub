/* MediaCaptureClientLib stand-in for Tobii Game Hub under Wine.
 *
 * Implements the camera-library interface Tobii's processor
 * (tobii_processor_ht1.dll) uses with the Tracker 6, feeding it greyscale
 * frames from the Linux helper t6feed through a shared file (feed.h) instead
 * of Windows' WinRT camera stack, which Wine does not have. Written from the
 * observed interface; no Tobii code.
 *
 * The stand-in runs the helper itself: while the processor has it loaded, a
 * supervisor thread keeps t6feed running (it starts %ProgramData%\tracker6\t6feed,
 * or %TOBII_T6FEED%, whenever the camera is present and the feed is not) and
 * bumps the feed's consumer heartbeat, so t6feed exits soon after Game Hub does.
 * The camera path is the present KSCATEGORY_SENSOR_CAMERA interface that
 * t6cam.sys registers, or %TOBII_T6_DEVICE_PATH%.
 *
 * Log: %TOBII_STANDIN_LOG%, else mcclient-standin.log beside this DLL.
 */
#include <windows.h>
#include <setupapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "feed.h"

#define EXPORT __declspec(dllexport)

/* ---- return codes ---- */
enum { MC_OK = 0, MC_FAIL = -1, MC_BAD_ARG = -5 };

/* ---- shapes the processor passes ---- */
typedef int (*arrived_fn)(const wchar_t *path, const wchar_t *name, void *ctx);
struct callbacks { arrived_fn arrived; void *removed; void *third; };
struct open_params { uint32_t type; uint16_t width, height; };
struct prop { uint32_t id; uint32_t value; };
#define FRAME_NV12_BYTES (T6FEED_SLOT_BYTES * 3 / 2)
#define FRAME_BUFFER_BYTES (FRAME_NV12_BYTES + 4096)

struct frame {                       /* 64 bytes */
    uint8_t *pixels;
    uint32_t width, height, stride;
    uint8_t zero[20];
    uint64_t timestamp_us;
    uint8_t marker[4];               /* 01 ff 00 00 */
    uint32_t constant;               /* 103 */
    uint64_t tail;
};
typedef int (*frame_fn)(struct frame *frame, void *ctx);
_Static_assert(sizeof(struct frame) == 64, "frame must be 64 bytes");
_Static_assert(sizeof(struct callbacks) == 24, "callbacks table is 24 bytes");

struct device {
    uint32_t type;                   /* first field, as the processor expects */
    uint32_t flag23;
    uint32_t mode;
    frame_fn frame_cb;
    void *frame_ctx;
    HANDLE thread;
    volatile LONG stop;
};

struct registration {
    struct callbacks cbs;
    void *ctx;
    HANDLE thread;
    volatile LONG stop;
};

/* ---- state ---- */
static const GUID kSensorCamera = {0x24e552d7, 0x6523, 0x47f7, {0xa6, 0x47, 0xd3, 0x46, 0x5b, 0xf1, 0xf5, 0xca}};
#define FEED_IDLE_EXIT_S 10   /* t6feed exits this long after the heartbeat stops */
#define FEED_STALL_MS 3000    /* no new frame for this long: replace the feed */
static BOOL g_path_fixed;     /* TOBII_T6_DEVICE_PATH given */
static CRITICAL_SECTION g_cs;
static FILE *g_log;
static HMODULE g_self;
static HANDLE g_map_file = INVALID_HANDLE_VALUE, g_map;
static struct t6feed_header *g_feed;
static volatile LONG g_outstanding;  /* frames handed out, not yet returned */
static LARGE_INTEGER g_freq, g_t0;

static const wchar_t kName[] = L"Tobii IR Camera";
static wchar_t g_path[512];

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    fprintf(g_log, "[%10.3f ms] tid %5lu  ", (double)(t.QuadPart - g_t0.QuadPart) * 1000.0 / g_freq.QuadPart,
            GetCurrentThreadId());
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

/* ---- the shared frame ring ---- */
static BOOL alive(const struct t6feed_header *f) {
    return f && __atomic_load_n(&f->magic, __ATOMIC_ACQUIRE) == T6FEED_MAGIC;
}
static BOOL feed_alive(void) { return alive(__atomic_load_n(&g_feed, __ATOMIC_ACQUIRE)); }

/* Map the feed (again). Views are never unmapped: another thread may still be
 * copying from the old one, and a restart only costs one 2 MB view.
 * Caller holds g_cs. */
static BOOL feed_open(BOOL force) {
    if (!force && feed_alive()) return TRUE;
    if (g_map) { CloseHandle(g_map); g_map = NULL; }
    if (g_map_file != INVALID_HANDLE_VALUE) { CloseHandle(g_map_file); g_map_file = INVALID_HANDLE_VALUE; }
    g_map_file = CreateFileW(T6FEED_PATH_WINE, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (g_map_file == INVALID_HANDLE_VALUE) return FALSE;
    g_map = CreateFileMappingW(g_map_file, NULL, PAGE_READWRITE, 0, 0, NULL);
    struct t6feed_header *f = g_map ? MapViewOfFile(g_map, FILE_MAP_WRITE, 0, 0, 0) : NULL;
    if (!alive(f)) {
        if (f) UnmapViewOfFile(f);  /* never published */
        return FALSE;
    }
    __atomic_store_n(&g_feed, f, __ATOMIC_RELEASE);
    logf_("feed opened: %ux%u, %u slots, helper pid %u", f->width, f->height, f->slots, f->helper_pid);
    return TRUE;
}

/* The camera's interface path: the present KSCATEGORY_SENSOR_CAMERA interface of
 * a 2104:0410 (registered by t6cam.sys), which follows the camera to any port. */
static BOOL find_camera(wchar_t *out, size_t len) {
    HDEVINFO set = SetupDiGetClassDevsW(&kSensorCamera, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return FALSE;
    SP_DEVICE_INTERFACE_DATA iface = {sizeof(iface)};
    BOOL found = FALSE;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, NULL, &kSensorCamera, i, &iface); i++) {
        union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; BYTE b[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + 1024]; } u;
        u.d.cbSize = sizeof(u.d);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, &u.d, sizeof(u), NULL, NULL)) continue;
        wchar_t up[512];
        wcsncpy(up, u.d.DevicePath, 511); up[511] = 0;
        _wcsupr(up);
        if (wcsstr(up, L"VID_2104&PID_0410") && wcslen(u.d.DevicePath) < len) {
            wcscpy(out, u.d.DevicePath);
            found = TRUE;
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

/* Start t6feed (a Linux program; Wine runs it directly). It takes the
 * single-instance lock itself, so a spare start just exits. */
static void spawn_feed(void) {
    wchar_t exe[MAX_PATH], data[MAX_PATH], log[MAX_PATH], cmd[2 * MAX_PATH + 64];
    DWORD n = GetEnvironmentVariableW(L"TOBII_T6FEED", exe, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        n = GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
        if (!n || n >= MAX_PATH - 32) return;
        _snwprintf(exe, MAX_PATH, L"%ls\\tracker6\\t6feed", data);
        _snwprintf(log, MAX_PATH, L"%ls\\tracker6\\t6feed.log", data);
    } else {
        _snwprintf(log, MAX_PATH, L"%ls.log", exe);
    }
    /* t6feed wants a Unix path for its log. */
    char *(CDECL *to_unix)(const wchar_t *) =
        (void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name");
    char *unix_log = to_unix ? to_unix(log) : NULL;
    if (unix_log)
        _snwprintf(cmd, sizeof(cmd) / sizeof(*cmd), L"\"%ls\" --watch-consumer %d --log \"%hs\"", exe,
                   FEED_IDLE_EXIT_S, unix_log);
    else
        _snwprintf(cmd, sizeof(cmd) / sizeof(*cmd), L"\"%ls\" --watch-consumer %d", exe, FEED_IDLE_EXIT_S);
    if (unix_log) HeapFree(GetProcessHeap(), 0, unix_log);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, NULL, NULL, &si,
                       &pi)) {
        logf_("started %ls (pid %lu)", exe, pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        logf_("cannot start %ls: error %lu", exe, GetLastError());
    }
}

/* Keeps the feed up for as long as this process uses the library. */
static DWORD WINAPI supervisor_thread(void *p) {
    (void)p;
    uint64_t seen = 0;
    DWORD last_frame = GetTickCount(), last_spawn = 0;
    BOOL had_camera = -1;
    for (;;) {
        wchar_t path[512];
        const BOOL camera = g_path_fixed || find_camera(path, 512);
        if (camera != had_camera) {
            logf_(camera ? "camera present" : "camera not present (t6cam driver installed? tracker plugged in?)");
            had_camera = camera;
        }
        EnterCriticalSection(&g_cs);
        if (camera && !g_path_fixed && wcscmp(path, g_path)) {
            wcscpy(g_path, path);
            logf_("camera path %ls", g_path);
        }
        struct t6feed_header *f = g_feed;
        if (alive(f)) {
            __atomic_add_fetch(&f->consumer_beat, 1, __ATOMIC_RELEASE);
            const uint64_t n = __atomic_load_n(&f->latest, __ATOMIC_ACQUIRE);
            if (n != seen) { seen = n; last_frame = GetTickCount(); }
        }
        const BOOL stalled = alive(f) && GetTickCount() - last_frame > FEED_STALL_MS;
        if (camera && stalled) {
            /* Hung, or killed without clearing its header: start a fresh feed
             * (a live one keeps the lock and the new start just exits). */
            logf_("feed stalled (no frame for %d ms)", FEED_STALL_MS);
            if (GetTickCount() - last_spawn > 5000) { spawn_feed(); last_spawn = GetTickCount(); }
            feed_open(TRUE);
            last_frame = GetTickCount();
        } else if (camera && !feed_open(FALSE)) {
            if (GetTickCount() - last_spawn > 5000) { spawn_feed(); last_spawn = GetTickCount(); }
            last_frame = GetTickCount();
        }
        LeaveCriticalSection(&g_cs);
        Sleep(500);
    }
    return 0;
}

static void start_supervisor(void) {
    static LONG started;
    if (InterlockedExchange(&started, 1)) return;
    HANDLE t = CreateThread(NULL, 0, supervisor_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

/* Wait (up to ms) for the supervisor to have a live feed. */
static BOOL wait_feed(DWORD ms) {
    const DWORD t0 = GetTickCount();
    while (!feed_alive()) {
        if (GetTickCount() - t0 >= ms) return FALSE;
        Sleep(100);
    }
    return TRUE;
}

/* Copy the newest frame newer than *last into dst. */
static BOOL feed_take(uint64_t *last, uint8_t *dst, uint64_t *ts) {
    struct t6feed_header *f = __atomic_load_n(&g_feed, __ATOMIC_ACQUIRE);  /* one view per take */
    if (!alive(f)) return FALSE;
    const uint64_t n = __atomic_load_n(&f->latest, __ATOMIC_ACQUIRE);
    if (n == 0 || n == *last) return FALSE;
    const unsigned s = (unsigned)(n % T6FEED_SLOTS);
    if (__atomic_load_n(&f->slot[s].seq, __ATOMIC_ACQUIRE) != n) return FALSE;
    memcpy(dst, t6feed_pixels(f, s), T6FEED_SLOT_BYTES);
    *ts = f->slot[s].timestamp_us;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&f->slot[s].seq, __ATOMIC_ACQUIRE) != n) return FALSE;  /* overwritten meanwhile */
    *last = n;
    return TRUE;
}

/* ---- threads ---- */
static DWORD WINAPI announce_thread(void *p) {
    struct registration *r = p;
    /* The camera "arrives" once its interface is present (so the processor's
     * own device lookups succeed) and frames are flowing, as Windows would
     * announce a plugged-in device. The processor opens it from inside this
     * callback, on this thread. */
    wchar_t path[512] = L"";
    while (!r->stop) {
        EnterCriticalSection(&g_cs);
        wcscpy(path, g_path);
        LeaveCriticalSection(&g_cs);
        if (path[0] && feed_alive()) break;
        Sleep(250);
    }
    if (r->stop || !r->cbs.arrived) return 0;
    logf_("-> arrived(%ls, %ls, %p)", path, kName, r->ctx);
    const int rc = r->cbs.arrived(path, kName, r->ctx);
    logf_("<- arrived = %d", rc);
    return 0;
}

static DWORD WINAPI stream_thread(void *p) {
    struct device *d = p;
    uint64_t last = 0, delivered = 0, dropped = 0;
    LARGE_INTEGER report; QueryPerformanceCounter(&report);
    timeBeginPeriod(1);
    while (!d->stop) {
        if (g_outstanding > 16) { Sleep(1); continue; }  /* the processor is behind: let the ring move on */
        /* The real library hands out NV12-sized buffers (960x536x1.5 = 771840
         * bytes, seen on Windows) and the processor reads all of it: luma from
         * the feed, then a neutral chroma plane, plus a little padding. */
        uint8_t *pixels = malloc(FRAME_BUFFER_BYTES);
        uint64_t ts = 0;
        if (!pixels) { Sleep(1); continue; }
        memset(pixels + T6FEED_SLOT_BYTES, 0x80, FRAME_BUFFER_BYTES - T6FEED_SLOT_BYTES);
        if (!feed_take(&last, pixels, &ts)) {  /* the supervisor replaces a dead feed */
            free(pixels);
            Sleep(1);
            continue;
        }
        struct frame *f = calloc(1, sizeof(*f));
        if (!f) { free(pixels); continue; }
        f->pixels = pixels;
        f->width = T6FEED_WIDTH;
        f->height = T6FEED_HEIGHT;
        f->stride = T6FEED_STRIDE;
        f->timestamp_us = ts;
        f->marker[0] = 0x01; f->marker[1] = 0xff;
        f->constant = 103;
        InterlockedIncrement(&g_outstanding);
        const int kept = d->frame_cb ? d->frame_cb(f, d->frame_ctx) : 0;
        if (!kept) { free(f->pixels); free(f); InterlockedDecrement(&g_outstanding); ++dropped; }
        else ++delivered;
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        if (now.QuadPart - report.QuadPart >= 5 * g_freq.QuadPart) {
            logf_("stream: %llu frames delivered, %llu refused, %ld outstanding",
                  (unsigned long long)delivered, (unsigned long long)dropped, g_outstanding);
            report = now;
        }
    }
    timeEndPeriod(1);
    return 0;
}

static void stop_stream(struct device *d) {
    if (!d || !d->thread) return;
    InterlockedExchange(&d->stop, 1);
    WaitForSingleObject(d->thread, 5000);
    CloseHandle(d->thread);
    d->thread = NULL;
}

/* ---- the interface ---- */
EXPORT int mcclient_init(void) { logf_("mcclient_init"); return MC_OK; }

EXPORT int mcclient_exit(void) { logf_("mcclient_exit"); return MC_OK; }

EXPORT void mcclient_set_log_callback(void *fn, void *ctx) { logf_("mcclient_set_log_callback(%p, %p)", fn, ctx); }

EXPORT int mcclient_get_targeted_location(int *out) {
    if (!out) return MC_BAD_ARG;
    *out = 1;
    logf_("mcclient_get_targeted_location -> 1");
    return MC_OK;
}

EXPORT int mcclient_regiester_for_device_callbacks(void **handle, const struct callbacks *cbs, void *ctx) {
    if (!handle || !cbs) return MC_BAD_ARG;
    struct registration *r = calloc(1, sizeof(*r));
    if (!r) return MC_FAIL;
    r->cbs = *cbs;
    r->ctx = ctx;
    start_supervisor();
    r->thread = CreateThread(NULL, 0, announce_thread, r, 0, NULL);
    *handle = r;
    logf_("mcclient_regiester_for_device_callbacks(arrived %p, ctx %p) -> %p", cbs->arrived, ctx, r);
    return MC_OK;
}

EXPORT int mcclient_unregiester_device_callbacks(void *handle) {
    struct registration *r = handle;
    logf_("mcclient_unregiester_device_callbacks(%p)", handle);
    if (!r) return MC_BAD_ARG;
    InterlockedExchange(&r->stop, 1);
    /* The announce thread may be the caller (unregistering from inside the
     * arrival callback): never wait on ourselves. */
    if (r->thread && GetThreadId(r->thread) != GetCurrentThreadId()) WaitForSingleObject(r->thread, 5000);
    if (r->thread) CloseHandle(r->thread);
    free(r);
    return MC_OK;
}

EXPORT int mcclient_get_device_capabilities(const wchar_t *path, uint32_t *out) {
    if (!path || !out) return MC_BAD_ARG;
    *out = 0x00000100;
    logf_("mcclient_get_device_capabilities(%ls) -> 0x100", path);
    return MC_OK;
}

EXPORT unsigned char mcclient_is_vidpid_used_by_device(const wchar_t *path, const wchar_t *vid, const wchar_t *pid) {
    if (!path || !vid || !pid) return 0;
    wchar_t want[64], up[512];
    _snwprintf(want, 64, L"VID_%ls&PID_%ls", vid, pid);
    _wcsupr(want);
    wcsncpy(up, path, 511); up[511] = 0;
    _wcsupr(up);
    const unsigned char yes = wcsstr(up, want) != NULL;
    logf_("mcclient_is_vidpid_used_by_device(%ls, %ls, %ls) -> %d", path, vid, pid, yes);
    return yes;
}

EXPORT int mcclient_device_open(struct device **out, const wchar_t *path, const struct open_params *p) {
    if (!out || !path) return MC_BAD_ARG;
    start_supervisor();
    const BOOL ok = wait_feed(5000);
    logf_("mcclient_device_open(%ls, type %u, %ux%u) feed %s", path, p ? p->type : 0, p ? p->width : 0,
          p ? p->height : 0, ok ? "ok" : "MISSING");
    if (!ok) return MC_FAIL;
    struct device *d = calloc(1, sizeof(*d));
    if (!d) return MC_FAIL;
    d->type = p ? p->type : 1;
    *out = d;
    return MC_OK;
}

EXPORT int mcclient_device_close(struct device *d) {
    logf_("mcclient_device_close(%p)", d);
    if (!d) return MC_BAD_ARG;
    stop_stream(d);
    free(d);
    return MC_OK;
}

EXPORT int mcclient_set_dev_property(struct device *d, struct prop *p) {
    if (!d || !p) return MC_BAD_ARG;
    int rc = MC_OK;
    switch (p->id) {
    case 23: d->flag23 = p->value != 0; break;
    case 16:
    case 9: d->mode = p->value; if (p->value != 11) rc = MC_FAIL; break;  /* only qHD 120 Hz IR exists here */
    default: rc = MC_FAIL; break;
    }
    logf_("mcclient_set_dev_property(%u = %u) -> %d", p->id, p->value, rc);
    return rc;
}

EXPORT int mcclient_get_dev_property(struct device *d, struct prop *p) {
    if (!d || !p) return MC_BAD_ARG;
    int rc = MC_OK;
    switch (p->id) {
    case 22: p->value = 26; break;       /* best colour mode: none */
    case 19: p->value = 0x1301; break;   /* "llc": on, as the Tracker 6 reported */
    case 17: case 21: p->value = 0; break;
    default: rc = MC_FAIL; break;
    }
    logf_("mcclient_get_dev_property(%u) -> %d, value %u (0x%x)", p->id, rc, p->value, p->value);
    return rc;
}

EXPORT int mcclient_register_for_excl_ctrl_status_event(struct device *d, void *cb, void *ctx) {
    logf_("mcclient_register_for_excl_ctrl_status_event(%p, %p, %p)", d, cb, ctx);
    return d ? MC_OK : MC_BAD_ARG;
}
EXPORT int mcclient_unregister_for_excl_ctrl_status_event(struct device *d) { (void)d; return MC_OK; }
EXPORT int mcclient_register_for_unsupported_format_status_event(struct device *d, void *cb, void *ctx) {
    logf_("mcclient_register_for_unsupported_format_status_event(%p, %p, %p)", d, cb, ctx);
    return d ? MC_OK : MC_BAD_ARG;
}
EXPORT int mcclient_unregister_for_unsupported_format_status_event(struct device *d) { (void)d; return MC_OK; }
EXPORT int mcclient_register_for_callback_perf_log_event(void *a, void *b) { (void)a; (void)b; return MC_OK; }
EXPORT int mcclient_unregister_for_callback_perf_log_event(void) { return MC_OK; }

EXPORT int mcclient_start_streaming_ex(struct device *d, frame_fn cb, void *ctx, int flag) {
    logf_("mcclient_start_streaming_ex(%p, cb %p, ctx %p, flag %d)", d, cb, ctx, flag);
    if (!d || !cb) return MC_BAD_ARG;
    stop_stream(d);
    d->frame_cb = cb;
    d->frame_ctx = ctx;
    d->stop = 0;
    d->thread = CreateThread(NULL, 0, stream_thread, d, 0, NULL);
    return d->thread ? MC_OK : MC_FAIL;
}

EXPORT int mcclient_stop_streaming_ex(struct device *d) {
    logf_("mcclient_stop_streaming_ex(%p)", d);
    if (!d) return MC_BAD_ARG;
    stop_stream(d);
    return MC_OK;
}

EXPORT int mcclient_return_frame(struct frame *f) {
    if (!f) return MC_BAD_ARG;
    free(f->pixels);
    free(f);
    InterlockedDecrement(&g_outstanding);
    return MC_OK;
}

/* Not called with the Tracker 6: report failure, log the call. */
#define UNUSED_EXPORT(name) \
    EXPORT int name(void *a, void *b, void *c, void *d) { (void)a; (void)b; (void)c; (void)d; \
        logf_("%s (not implemented)", #name); return MC_FAIL; }
UNUSED_EXPORT(mcclient_get_device_locations)
UNUSED_EXPORT(mcclient_get_exposure)
UNUSED_EXPORT(mcclient_get_iso_speed)
UNUSED_EXPORT(mcclient_get_source_group_type)
UNUSED_EXPORT(mcclient_get_source_group_type_for_vid_pid)
UNUSED_EXPORT(mcclient_register_for_rgb_status_event)
UNUSED_EXPORT(mcclient_register_for_rgb_stopped_event)
UNUSED_EXPORT(mcclient_set_exposure)
UNUSED_EXPORT(mcclient_set_iso_speed)
UNUSED_EXPORT(mcclient_set_led_power)
UNUSED_EXPORT(mcclient_start_streaming)
UNUSED_EXPORT(mcclient_stop_streaming)
UNUSED_EXPORT(mcclient_unregister_for_rgb_status_event)
UNUSED_EXPORT(mcclient_unregister_for_rgb_stopped_event)

/* The one C++ export: int mcclient_get_led_power(mcclient_device *, unsigned *). */
int standin_get_led_power(void *d, unsigned *out) {
    (void)d;
    if (out) *out = 1;
    logf_("mcclient_get_led_power -> 1");
    return MC_OK;
}
__asm__(".section .drectve\n"
        ".ascii \" -export:\\\"?mcclient_get_led_power@@YAHPEAUmcclient_device@@PEAI@Z\\\"=standin_get_led_power\"\n"
        ".text\n");

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = inst;
        InitializeCriticalSection(&g_cs);
        QueryPerformanceFrequency(&g_freq);
        QueryPerformanceCounter(&g_t0);
        wchar_t path[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"TOBII_STANDIN_LOG", path, MAX_PATH);
        if (!n || n >= MAX_PATH) {
            GetModuleFileNameW(inst, path, MAX_PATH);
            wchar_t *s = wcsrchr(path, L'\\');
            wcscpy(s ? s + 1 : path, L"mcclient-standin.log");
        }
        g_log = _wfopen(path, L"a");
        wchar_t custom[512];
        n = GetEnvironmentVariableW(L"TOBII_T6_DEVICE_PATH", custom, 512);
        if (n && n < 512) { wcscpy(g_path, custom); g_path_fixed = TRUE; }
        logf_("==== MediaCaptureClientLib stand-in loaded (pid %lu)", GetCurrentProcessId());
    } else if (reason == DLL_PROCESS_DETACH) {
        logf_("==== unloaded");
    }
    return TRUE;
}
