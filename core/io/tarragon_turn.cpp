/**************************************************************************/
/*  tarragon_turn.cpp                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_turn.h"

#include "core/os/os.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#if defined(TOOLS_ENABLED) && defined(WINDOWS_ENABLED)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef HANDLE Lock;
static const Lock NO_LOCK = nullptr;

// Takes the lock of that name when nobody has it.
static Lock _try_lock(const char *p_name) {
	char name[64];
	snprintf(name, sizeof(name), "Local\\tarragon-start-%s", p_name);
	HANDLE mutex = CreateMutexA(nullptr, FALSE, name);
	if (!mutex) {
		return NO_LOCK;
	}
	const DWORD got = WaitForSingleObject(mutex, 0);
	if (got == WAIT_OBJECT_0 || got == WAIT_ABANDONED) {
		return mutex;
	}
	CloseHandle(mutex);
	return NO_LOCK;
}

static void _unlock(Lock &r_lock) {
	ReleaseMutex(r_lock);
	CloseHandle(r_lock);
	r_lock = NO_LOCK;
}

#define TARRAGON_HAS_LOCKS

#elif defined(TOOLS_ENABLED) && defined(LINUXBSD_ENABLED)

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

typedef int Lock;
static const Lock NO_LOCK = -1;

static Lock _try_lock(const char *p_name) {
	char path[96];
	snprintf(path, sizeof(path), "/tmp/tarragon-start-%u-%s", (unsigned int)getuid(), p_name);
	const int file = ::open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (file >= 0 && flock(file, LOCK_EX | LOCK_NB) != 0) {
		::close(file);
		return NO_LOCK;
	}
	return file;
}

static void _unlock(Lock &r_lock) {
	::close(r_lock); // This gives the lock back.
	r_lock = NO_LOCK;
}

#define TARRAGON_HAS_LOCKS

#endif

#ifdef TARRAGON_HAS_LOCKS

static Lock door = NO_LOCK;
static Lock places[TarragonStartPlaces::COUNT] = { NO_LOCK, NO_LOCK, NO_LOCK, NO_LOCK };
static const char *PLACE_NAMES[TarragonStartPlaces::COUNT] = { "0", "1", "2", "3" };

static bool _is_off() {
	const char *value = getenv("TARRAGON_START_QUEUE");
	return value && strcmp(value, "0") == 0;
}

bool TarragonStartPlaces::open() {
	if (door == NO_LOCK && !_is_off()) {
		door = _try_lock("door");
		return door != NO_LOCK;
	}
	return true;
}

int TarragonStartPlaces::taken() {
	if (_is_off()) {
		return 0;
	}
	int count = 0;
	for (int i = 0; i < COUNT; i++) {
		if (places[i] == NO_LOCK) {
			Lock probe = _try_lock(PLACE_NAMES[i]);
			if (probe != NO_LOCK) {
				_unlock(probe);
				continue;
			}
		}
		count++;
	}
	return count;
}

int TarragonStartPlaces::take() {
	for (int i = 0; i < COUNT && !_is_off(); i++) {
		if (places[i] == NO_LOCK) {
			places[i] = _try_lock(PLACE_NAMES[i]);
			if (places[i] != NO_LOCK) {
				return i;
			}
		}
	}
	return -1;
}

void TarragonStartPlaces::close() {
	if (door != NO_LOCK) {
		_unlock(door);
	}
}

void TarragonStartPlaces::leave(int p_place) {
	if (p_place >= 0 && p_place < COUNT && places[p_place] != NO_LOCK) {
		_unlock(places[p_place]);
	}
}

int TarragonStartPlaces::wait_and_take() {
	for (int waited = 0; waited < 60000 && !_is_off(); waited += 20) {
		if (open()) {
			const int place = take();
			close();
			if (place >= 0) {
				return place;
			}
		}
		OS::get_singleton()->delay_usec(20000);
	}
	return -1;
}

#else

bool TarragonStartPlaces::open() {
	return true;
}

int TarragonStartPlaces::taken() {
	return 0;
}

int TarragonStartPlaces::take() {
	return -1;
}

int TarragonStartPlaces::wait_and_take() {
	return -1;
}

void TarragonStartPlaces::close() {}
void TarragonStartPlaces::leave(int p_place) {}

#endif
