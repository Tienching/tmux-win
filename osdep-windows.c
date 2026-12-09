/* $OpenBSD$ */

/*
 * Copyright (c) 2026 jonaszchen <jonaszchen@gmail.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF MIND, USE, DATA OR PROFITS, WHETHER
 * IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING
 * OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "tmux.h"

#include <tlhelp32.h>
#include <winternl.h>
#include <wchar.h>

#ifndef PROCESS_QUERY_LIMITED_INFORMATION
#define PROCESS_QUERY_LIMITED_INFORMATION 0x1000
#endif

struct osdep_win32_curdir {
	UNICODE_STRING	DosPath;
	HANDLE		Handle;
};

struct osdep_win32_process_parameters {
	ULONG				MaximumLength;
	ULONG				Length;
	ULONG				Flags;
	ULONG				DebugFlags;
	HANDLE				ConsoleHandle;
	ULONG				ConsoleFlags;
#ifdef _WIN64
	ULONG				Padding;
#endif
	HANDLE				StandardInput;
	HANDLE				StandardOutput;
	HANDLE				StandardError;
	struct osdep_win32_curdir	CurrentDirectory;
};

typedef NTSTATUS (NTAPI *osdep_win32_ntqueryinformationprocess)(
    HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);

static int
osdep_win32_pid_from_tty(const char *tty, DWORD *pid)
{
	char	*end;
	u_long	 value;

	if (tty == NULL || strncmp(tty, "conpty:", 7) != 0)
		return (-1);
	value = strtoul(tty + 7, &end, 10);
	if (*end != '\0' || value == 0 || value > UINT32_MAX)
		return (-1);
	*pid = (DWORD)value;
	return (0);
}

static osdep_win32_ntqueryinformationprocess
osdep_win32_get_ntqueryinformationprocess(void)
{
	HMODULE	module;

	module = GetModuleHandleA("ntdll.dll");
	if (module == NULL)
		return (NULL);
	return ((osdep_win32_ntqueryinformationprocess)
	    GetProcAddress(module, "NtQueryInformationProcess"));
}

static int
osdep_win32_is_console_host(const PROCESSENTRY32W *entry)
{
	return (_wcsicmp(entry->szExeFile, L"conhost.exe") == 0 ||
	    _wcsicmp(entry->szExeFile, L"OpenConsole.exe") == 0);
}

static int
osdep_win32_process_creation_time(DWORD pid, FILETIME *creation)
{
	FILETIME	exited, kernel, user;
	HANDLE		process;
	BOOL		found;

	process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == NULL)
		return (0);
	found = GetProcessTimes(process, creation, &exited, &kernel, &user);
	CloseHandle(process);
	return (found);
}

/* These helpers run on the server thread. Reuse a bounded-age process
 * snapshot, and never refresh it in the middle of format expansion. */
static HANDLE osdep_win32_snapshot = INVALID_HANDLE_VALUE;
static ULONGLONG osdep_win32_snapshot_at;
static int osdep_win32_snapshot_ready;
static u_int osdep_win32_format_depth;

struct osdep_win32_child {
	DWORD	parent;
	DWORD	pid;
	size_t	order;
};
static struct osdep_win32_child	*osdep_win32_children;
static size_t			 osdep_win32_nchildren;
static int			 osdep_win32_children_ready;

/* Retain the snapshot order within each group of siblings. */
static int
osdep_win32_child_cmp(const void *a, const void *b)
{
	const struct osdep_win32_child	*left = a, *right = b;

	if (left->parent != right->parent)
		return (left->parent < right->parent ? -1 : 1);
	if (left->order == right->order)
		return (0);
	return (left->order < right->order ? -1 : 1);
}

/* Only formats that look up an active process need this index. */
static int
osdep_win32_index_children(void)
{
	PROCESSENTRY32W		 entry;
	size_t			 n = 0, capacity = 0;

	memset(&entry, 0, sizeof entry);
	entry.dwSize = sizeof entry;
	if (!Process32FirstW(osdep_win32_snapshot, &entry))
		return (0);
	do {
		if (entry.th32ProcessID == entry.th32ParentProcessID ||
		    osdep_win32_is_console_host(&entry))
			continue;
		if (n == capacity) {
			capacity = capacity == 0 ? 64 : capacity * 2;
			osdep_win32_children = xreallocarray(osdep_win32_children,
			    capacity, sizeof *osdep_win32_children);
		}
		osdep_win32_children[n].parent = entry.th32ParentProcessID;
		osdep_win32_children[n].pid = entry.th32ProcessID;
		osdep_win32_children[n].order = n;
		n++;
	} while (Process32NextW(osdep_win32_snapshot, &entry));
	if (n > 1)
		qsort(osdep_win32_children, n, sizeof *osdep_win32_children,
		    osdep_win32_child_cmp);
	osdep_win32_nchildren = n;
	osdep_win32_children_ready = 1;
	return (1);
}

