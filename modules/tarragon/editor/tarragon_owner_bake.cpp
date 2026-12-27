/**************************************************************************/
/*  tarragon_owner_bake.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 12: files that are made from other files.
//
// A TarragonBake names inputs, outputs and what bakes. Beside it lies a .lock file with a
// checksum of each input and output at the last bake. A bake is stale when one of those
// differs. It is run by "bake" only, and never by a sync.
//
// The lock belongs in version control. So checksums are taken of the text without
// carriage returns, which git adds and removes, and paths are those of the project.

#include "tarragon_owner.h"

#include "../runtime/tarragon_bake.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "editor/file_system/editor_file_system.h"

static const int REASONS_SHOWN = 5;
static const int OUTPUT_LINES = 40;

static uint64_t _msec() {
	return OS::get_singleton()->get_ticks_msec();
}

static bool _is_beside(const String &p_name) {
	return p_name.ends_with(".import") || p_name.ends_with(".uid") || p_name.ends_with(".lock");
}

/* What the files are now */

String TarragonOwner::_bake_hash(const String &p_path) {
	const uint64_t modified = FileAccess::get_modified_time(p_path);
	const int64_t size = FileAccess::get_size(p_path);
	if (const BakeHash *known = bake_hashes.getptr(p_path)) {
		if (known->modified == modified && known->size == size) {
			return known->hash;
		}
	}
	Error err = OK;
	Vector<uint8_t> bytes = FileAccess::get_file_as_bytes(p_path, &err);
	if (err != OK) {
		return String();
	}
	bool text = true;
	for (int64_t i = 0; i < MIN(bytes.size(), int64_t(8000)); i++) {
		text = text && bytes[i] != 0;
	}
	if (text) {
		uint8_t *write = bytes.ptrw();
		int64_t kept = 0;
		for (int64_t i = 0; i < bytes.size(); i++) {
			if (write[i] != '\r' || i + 1 == bytes.size() || write[i + 1] != '\n') {
				write[kept++] = write[i];
			}
		}
		bytes.resize(kept);
	}
	BakeHash made;
	made.modified = modified;
	made.size = size;
	uint8_t digest[16];
	CryptoCore::md5(bytes.ptr(), bytes.size(), digest);
	made.hash = String::hex_encode_buffer(digest, sizeof(digest));
	bake_hashes[p_path] = made;
	return made.hash;
}

static void _list_files(const String &p_dir, const String &p_pattern, bool p_below, HashSet<String> &r_paths) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_null()) {
		return;
	}
	for (const String &name : dir->get_files()) {
		if (!_is_beside(name) && (p_pattern.is_empty() || name.match(p_pattern))) {
			r_paths.insert(p_dir.path_join(name));
		}
	}
	if (p_below) {
		for (const String &name : dir->get_directories()) {
			if (!name.begins_with(".")) {
				_list_files(p_dir.path_join(name), p_pattern, true, r_paths);
			}
		}
	}
}

// Files, folders, and patterns in the last part. "**" as a folder means at any depth.
void TarragonOwner::_expand_bake_paths(const PackedStringArray &p_given, HashSet<String> &r_paths, PackedStringArray &r_missing) const {
	for (const String &given : p_given) {
		const String path = _res_path(given);
		if (path.is_empty()) {
			continue;
		}
		const uint32_t before = r_paths.size();
		if (path.contains_char('*') || path.contains_char('?')) {
			String folder = path.get_base_dir();
			const bool below = folder.get_file() == "**";
			if (below) {
				folder = folder.get_base_dir();
			}
			_list_files(folder, path.get_file(), below, r_paths);
		} else if (DirAccess::exists(path)) {
			_list_files(path, String(), true, r_paths);
		} else if (FileAccess::exists(path)) {
			r_paths.insert(path);
			continue;
		}
		if (r_paths.size() == before) {
			r_missing.push_back(path);
		}
	}
}

