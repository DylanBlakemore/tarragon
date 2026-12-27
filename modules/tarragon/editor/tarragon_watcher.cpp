/**************************************************************************/
/*  tarragon_watcher.cpp                                                  */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_watcher.h"

#ifdef WINDOWS_ENABLED

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

void TarragonWatcher::_thread_func(void *p_userdata) {
	TarragonWatcher *self = static_cast<TarragonWatcher *>(p_userdata);

	// DWORD-aligned, as FILE_NOTIFY_INFORMATION requires. 64 KiB is the largest
	// size that also works on network shares.
	const DWORD buffer_size = 64 * 1024;
	DWORD *buffer = (DWORD *)memalloc(buffer_size);

	OVERLAPPED overlapped = {};
	overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	HANDLE wait_handles[2] = { overlapped.hEvent, (HANDLE)self->stop_event };

	const DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_CREATION;

	while (true) {
		ResetEvent(overlapped.hEvent);
		if (!ReadDirectoryChangesW((HANDLE)self->dir_handle, buffer, buffer_size, TRUE, filter, nullptr, &overlapped, nullptr)) {
			// The directory went away or the handle broke. Report it as lost events
			// and stop; the owner keeps working by polling.
			MutexLock lock(self->mutex);
			self->overflowed = true;
			self->failed = true;
			break;
		}

		const DWORD waited = WaitForMultipleObjects(2, wait_handles, FALSE, INFINITE);
		if (waited != WAIT_OBJECT_0) {
			// Stop requested. Cancel the pending read and wait for it to unwind
			// before the buffer is freed.
			CancelIoEx((HANDLE)self->dir_handle, &overlapped);
			DWORD ignored = 0;
			GetOverlappedResult((HANDLE)self->dir_handle, &overlapped, &ignored, TRUE);
			break;
		}

		DWORD bytes = 0;
		if (!GetOverlappedResult((HANDLE)self->dir_handle, &overlapped, &bytes, FALSE) || bytes == 0) {
			// Zero bytes means the kernel buffer overflowed and events were dropped.
			MutexLock lock(self->mutex);
			self->overflowed = true;
			continue;
		}

		Vector<String> batch;
		const uint8_t *cursor = (const uint8_t *)buffer;
		while (true) {
			const FILE_NOTIFY_INFORMATION *info = (const FILE_NOTIFY_INFORMATION *)cursor;
			const String path = String::utf16((const char16_t *)info->FileName, info->FileNameLength / sizeof(WCHAR)).replace_char('\\', '/');
			batch.push_back(path);
			if (info->NextEntryOffset == 0) {
				break;
			}
			cursor += info->NextEntryOffset;
		}

		MutexLock lock(self->mutex);
		self->queued.append_array(batch);
		if (self->recording) {
			for (const String &path : batch) {
				self->recorded.insert(path);
			}
		}
	}

	CloseHandle(overlapped.hEvent);
	memfree(buffer);
}

Error TarragonWatcher::start(const String &p_root_os_path) {
	ERR_FAIL_COND_V(running, ERR_ALREADY_IN_USE);

	const Char16String wpath = p_root_os_path.replace_char('/', '\\').utf16();
	HANDLE dir = CreateFileW((LPCWSTR)wpath.get_data(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
	if (dir == INVALID_HANDLE_VALUE) {
		return ERR_CANT_OPEN;
	}

	dir_handle = dir;
	stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	running = true;
	thread.start(_thread_func, this);
	return OK;
}

void TarragonWatcher::stop() {
	if (!running) {
		return;
	}
	SetEvent((HANDLE)stop_event);
	thread.wait_to_finish();
	CloseHandle((HANDLE)dir_handle);
	CloseHandle((HANDLE)stop_event);
	dir_handle = nullptr;
	stop_event = nullptr;
	running = false;
}

#else // !WINDOWS_ENABLED

Error TarragonWatcher::start(const String &p_root_os_path) {
	return ERR_UNAVAILABLE;
}

void TarragonWatcher::stop() {
}

#endif // WINDOWS_ENABLED

void TarragonWatcher::drain(Vector<String> &r_paths, bool &r_overflowed) {
	MutexLock lock(mutex);
	r_paths.append_array(queued);
	queued.clear();
	r_overflowed = overflowed;
	overflowed = false;
}

void TarragonWatcher::record(bool p_on) {
	MutexLock lock(mutex);
	recording = p_on;
	recorded.clear();
	if (p_on) {
		for (const String &path : queued) {
			recorded.insert(path);
		}
	}
}

bool TarragonWatcher::has_recorded(const String &p_path) {
	MutexLock lock(mutex);
	return recorded.has(p_path);
}

Vector<String> TarragonWatcher::get_recorded() {
	MutexLock lock(mutex);
	Vector<String> paths;
	for (const String &path : recorded) {
		paths.push_back(path);
	}
	return paths;
}

bool TarragonWatcher::has_failed() {
	MutexLock lock(mutex);
	return failed;
}

TarragonWatcher::~TarragonWatcher() {
	stop();
}
