/**************************************************************************/
/*  neo_project_lock.cpp                                                  */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "neo_project_lock.h"

#ifdef WINDOWS_ENABLED

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

bool NeoProjectLock::acquire(const String &p_path) {
	if (handle) {
		return true;
	}
	const Char16String wpath = p_path.replace_char('/', '\\').utf16();
	// Share mode 0: a second open of the file fails with a sharing violation for as
	// long as this handle lives.
	HANDLE h = CreateFileW((LPCWSTR)wpath.get_data(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE) {
		return false;
	}
	handle = h;
	return true;
}

void NeoProjectLock::release() {
	if (handle) {
		CloseHandle((HANDLE)handle);
		handle = nullptr;
	}
}

bool NeoProjectLock::is_held() const {
	return handle != nullptr;
}

#else // !WINDOWS_ENABLED

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

bool NeoProjectLock::acquire(const String &p_path) {
	if (fd >= 0) {
		return true;
	}
	int f = open(p_path.utf8().get_data(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (f < 0) {
		return false;
	}
	if (flock(f, LOCK_EX | LOCK_NB) != 0) {
		close(f);
		return false;
	}
	fd = f;
	return true;
}

void NeoProjectLock::release() {
	if (fd >= 0) {
		flock(fd, LOCK_UN);
		close(fd);
		fd = -1;
	}
}

bool NeoProjectLock::is_held() const {
	return fd >= 0;
}

#endif // WINDOWS_ENABLED

NeoProjectLock::~NeoProjectLock() {
	release();
}
