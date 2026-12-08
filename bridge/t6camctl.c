/* t6camctl.dll: the DirectShow side of the Tracker 6 for Tobii Game Hub under
 * Wine.
 *
 * Game Hub sets the camera's roll (mount orientation) by binding the moniker
 * "@device:pnp:<device path>" to a filter and calling IAMCameraControl::Set
 * (CameraControl_Roll). On Windows that filter is the kernel-streaming proxy;
 * here the device interface's registry key names this object instead (the
 * camera driver's t6cam.inf writes it). It is a minimal filter: it answers
 * camera-control calls, keeps the roll, logs every call and passes the
 * requested roll to the Linux helper through the feed header (roll_request).
 * It has no pins and streams nothing; frames go through the
 * MediaCaptureClientLib stand-in.
 *
 * Log: %TOBII_CAMCTL_LOG%, else t6camctl.log beside this DLL.
 */
#define COBJMACROS
#define CINTERFACE
#include <windows.h>
#include <ocidl.h>
#include <strmif.h>
#include <vfwmsgs.h>
#ifndef E_PROP_ID_UNSUPPORTED
#define E_PROP_ID_UNSUPPORTED HRESULT_FROM_WIN32(ERROR_NOT_FOUND)
#endif
#include <stdarg.h>
#include <stdio.h>

#include "feed.h"

/* {84197ADD-0D8D-4558-9DFB-947302AD20B4} */
static const CLSID CLSID_T6CameraControl =
    {0x84197add, 0x0d8d, 0x4558, {0x9d, 0xfb, 0x94, 0x73, 0x02, 0xad, 0x20, 0xb4}};

static HMODULE g_module;
static LONG g_objects, g_locks;
static FILE *g_log;
static CRITICAL_SECTION g_log_cs;

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_log_cs);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d tid %5lu  ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
            GetCurrentThreadId());
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_log_cs);
}

static void open_log(void) {
    WCHAR path[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"TOBII_CAMCTL_LOG", path, MAX_PATH);
    if (!n || n >= MAX_PATH) {
        n = GetModuleFileNameW(g_module, path, MAX_PATH);
        WCHAR *slash = wcsrchr(path, L'\\');
        if (!n || !slash || slash - path + 14 >= MAX_PATH) return;
        wcscpy(slash + 1, L"t6camctl.log");
    }
    g_log = _wfopen(path, L"a");
    logf_("==== t6camctl loaded (pid %lu)", GetCurrentProcessId());
}

/* Tracker 6 roll: 2 = upright (top mount), 1 = turned 180 degrees, 3 and 0 = mirrors. */
enum { ROLL_MIN = 0, ROLL_MAX = 3, ROLL_DEFAULT = 2 };

static void pass_roll_to_helper(LONG roll) {
    HANDLE file = CreateFileW(T6FEED_PATH_WINE, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (file == INVALID_HANDLE_VALUE) { logf_("  (camera helper not running; roll kept here only)"); return; }
    HANDLE map = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, 0, NULL);
    struct t6feed_header *h = map ? MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, sizeof(*h)) : NULL;
    if (h && h->magic == T6FEED_MAGIC) {
        InterlockedExchange((volatile LONG *)&h->roll_request, roll + 1);
        logf_("  roll %ld passed to the camera helper (pid %u)", roll, h->helper_pid);
    } else {
        logf_("  (camera helper's feed not ready; roll kept here only)");
    }
    if (h) UnmapViewOfFile(h);
    if (map) CloseHandle(map);
    CloseHandle(file);
}

struct camctl {
    IBaseFilter IBaseFilter_iface;
    IPersistPropertyBag IPersistPropertyBag_iface;
    IAMCameraControl IAMCameraControl_iface;
    LONG ref;
    LONG roll;
    IFilterGraph *graph;
    FILTER_STATE state;
    WCHAR name[128];
};

