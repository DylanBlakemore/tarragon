/**************************************************************************/
/*  tarragon_system.h                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/variant/variant.h"

// What the owner needs from the operating system and the engine does not offer.
namespace TarragonSystem {

// Memory that processes can still ask for before the system runs out, in MiB.
// On Windows this is the commit limit less what is committed. -1 when unknown.
int64_t free_memory_mb();
// Physical memory that is free or can be reused at once, in MiB. -1 when unknown.
int64_t free_physical_mb();
// The processes that hold the most memory, as {name, pid, mb}. Empty when unknown.
Array largest_processes(int p_count);

// What a process holds and the most it ever held, in MiB. On Windows this is the
// memory committed for it alone, and the second figure also holds just after it
// ended. False when the process is not there.
bool process_memory(int64_t p_pid, int64_t &r_mb, int64_t &r_peak_mb);
// When a live process started, in units of the system's own. Two processes that
// had the same id differ in it. 0 when no such process runs.
int64_t process_started(int64_t p_pid);
// Memory that every process of this user finds under the same name, zero at first.
// It stays until this process ends. Null when there is none to be had.
void *shared_memory(const String &p_name, size_t p_size);

uint64_t current_thread();

// A file that is written in place, at once and from any thread, and that keeps
// what was written when the process ends without warning.
class Record {
	void *handle = nullptr;
	int fd = -1;

public:
	bool open(const String &p_path);
	void close();
	bool is_open() const;
	void write(uint64_t p_offset, const char *p_bytes, uint32_t p_size);
};

// A lock that one process on this computer holds at a time. It is given back when
// the process ends, whatever way it ends. Taken and given back on one thread.
class MachineLock {
	void *handle = nullptr;
	int fd = -1;

public:
	bool try_lock(const String &p_name);
	void unlock();
	~MachineLock() { unlock(); }
};

// Has p_crashed called for a fault on any thread and for abort(), with the exit
// code of the fault. With p_end the process ends right after that.
void watch_crashes(void (*p_crashed)(uint32_t p_code), bool p_end);

} // namespace TarragonSystem