// The names in a folder, without those the bake itself writes.
static String _names_hash(const String &p_dir, const HashSet<String> &p_outputs) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_null()) {
		return String();
	}
	String names;
	for (const String &name : dir->get_directories()) {
		names += name + "/\n";
	}
	for (const String &name : dir->get_files()) {
		if (!_is_beside(name) && !p_outputs.has(p_dir.path_join(name))) {
			names += name + "\n";
		}
	}
	return names.md5_text();
}

static String _definition_of(const Ref<TarragonBake> &p_bake) {
	const Array parts = { p_bake->get_inputs(), p_bake->get_outputs(), p_bake->get_script_path(), p_bake->get_command(), p_bake->get_args() };
	return JSON::stringify(parts).md5_text();
}

/* Which are stale */

void TarragonOwner::_find_bakes(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		if (p_dir->get_file_type(i) == SNAME("TarragonBake")) {
			r_paths.push_back(p_dir->get_file_path(i));
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_find_bakes(p_dir->get_subdir(i), r_paths);
	}
}

TarragonOwner::BakeState TarragonOwner::_bake_state(const String &p_path) {
	BakeState state;
	state.path = p_path;
	state.id = p_path.get_file().get_basename();
	const Ref<TarragonBake> bake = ResourceLoader::load(p_path);
	if (bake.is_null()) {
		state.error = "The file did not load as a TarragonBake.";
		return state;
	}
	state.bake = bake;
	const String script = _res_path(bake->get_script_path());
	if (script.is_empty() == bake->get_command().is_empty()) {
		state.error = "It needs script_path or command, and not both.";
	} else if (!script.is_empty() && !FileAccess::exists(script)) {
		state.error = vformat("Its script %s does not exist.", script);
	} else if (bake->get_outputs().is_empty()) {
		state.error = "It names no outputs.";
	}

	PackedStringArray missing;
	PackedStringArray unmade;
	_expand_bake_paths(bake->get_outputs(), state.outputs, unmade);
	HashSet<String> named;
	_expand_bake_paths(bake->get_inputs(), named, missing);
	if (!script.is_empty()) {
		named.insert(script);
	}
	if (state.error.is_empty() && !missing.is_empty()) {
		state.error = "An input does not exist: " + String(", ").join(missing);
	}

	const Dictionary lock = JSON::parse_string(FileAccess::exists(p_path + ".lock") ? FileAccess::get_file_as_string(p_path + ".lock") : String("{}"));
	const Dictionary locked_inputs = lock.get("inputs", Dictionary());
	const Dictionary locked_folders = lock.get("folders", Dictionary());
	const Dictionary locked_outputs = lock.get("outputs", Dictionary());
	for (const KeyValue<Variant, Variant> &E : locked_outputs) {
		state.outputs.insert(E.key);
	}
	for (const String &path : named) {
		if (!state.outputs.has(path)) {
			state.inputs[path] = _bake_hash(path);
		}
	}
	for (const KeyValue<Variant, Variant> &E : locked_inputs) {
		const String path = E.key;
		if (!state.inputs.has(path) && FileAccess::exists(path)) {
			if (Array(lock.get("found", Array())).has(path)) {
				state.inputs[path] = _bake_hash(path);
				state.found.insert(path);
			}
		}
	}

	if (lock.is_empty()) {
		state.reasons.push_back("it was never baked, or its .lock file is missing");
		return state;
	}
	if (String(lock.get("definition", "")) != _definition_of(bake)) {
		state.reasons.push_back("the bake itself changed");
	}
	Vector<String> order;
	for (const KeyValue<String, String> &E : state.inputs) {
		order.push_back(E.key);
	}
	order.sort();
	for (const String &path : order) {
		if (!locked_inputs.has(path)) {
			state.reasons.push_back("new: " + path);
		} else if (String(locked_inputs[path]) != state.inputs[path]) {
			state.reasons.push_back("changed: " + path);
		}
	}
	for (const KeyValue<Variant, Variant> &E : locked_inputs) {
		if (!state.inputs.has(E.key)) {
			state.reasons.push_back("gone: " + String(E.key));
		}
	}
	for (const KeyValue<Variant, Variant> &E : locked_folders) {
		if (_names_hash(E.key, state.outputs) != String(E.value)) {
			state.reasons.push_back("other files are in " + String(E.key));
		}
	}
	for (const KeyValue<Variant, Variant> &E : locked_outputs) {
		const String path = E.key;
		if (!FileAccess::exists(path)) {
			state.reasons.push_back("not there: " + path);
		} else if (_bake_hash(path) != String(E.value)) {
			state.edited.push_back(path);
		}
	}
	return state;
}

