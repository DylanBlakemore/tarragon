/**************************************************************************/
/*  tarragon_crash.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_crash.h"

#include "tarragon_system.h"

#include "core/config/engine.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/tarragon_hooks.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"

#include <atomic>
#include <cstdio>
#include <cstring>

// The session file is a row of fixed regions, each one line of text padded with
// spaces, so that any of them can be rewritten in place with one write.
static const int HEADER_SIZE = 512;
static const int PHASE_AT = 512;
static const int PHASE_SIZE = 256;
static const int CRASH_AT = 768;
static const int CRASH_SIZE = 256;
static const int SLOTS_AT = 1024;
static const int SLOT_SIZE = 1024;
static const int SLOT_COUNT = 32;

// A crash with less memory than this left says little about the file it hit.
static const int64_t LOW_MEMORY_MB = 1024;
static const uint64_t OLD_LOG_SEC = 3600;

struct SkipEntry {
	String md5;
	String uses; // A digest of the files it depends on. Empty until it is known.
	uint64_t at = 0; // When the engine died, in Unix time.
	uint32_t code = 0;
	int strikes = 0;
	bool skipped = false;
};

static TarragonSystem::Record session;
static String session_path;
static String skipped_path;
static String engine_id;
static std::atomic<bool> crash_noted = false;
static std::atomic<uint32_t> slots_taken = 0;

static BinaryMutex skip_mutex;
static HashMap<String, SkipEntry> skip_entries; // By "<kind> <path>".
static std::atomic<bool> any_skipped = false;

static TarragonSystem::Record command_log;
static String command_log_path;
static uint64_t command_log_size = 0;
static bool command_open = false;
static bool command_noted = false;
static String command_header;
static String current_phase = "start";

struct FileWork {
	String path;
	const char *kind = nullptr;
};
struct ThreadWork {
	int slot = -1;
	LocalVector<FileWork> stack;
};
static thread_local ThreadWork thread_work;

static void _write_region(int p_at, int p_size, const char *p_text) {
	char buffer[SLOT_SIZE];
	memset(buffer, ' ', p_size);
	buffer[p_size - 1] = '\n';
	const size_t length = strlen(p_text);
	memcpy(buffer, p_text, MIN(length, size_t(p_size - 1)));
	session.write(p_at, buffer, p_size);
}

// Runs inside a crash: no allocation, no locks, and only the first fault counts.
static void _crashed(uint32_t p_code) {
	if (crash_noted.exchange(true)) {
		return;
	}
	char text[CRASH_SIZE];
	snprintf(text, sizeof(text), "crash %lu %llu %lld", (unsigned long)p_code, (unsigned long long)TarragonSystem::current_thread(), (long long)TarragonSystem::free_memory_mb());
	_write_region(CRASH_AT, CRASH_SIZE, text);
}

static void _write_slot() {
	if (thread_work.slot < 0) {
		return;
	}
	const FileWork &work = thread_work.stack[thread_work.stack.size() - 1];
	const CharString path = work.path.utf8();
	char text[SLOT_SIZE];
	snprintf(text, sizeof(text), "file %llu %s %s", (unsigned long long)TarragonSystem::current_thread(), work.kind, path.length() < SLOT_SIZE - 64 ? path.get_data() : "");
	_write_region(SLOTS_AT + thread_work.slot * SLOT_SIZE, SLOT_SIZE, text);
}

String TarragonCrash::current_file() {
	const LocalVector<FileWork> &stack = thread_work.stack;
	return stack.is_empty() ? String() : stack[stack.size() - 1].path;
}

static bool _file_work(const String &p_path, const char *p_kind, bool p_begin) {
	LocalVector<FileWork> &stack = thread_work.stack;
	if (p_begin) {
		if (TarragonCrash::is_skipped(p_path, p_kind)) {
			return false;
		}
		const bool same = !stack.is_empty() && stack[stack.size() - 1].path == p_path && strcmp(stack[stack.size() - 1].kind, p_kind) == 0;
		stack.push_back({ p_path, p_kind });
		if (thread_work.slot < 0) {
			uint32_t taken = slots_taken.load();
			while (taken != UINT32_MAX) {
				int slot = 0;
				while (taken & (1u << slot)) {
					slot++;
				}
				if (slots_taken.compare_exchange_weak(taken, taken | (1u << slot))) {
					thread_work.slot = slot;
					break;
				}
			}
		}
		if (!same) {
			_write_slot();
		}
		return true;
	}

	if (stack.is_empty()) {
		return true;
	}
	const FileWork done = stack[stack.size() - 1];
	stack.resize(stack.size() - 1);
	if (stack.is_empty()) {
		if (thread_work.slot >= 0) {
			_write_region(SLOTS_AT + thread_work.slot * SLOT_SIZE, SLOT_SIZE, "");
			slots_taken.fetch_and(~(1u << thread_work.slot));
			thread_work.slot = -1;
		}
	} else if (stack[stack.size() - 1].path != done.path || strcmp(stack[stack.size() - 1].kind, done.kind) != 0) {
		_write_slot();
	}
	return true;
}

/* The skip list */

