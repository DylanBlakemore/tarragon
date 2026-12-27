/**************************************************************************/
/*  tarragon_memory.h                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/templates/vector.h"

// What the runs of all projects are expected to take, so that two which fit one at
// a time are not started together.
//
// Memory that is free when a run starts may be promised already: a run that took
// 6 GB the last time holds a few hundred MB in its first seconds. Each owner notes
// the figure for its runs in memory that all owners of this user share. An entry
// ends with its process, whatever way that ends.
//
// To be used from the main thread. Between TarragonStartPlaces::open() and close() no
// other owner adds an entry.
class TarragonMemory {
public:
	struct Entry {
		int slot = -1;
		int64_t pid = 0; // 0 until the process exists.
		int64_t owner = 0;
		int64_t reserved_mb = 0; // 0 when nothing is known about its target.
		int64_t used_mb = 0;
		bool starting = false; // It holds one of the TarragonStartPlaces.
		bool host = false; // A test host or a preview process, which stays for the next request.
		String target;
		String project;

		// What it is still expected to take. One that starts takes at least p_floor_mb.
		int64_t get_open_mb(int64_t p_floor_mb) const {
			return MAX(int64_t(0), (starting ? MAX(p_floor_mb, reserved_mb) : reserved_mb) - used_mb);
		}
	};

	// Returns the entry's slot, or -1 when there is no place for one.
	static int reserve(int64_t p_reserved_mb, bool p_host, const String &p_target, const String &p_project);
	static void started(int p_slot, int64_t p_pid);
	static void began(int p_slot); // Its start is over.
	static void release(int p_slot);
	static Vector<Entry> get_entries();

	// The most a target used, from .godot/tarragon/memory.json. 0 when it never ran.
	static int64_t known_mb(const String &p_data_dir, const String &p_target);
	static void note(const String &p_data_dir, const String &p_target, int64_t p_peak_mb);
};