Dictionary TarragonOwner::_bake_entry(const BakeState &p_state) const {
	Dictionary entry;
	entry["id"] = p_state.id;
	entry["path"] = p_state.path;
	if (!p_state.error.is_empty()) {
		entry["error"] = p_state.error;
	}
	if (!p_state.reasons.is_empty()) {
		PackedStringArray shown = p_state.reasons;
		if (shown.size() > REASONS_SHOWN) {
			const int more = shown.size() - REASONS_SHOWN;
			shown.resize(REASONS_SHOWN);
			shown.push_back(vformat("and %d more", more));
		}
		entry["why"] = shown;
	}
	if (!p_state.edited.is_empty()) {
		entry["edited_outputs"] = p_state.edited;
	}
	return entry;
}

// For the report of a sync: what is stale. Nothing is run.
void TarragonOwner::_append_bakes(Dictionary &r_result) {
	Vector<String> paths;
	_find_bakes(EditorFileSystem::get_singleton()->get_filesystem(), paths);
	paths.sort();
	Array stale;
	for (const String &path : paths) {
		const BakeState state = _bake_state(path);
		if (!state.error.is_empty() || !state.reasons.is_empty() || !state.edited.is_empty()) {
			stale.push_back(_bake_entry(state));
		}
	}
	if (!stale.is_empty()) {
		r_result["stale_bakes"] = stale;
	}
}

bool TarragonOwner::_write_bake_lock(const BakeState &p_state, const HashMap<String, String> &p_inputs, const PackedStringArray &p_found, const PackedStringArray &p_folders, const HashSet<String> &p_outputs) {
	Dictionary inputs;
	for (const KeyValue<String, String> &E : p_inputs) {
		inputs[E.key] = E.value;
	}
	Dictionary outputs;
	for (const String &path : p_outputs) {
		if (FileAccess::exists(path)) {
			outputs[path] = _bake_hash(path);
		}
	}
	Dictionary folders;
	for (const String &path : p_folders) {
		folders[path] = _names_hash(path, p_outputs);
	}
	Dictionary lock;
	lock["definition"] = _definition_of(p_state.bake);
	lock["inputs"] = inputs;
	lock["found"] = p_found;
	lock["folders"] = folders;
	lock["outputs"] = outputs;
	Ref<FileAccess> file = FileAccess::open(p_state.path + ".lock", FileAccess::WRITE);
	if (file.is_null()) {
		return false;
	}
	file->store_string(JSON::stringify(lock, "\t", true) + "\n");
	return true;
}

/* Programs */

// A program that bakes. It is read from threads, and followed from the main one.
struct TarragonOwner::BakeProgram {
	struct Stream {
		Ref<FileAccess> pipe;
		Mutex mutex;
		Vector<uint8_t> bytes;
		SafeFlag done;
		Thread thread;

		static void read(void *p_self) {
			Stream *stream = static_cast<Stream *>(p_self);
			uint8_t buffer[4096];
			while (true) {
				const uint64_t got = stream->pipe->get_buffer(buffer, sizeof(buffer));
				if (got == 0 || got > sizeof(buffer)) {
					break;
				}
				MutexLock lock(stream->mutex);
				const int64_t at = stream->bytes.size();
				stream->bytes.resize(at + got);
				memcpy(stream->bytes.ptrw() + at, buffer, got);
			}
			stream->done.set();
		}
	};
	Stream streams[2];
	int64_t pid = 0;
	uint64_t deadline_msec = 0;
	uint64_t started_msec = 0;
	uint64_t ended_msec = 0;
	bool timed_out = false;