static void _save_skips() {
	bool any = false;
	Dictionary files;
	for (const KeyValue<String, SkipEntry> &E : skip_entries) {
		Dictionary item;
		item["md5"] = E.value.md5;
		item["uses"] = E.value.uses;
		item["code"] = int64_t(E.value.code);
		item["at"] = int64_t(E.value.at);
		item["strikes"] = E.value.strikes;
		item["skipped"] = E.value.skipped;
		files[E.key] = item;
		any = any || E.value.skipped;
	}
	any_skipped = any;
	if (files.is_empty()) {
		if (FileAccess::exists(skipped_path)) {
			DirAccess::remove_absolute(skipped_path);
		}
		return;
	}
	Dictionary out;
	out["engine"] = engine_id;
	out["files"] = files;
	Ref<FileAccess> file = FileAccess::open(skipped_path, FileAccess::WRITE);
	if (file.is_valid()) {
		file->store_string(JSON::stringify(out, "\t") + "\n");
	}
}

static void _load_skips() {
	skip_entries.clear();
	if (!FileAccess::exists(skipped_path)) {
		return;
	}
	const Variant parsed = JSON::parse_string(FileAccess::get_file_as_string(skipped_path));
	if (parsed.get_type() != Variant::DICTIONARY || String(Dictionary(parsed).get("engine", "")) != engine_id) {
		return; // Another build of the engine may well manage these files.
	}
	const Dictionary files = Dictionary(parsed).get("files", Dictionary());
	for (const KeyValue<Variant, Variant> &E : files) {
		const Dictionary item = E.value;
		SkipEntry entry;
		entry.md5 = item.get("md5", "");
		entry.uses = item.get("uses", "");
		entry.code = uint32_t(int64_t(item.get("code", 0)));
		entry.at = uint64_t(int64_t(item.get("at", 0)));
		entry.strikes = item.get("strikes", 0);
		entry.skipped = item.get("skipped", false);
		const String key = E.key;
		const String path = key.substr(key.find_char(' ') + 1);
		if (FileAccess::exists(path) && FileAccess::get_md5(path) == entry.md5) {
			skip_entries[key] = entry;
		}
	}
}

bool TarragonCrash::is_skipped(const String &p_path, const char *p_kind) {
	if (!any_skipped) {
		return false;
	}
	MutexLock lock(skip_mutex);
	const SkipEntry *entry = skip_entries.getptr(String(p_kind) + " " + p_path);
	if (!(entry && entry->skipped) && strcmp(p_kind, "import") != 0) {
		// A script that crashes the parser does so for everybody who parses it.
		entry = skip_entries.getptr("scan " + p_path);
	}
	return entry && entry->skipped;
}

static TarragonCrash::Skip _to_skip(const String &p_key, const SkipEntry &p_entry) {
	TarragonCrash::Skip skip;
	const int space = p_key.find_char(' ');
	skip.kind = p_key.left(space);
	skip.path = p_key.substr(space + 1);
	skip.code = p_entry.code;
	skip.message = TarragonCrash::describe(skip);
	return skip;
}

Vector<TarragonCrash::Skip> TarragonCrash::get_skips() {
	Vector<Skip> out;
	if (!any_skipped) {
		return out;
	}
	MutexLock lock(skip_mutex);
	Vector<String> keys;
	for (const KeyValue<String, SkipEntry> &E : skip_entries) {
		if (E.value.skipped) {
			keys.push_back(E.key);
		}
	}
	keys.sort();
	for (const String &key : keys) {
		out.push_back(_to_skip(key, skip_entries[key]));
	}
	return out;
}

static String _doing(const String &p_kind) {
	return p_kind == "import" ? "importing" : (p_kind == "scan" ? "reading the class name of" : "checking");
}

static String _code_text(uint32_t p_code) {
	return p_code ? vformat("crashed (code 0x%s)", String::num_uint64(p_code, 16, true)) : String("ended unexpectedly");
}