static struct camctl *from_filter(IBaseFilter *i) { return CONTAINING_RECORD(i, struct camctl, IBaseFilter_iface); }
static struct camctl *from_bag(IPersistPropertyBag *i) { return CONTAINING_RECORD(i, struct camctl, IPersistPropertyBag_iface); }
static struct camctl *from_cc(IAMCameraControl *i) { return CONTAINING_RECORD(i, struct camctl, IAMCameraControl_iface); }

static const char *iid_name(REFIID iid) {
    static char buf[40];
    snprintf(buf, sizeof buf, "{%08lx-%04x-%04x-%02x%02x-...}", iid->Data1, iid->Data2, iid->Data3,
             iid->Data4[0], iid->Data4[1]);
    return buf;
}

static HRESULT camctl_qi(struct camctl *c, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IPersist) || IsEqualIID(iid, &IID_IMediaFilter) ||
        IsEqualIID(iid, &IID_IBaseFilter))
        *out = &c->IBaseFilter_iface;
    else if (IsEqualIID(iid, &IID_IPersistPropertyBag))
        *out = &c->IPersistPropertyBag_iface;
    else if (IsEqualIID(iid, &IID_IAMCameraControl))
        *out = &c->IAMCameraControl_iface;
    else {
        *out = NULL;
        logf_("QueryInterface %s -> E_NOINTERFACE", iid_name(iid));
        return E_NOINTERFACE;
    }
    InterlockedIncrement(&c->ref);
    return S_OK;
}

static ULONG camctl_release(struct camctl *c) {
    LONG r = InterlockedDecrement(&c->ref);
    if (!r) {
        logf_("filter released");
        HeapFree(GetProcessHeap(), 0, c);
        InterlockedDecrement(&g_objects);
    }
    return r;
}

/* ---- IBaseFilter (no pins; state is kept but nothing streams) ---- */
static HRESULT WINAPI f_QueryInterface(IBaseFilter *i, REFIID iid, void **out) { return camctl_qi(from_filter(i), iid, out); }
static ULONG WINAPI f_AddRef(IBaseFilter *i) { return InterlockedIncrement(&from_filter(i)->ref); }
static ULONG WINAPI f_Release(IBaseFilter *i) { return camctl_release(from_filter(i)); }
static HRESULT WINAPI f_GetClassID(IBaseFilter *i, CLSID *clsid) {
    if (!clsid) return E_POINTER;
    *clsid = CLSID_T6CameraControl;
    return S_OK;
}
static HRESULT WINAPI f_Stop(IBaseFilter *i) { from_filter(i)->state = State_Stopped; return S_OK; }
static HRESULT WINAPI f_Pause(IBaseFilter *i) { from_filter(i)->state = State_Paused; return S_OK; }
static HRESULT WINAPI f_Run(IBaseFilter *i, REFERENCE_TIME start) { from_filter(i)->state = State_Running; return S_OK; }
static HRESULT WINAPI f_GetState(IBaseFilter *i, DWORD timeout, FILTER_STATE *state) {
    if (!state) return E_POINTER;
    *state = from_filter(i)->state;
    return S_OK;
}
static HRESULT WINAPI f_SetSyncSource(IBaseFilter *i, IReferenceClock *clock) { return S_OK; }
static HRESULT WINAPI f_GetSyncSource(IBaseFilter *i, IReferenceClock **clock) {
    if (!clock) return E_POINTER;
    *clock = NULL;
    return S_OK;
}
static HRESULT WINAPI f_EnumPins(IBaseFilter *i, IEnumPins **pins) {
    logf_("EnumPins -> E_NOTIMPL (no pins)");
    if (pins) *pins = NULL;
    return E_NOTIMPL;
}
static HRESULT WINAPI f_FindPin(IBaseFilter *i, LPCWSTR id, IPin **pin) {
    if (pin) *pin = NULL;
    return VFW_E_NOT_FOUND;
}
static HRESULT WINAPI f_QueryFilterInfo(IBaseFilter *i, FILTER_INFO *info) {
    struct camctl *c = from_filter(i);
    if (!info) return E_POINTER;
    lstrcpynW(info->achName, c->name, ARRAYSIZE(info->achName));
    info->pGraph = c->graph;
    if (c->graph) IFilterGraph_AddRef(c->graph);
    return S_OK;
}
static HRESULT WINAPI f_JoinFilterGraph(IBaseFilter *i, IFilterGraph *graph, LPCWSTR name) {
    struct camctl *c = from_filter(i);
    c->graph = graph;  /* not referenced, as DirectShow filters do */
    if (name) lstrcpynW(c->name, name, ARRAYSIZE(c->name));
    return S_OK;
}
static HRESULT WINAPI f_QueryVendorInfo(IBaseFilter *i, LPWSTR *info) {
    if (info) *info = NULL;
    return E_NOTIMPL;
}
static IBaseFilterVtbl filter_vtbl = {
    f_QueryInterface, f_AddRef, f_Release, f_GetClassID, f_Stop, f_Pause, f_Run, f_GetState,
    f_SetSyncSource, f_GetSyncSource, f_EnumPins, f_FindPin, f_QueryFilterInfo, f_JoinFilterGraph,
    f_QueryVendorInfo,
};

