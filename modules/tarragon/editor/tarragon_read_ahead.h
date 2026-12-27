/**************************************************************************/
/*  tarragon_read_ahead.h                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/os/thread.h"
#include "core/templates/safe_refcount.h"
#include "core/templates/vector.h"

// Reads files a moment before the main thread does.
//
// The first time a file is opened, the system and its virus scanner take a few
// milliseconds, during which the engine waits. The second time takes a tenth of
// one. A few threads that open files in the order in which they will be needed
// spread that wait. What they read is thrown away, so nothing depends on them.
class TarragonReadAhead {
	static const int THREADS = 4;

	Thread threads[THREADS];
	Vector<String> paths;
	SafeNumeric<uint32_t> next;
	SafeFlag stopping;
	bool running = false;

	static void _work(void *p_self);
	static void _read(const String &p_path, Vector<uint8_t> &r_buffer, String *r_text = nullptr);

public:
	// For the source of an import, its .import file and the outputs named there are read.
	void start(const Vector<String> &p_paths);
	void stop();

	~TarragonReadAhead() { stop(); }
};