	String text() {
		String out;
		for (Stream &stream : streams) {
			MutexLock lock(stream.mutex);
			if (!stream.bytes.is_empty()) {
				out += String::utf8(reinterpret_cast<const char *>(stream.bytes.ptr()), stream.bytes.size()) + "\n";
			}
		}
		return out;
	}
	bool is_read() const { return streams[0].done.is_set() && streams[1].done.is_set(); }
};

bool TarragonOwner::_start_bake_program(BakeJob &r_job, const Ref<TarragonBake> &p_bake) {
	const PackedStringArray command = p_bake->get_command();
	List<String> arguments;
	for (int i = 1; i < command.size(); i++) {
		arguments.push_back(command[i]);
	}
	const Dictionary started = OS::get_singleton()->execute_with_pipe(command[0], arguments, true);
	if (started.is_empty()) {
		return false;
	}
	BakeProgram *program = memnew(BakeProgram);
	program->pid = started["pid"];
	program->started_msec = _msec();
	program->deadline_msec = program->started_msec + uint64_t(p_bake->get_timeout() * 1000.0);
	program->streams[0].pipe = started["stdio"];
	program->streams[1].pipe = started["stderr"];
	for (BakeProgram::Stream &stream : program->streams) {
		stream.thread.start(BakeProgram::Stream::read, &stream);
	}
	r_job.program = program;
	return true;
}

// Fills r_result once the program is over.
bool TarragonOwner::_program_ended(BakeProgram *p_program, Dictionary &r_result) {
	const uint64_t now = _msec();
	if (OS::get_singleton()->is_process_running(p_program->pid)) {
		if (now >= p_program->deadline_msec) {
			p_program->timed_out = true;
			OS::get_singleton()->kill(p_program->pid);
		}
		return false;
	}
	if (p_program->ended_msec == 0) {
		p_program->ended_msec = now;
	}
	if (!p_program->is_read() && now - p_program->ended_msec < 2000) {
		return false; // The rest of what it printed. A program it left behind can hold the pipe.
	}
	const int exit_code = OS::get_singleton()->get_process_exit_code(p_program->pid);
	PackedStringArray lines = p_program->text().strip_edges().replace("\r", "").split("\n", false);
	Array tail;
	for (int i = MAX(0, int(lines.size()) - OUTPUT_LINES); i < lines.size(); i++) {
		tail.push_back(lines[i]);
	}
	r_result["ok"] = exit_code == 0 && !p_program->timed_out;
	r_result["reason"] = p_program->timed_out ? "timeout" : "quit";
	r_result["exit_code"] = exit_code;
	r_result["log_tail"] = tail;
	r_result["wall_seconds"] = double(p_program->ended_msec - p_program->started_msec) / 1000.0;
	if (p_program->is_read()) {
		for (BakeProgram::Stream &stream : p_program->streams) {
			stream.thread.wait_to_finish();
		}
		memdelete(p_program);
	} // Otherwise a thread still reads, and what it reads into stays.
	return true;
}

/* The command */