static int
osdep_win32_find_child(DWORD parent, const FILETIME *parent_creation,
    DWORD *child, FILETIME *child_creation)
{
	const struct osdep_win32_child	*entry;
	size_t				 low = 0, high, mid, i;

	if (!osdep_win32_children_ready && !osdep_win32_index_children())
		return (0);
	high = osdep_win32_nchildren;
	while (low < high) {
		mid = low + (high - low) / 2;
		if (osdep_win32_children[mid].parent < parent)
			low = mid + 1;
		else
			high = mid;
	}
	for (i = low; i < osdep_win32_nchildren; i++) {
		entry = &osdep_win32_children[i];
		if (entry->parent != parent)
			break;
		/* A parent PID in the snapshot can refer to an older process. */
		if (!osdep_win32_process_creation_time(entry->pid,
		    child_creation) ||
		    CompareFileTime(child_creation, parent_creation) < 0)
			continue;
		*child = entry->pid;
		return (1);
	}
	return (0);
}

static void
osdep_win32_refresh_snapshot(void)
{
	ULONGLONG now = GetTickCount64();

	if (osdep_win32_snapshot_ready &&
	    now - osdep_win32_snapshot_at < 500)
		return;
	if (osdep_win32_snapshot != INVALID_HANDLE_VALUE)
		CloseHandle(osdep_win32_snapshot);
	free(osdep_win32_children);
	osdep_win32_children = NULL;
	osdep_win32_children_ready = 0;
	osdep_win32_snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	/* Back off after failures too; date the cache after the slow call. */
	osdep_win32_snapshot_at = GetTickCount64();
	osdep_win32_snapshot_ready = 1;
}

void
osdep_format_begin(void)
{
	if (osdep_win32_format_depth == 0)
		osdep_win32_refresh_snapshot();
	osdep_win32_format_depth++;
}

void
osdep_format_end(void)
{
	if (osdep_win32_format_depth != 0)
		osdep_win32_format_depth--;
}

static DWORD
osdep_win32_active_pid(DWORD pid)
{
	FILETIME	parent_creation, child_creation;
	DWORD		child;
	u_int		i;

	if (osdep_win32_format_depth == 0)
		osdep_win32_refresh_snapshot();
	if (osdep_win32_snapshot == INVALID_HANDLE_VALUE ||
	    !osdep_win32_process_creation_time(pid, &parent_creation))
		return (pid);

	for (i = 0; i < 64; i++) {
		if (!osdep_win32_find_child(pid, &parent_creation, &child,
		    &child_creation))
			break;
		pid = child;
		parent_creation = child_creation;
	}
	return (pid);
}

static char *
osdep_win32_wide_to_utf8(const wchar_t *s, int len)
{
	char	*out;
	int	 size, flags = WC_ERR_INVALID_CHARS;

	if (len <= 0)
		return (NULL);
retry:
	size = WideCharToMultiByte(CP_UTF8, flags, s, len, NULL, 0, NULL, NULL);
	if (size == 0 && flags != 0) {
		flags = 0;
		goto retry;
	}
	if (size == 0)
		return (NULL);

	out = xmalloc((size_t)size + 1);
	if (WideCharToMultiByte(CP_UTF8, flags, s, len, out, size, NULL,
	    NULL) == 0) {
		free(out);
		return (NULL);
	}
	out[size] = '\0';
	return (out);
}

static const wchar_t *
osdep_win32_skip_path_prefix(const wchar_t *path)
{
	if (wcsncmp(path, L"\\\\?\\", 4) == 0 &&
	    wcsncmp(path + 4, L"UNC\\", 4) != 0)
		return (path + 4);
	return (path);
}

static char *
osdep_win32_path_to_utf8(const wchar_t *wide)
{
	const wchar_t	*path;
	size_t		 length;

	path = osdep_win32_skip_path_prefix(wide);
	length = wcslen(path);
	while (length > 3 &&
	    (path[length - 1] == L'\\' || path[length - 1] == L'/'))
		length--;
	if (length == 0 || length > INT_MAX)
		return (NULL);
	return (osdep_win32_wide_to_utf8(path, (int)length));
}

static char *
osdep_win32_cwd_from_handle(HANDLE process, HANDLE remote)
{
	HANDLE	 local = NULL;
	wchar_t	*wide;
	DWORD	 size, needed;
	char	*path;

	if (remote == NULL)
		return (NULL);
	if (!DuplicateHandle(process, remote, GetCurrentProcess(), &local, 0,
	    FALSE, DUPLICATE_SAME_ACCESS))
		return (NULL);

	size = MAX_PATH;
	wide = xcalloc(size, sizeof *wide);
	for (;;) {
		needed = GetFinalPathNameByHandleW(local, wide, size,
		    VOLUME_NAME_DOS);
		if (needed == 0) {
			free(wide);
			CloseHandle(local);
			return (NULL);
		}
		if (needed < size)
			break;
		size = needed + 1;
		wide = xreallocarray(wide, size, sizeof *wide);
	}
	CloseHandle(local);

	path = osdep_win32_path_to_utf8(wide);
	free(wide);
	return (path);
}

