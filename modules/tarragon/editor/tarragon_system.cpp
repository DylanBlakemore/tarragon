/**************************************************************************/
/*  tarragon_system.cpp                                                   */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_system.h"

#include "core/io/file_access.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>

static void (*crash_callback)(uint32_t) = nullptr;
static bool crash_ends = false;

#ifdef WINDOWS_ENABLED

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <psapi.h>
#include <tlhelp32.h>

int64_t TarragonSystem::free_memory_mb() {
	PERFORMANCE_INFORMATION info = {};
	info.cb = sizeof(info);
	if (!GetPerformanceInfo(&info, sizeof(info)) || info.CommitLimit < info.CommitTotal) {
		return -1;
	}
	return int64_t((info.CommitLimit - info.CommitTotal) * info.PageSize / (1024 * 1024));
}

int64_t TarragonSystem::free_physical_mb() {
	PERFORMANCE_INFORMATION info = {};
	info.cb = sizeof(info);
	if (!GetPerformanceInfo(&info, sizeof(info))) {
		return -1;
	}
	return int64_t(info.PhysicalAvailable * info.PageSize / (1024 * 1024));
}

Array TarragonSystem::largest_processes(int p_count) {
	struct Entry {
		String name;
		int64_t pid = 0;
		int64_t mb = 0;
		bool operator<(const Entry &p_other) const { return mb > p_other.mb; }
	};
	Vector<Entry> found;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot != INVALID_HANDLE_VALUE) {
		PROCESSENTRY32W process = {};
		process.dwSize = sizeof(process);
		for (BOOL more = Process32FirstW(snapshot, &process); more; more = Process32NextW(snapshot, &process)) {
			HANDLE handle = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.th32ProcessID);
			if (!handle) {
				continue; // A process of the system or of another user.
			}
			PROCESS_MEMORY_COUNTERS_EX counters = {};
			counters.cb = sizeof(counters);
			if (GetProcessMemoryInfo(handle, (PROCESS_MEMORY_COUNTERS *)&counters, sizeof(counters))) {
				Entry entry;
				entry.name = String::utf16((const char16_t *)process.szExeFile);
				entry.pid = process.th32ProcessID;
				entry.mb = int64_t(counters.PrivateUsage / (1024 * 1024));
				found.push_back(entry);
			}
			CloseHandle(handle);
		}
		CloseHandle(snapshot);
	}
	found.sort();
	Array out;
	for (int i = 0; i < MIN(p_count, found.size()); i++) {
		Dictionary item;
		item["name"] = found[i].name;
		item["pid"] = found[i].pid;
		item["mb"] = found[i].mb;
		out.push_back(item);
	}
	return out;
}

bool TarragonSystem::process_memory(int64_t p_pid, int64_t &r_mb, int64_t &r_peak_mb) {
	r_mb = 0;
	r_peak_mb = 0;
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(p_pid));
	if (!process) {
		return false;
	}
	PROCESS_MEMORY_COUNTERS_EX counters = {};
	counters.cb = sizeof(counters);
	const bool known = GetProcessMemoryInfo(process, (PROCESS_MEMORY_COUNTERS *)&counters, sizeof(counters));
	CloseHandle(process);
	if (known) {
		r_mb = int64_t(counters.PrivateUsage / (1024 * 1024));
		r_peak_mb = int64_t(counters.PeakPagefileUsage / (1024 * 1024));
	}
	return known;
}

int64_t TarragonSystem::process_started(int64_t p_pid) {
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, DWORD(p_pid));
	if (!process) {
		return 0;
	}
	FILETIME created = {};
	FILETIME ended = {};
	FILETIME kernel = {};
	FILETIME user = {};
	DWORD code = 0;
	int64_t started = 0;
	if (GetExitCodeProcess(process, &code) && code == STILL_ACTIVE && GetProcessTimes(process, &created, &ended, &kernel, &user)) {
		started = (int64_t(created.dwHighDateTime) << 32) | int64_t(created.dwLowDateTime);
	}
	CloseHandle(process);
	return started;
}

void *TarragonSystem::shared_memory(const String &p_name, size_t p_size) {
	const Char16String wide = ("Local\\tarragon-" + p_name).utf16();
	// The handle stays open on purpose. The memory lasts as long as a process has one.
	HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(p_size), (LPCWSTR)wide.get_data());
	return mapping ? MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, p_size) : nullptr;
}

