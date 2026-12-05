/**************************************************************************/
/*  neo_watcher.h                                                         */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/string/ustring.h"
#include "core/templates/vector.h"

// Recursive file watcher on one directory tree. Events are delivered in the order
// the file system made them, as paths relative to the root with forward slashes.
//
// Only Windows has a native backend so far (ReadDirectoryChangesW). On other
// platforms start() returns ERR_UNAVAILABLE and the owner falls back to polling.
class NeoWatcher {
	Thread thread;
	Mutex mutex;
	Vector<String> queued;
	bool overflowed = false;
	bool failed = false;
	bool running = false;

#ifdef WINDOWS_ENABLED
	void *dir_handle = nullptr;
	void *stop_event = nullptr;
	static void _thread_func(void *p_userdata);
#endif

public:
	Error start(const String &p_root_os_path);
	void stop();
	bool is_running() const { return running; }
	// True once the backend has stopped delivering events (the root vanished, or the
	// handle broke). The owner then polls.
	bool has_failed();

	// Moves the queued paths into r_paths. r_overflowed is set when the OS dropped
	// events since the last call, in which case the caller must rescan everything.
	void drain(Vector<String> &r_paths, bool &r_overflowed);

	~NeoWatcher();
};