Dictionary TarragonOwner::_op_bake(PendingSync &r_sync) {
	const Dictionary &params = r_sync.op_params;
	const bool list = params.get("list", false);
	const bool force = params.get("force", false);
	const bool accept = params.get("accept", false);

	Vector<String> paths;
	_find_bakes(EditorFileSystem::get_singleton()->get_filesystem(), paths);
	paths.sort();
	const Array wanted = params.get("bakes", Array());
	if (!wanted.is_empty()) {
		Vector<String> chosen;
		for (const Variant &given : wanted) {
			const String name = given;
			int found = 0;
			for (const String &path : paths) {
				if (path.get_file().get_basename() == name || path == _res_path(name)) {
					found++;
					if (!chosen.has(path)) {
						chosen.push_back(path);
					}
				}
			}
			if (found != 1) {
				PackedStringArray known;
				for (const String &path : paths) {
					known.push_back(path.get_file().get_basename());
				}
				return _refusal(found > 1 ? vformat("More than one bake is called \"%s\". Give the path.", name) : vformat("No bake is called \"%s\". %s", name, known.is_empty() ? String("The project has none: a bake is a resource of class TarragonBake.") : "Bakes: " + String(", ").join(known) + "."));
			}
		}
		paths = chosen;
	}

	BakeJob job;
	const int64_t job_id = params.get("job", 0);
	if (const BakeJob *known = bake_jobs.getptr(job_id)) {
		job = *known;
		bake_jobs.erase(job_id);
	} else {
		job.started_msec = _msec();
	}

	Vector<BakeState> pending_bakes;
	Array listed;
	Array current;
	for (const String &path : paths) {
		const BakeState state = _bake_state(path);
		const bool stale = !state.reasons.is_empty() || !state.edited.is_empty();
		if (list) {
			Dictionary entry = _bake_entry(state);
			entry["stale"] = stale;
			entry["description"] = state.bake.is_valid() ? state.bake->get_description() : String();
			entry["inputs"] = state.inputs.size();
			listed.push_back(entry);
			continue;
		}
		if (job.done.has(path)) {
			continue;
		}
		if (!state.error.is_empty()) {
			Dictionary entry = _bake_entry(state);
			entry["message"] = state.error;
			job.failed.push_back(entry);
			job.done.insert(path);
		} else if (!stale && !force) {
			current.push_back(state.id);
		} else if (accept) {
			PackedStringArray found;
			for (const String &input : state.found) {
				found.push_back(input);
			}
			found.sort();
			const Dictionary lock = FileAccess::exists(path + ".lock") ? Dictionary(JSON::parse_string(FileAccess::get_file_as_string(path + ".lock"))) : Dictionary();
			PackedStringArray folders;
			for (const Variant &folder : Dictionary(lock.get("folders", Dictionary())).keys()) {
				folders.push_back(folder);
			}
			if (_write_bake_lock(state, state.inputs, found, folders, state.outputs)) {
				job.baked.push_back(_bake_entry(state));
			} else {
				Dictionary entry = _bake_entry(state);
				entry["message"] = "The .lock file cannot be written.";
				job.failed.push_back(entry);
			}
		} else if (!state.edited.is_empty() && !force) {
			Dictionary entry = _bake_entry(state);
			entry["message"] = "Its outputs were changed since they were baked, and baking would write over that. --force does it, and --accept keeps the files as they are.";
			job.failed.push_back(entry);
			job.done.insert(path);
		} else {
			pending_bakes.push_back(state);
		}
	}

	Dictionary result;
	if (list) {
		result["ok"] = true;
		result["bakes"] = listed;
		return result;
	}

	// One that reads what another one is about to write waits for it.
	const BakeState *next = nullptr;
	for (const BakeState &state : pending_bakes) {
		bool waits = false;
		for (const BakeState &other : pending_bakes) {
			waits = waits || (other.path != state.path && _bake_needs(state, other));
		}
		if (!waits) {
			next = &state;
			break;
		}
	}
	if (!next && !pending_bakes.is_empty()) {
		next = &pending_bakes[0]; // They wait for each other.
	}
	if (next) {
		String message;
		if (!_start_bake(job, *next, message)) {
			Dictionary entry = _bake_entry(*next);
			entry["message"] = message;
			job.failed.push_back(entry);
			job.done.insert(next->path);
			Dictionary again = params.duplicate();
			const int64_t id = next_bake_job++;
			again["job"] = id;
			bake_jobs[id] = job;
			r_sync.op_params = again;
			return _op_bake(r_sync);
		}
		job.client = r_sync.client;
		job.id = r_sync.id;
		job.mcp = r_sync.mcp;
		job.params = params.duplicate();
		bake_jobs[next_bake_job++] = job;
		r_sync.op_async = true;
		return Dictionary();
	}

	result["ok"] = job.failed.is_empty();
	result[accept ? "accepted" : "baked"] = job.baked;
	result["failed"] = job.failed;
	result["up_to_date"] = current;
	result["wall_seconds"] = double(_msec() - job.started_msec) / 1000.0;
	return result;
}