String TarragonCrash::describe(const Skip &p_skip) {
	return vformat("The engine %s while %s this file. It is skipped until it or a file it uses changes. \"tarragon check --retry\" tries it again.", _code_text(p_skip.code), _doing(p_skip.kind));
}

bool TarragonCrash::release_if_changed(const Skip &p_skip, const String &p_uses, uint64_t p_newest) {
	MutexLock lock(skip_mutex);
	const String key = p_skip.kind + " " + p_skip.path;
	SkipEntry *entry = skip_entries.getptr(key);
	if (!entry) {
		return false;
	}
	const bool same = FileAccess::exists(p_skip.path) && FileAccess::get_md5(p_skip.path) == entry->md5 && (entry->uses.is_empty() ? p_newest <= entry->at : entry->uses == p_uses);
	if (same) {
		if (entry->uses != p_uses) {
			entry->uses = p_uses;
			_save_skips();
		}
		return false;
	}
	skip_entries.erase(key);
	_save_skips();
	return true;
}

void TarragonCrash::release_all() {
	MutexLock lock(skip_mutex);
	skip_entries.clear();
	_save_skips();
}

/* The last owner */

struct Suspect {
	String key;
	uint64_t thread = 0;
};

static void _read_last(Dictionary &r_last) {
	if (!FileAccess::exists(session_path)) {
		// It ended well. Files under suspicion are cleared.
		Vector<String> cleared;
		for (const KeyValue<String, SkipEntry> &E : skip_entries) {
			if (!E.value.skipped) {
				cleared.push_back(E.key);
			}
		}
		for (const String &key : cleared) {
			skip_entries.erase(key);
		}
		return;
	}

	Vector<Suspect> suspects;
	bool crashed = false;
	uint32_t code = 0;
	uint64_t crash_thread = 0;
	int64_t free_mb = -1;
	String phase;
	for (const String &raw : FileAccess::get_file_as_string(session_path).split("\n")) {
		const String line = raw.strip_edges();
		if (line.begins_with("pid ")) {
			r_last["pid"] = line.substr(4).to_int();
		} else if (line.begins_with("mode ")) {
			r_last["mode"] = line.substr(5);
		} else if (line.begins_with("phase ")) {
			phase = line.substr(6);
		} else if (line.begins_with("crash ")) {
			crashed = true;
			code = uint32_t(line.get_slicec(' ', 1).to_int());
			crash_thread = uint64_t(line.get_slicec(' ', 2).to_int());
			free_mb = line.get_slicec(' ', 3).to_int();
		} else if (line.begins_with("file ")) {
			Suspect suspect;
			suspect.thread = uint64_t(line.get_slicec(' ', 1).to_int());
			const int kind_at = line.find_char(' ', 5) + 1;
			suspect.key = line.substr(kind_at);
			if (kind_at > 0 && suspect.key.contains("://")) {
				suspects.push_back(suspect);
			}
		}
	}

	if (crashed) {
		for (const Suspect &suspect : suspects) {
			if (suspect.thread == crash_thread) {
				const Suspect found = suspect;
				suspects.clear();
				suspects.push_back(found);
				break;
			}
		}
	}
	const bool low_memory = free_mb >= 0 && free_mb < LOW_MEMORY_MB;
	const bool certain = crashed && suspects.size() == 1 && !low_memory;

	HashMap<String, SkipEntry> kept;
	for (const KeyValue<String, SkipEntry> &E : skip_entries) {
		if (E.value.skipped) {
			kept[E.key] = E.value;
		}
	}
	for (const Suspect &suspect : suspects) {
		const String path = suspect.key.substr(suspect.key.find_char(' ') + 1);
		if (!FileAccess::exists(path)) {
			continue;
		}
		SkipEntry entry;
		const SkipEntry *known = skip_entries.getptr(suspect.key);
		if (known) {
			entry = *known; // _load_skips() kept it, so the file is the same.
		}
		entry.md5 = FileAccess::get_md5(path);
		entry.code = code;
		entry.at = FileAccess::get_modified_time(session_path);
		entry.strikes++;
		// A process that was killed says nothing about the file it had open. The
		// same file twice in a row does.
		entry.skipped = entry.skipped || certain || entry.strikes >= 2;
		kept[suspect.key] = entry;
	}
	skip_entries = kept;

	String where;
	if (suspects.size() == 1) {
		const String &key = suspects[0].key;
		const String path = key.substr(key.find_char(' ') + 1);
		where = vformat(" while %s %s", _doing(key.left(key.find_char(' '))), path);
		r_last["path"] = path;
		const SkipEntry *entry = kept.getptr(key);
		r_last["skipped"] = entry && entry->skipped;
	} else if (phase == "start") {
		where = " while it started";
	} else if (!phase.is_empty() && phase != "serving") {
		where = vformat(" while \"%s\" ran", phase);
	}
	r_last["crashed"] = crashed;
	r_last["phase"] = phase;
	if (crashed) {
		r_last["code"] = "0x" + String::num_uint64(code, 16, true);
	}
	if (low_memory) {
		r_last["free_memory_mb"] = free_mb;
	}
	r_last["message"] = vformat("The owner before this one (pid %d) %s%s.%s", int64_t(r_last.get("pid", 0)), _code_text(code), where, low_memory ? vformat(" Only %d MB of memory were free.", free_mb) : String());
}