/* ---- IPersistPropertyBag (the moniker hands over the device's property bag) ---- */
static HRESULT WINAPI b_QueryInterface(IPersistPropertyBag *i, REFIID iid, void **out) { return camctl_qi(from_bag(i), iid, out); }
static ULONG WINAPI b_AddRef(IPersistPropertyBag *i) { return InterlockedIncrement(&from_bag(i)->ref); }
static ULONG WINAPI b_Release(IPersistPropertyBag *i) { return camctl_release(from_bag(i)); }
static HRESULT WINAPI b_GetClassID(IPersistPropertyBag *i, CLSID *clsid) { return f_GetClassID(&from_bag(i)->IBaseFilter_iface, clsid); }
static HRESULT WINAPI b_InitNew(IPersistPropertyBag *i) { return S_OK; }
static HRESULT WINAPI b_Load(IPersistPropertyBag *i, IPropertyBag *bag, IErrorLog *errors) {
    struct camctl *c = from_bag(i);
    VARIANT v;
    VariantInit(&v);
    V_VT(&v) = VT_BSTR;
    if (bag && SUCCEEDED(IPropertyBag_Read(bag, L"DevicePath", &v, NULL))) {
        logf_("bound to %ls", V_BSTR(&v));
        VariantClear(&v);
    }
    VariantInit(&v);
    V_VT(&v) = VT_BSTR;
    if (bag && SUCCEEDED(IPropertyBag_Read(bag, L"FriendlyName", &v, NULL))) {
        lstrcpynW(c->name, V_BSTR(&v), ARRAYSIZE(c->name));
        VariantClear(&v);
    }
    return S_OK;
}
static HRESULT WINAPI b_Save(IPersistPropertyBag *i, IPropertyBag *bag, BOOL clear_dirty, BOOL save_all) { return E_NOTIMPL; }
static IPersistPropertyBagVtbl bag_vtbl = {
    b_QueryInterface, b_AddRef, b_Release, b_GetClassID, b_InitNew, b_Load, b_Save,
};