bool TarragonOwner::_bake_needs(const BakeState &p_state, const BakeState &p_other) const {
	for (const String &path : p_other.outputs) {
		if (p_state.inputs.has(path)) {
			return true;
		}
	}
	// Outputs that are not there yet have only the names the bakes give them.
	for (const String &given : p_other.bake->get_outputs()) {
		const String output = _res_path(given);
		for (const String &wanted : p_state.bake->get_inputs()) {
			const String input = _res_path(wanted);
			if (output == input || output.match(input) || output.begins_with(input + "/") || (input.contains_char('*') && output.get_base_dir() == input.get_base_dir() && output.get_file().match(input.get_file()))) {
				return true;
			}
		}
	}
	return false;
}

bool TarragonOwner::_start_bake(BakeJob &r_job, const BakeState &p_state, String &r_error) {
	r_job.current = p_state;
	r_job.run = String();
	r_job.program = nullptr;
	const Ref<TarragonBake> &bake = p_state.bake;
	if (!bake->get_command().is_empty()) {
		if (!_start_bake_program(r_job, bake)) {
			r_error = vformat("\"%s\" could not be started.", bake->get_command()[0]);
			return false;
		}
		return true;
	}
	PendingSync start;
	start.op_params["target"] = _res_path(bake->get_script_path());
	start.op_params["args"] = bake->get_args();
	start.op_params["timeout"] = bake->get_timeout();
	start.op_params["capture_end"] = false;
	start.op_params["detach"] = true; // This waits for it itself.
	start.op_params["realtime"] = false;
	start.op_params["client"] = "bake " + p_state.id;
	const Dictionary started = _op_run(start);
	if (!bool(started.get("ok", false))) {
		r_error = started.get("message", "It could not be started.");
		return false;
	}
	r_job.run = started["id"];
	runs[r_job.run].spec["trace"] = true; // The process starts with the next frame.
	return true;
}

