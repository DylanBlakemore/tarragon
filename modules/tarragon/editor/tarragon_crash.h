/**************************************************************************/
/*  tarragon_crash.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/variant/variant.h"

// What an owner leaves behind for the next one when it crashes.
//
// .godot/tarragon/session holds what the process is doing: which file each thread is
// checking or importing, and the exit code once a fault was caught. It is written
// in place before each file, and removed by a clean exit. An owner that finds one
// knows that the last owner died, and where.
//
// .godot/tarragon/skipped.json lists the files that crashed the engine. They are left
// alone until they change, or something they use does.
//
// .godot/tarragon/ops-<pid>.log lists what each command wrote, so that a client whose
// command was cut off can say how far it came.
//
// The tarragon client reads the first and the last of these (modules/tarragon/cli).
class TarragonCrash {
public:
	struct Skip {
		String path;
		String kind; // "scan", "import", "check" or "resource".
		uint32_t code = 0; // 0 when the process ended without a fault being caught.
		String message;
	};

	// Reads what the last owner left, then starts the record of this one.
	// r_last says how the last one ended, and is empty when it ended well.
	static void begin(const String &p_data_dir, const String &p_mode, bool p_recovery, Dictionary &r_last);
	// A clean exit.
	static void end();

	// "start" until the project has been scanned once, then "serving", or the
	// name of the command that runs.
	static void set_phase(const String &p_phase);

	static String current_file(); // What this thread is loading, checking or importing.
	static bool is_skipped(const String &p_path, const char *p_kind);
	static Vector<Skip> get_skips();
	// The text for a skipped file in a list of errors.
	static String describe(const Skip &p_skip);
	// Compares a skipped file's dependencies with what they were. True when they
	// changed, and the file is then no longer skipped. p_newest is when the latest
	// of them was written.
	static bool release_if_changed(const Skip &p_skip, const String &p_uses, uint64_t p_newest);
	// Forgets the whole list.
	static void release_all();

	// A command that may write. What it writes is noted while this lives.
	class Command {
		String previous_phase;

	public:
		Command(uint64_t p_client, const Variant &p_id, const String &p_method);
		~Command();
	};
	static void wrote(const String &p_what);
};