/* The session */

void TarragonCrash::begin(const String &p_data_dir, const String &p_mode, bool p_recovery, Dictionary &r_last) {
	session_path = p_data_dir.path_join("session");
	skipped_path = p_data_dir.path_join("skipped.json");
	engine_id = String(Engine::get_singleton()->get_version_info().get("string", "")) + " " + itos(FileAccess::get_modified_time(OS::get_singleton()->get_executable_path()));

	{
		MutexLock lock(skip_mutex);
		_load_skips();
		_read_last(r_last);
		_save_skips();
	}

	// Logs of commands whose clients have long read them.
	Ref<DirAccess> dir = DirAccess::open(p_data_dir);
	if (dir.is_valid()) {
		const uint64_t now = uint64_t(Time::get_singleton()->get_unix_time_from_system());
		for (const String &name : dir->get_files()) {
			if (name.begins_with("ops-") && FileAccess::get_modified_time(p_data_dir.path_join(name)) + OLD_LOG_SEC < now) {
				dir->remove(name);
			}
		}
	}
	command_log_path = p_data_dir.path_join("ops-" + itos(OS::get_singleton()->get_process_id()) + ".log");

	if (!session.open(session_path)) {
		ERR_PRINT("tarragon: could not write .godot/tarragon/session. A file that crashes the engine will not be recognised.");
		return;
	}
	const CharString header = vformat("tarragon-session 1\npid %d\nmode %s\nrecovery %d", OS::get_singleton()->get_process_id(), p_mode, p_recovery ? 1 : 0).utf8();
	_write_region(0, HEADER_SIZE, header.get_data());
	_write_region(PHASE_AT, PHASE_SIZE, "phase start");
	_write_region(CRASH_AT, CRASH_SIZE, "");
	for (int i = 0; i < SLOT_COUNT; i++) {
		_write_region(SLOTS_AT + i * SLOT_SIZE, SLOT_SIZE, "");
	}

	TarragonHooks::crashed = _crashed;
	TarragonHooks::file_work = _file_work;
	TarragonSystem::watch_crashes(_crashed, TarragonHooks::unattended);
}

void TarragonCrash::end() {
	if (!session.is_open()) {
		return;
	}
	TarragonHooks::file_work = nullptr;
	session.close();
	DirAccess::remove_absolute(session_path);
	command_log.close();
}

void TarragonCrash::set_phase(const String &p_phase) {
	current_phase = p_phase;
	if (session.is_open()) {
		_write_region(PHASE_AT, PHASE_SIZE, ("phase " + p_phase).utf8().get_data());
	}
}

/* What commands wrote */

static void _note(const String &p_line) {
	const CharString line = (p_line + "\n").utf8();
	command_log.write(command_log_size, line.get_data(), line.length());
	command_log_size += line.length();
}

TarragonCrash::Command::Command(uint64_t p_client, const Variant &p_id, const String &p_method) {
	command_open = true;
	command_noted = false;
	previous_phase = current_phase;
	command_header = vformat("begin %d %s %s", p_client, p_method, JSON::stringify(p_id));
	set_phase(p_method);
}

TarragonCrash::Command::~Command() {
	if (command_noted) {
		_note("end");
	}
	command_open = false;
	set_phase(previous_phase);
}

void TarragonCrash::wrote(const String &p_what) {
	if (!command_open || !session.is_open()) {
		return;
	}
	if (!command_noted) {
		if (!command_log.is_open() && !command_log.open(command_log_path)) {
			return;
		}
		command_noted = true;
		_note(command_header);
	}
	_note("- " + p_what);
}