void TarragonOwner::_bake_ended(BakeJob &r_job, const Dictionary &p_result) {
	const BakeState &state = r_job.current;
	const Dictionary trace = p_result.get("trace", Dictionary());
	Dictionary entry = _bake_entry(state);
	entry["seconds"] = p_result.get("wall_seconds", 0.0);
	r_job.done.insert(state.path);

	HashSet<String> outputs;
	PackedStringArray unmade;
	_expand_bake_paths(state.bake->get_outputs(), outputs, unmade);
	String message;
	if (!bool(p_result.get("ok", false))) {
		const Array errors = p_result.get("errors", Array());
		message = errors.is_empty() ? vformat("It ended with \"%s\", exit code %d.", String(p_result.get("reason", "")), int(p_result.get("exit_code", 0))) : String(Dictionary(errors[0]).get("message", ""));
		entry["errors"] = errors;
		entry["log_tail"] = p_result.get("log_tail", Array());
	} else if (!unmade.is_empty()) {
		message = "It ended without writing " + String(", ").join(unmade) + ".";
		entry["log_tail"] = p_result.get("log_tail", Array());
	}
	if (!message.is_empty()) {
		entry["message"] = message;
		r_job.failed.push_back(entry);
		return;
	}

	PackedStringArray unnamed_outputs;
	for (const Variant &path : Array(trace.get("writes", Array()))) {
		if (!outputs.has(path) && !_is_beside(path)) {
			outputs.insert(path);
			unnamed_outputs.push_back(path);
		}
	}
	// Named inputs count as they were before it ran, so that an edit made meanwhile
	// makes the bake stale again.
	HashMap<String, String> inputs;
	for (const KeyValue<String, String> &E : state.inputs) {
		if (!outputs.has(E.key) && !state.found.has(E.key)) {
			inputs[E.key] = E.value;
		}
	}
	PackedStringArray found;
	auto add_found = [&](const String &p_path) {
		if (inputs.has(p_path) || outputs.has(p_path) || p_path == state.path) {
			return;
		}
		const String *before = state.inputs.getptr(p_path);
		inputs[p_path] = before ? *before : _bake_hash(p_path);
		found.push_back(p_path);
	};
	for (const Variant &path : Array(trace.get("reads", Array()))) {
		add_found(path);
	}
	for (const Variant &path : Array(trace.get("loads", Array()))) {
		add_found(path);
		if (FileAccess::exists(String(path) + ".import")) {
			add_found(String(path) + ".import"); // A model is what its import settings make of it.
		}
	}
	if (!state.bake->get_command().is_empty()) {
		for (const String &path : state.found) {
			add_found(path);
		}
	}
	PackedStringArray folders;
	for (const Variant &path : Array(trace.get("folders", Array()))) {
		if (DirAccess::exists(path)) {
			folders.push_back(path);
		}
	}
	if (!_write_bake_lock(state, inputs, found, folders, outputs)) {
		entry["message"] = vformat("%s.lock cannot be written.", state.path);
		r_job.failed.push_back(entry);
		return;
	}
	PackedStringArray made;
	for (const String &path : outputs) {
		made.push_back(path);
	}
	made.sort();
	entry["outputs"] = made;
	if (!found.is_empty()) {
		entry["unnamed_inputs"] = found;
	}
	if (!unnamed_outputs.is_empty()) {
		entry["unnamed_outputs"] = unnamed_outputs;
	}
	r_job.baked.push_back(entry);
}

void TarragonOwner::_process_bakes() {
	if (bake_jobs.is_empty()) {
		return;
	}
	Vector<int64_t> ended;
	Vector<int64_t> dropped;
	for (KeyValue<int64_t, BakeJob> &E : bake_jobs) {
		BakeJob &job = E.value;
		Dictionary result;
		if (job.program) {
			if (!_program_ended(job.program, result)) {
				continue;
			}
			job.program = nullptr;
		} else if (!job.run.is_empty()) {
			const Run *run = runs.getptr(job.run);
			if (run && run->state != "done") {
				continue;
			}
			if (run) {
				result = run->result;
			}
			job.run = String();
		} else {
			bool syncs = false; // Or its request ran out of time.
			for (const PendingSync &sync : pending) {
				syncs = syncs || (sync.op == "bake" && int64_t(sync.op_params.get("job", 0)) == E.key);
			}
			if (!syncs) {
				dropped.push_back(E.key);
			}
			continue;
		}
		_bake_ended(job, result);
		ended.push_back(E.key);
	}
	for (const int64_t id : dropped) {
		bake_jobs.erase(id);
	}
	for (const int64_t id : ended) {
		// The outputs are imported before the next one can read them.
		const BakeJob &job = bake_jobs[id];
		PendingSync sync;
		sync.client = job.client;
		sync.id = job.id;
		sync.mcp = job.mcp;
		sync.op = "bake";
		sync.op_params = job.params.duplicate();
		sync.op_params["job"] = id;
		sync.has_since = true;
		sync.since = last_sync_cursor;
		sync.deadline_msec = _msec() + 10 * 60 * 1000;
		_arm_flush(sync);
		pending.push_back(sync);
	}
}

void TarragonOwner::_stop_bakes() {
	for (KeyValue<int64_t, BakeJob> &E : bake_jobs) {
		if (E.value.program) {
			OS::get_singleton()->kill(E.value.program->pid);
		}
		if (E.value.program || !E.value.run.is_empty()) {
			server.reply_error(E.value.client, E.value.id, TarragonServer::RPC_REFUSED, "The owner is shutting down, and the bake ends with it.", TarragonServer::EXIT_UNAVAILABLE);
		}
	}
	bake_jobs.clear();
}
