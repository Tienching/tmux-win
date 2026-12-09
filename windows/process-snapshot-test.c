/* Test the actual native cache implementation without touching any server. */
#include <winsock2.h>
#include <windows.h>
#include <tlhelp32.h>
#include <assert.h>
#include <stdio.h>
static ULONGLONG clock_ms;
static int opened, closed, fail_snapshot, fail_first, enumerations, entries;
static int launcher_exited;
static size_t index_entry;
static const struct {
    DWORD pid, parent, creation;
    const wchar_t *name;
} processes[] = {
    { 10, 1, 200, L"shell.exe" },
    { 30, 10, 100, L"csrss.exe" }, /* Parent PID was reused. */
    { 40, 10, 201, L"conhost.exe" },
    { 20, 10, 300, L"child.exe" },
    { 15, 10, 305, L"sibling.exe" }, /* First in snapshot wins, not lowest PID. */
    { 50, 20, 250, L"unrelated.exe" }, /* Newer than the root, older than its alleged parent. */
    { 70, 20, 320, L"application.exe" },
};
static ULONGLONG fake_ticks(void) { return clock_ms; }
static HANDLE fake_snapshot(DWORD flags, DWORD pid) {
    assert(flags == TH32CS_SNAPPROCESS && pid == 0);
    opened++; clock_ms += 120; /* slower than the format's 100 ms budget */
    return fail_snapshot ? INVALID_HANDLE_VALUE : (HANDLE)(uintptr_t)opened;
}
static BOOL fake_close(HANDLE handle) {
    assert(handle != INVALID_HANDLE_VALUE);
    if ((uintptr_t)handle < 1000) closed++;
    return TRUE;
}
static HANDLE fake_open(DWORD access, BOOL inherit, DWORD pid) {
    assert(access == PROCESS_QUERY_LIMITED_INFORMATION && !inherit);
    if (pid == 20 && launcher_exited) return NULL;
    for (size_t i = 0; i < _countof(processes); i++) {
        if (processes[i].pid == pid) return (HANDLE)(uintptr_t)(1000 + i);
    }
    return NULL;
}
static BOOL fake_process_times(HANDLE process, LPFILETIME creation,
    LPFILETIME exit, LPFILETIME kernel, LPFILETIME user) {
    uintptr_t index = (uintptr_t)process - 1000;
    assert(index < _countof(processes));
    (void)exit; (void)kernel; (void)user;
    creation->dwHighDateTime = 0;
    creation->dwLowDateTime = processes[index].creation;
    return TRUE;
}
static BOOL copy_entry(LPPROCESSENTRY32W entry) {
    if (index_entry >= _countof(processes)) return FALSE;
    entries++;
    entry->th32ProcessID = processes[index_entry].pid;
    entry->th32ParentProcessID = processes[index_entry].parent;
    wcscpy(entry->szExeFile, processes[index_entry].name);
    return TRUE;
}
static BOOL fake_first(HANDLE handle, LPPROCESSENTRY32W entry) {
    (void)handle; index_entry = 0;
    enumerations++;
    if (fail_first) {
        fail_first = 0;
        return FALSE;
    }
    return copy_entry(entry);
}
static BOOL fake_next(HANDLE handle, LPPROCESSENTRY32W entry) {
    (void)handle; index_entry++;
    return copy_entry(entry);
}
#define GetTickCount64 fake_ticks
#define CreateToolhelp32Snapshot fake_snapshot
#define CloseHandle fake_close
#define OpenProcess fake_open
#define GetProcessTimes fake_process_times
#define Process32FirstW fake_first
#define Process32NextW fake_next
#include "../osdep-windows.c"

void *xreallocarray(void *ptr, size_t count, size_t size) {
    assert(size != 0 && count <= SIZE_MAX / size);
    ptr = realloc(ptr, count * size);
    assert(ptr != NULL);
    return ptr;
}

int main(void) {
    osdep_format_begin();
    assert(opened == 1 && clock_ms == 120);
    for (int i = 0; i < 18; i++) assert(osdep_win32_active_pid(10) == 70);
    assert(opened == 1);
    fprintf(stderr, "18 PID lookups: %d enumeration starts, %d process entries\n",
        enumerations, entries);
    assert(enumerations == 1 && entries == _countof(processes));
    launcher_exited = 1;
    assert(osdep_win32_active_pid(10) == 15);
    launcher_exited = 0;
    assert(osdep_win32_active_pid(10) == 70 && enumerations == 1);
    clock_ms += 1000;
    osdep_format_begin(); /* nested expansion cannot replace the snapshot */
    assert(osdep_win32_active_pid(10) == 70 && opened == 1 && enumerations == 1);
    osdep_format_end();
    osdep_format_end();
    osdep_format_begin();
    assert(opened == 2 && closed == 1);
    osdep_format_end();
    clock_ms += 499;
    assert(osdep_win32_active_pid(10) == 70 && opened == 2 && enumerations == 2);
    clock_ms++;
    fail_first = 1;
    assert(osdep_win32_active_pid(10) == 10 && opened == 3 && closed == 2);
    assert(osdep_win32_active_pid(10) == 70 && opened == 3 && enumerations == 4);
    clock_ms += 500; fail_snapshot = 1;
    osdep_format_begin();
    assert(osdep_win32_active_pid(10) == 10 && opened == 4 && closed == 3);
    osdep_format_end();
    assert(osdep_win32_active_pid(10) == 10 && opened == 4);
    clock_ms += 500; fail_snapshot = 0;
    assert(osdep_win32_active_pid(10) == 70 && opened == 5 && closed == 3);
    puts("PASS: snapshot reuse, expiry, nesting, slow acquisition, failure backoff and recovery");
    puts("PASS: single enumeration, snapshot order, live creation-time checks and nested children");
    return 0;
}
