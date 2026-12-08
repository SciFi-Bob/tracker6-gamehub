/* t6start.exe: starts Tobii Game Hub (hidden, as Windows does at login) once
 * the Tracker 6 is ready in this Wine prefix.
 *
 * At a cold prefix start Wine enumerates USB devices in the background, and
 * the camera's interfaces (registered by t6cam.sys) appear a few seconds
 * later. Game Hub looks for the camera once at startup and is not told when
 * it arrives, so it must start after the interfaces exist. Waits up to
 * 20 s; without a tracker it starts Game Hub anyway, which then shows its
 * normal "no tracker" state.
 *
 * It first checks that Game Hub still has our camera stand-in: a Game Hub
 * update (Velopack) replaces the whole app folder, Tobii's
 * MediaCaptureClientLib.dll included. When it finds Tobii's file it keeps it
 * as MediaCaptureClientLib_real.dll and puts back the stand-in kept in
 * %ProgramData%\tracker6; an older stand-in is just replaced.
 *
 * Log: %ProgramData%\tracker6\t6start.log
 */
#include <windows.h>
#include <setupapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static const GUID kSensorCamera = {0x24e552d7, 0x6523, 0x47f7, {0xa6, 0x47, 0xd3, 0x46, 0x5b, 0xf1, 0xf5, 0xca}};
/* A string only the stand-in contains (its first log line). */
static const char kStandinMark[] = "MediaCaptureClientLib stand-in loaded";
static FILE *g_log;

static void logf_(const char *fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "%02u:%02u:%02u.%03u ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log);
    fflush(g_log);
}

static BOOL camera_present(void) {
    HDEVINFO set = SetupDiGetClassDevsW(&kSensorCamera, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return FALSE;
    SP_DEVICE_INTERFACE_DATA iface = {sizeof(iface)};
    BOOL found = FALSE;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, NULL, &kSensorCamera, i, &iface); i++) {
        union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; BYTE b[sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) + 1024]; } u;
        u.d.cbSize = sizeof(u.d);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &iface, &u.d, sizeof(u), NULL, NULL)) continue;
        _wcsupr(u.d.DevicePath);
        found = wcsstr(u.d.DevicePath, L"VID_2104&PID_0410") != NULL;
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

/* The whole file, or NULL. Free with HeapFree. */
static BYTE *read_file(const wchar_t *path, DWORD *size) {
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER len;
    BYTE *buf = NULL;
    DWORD got = 0;
    if (GetFileSizeEx(f, &len) && len.QuadPart > 0 && len.QuadPart < (64 << 20) &&
        (buf = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)len.QuadPart)) &&
        (!ReadFile(f, buf, (DWORD)len.QuadPart, &got, NULL) || got != (DWORD)len.QuadPart)) {
        HeapFree(GetProcessHeap(), 0, buf);
        buf = NULL;
    }
    CloseHandle(f);
    if (buf) *size = got;
    return buf;
}

static BOOL contains(const BYTE *buf, DWORD size, const char *s) {
    const DWORD n = (DWORD)strlen(s);
    for (DWORD i = 0; i + n <= size; i++)
        if (buf[i] == (BYTE)s[0] && !memcmp(buf + i, s, n)) return TRUE;
    return FALSE;
}

static BOOL gamehub_running(void) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return FALSE;
    PROCESSENTRY32W pe = {sizeof(pe)};
    BOOL found = FALSE;
    for (BOOL more = Process32FirstW(snap, &pe); more && !found; more = Process32NextW(snap, &pe))
        found = !_wcsicmp(pe.szExeFile, L"TobiiGameHub.exe");
    CloseHandle(snap);
    return found;
}

/* Puts the stand-in back in Game Hub's folder if a Game Hub update replaced it. */
static void repair_standin(const wchar_t *gamehub_dir, const wchar_t *programdata) {
    wchar_t master[MAX_PATH], dll[MAX_PATH], real[MAX_PATH], tmp[MAX_PATH];
    _snwprintf(master, MAX_PATH, L"%ls\\tracker6\\MediaCaptureClientLib.dll", programdata);
    _snwprintf(dll, MAX_PATH, L"%ls\\MediaCaptureClientLib.dll", gamehub_dir);
    _snwprintf(real, MAX_PATH, L"%ls\\MediaCaptureClientLib_real.dll", gamehub_dir);
    _snwprintf(tmp, MAX_PATH, L"%ls\\MediaCaptureClientLib.dll.tracker6-new", gamehub_dir);

    DWORD master_size = 0, dll_size = 0;
    BYTE *want = read_file(master, &master_size);
    if (!want) { logf_("no stand-in copy in %ls; can't check Game Hub's camera library", master); return; }
    BYTE *have = read_file(dll, &dll_size);
    const BOOL same = have && dll_size == master_size && !memcmp(have, want, master_size);
    const BOOL tobii = have && !contains(have, dll_size, kStandinMark);
    HeapFree(GetProcessHeap(), 0, want);
    if (have) HeapFree(GetProcessHeap(), 0, have);
    if (same) return;

    if (gamehub_running()) { logf_("Game Hub's camera library needs updating, but Game Hub is running; left for next time"); return; }
    if (tobii) {
        /* Never replace Tobii's file without keeping it. */
        if (!CopyFileW(dll, real, FALSE)) { logf_("cannot keep Tobii's camera library: error %lu", GetLastError()); return; }
        logf_("Game Hub has Tobii's camera library again (a Game Hub update?); kept it as MediaCaptureClientLib_real.dll");
    }
    if (CopyFileW(master, tmp, FALSE) && MoveFileExW(tmp, dll, MOVEFILE_REPLACE_EXISTING))
        logf_(tobii ? "camera stand-in put back" : have ? "camera stand-in updated" : "camera stand-in installed");
    else {
        logf_("cannot install the camera stand-in: error %lu", GetLastError());
        DeleteFileW(tmp);
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show) {
    (void)inst; (void)prev; (void)args; (void)show;
    wchar_t programdata[MAX_PATH], data[MAX_PATH], path[MAX_PATH], dir[MAX_PATH], cmd[MAX_PATH + 16];
    DWORD n = GetEnvironmentVariableW(L"ProgramData", programdata, MAX_PATH);
    if (!n || n >= MAX_PATH - 64) programdata[0] = 0;
    if (programdata[0]) {
        _snwprintf(path, MAX_PATH, L"%ls\\tracker6\\t6start.log", programdata);
        g_log = _wfopen(path, L"a");
    }
    n = GetEnvironmentVariableW(L"LOCALAPPDATA", data, MAX_PATH);
    if (!n || n >= MAX_PATH - 64) { logf_("LOCALAPPDATA not set"); return 1; }
    _snwprintf(dir, MAX_PATH, L"%ls\\TobiiGameHub\\current", data);
    _snwprintf(path, MAX_PATH, L"%ls\\TobiiGameHub.exe", dir);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) { logf_("Game Hub not installed (%ls)", path); return 1; }
    if (programdata[0]) repair_standin(dir, programdata);

    const DWORD t0 = GetTickCount();
    BOOL ready;
    while (!(ready = camera_present()) && GetTickCount() - t0 < 20000) Sleep(250);
    logf_(ready ? "tracker ready after %lu ms" : "no tracker after %lu ms; starting Game Hub anyway",
          GetTickCount() - t0);

    _snwprintf(cmd, sizeof(cmd) / sizeof(*cmd), L"\"%ls\" -hidden", path);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(path, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        logf_("cannot start %ls: error %lu", path, GetLastError());
        return 1;
    }
    logf_("started Game Hub (pid %lu)", pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 0;
}