/* ---- IAMCameraControl: roll is real (kept and passed on); nothing else is supported ---- */
static HRESULT WINAPI c_QueryInterface(IAMCameraControl *i, REFIID iid, void **out) { return camctl_qi(from_cc(i), iid, out); }
static ULONG WINAPI c_AddRef(IAMCameraControl *i) { return InterlockedIncrement(&from_cc(i)->ref); }
static ULONG WINAPI c_Release(IAMCameraControl *i) { return camctl_release(from_cc(i)); }
static HRESULT WINAPI c_GetRange(IAMCameraControl *i, LONG prop, LONG *min, LONG *max, LONG *step, LONG *def, LONG *flags) {
    if (prop != CameraControl_Roll) { logf_("GetRange(%ld) -> unsupported", prop); return E_PROP_ID_UNSUPPORTED; }
    if (!min || !max || !step || !def || !flags) return E_POINTER;
    *min = ROLL_MIN; *max = ROLL_MAX; *step = 1; *def = ROLL_DEFAULT; *flags = CameraControl_Flags_Manual;
    logf_("GetRange(roll) -> %d..%d, default %d", ROLL_MIN, ROLL_MAX, ROLL_DEFAULT);
    return S_OK;
}
static HRESULT WINAPI c_Set(IAMCameraControl *i, LONG prop, LONG value, LONG flags) {
    struct camctl *c = from_cc(i);
    if (prop != CameraControl_Roll) { logf_("Set(%ld, %ld, flags %ld) -> unsupported", prop, value, flags); return E_PROP_ID_UNSUPPORTED; }
    if (value < ROLL_MIN || value > ROLL_MAX) { logf_("Set(roll %ld) -> out of range", value); return E_INVALIDARG; }
    logf_("Set(roll %ld, flags %ld)", value, flags);
    c->roll = value;
    pass_roll_to_helper(value);
    return S_OK;
}
static HRESULT WINAPI c_Get(IAMCameraControl *i, LONG prop, LONG *value, LONG *flags) {
    struct camctl *c = from_cc(i);
    if (prop != CameraControl_Roll) { logf_("Get(%ld) -> unsupported", prop); return E_PROP_ID_UNSUPPORTED; }
    if (!value || !flags) return E_POINTER;
    *value = c->roll;
    *flags = CameraControl_Flags_Manual;
    logf_("Get(roll) -> %ld", c->roll);
    return S_OK;
}
static IAMCameraControlVtbl cc_vtbl = {
    c_QueryInterface, c_AddRef, c_Release, c_GetRange, c_Set, c_Get,
};

/* ---- class factory ---- */
static HRESULT WINAPI cf_QueryInterface(IClassFactory *i, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IClassFactory)) { *out = i; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI cf_AddRef(IClassFactory *i) { return 2; }
static ULONG WINAPI cf_Release(IClassFactory *i) { return 1; }
static HRESULT WINAPI cf_CreateInstance(IClassFactory *i, IUnknown *outer, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (outer) return CLASS_E_NOAGGREGATION;
    struct camctl *c = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*c));
    if (!c) return E_OUTOFMEMORY;
    c->IBaseFilter_iface.lpVtbl = &filter_vtbl;
    c->IPersistPropertyBag_iface.lpVtbl = &bag_vtbl;
    c->IAMCameraControl_iface.lpVtbl = &cc_vtbl;
    c->ref = 1;
    c->roll = ROLL_DEFAULT;
    c->state = State_Stopped;
    lstrcpyW(c->name, L"Tobii IR Camera");
    InterlockedIncrement(&g_objects);
    logf_("filter created");
    HRESULT hr = camctl_qi(c, iid, out);
    camctl_release(c);
    return hr;
}
static HRESULT WINAPI cf_LockServer(IClassFactory *i, BOOL lock) {
    if (lock) InterlockedIncrement(&g_locks); else InterlockedDecrement(&g_locks);
    return S_OK;
}
static IClassFactoryVtbl cf_vtbl = { cf_QueryInterface, cf_AddRef, cf_Release, cf_CreateInstance, cf_LockServer };
static IClassFactory g_factory = { &cf_vtbl };

__declspec(dllexport) HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void **out) {
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualCLSID(clsid, &CLSID_T6CameraControl)) return CLASS_E_CLASSNOTAVAILABLE;
    return IClassFactory_QueryInterface(&g_factory, iid, out);
}

__declspec(dllexport) HRESULT WINAPI DllCanUnloadNow(void) {
    return (g_objects || g_locks) ? S_FALSE : S_OK;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, void *reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = inst;
        DisableThreadLibraryCalls(inst);
        InitializeCriticalSection(&g_log_cs);
        open_log();
    } else if (reason == DLL_PROCESS_DETACH && g_log) {
        logf_("==== unloaded");
        fclose(g_log);
        g_log = NULL;
    }
    return TRUE;
}