static char *
osdep_win32_cwd_from_string(HANDLE process, const UNICODE_STRING *string)
{
	wchar_t	*wide;
	char	*path;
	SIZE_T	 got, length;

	length = string->Length;
	if (length == 0 || string->Buffer == NULL ||
	    (length % sizeof *wide) != 0)
		return (NULL);
	/*
	 * UNICODE_STRING::Length is a USHORT and string->MaximumLength is its
	 * declared upper bound; combined with PATH-shaped data this should
	 * never exceed a few KiB. Cap it explicitly so a malformed/hostile
	 * remote PEB cannot make us xcalloc gigabytes.
	 */
	if (length > 32 * 1024 ||
	    (string->MaximumLength != 0 && length > string->MaximumLength))
		return (NULL);
	wide = xcalloc((length / sizeof *wide) + 1, sizeof *wide);
	if (!ReadProcessMemory(process, string->Buffer, wide, length, &got) ||
	    got != length) {
		free(wide);
		return (NULL);
	}
	path = osdep_win32_path_to_utf8(wide);
	free(wide);
	return (path);
}

static char *
osdep_win32_get_name_from_pid(DWORD pid)
{
	char	path[MAX_PATH];
	DWORD	size;
	HANDLE	process;

	process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process == NULL)
		return (NULL);
	size = sizeof path;
	if (!QueryFullProcessImageNameA(process, 0, path, &size)) {
		CloseHandle(process);
		return (NULL);
	}
	CloseHandle(process);
	path[sizeof path - 1] = '\0';
	return (xstrdup(path));
}

char *
osdep_get_name(__unused int fd, char *tty)
{
	char	*path;
	DWORD	 pid, active;

	if (osdep_win32_pid_from_tty(tty, &pid) != 0)
		return (NULL);

	active = osdep_win32_active_pid(pid);
	path = osdep_win32_get_name_from_pid(active);
	if (path != NULL || active == pid)
		return (path);
	return (osdep_win32_get_name_from_pid(pid));
}

char *
osdep_get_cwd(__unused int fd)
{
	return (NULL);
}

static char *
osdep_win32_get_cwd_from_pid(DWORD pid)
{
	PROCESS_BASIC_INFORMATION		 pbi;
	PEB					 peb;
	struct osdep_win32_process_parameters	 params;
	osdep_win32_ntqueryinformationprocess	 ntquery;
	HANDLE					 process;
	char					*path;
	SIZE_T					 got;
	NTSTATUS				 status;

	ntquery = osdep_win32_get_ntqueryinformationprocess();
	if (ntquery == NULL)
		return (NULL);

	process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION |
	    PROCESS_VM_READ|PROCESS_DUP_HANDLE, FALSE, pid);
	if (process == NULL)
		return (NULL);

	memset(&pbi, 0, sizeof pbi);
	status = ntquery(process, ProcessBasicInformation, &pbi, sizeof pbi,
	    NULL);
	if (!NT_SUCCESS(status) || pbi.PebBaseAddress == NULL)
		goto fail;
	if (!ReadProcessMemory(process, pbi.PebBaseAddress, &peb, sizeof peb,
	    &got) || got != sizeof peb || peb.ProcessParameters == NULL)
		goto fail;
	if (!ReadProcessMemory(process, peb.ProcessParameters, &params,
	    sizeof params, &got) || got != sizeof params)
		goto fail;

	path = osdep_win32_cwd_from_string(process,
	    &params.CurrentDirectory.DosPath);
	if (path != NULL) {
		CloseHandle(process);
		return (path);
	}

	path = osdep_win32_cwd_from_handle(process,
	    params.CurrentDirectory.Handle);
	if (path != NULL) {
		CloseHandle(process);
		return (path);
	}

fail:
	CloseHandle(process);
	return (NULL);
}

char *
osdep_get_cwd_from_tty(const char *tty)
{
	char	*path;
	DWORD	 pid, active;

	if (osdep_win32_pid_from_tty(tty, &pid) != 0)
		return (NULL);

	active = osdep_win32_active_pid(pid);
	path = osdep_win32_get_cwd_from_pid(active);
	if (path != NULL || active == pid)
		return (path);
	return (osdep_win32_get_cwd_from_pid(pid));
}

struct event_base *
osdep_event_init(void)
{
	WSADATA	data;

	if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
		fatalx("WSAStartup failed");
	return (event_init());
}