uint64_t TarragonSystem::current_thread() {
	return GetCurrentThreadId();
}

bool TarragonSystem::Record::open(const String &p_path) {
	const Char16String wide = p_path.replace_char('/', '\\').utf16();
	HANDLE file = CreateFileW((LPCWSTR)wide.get_data(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	handle = file == INVALID_HANDLE_VALUE ? nullptr : file;
	return handle != nullptr;
}

void TarragonSystem::Record::close() {
	if (handle) {
		CloseHandle((HANDLE)handle);
		handle = nullptr;
	}
}

bool TarragonSystem::Record::is_open() const {
	return handle != nullptr;
}

void TarragonSystem::Record::write(uint64_t p_offset, const char *p_bytes, uint32_t p_size) {
	if (!handle) {
		return;
	}
	// With an offset of its own a write needs no lock against other threads.
	OVERLAPPED at = {};
	at.Offset = DWORD(p_offset);
	at.OffsetHigh = DWORD(p_offset >> 32);
	DWORD written = 0;
	WriteFile((HANDLE)handle, p_bytes, p_size, &written, &at);
}

bool TarragonSystem::MachineLock::try_lock(const String &p_name) {
	unlock();
	const Char16String wide = ("Local\\tarragon-" + p_name).utf16();
	HANDLE mutex = CreateMutexW(nullptr, FALSE, (LPCWSTR)wide.get_data());
	if (!mutex) {
		return false;
	}
	const DWORD got = WaitForSingleObject(mutex, 0);
	if (got != WAIT_OBJECT_0 && got != WAIT_ABANDONED) {
		CloseHandle(mutex);
		return false;
	}
	handle = mutex;
	return true;
}

void TarragonSystem::MachineLock::unlock() {
	if (handle) {
		ReleaseMutex((HANDLE)handle);
		CloseHandle((HANDLE)handle);
		handle = nullptr;
	}
}

static LPTOP_LEVEL_EXCEPTION_FILTER previous_filter = nullptr;

// The C runtime hands a fault to the engine's own crash handler on the main
// thread only. Faults on every other thread, and those the runtime has no signal
// for, arrive here.
static LONG WINAPI _unhandled(EXCEPTION_POINTERS *p_info) {
	const DWORD code = p_info->ExceptionRecord->ExceptionCode;
	if (crash_callback) {
		crash_callback(code);
	}
	if (crash_ends && code != EXCEPTION_STACK_OVERFLOW) {
		fprintf(stderr, "Program crashed with code 0x%08lX on thread %lu.\n", code, GetCurrentThreadId());
		fflush(stderr);
	}
	// Prints a backtrace when the runtime has a handler for this thread.
	const LONG answer = previous_filter ? previous_filter(p_info) : EXCEPTION_CONTINUE_SEARCH;
	if (crash_ends) {
		TerminateProcess(GetCurrentProcess(), code);
	}
	return answer;
}

static void _watch_faults() {
	previous_filter = SetUnhandledExceptionFilter(_unhandled);
}

static void _end_now(uint32_t p_code) {
	TerminateProcess(GetCurrentProcess(), p_code);
}

static const uint32_t ABORT_CODE = 0xC0000409;

#else // !WINDOWS_ENABLED

#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>

static int64_t _meminfo_mb(const char *const *p_names) {
	Ref<FileAccess> file = FileAccess::open("/proc/meminfo", FileAccess::READ);
	if (file.is_null()) {
		return -1;
	}
	int64_t kb = -1;
	while (!file->eof_reached()) {
		const String line = file->get_line();
		for (const char *const *name = p_names; *name; name++) {
			if (line.begins_with(String(*name) + ":")) {
				kb = MAX(kb, int64_t(0)) + line.get_slicec(':', 1).strip_edges().get_slicec(' ', 0).to_int();
			}
		}
	}
	return kb < 0 ? -1 : kb / 1024;
}

int64_t TarragonSystem::free_memory_mb() {
	static const char *const names[] = { "MemAvailable", "SwapFree", nullptr };
	return _meminfo_mb(names);
}

int64_t TarragonSystem::free_physical_mb() {
	static const char *const names[] = { "MemAvailable", nullptr };
	return _meminfo_mb(names);
}

Array TarragonSystem::largest_processes(int p_count) {
	return Array();
}

bool TarragonSystem::process_memory(int64_t p_pid, int64_t &r_mb, int64_t &r_peak_mb) {
	r_mb = 0;
	r_peak_mb = 0;
	Ref<FileAccess> file = FileAccess::open(vformat("/proc/%d/status", p_pid), FileAccess::READ);
	if (file.is_null()) {
		return false;
	}
	while (!file->eof_reached()) {
		const String line = file->get_line();
		const int64_t mb = line.get_slicec(':', 1).strip_edges().get_slicec(' ', 0).to_int() / 1024;
		if (line.begins_with("VmRSS:") || line.begins_with("VmSwap:")) {
			r_mb += mb;
		} else if (line.begins_with("VmHWM:")) {
			r_peak_mb = mb;
		}
	}
	r_peak_mb = MAX(r_peak_mb, r_mb);
	return true;
}

int64_t TarragonSystem::process_started(int64_t p_pid) {
	Ref<FileAccess> file = FileAccess::open(vformat("/proc/%d/stat", p_pid), FileAccess::READ);
	if (file.is_null()) {
		return 0;
	}
	// The name in the second field can hold spaces and brackets.
	const PackedStringArray fields = file->get_line().get_slice(") ", 1).split(" ");
	return fields.size() > 19 && fields[0] != "Z" ? fields[19].to_int() : 0;
}

void *TarragonSystem::shared_memory(const String &p_name, size_t p_size) {
	const String path = vformat("/tmp/tarragon-%d-%s", int64_t(getuid()), p_name);
	const int file = ::open(path.utf8().get_data(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (file < 0) {
		return nullptr;
	}
	void *memory = ftruncate(file, off_t(p_size)) == 0 ? mmap(nullptr, p_size, PROT_READ | PROT_WRITE, MAP_SHARED, file, 0) : MAP_FAILED;
	::close(file);
	return memory == MAP_FAILED ? nullptr : memory;
}

uint64_t TarragonSystem::current_thread() {
	return uint64_t(pthread_self());
}

bool TarragonSystem::Record::open(const String &p_path) {
	fd = ::open(p_path.utf8().get_data(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	return fd >= 0;
}

void TarragonSystem::Record::close() {
	if (fd >= 0) {
		::close(fd);
		fd = -1;
	}
}

bool TarragonSystem::Record::is_open() const {
	return fd >= 0;
}

void TarragonSystem::Record::write(uint64_t p_offset, const char *p_bytes, uint32_t p_size) {
	if (fd >= 0) {
		const ssize_t written = pwrite(fd, p_bytes, p_size, off_t(p_offset));
		(void)written;
	}
}

bool TarragonSystem::MachineLock::try_lock(const String &p_name) {
	unlock();
	const String path = vformat("/tmp/tarragon-%d-%s", int64_t(getuid()), p_name);
	const int file = ::open(path.utf8().get_data(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (file >= 0 && flock(file, LOCK_EX | LOCK_NB) != 0) {
		::close(file);
		return false;
	}
	fd = file;
	return file >= 0;
}

void TarragonSystem::MachineLock::unlock() {
	if (fd >= 0) {
		::close(fd); // This gives the lock back.
		fd = -1;
	}
}

static void _watch_faults() {
	// Signals reach the engine's crash handler from every thread here, and it
	// calls TarragonHooks::crashed.
}

static void _end_now(uint32_t p_code) {
	_exit(128 + int(p_code & 0x7f));
}

static const uint32_t ABORT_CODE = SIGABRT;

#endif // WINDOWS_ENABLED

static void _aborted(int p_signal) {
	if (crash_callback) {
		crash_callback(ABORT_CODE);
	}
	if (crash_ends) {
		fprintf(stderr, "Program crashed: abort() was called.\n");
		fflush(stderr);
		_end_now(ABORT_CODE);
	}
}

void TarragonSystem::watch_crashes(void (*p_crashed)(uint32_t), bool p_end) {
	crash_callback = p_crashed;
	crash_ends = p_end;
	signal(SIGABRT, _aborted);
	_watch_faults();
}
