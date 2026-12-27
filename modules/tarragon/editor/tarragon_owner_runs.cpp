/**************************************************************************/
/*  tarragon_owner_runs.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 4: runs, gyms and tests.
//
// A run is a game process the owner starts from its own binary with
// --tarragon-run <spec.json>. The process's side is modules/tarragon/runtime. It polls the
// owner ("run.poll") for commands and writes result.json when it ends. The owner
// keeps every run under an id and an owner name, starts at most a few at a time,
// ends the ones that outlive their timeout and answers the requests that wait
// for them.
//
// A test host is a run that stays alive and takes "test" commands.

#include "tarragon_owner.h"

#include "tarragon_memory.h"
#include "tarragon_system.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/io/tarragon_turn.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "editor/file_system/editor_file_system.h"

static const int DEFAULT_MAX_RUNS = 3;
static const int KEPT_DONE_RUNS = 20;
// Memory a run needs to start, counting the page file, for itself and for each
// other start under way. Processes crash without it. Graphics drivers also crash
// when several start with little physical memory left, so one starts at a time
// then. TARRAGON_MIN_FREE_MB replaces the first; 0 turns both off.
static const int64_t MIN_FREE_MB = 1536;
static const int64_t MIN_FREE_PHYSICAL_MB = 1024;
static const uint64_t MEMORY_WAIT_MSEC = 120000;
static const uint64_t RUNS_TICK_MSEC = 20;
static const uint64_t STOP_GRACE_MSEC = 3000;
static const uint64_t LEAVE_MSEC = 15000;
static const uint64_t RESULT_READ_MSEC = 5000;
static const uint64_t TIMEOUT_GRACE_MSEC = 3000;
static const uint64_t STARTUP_ALLOWANCE_MSEC = 60000;
static const uint64_t COMMAND_TIMEOUT_MSEC = 20000;
// How long one start may count as one, and keep others waiting.
static const uint64_t PLACE_MSEC = 30000;
static const uint64_t HOST_IDLE_MSEC = 15 * 60 * 1000;
static const uint64_t PREVIEW_IDLE_MSEC = 5 * 60 * 1000;
static const char *HOST_SCENE = "res://.godot/tarragon/host.tscn";

static uint64_t _msec() {
	return OS::get_singleton()->get_ticks_msec();
}

static String _random_hex(int p_digits) {
	String out;
	while (out.length() < p_digits) {
		out += String::num_int64(Math::rand() & 0xffff, 16).lpad(4, "0");
	}
	return out.left(p_digits);
}

static void _remove_tree(const String &p_dir) {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_valid()) {
		dir->erase_contents_recursive();
	}
	DirAccess::remove_absolute(p_dir);
}

// A value given for --set, as the text the run parses.
static String _value_text(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::STRING:
			return p_value;
		case Variant::NIL:
			return "null";
		case Variant::BOOL:
			return bool(p_value) ? "true" : "false";
		case Variant::INT:
			return itos(int64_t(p_value));
		case Variant::FLOAT:
			return String::num(double(p_value));
		default:
			return JSON::stringify(p_value);
	}
}

static Dictionary _read_json(const String &p_path) {
	Error err = OK;
	const String text = FileAccess::get_file_as_string(p_path, &err);
	if (err != OK) {
		return Dictionary();
	}
	const Variant parsed = JSON::parse_string(text);
	return parsed.get_type() == Variant::DICTIONARY ? Dictionary(parsed) : Dictionary();
}

static int _max_runs() {
	const String configured = OS::get_singleton()->get_environment("TARRAGON_MAX_RUNS");
	return configured.is_valid_int() ? MAX(1, int(configured.to_int())) : DEFAULT_MAX_RUNS;
}

static int64_t _min_free_mb() {
	const String configured = OS::get_singleton()->get_environment("TARRAGON_MIN_FREE_MB");
	return configured.is_valid_int() ? configured.to_int() : MIN_FREE_MB;
}

static uint64_t _memory_wait_msec() {
	const String configured = OS::get_singleton()->get_environment("TARRAGON_MEMORY_WAIT_SEC");
	return configured.is_valid_int() ? uint64_t(MAX(int64_t(0), configured.to_int())) * 1000 : MEMORY_WAIT_MSEC;
}

// A process that cannot get memory crashes, and so may the others on the machine.
// p_starting others have yet to take their share, and so may runs that are live.
TarragonOwner::MemoryAnswer TarragonOwner::_memory_for_run(Run &r_run, int p_starting) {
	const int64_t floor = _min_free_mb();
	const int64_t given = r_run.spec.get("memory_mb", 0);
	r_run.reserved_mb = given > 0 ? given : TarragonMemory::known_mb(data_dir, _memory_key(r_run));
	r_run.needed_mb = MAX(floor, r_run.reserved_mb);
	if (floor <= 0) {
		return MEMORY_ENOUGH;
	}
	free_mb = TarragonSystem::free_memory_mb();
	free_physical_mb = TarragonSystem::free_physical_mb();

	int64_t starting_mb = 0; // What the ones that start may still take.
	int64_t reserved_mb = 0; // The same for the ones past their start.
	int64_t returned_mb = 0; // What comes back when the runs end. A host stays.
	int starting = 0;
	Vector<String> holders;
	for (const TarragonMemory::Entry &entry : TarragonMemory::get_entries()) {
		const int64_t open_mb = entry.get_open_mb(floor);
		if (entry.starting) {
			starting++;
			starting_mb += open_mb;
		} else {
			reserved_mb += open_mb;
		}
		if (!entry.host) {
			returned_mb += entry.used_mb;
		}
		holders.push_back(vformat("%s in %s (%d MB, %d of them in use)", entry.target, entry.project, MAX(entry.reserved_mb, entry.used_mb), entry.used_mb));
	}
	// Editor windows take a place as they start, and have no entry.
	starting_mb += int64_t(MAX(0, p_starting - starting)) * floor;

	const int64_t needed = r_run.needed_mb;
	if (free_mb >= 0 && free_mb - starting_mb - reserved_mb < needed) {
		r_run.memory_wait_text = _memory_text(r_run);
		if (!holders.is_empty()) {
			r_run.memory_wait_text += ". Other runs hold or expect memory: " + String(", ").join(holders);
		}
		if (free_mb + returned_mb < needed) {
			return MEMORY_SHORT;
		}
		if (free_mb >= needed && free_mb - reserved_mb >= needed) {
			return MEMORY_OTHERS_START;
		}
		return MEMORY_RESERVED;
	}
	if (p_starting > 0 && free_physical_mb >= 0 && free_physical_mb < MIN_FREE_PHYSICAL_MB) {
		return MEMORY_OTHERS_START;
	}
	return MEMORY_ENOUGH;
}

// The name a run's memory is recorded under.
String TarragonOwner::_memory_key(const Run &p_run) {
	if (p_run.kind == "host") {
		return "host:" + p_run.host_mode;
	}
	return p_run.gym.is_empty() ? p_run.target : p_run.gym;
}

String TarragonOwner::_memory_text(const Run &p_run) const {
	return vformat("%d MB of memory are free and this run needs %d%s", free_mb, p_run.needed_mb, p_run.reserved_mb > 0 && p_run.reserved_mb == p_run.needed_mb && !p_run.spec.has("memory_mb") ? String(", the most it used before") : String());
}

Dictionary TarragonOwner::_memory_status() {
	Array list;
	int64_t open_mb = 0;
	for (const TarragonMemory::Entry &entry : TarragonMemory::get_entries()) {
		Dictionary item;
		item["project"] = entry.project;
		item["target"] = entry.target;
		item["pid"] = entry.pid;
		item["reserved_mb"] = entry.reserved_mb;
		item["used_mb"] = entry.used_mb;
		if (entry.starting) {
			item["starting"] = true;
		}
		list.push_back(item);
		open_mb += entry.get_open_mb(_min_free_mb());
	}
	Dictionary result;
	result["free_mb"] = TarragonSystem::free_memory_mb();
	result["expected_mb"] = open_mb;
	result["runs"] = list;
	return result;
}

void TarragonOwner::_leave_start_place(Run &r_run) {
	TarragonStartPlaces::leave(r_run.start_place);
	r_run.start_place = -1;
	TarragonMemory::began(r_run.memory_slot);
}

String TarragonOwner::_client_name(const Dictionary &p_params, uint64_t p_client, bool p_mcp) {
	const String given = String(p_params.get("client", "")).strip_edges();
	if (!given.is_empty()) {
		return given;
	}
	// One "tarragon mcp" bridge is one connection for as long as its session lasts.
	return p_mcp ? "mcp:" + itos(p_client) : String("cli");
}

Array TarragonOwner::_log_tail(const String &p_path, int p_lines) {
	Array out;
	// The game may still hold its log open for writing. An editor process opens
	// files in a mode that refuses to share with a writer, so that is lifted here.
	const bool backup_save = FileAccess::is_backup_save_enabled();
	FileAccess::set_backup_save(false);
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	FileAccess::set_backup_save(backup_save);
	if (file.is_null()) {
		return out;
	}
	const uint64_t length = file->get_length();
	const uint64_t wanted = MIN(length, uint64_t(16 * 1024));
	file->seek(length - wanted);
	const Vector<uint8_t> bytes = file->get_buffer(wanted);
	const PackedStringArray lines = String::utf8((const char *)bytes.ptr(), bytes.size()).replace("\r", "").split("\n", false);
	for (int i = MAX(0, lines.size() - p_lines); i < lines.size(); i++) {
		out.push_back(lines[i]);
	}
	return out;
}

/* Targets and gyms */

void TarragonOwner::_find_gyms(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		if (p_dir->get_file_type(i) == SNAME("TarragonGym")) {
			r_paths.push_back(p_dir->get_file_path(i));
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_find_gyms(p_dir->get_subdir(i), r_paths);
	}
}

// A target is a scene, a script that extends SceneTree, a gym file, or a gym's id.
bool TarragonOwner::_resolve_run_target(const String &p_target, String &r_scene, String &r_gym, String &r_error) {
	const String extension = p_target.get_extension().to_lower();
	const bool is_path = p_target.begins_with("res://") || p_target.contains_char('/') || p_target.contains_char('\\') || extension == "tscn" || extension == "scn" || extension == "gd" || extension == "tres" || extension == "res";
	if (is_path) {
		const String path = _res_path(p_target);
		if (!FileAccess::exists(path)) {
			r_error = vformat("%s does not exist.", path);
			return false;
		}
		if (extension == "tres" || extension == "res") {
			r_gym = path;
		} else {
			r_scene = path;
		}
		return true;
	}

	Vector<String> gyms;
	_find_gyms(EditorFileSystem::get_singleton()->get_filesystem(), gyms);
	Vector<String> matches;
	PackedStringArray known;
	for (const String &path : gyms) {
		const String gym_id = path.get_file().get_basename();
		known.push_back(gym_id);
		if (gym_id == p_target) {
			matches.push_back(path);
		}
	}
	if (matches.size() == 1) {
		r_gym = matches[0];
		return true;
	}
	if (matches.is_empty()) {
		r_error = known.is_empty() ? vformat("\"%s\" is not a path, and the project has no gym files.", p_target) : vformat("No gym is called \"%s\". Gyms: %s.", p_target, String(", ").join(known));
	} else {
		r_error = vformat("More than one gym is called \"%s\": %s. Give the path.", p_target, String(", ").join(PackedStringArray(matches)));
	}
	return false;
}

Dictionary TarragonOwner::_op_gym_list() {
	Vector<String> paths;
	_find_gyms(EditorFileSystem::get_singleton()->get_filesystem(), paths);
	paths.sort();
	Array gyms;
	for (const String &path : paths) {
		Dictionary entry;
		entry["id"] = path.get_file().get_basename();
		entry["path"] = path;
		Ref<Resource> gym = ResourceLoader::load(path);
		if (gym.is_valid()) {
			entry["scene"] = gym->get("scene");
			entry["description"] = gym->get("description");
			entry["stop_after_frames"] = gym->get("stop_after_frames");
			entry["stop_when"] = gym->get("stop_when");
			entry["overrides"] = Dictionary(gym->get("overrides")).keys();
		} else {
			entry["error"] = "The file did not load.";
		}
		gyms.push_back(entry);
	}
	Dictionary result;
	result["ok"] = true;
	result["gyms"] = gyms;
	return result;
}

/* Starting */

TarragonOwner::Run *TarragonOwner::_create_run(const String &p_kind, const String &p_owner) {
	const String runs_dir = data_dir.path_join("runs");
	if (!old_runs_pruned) {
		// What an earlier owner process left. Its ids mean nothing to this one.
		old_runs_pruned = true;
		Ref<DirAccess> dir = DirAccess::open(runs_dir);
		if (dir.is_valid()) {
			for (const String &name : dir->get_directories()) {
				_remove_tree(runs_dir.path_join(name));
			}
		}
	}

	Run run;
	run.id = vformat("r%d-%s", next_run_number++, _random_hex(4));
	run.key = _random_hex(24);
	run.kind = p_kind;
	run.owner_name = p_owner;
	run.dir = runs_dir.path_join(run.id);
	run.queued_msec = _msec();
	run.last_used_msec = run.queued_msec;
	DirAccess::make_dir_recursive_absolute(run.dir);

	run.spec["id"] = run.id;
	run.spec["key"] = run.key;
	run.spec["kind"] = p_kind;
	run.spec["dir"] = run.dir;
	run.spec["port"] = server.get_port();
	run.spec["token"] = token;

	runs[run.id] = run;
	run_order.push_back(run.id);
	return runs.getptr(run.id);
}

bool TarragonOwner::_start_run(Run &r_run) {
	{
		Ref<FileAccess> file = FileAccess::open(r_run.dir.path_join("spec.json"), FileAccess::WRITE);
		if (file.is_null()) {
			return false;
		}
		file->store_string(JSON::stringify(r_run.spec, "\t"));
	}
	List<String> arguments;
	for (const String &argument : r_run.process_args) {
		arguments.push_back(argument);
	}
	ProcessID pid = 0;
	const Error err = OS::get_singleton()->create_process(OS::get_singleton()->get_executable_path(), arguments, &pid);
	if (err != OK) {
		return false;
	}
	r_run.pid = pid;
	TarragonMemory::started(r_run.memory_slot, pid);
	r_run.state = "running";
	r_run.started_msec = _msec();
	return true;
}

Dictionary TarragonOwner::_op_run(PendingSync &r_sync) {
	const Dictionary &params = r_sync.op_params;
	const String target = String(params.get("target", "")).strip_edges();
	if (target.is_empty()) {
		return _refusal("\"target\" is required: a scene, a script that extends SceneTree, a gym file or a gym's id.");
	}
	String scene;
	String gym_path;
	String error;
	if (!_resolve_run_target(target, scene, gym_path, error)) {
		return _refusal(error);
	}

	Ref<Resource> gym;
	if (!gym_path.is_empty()) {
		gym = ResourceLoader::load(gym_path);
		if (gym.is_null() || !gym->is_class("TarragonGym")) {
			return _refusal(vformat("%s is not a gym (a resource of class TarragonGym).", gym_path));
		}
		scene = _res_path(gym->get("scene"));
		if (scene.is_empty() || !FileAccess::exists(scene)) {
			return _refusal(vformat("The gym %s names the scene \"%s\", which does not exist.", gym_path, String(gym->get("scene"))));
		}
	}
	const bool script_mode = scene.get_extension().to_lower() == "gd";
	const bool detach = params.get("detach", false);
	const bool show = params.get("show", false);
	// A run that someone drives while it is live keeps the pace of a played game.
	// A run with an end is stepped as fast as the machine goes.
	const bool realtime = params.get("realtime", detach);

	// A value on the command line replaces the gym's.
	auto pick = [&](const String &p_param, const String &p_property, const Variant &p_default) -> Variant {
		if (params.has(p_param)) {
			return params[p_param];
		}
		return gym.is_valid() ? gym->get(p_property) : p_default;
	};

	const int ticks_per_second = MAX(1, int(GLOBAL_GET("physics/common/physics_ticks_per_second")));
	const int fps = MAX(1, int(params.get("fps", ticks_per_second)));

	Array films;
	Dictionary recording;
	if (!_films_from_params(params, gym, films, error) || !_recording_from_params(params, recording, error)) {
		return _refusal(error);
	}
	const String play_script = String(pick("play", "play", "")).is_empty() ? String() : _res_path(pick("play", "play", ""));
	if (!play_script.is_empty() && !FileAccess::exists(play_script)) {
		return _refusal(vformat("%s does not exist.", play_script));
	}

	int64_t stop_frames = int64_t(pick("frames", "stop_after_frames", 0));
	if (!recording.is_empty() && !params.has("frames")) {
		stop_frames = int64_t(recording.get("ticks", 0));
	}
	if (params.has("seconds")) {
		stop_frames = int64_t(Math::round(double(params["seconds"]) * ticks_per_second));
	}
	const String stop_when = pick("until", "stop_when", "");
	bool default_stop = false;
	if (stop_frames <= 0 && stop_when.is_empty() && !script_mode && !detach && play_script.is_empty()) {
		// A look at a scene with nothing said about how long: one second of it,
		// or as much as the films need.
		stop_frames = ticks_per_second;
		for (const Variant &film : films) {
			stop_frames = MAX(stop_frames, int64_t(Dictionary(film).get("to", 0)));
		}
		default_stop = true;
	}
	double timeout = double(pick("timeout", "timeout", 0.0));
	if (timeout <= 0.0) {
		timeout = detach ? 600.0 : 120.0;
	}
	timeout = CLAMP(timeout, 1.0, 3600.0);

	Array capture_at;
	for (const Variant &tick : Array(pick("capture", "capture_at", Array()))) {
		capture_at.push_back(int64_t(tick));
	}
	Dictionary set_text;
	const Dictionary set_given = params.get("set", Dictionary());
	for (const KeyValue<Variant, Variant> &E : set_given) {
		set_text[String(E.key)] = _value_text(E.value);
	}

	// Leaks: how often to play the scene, or the ticks to compare.
	int64_t leak_passes = 0;
	const Variant leaks_given = params.get("leaks", false);
	if (leaks_given.get_type() == Variant::BOOL) {
		leak_passes = bool(leaks_given) ? 3 : 0;
	} else {
		leak_passes = int64_t(leaks_given);
	}
	if (params.has("leak_passes")) {
		leak_passes = int64_t(params["leak_passes"]);
	}
	Array leak_marks;
	for (const Variant &tick : Array(params.get("leak_marks", Array()))) {
		leak_marks.push_back(int64_t(tick));
	}
	leak_marks.sort();
	if (leak_passes != 0 || !leak_marks.is_empty()) {
		const bool replays = !recording.is_empty() || params.has("record");
		if (leak_passes != 0 && !leak_marks.is_empty()) {
			return _refusal("\"leaks\" plays the scene several times, and \"leak_marks\" compares two ticks of one play. Give one of them.");
		}
		if (leak_passes != 0 && (leak_passes < 3 || leak_passes > 50)) {
			return _refusal("\"leak_passes\" is 3 to 50. The first pass fills caches, and a leak has to show in at least two more.");
		}
		if (leak_passes != 0 && script_mode) {
			return _refusal("Leaks are found by playing a scene several times, and a script runs once. Compare two of its ticks with \"leak_marks\".");
		}
		if (leak_passes != 0 && (replays || !films.is_empty())) {
			return _refusal("A run that looks for leaks plays the scene several times, so it cannot film, record or replay.");
		}
		if (!leak_marks.is_empty() && (leak_marks.size() < 2 || leak_marks[0] == leak_marks[1])) {
			return _refusal("\"leak_marks\" needs at least two different ticks.");
		}
		if (default_stop && !leak_marks.is_empty()) {
			stop_frames = MAX(stop_frames, int64_t(leak_marks[leak_marks.size() - 1]) + 1);
		}
	}

	Run *run = _create_run("run", _client_name(params, r_sync.client, r_sync.mcp));
	run->target = scene;
	run->gym = gym_path;
	run->timeout_sec = timeout;

	Dictionary &spec = run->spec;
	spec["target"] = scene;
	spec["script_mode"] = script_mode;
	spec["gym"] = gym_path;
	spec["set"] = set_text;
	spec["seed"] = int64_t(recording.is_empty() || params.has("seed") ? pick("seed", "seed", -1) : recording.get("seed", -1));
	spec["fps"] = fps;
	spec["start_when"] = pick("start_when", "start_when", "");
	spec["stop_when"] = stop_when;
	spec["stop_frames"] = stop_frames;
	spec["timeout"] = timeout;
	spec["capture_at"] = capture_at;
	spec["capture_every"] = int64_t(pick("capture_every", "capture_every", 0));
	spec["capture_end"] = bool(pick("capture_end", "capture_at_end", true));
	// Reports and expectations given with the command are added to the gym's.
	auto merged = [&](const String &p_name) -> Dictionary {
		Dictionary out = gym.is_valid() ? Dictionary(gym->get(p_name)).duplicate() : Dictionary();
		const Dictionary given = params.get(p_name, Dictionary());
		for (const KeyValue<Variant, Variant> &E : given) {
			out[E.key] = E.value;
		}
		return out;
	};
	spec["report"] = merged("report");
	spec["expect"] = merged("expect");
	spec["timeline"] = recording.is_empty() ? pick("input", "timeline", Array()) : recording.get("events", Array());
	spec["films"] = films;
	if (params.has("memory_mb")) {
		spec["memory_mb"] = MAX(int64_t(0), int64_t(params["memory_mb"]));
	}
	spec["draw"] = params.get("draw", "all");
	spec["play"] = play_script;
	if (params.has("record")) {
		spec["record"] = _os_path(params["record"]);
	}
	if (leak_passes > 0) {
		spec["leaks"] = leak_passes;
	}
	if (!leak_marks.is_empty()) {
		spec["leak_marks"] = leak_marks;
	}
	spec["checkpoints"] = params.get("checkpoints", Array());
	spec["checkpoint_every"] = int64_t(params.get("checkpoint_every", 30));
	if (recording.has("checkpoints")) {
		// The expressions that were recorded are read again on the same ticks.
		const Dictionary recorded = recording["checkpoints"];
		if (!recorded.is_empty()) {
			spec["checkpoints"] = Dictionary(recorded.get_value_at_index(0)).keys();
			spec["checkpoint_every"] = int64_t(recording.get("checkpoint_every", 30));
			spec["replay_values"] = recorded;
		}
	}
	if (default_stop) {
		spec["default_stop"] = true;
	}

	Vector<String> &args = run->process_args;
	args.push_back("--path");
	args.push_back(root_dir);
	args.push_back("--tarragon-run");
	args.push_back(run->dir.path_join("spec.json"));
	args.push_back("--log-file");
	args.push_back(run->dir.path_join("log.txt"));
	const Variant as_exported = params.get("as_exported", false);
	if (as_exported.get_type() == Variant::STRING || bool(as_exported)) {
		Dictionary info;
		const Vector<String> needed = { scene, gym_path, play_script };
		if (!_list_exported_files(run->dir, as_exported.get_type() == Variant::STRING ? String(as_exported) : String(), needed, info, error)) {
			_end_run(*run, "stopped");
			return _refusal(error);
		}
		args.push_back("--tarragon-as-exported");
		args.push_back(run->dir);
		spec["as_exported"] = info;
	}
	if (!bool(params.get("real_user_dir", false))) {
		const String user_dir = run->dir.path_join("user");
		DirAccess::make_dir_recursive_absolute(user_dir);
		args.push_back("--tarragon-user-dir");
		args.push_back(user_dir);
		args.push_back("--tarragon-shader-cache");
		args.push_back(data_dir);
	}
	if (!show) {
		args.push_back("--tarragon-hidden");
		args.push_back(realtime ? "--max-fps" : "--fixed-fps");
		args.push_back(itos(fps));
		args.push_back("--disable-vsync");
	}
	spec["realtime"] = realtime || show;
	const Variant resolution = recording.has("resolution") && !params.has("resolution") ? recording["resolution"] : pick("resolution", "resolution", Variant());
	Vector2i size;
	if (resolution.get_type() == Variant::VECTOR2I) {
		size = resolution;
	} else if (resolution.get_type() == Variant::ARRAY && Array(resolution).size() == 2) {
		size = Vector2i(int(Array(resolution)[0]), int(Array(resolution)[1]));
	} else if (resolution.get_type() == Variant::STRING) {
		const PackedStringArray parts = String(resolution).to_lower().split("x");
		if (parts.size() == 2) {
			size = Vector2i(parts[0].to_int(), parts[1].to_int());
		}
	}
	if (size.x > 0 && size.y > 0) {
		args.push_back("--resolution");
		args.push_back(vformat("%dx%d", size.x, size.y));
	}
	args.push_back(script_mode ? "--script" : "--scene");
	args.push_back(scene);
	PackedStringArray user_args;
	const Variant given_args = pick("args", "args", PackedStringArray());
	for (const Variant &argument : Array(given_args)) {
		user_args.push_back(String(argument));
	}
	if (!user_args.is_empty()) {
		args.push_back("--");
		for (const String &argument : user_args) {
			args.push_back(argument);
		}
	}

	if (detach) {
		Dictionary result = _run_summary(*run);
		result["ok"] = true;
		return result;
	}
	RunWaiter waiter;
	waiter.client = r_sync.client;
	waiter.id = r_sync.id;
	waiter.run = run->id;
	if (params.has("wait_ms")) {
		waiter.deadline_msec = _msec() + uint64_t(MAX(int64_t(0), int64_t(params["wait_ms"])));
	}
	run_waiters.push_back(waiter);
	r_sync.op_async = true;
	return Dictionary();
}

/* Ending */

static bool _seeks_leaks(const Dictionary &p_spec) {
	return p_spec.has("leaks") || p_spec.has("leak_marks");
}

void TarragonOwner::_end_run(Run &r_run, const String &p_fallback_reason) {
	_leave_start_place(r_run);
	TarragonMemory::release(r_run.memory_slot);
	r_run.memory_slot = -1;
	if (r_run.first_poll_msec > 0 || FileAccess::exists(r_run.dir.path_join("began"))) {
		TarragonMemory::note(data_dir, _memory_key(r_run), r_run.peak_mb);
	}
	const uint64_t now = _msec();
	Dictionary result = _read_json(r_run.dir.path_join("result.json"));
	const bool wrote_result = !result.is_empty();
	if (!wrote_result) {
		result["reason"] = p_fallback_reason;
		result["errors"] = Array();
		result["error_count"] = 0;
		result["captures"] = Array();
		result["failed"] = Array();
	} else if (r_run.timed_out) {
		result["reason"] = "timeout";
	}

	const String reason = result["reason"];
	const int exit_code = int(result.get("exit_code", r_run.kind == "run" && !wrote_result ? 1 : 0));
	const bool ended_well = reason == "frames" || reason == "until" || reason == "stopped" || reason == "played" || (reason == "quit" && exit_code == 0);
	result["ok"] = ended_well && int(result.get("error_count", 0)) == 0 && Array(result.get("failed", Array())).is_empty();
	result["id"] = r_run.id;
	result["kind"] = r_run.kind;
	result["state"] = "done";
	result["target"] = r_run.target;
	if (!r_run.gym.is_empty()) {
		result["gym"] = r_run.gym;
	}
	result["owner"] = r_run.owner_name;
	result["dir"] = r_run.dir;
	result["log"] = r_run.dir.path_join("log.txt");
	result["log_tail"] = _log_tail(r_run.dir.path_join("log.txt"), ended_well ? 8 : 40);
	result["wall_seconds"] = double(now - (r_run.started_msec ? r_run.started_msec : now)) / 1000.0;
	if (r_run.peak_mb > 0) {
		result["peak_memory_mb"] = r_run.peak_mb;
	}
	if (r_run.memory_waited_msec > 1000) {
		result["waited_for_memory_seconds"] = double(r_run.memory_waited_msec) / 1000.0;
		result["waited_for"] = r_run.memory_wait_text;
	}
	if (r_run.restarted) {
		const bool logged = FileAccess::exists(r_run.dir.path_join("log.first.txt"));
		result["restarted"] = String("The first process ended before the game began, so the run was started again.") + (logged ? " Its log is log.first.txt." : "");
	}
	if (r_run.spec.has("as_exported")) {
		result["as_exported"] = r_run.spec["as_exported"];
	}
	if (r_run.spec.has("default_stop")) {
		result["note"] = "No --frames, --seconds or --until was given, so the run stopped after one second of game time.";
	}
	const String current = FileAccess::get_file_as_string(r_run.dir.path_join("current.txt"));
	if (!current.is_empty()) {
		result["current"] = current;
	}

	if (_seeks_leaks(r_run.spec) && result.has("leaks")) {
		Dictionary leaks = result["leaks"];
		const Dictionary left = _read_json(r_run.dir.path_join("left_at_exit.json"));
		if (!left.is_empty()) {
			leaks["left_at_exit"] = left;
		}
	}

	r_run.result = result;
	r_run.state = "done";
	r_run.ended_msec = now;
	r_run.commands = Array();
}

uint64_t TarragonOwner::_queue_run_command(Run &r_run, Dictionary p_command) {
	const uint64_t command = r_run.next_command++;
	p_command["id"] = int64_t(command);
	r_run.commands.push_back(p_command);
	return command;
}

Dictionary TarragonOwner::_run_summary(const Run &p_run) const {
	Dictionary summary;
	summary["id"] = p_run.id;
	summary["kind"] = p_run.kind;
	summary["state"] = p_run.state;
	summary["owner"] = p_run.owner_name;
	summary["target"] = p_run.target;
	if (!p_run.gym.is_empty()) {
		summary["gym"] = p_run.gym;
	}
	summary["dir"] = p_run.dir;
	if (p_run.state == "running") {
		summary["pid"] = p_run.pid;
		summary["tick"] = p_run.tick;
		summary["connected"] = p_run.connected;
		summary["errors"] = p_run.game_errors;
		summary["seconds"] = double(_msec() - p_run.started_msec) / 1000.0;
	} else if (p_run.state == "queued") {
		summary["waiting_for"] = p_run.waits_for_turn ? String("its turn: other runs are starting, in this project or another") : (p_run.memory_held_msec ? "memory: " + p_run.memory_wait_text : String("its turn: other runs are live"));
	} else if (p_run.state == "done") {
		summary["reason"] = p_run.result.get("reason", "");
		summary["ok"] = p_run.result.get("ok", false);
	}
	return summary;
}

void TarragonOwner::_stop_all_runs() {
	for (const Pair<int64_t, uint64_t> &E : leaving) {
		OS::get_singleton()->kill(E.first);
	}
	leaving.clear();
	for (KeyValue<String, Run> &E : runs) {
		if (E.value.state == "running") {
			OS::get_singleton()->kill(E.value.pid);
			E.value.state = "done";
		}
	}
	for (const RunWaiter &waiter : run_waiters) {
		server.reply_error(waiter.client, waiter.id, TarragonServer::RPC_REFUSED, "The owner is shutting down, and its runs end with it.", TarragonServer::EXIT_UNAVAILABLE);
	}
	run_waiters.clear();
	for (const TestRequest &request : test_requests) {
		server.reply_error(request.client, request.id, TarragonServer::RPC_REFUSED, "The owner is shutting down.", TarragonServer::EXIT_UNAVAILABLE);
	}
	test_requests.clear();
}

/* Requests about a run */

void TarragonOwner::_run_poll(const TarragonServer::Request &p_request) {
	Run *run = runs.getptr(String(p_request.params.get("run", "")));
	if (!run || run->key != String(p_request.params.get("key", "")) || run->state != "running") {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, "This owner has no such run.", TarragonServer::EXIT_USAGE);
		return;
	}
	const uint64_t now = _msec();
	run->connected = true;
	if (run->first_poll_msec == 0) {
		run->first_poll_msec = now;
	}
	run->last_poll_msec = now;
	run->tick = int64_t(p_request.params.get("tick", 0));
	run->game_state = p_request.params.get("state", "");
	run->game_errors = int(p_request.params.get("errors", 0));

	for (const Variant &item : Array(p_request.params.get("reports", Array()))) {
		if (item.get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary report = item;
		const uint64_t command = uint64_t(int64_t(report.get("id", 0)));
		report.erase("id");
		if (run->busy_command == command) {
			run->busy_command = 0;
			run->last_used_msec = now;
		}
		for (int i = 0; i < run_waiters.size(); i++) {
			const RunWaiter &waiter = run_waiters[i];
			if (waiter.run != run->id || waiter.command != command) {
				continue;
			}
			if (waiter.extra.has("test")) {
				// Files that could not be handed to the host count as failures too.
				const Array before = waiter.extra.get("failures", Array());
				Array failures = before.duplicate();
				failures.append_array(Array(report.get("failures", Array())));
				report["failures"] = failures;
				report["failed"] = int(report.get("failed", 0)) + before.size();
				report["files"] = int(report.get("files", 0)) + before.size();
				report["ok"] = bool(report.get("ok", false)) && before.is_empty();
				report["host"] = waiter.extra["host"];
				report["wall_seconds"] = double(now - uint64_t(int64_t(waiter.extra["started_msec"]))) / 1000.0;
			}
			if (waiter.extra.has("render")) {
				report["host"] = waiter.extra["host"];
				report["wall_seconds"] = double(now - uint64_t(int64_t(waiter.extra["started_msec"]))) / 1000.0;
			}
			report["run"] = run->id;
			server.reply(waiter.client, waiter.id, report, bool(report.get("ok", false)) ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
			run_waiters.remove_at(i);
			break;
		}
	}

	Dictionary result;
	result["commands"] = run->commands;
	run->commands = Array();
	server.reply_plain(p_request.client, p_request.id, result);
}

void TarragonOwner::_run_command(const TarragonServer::Request &p_request) {
	const String &method = p_request.method;
	const Dictionary &params = p_request.params;
	if (method == "run.poll") {
		_run_poll(p_request);
		return;
	}
	if (method == "run.list") {
		Array list;
		for (const String &run_id : run_order) {
			const Run *run = runs.getptr(run_id);
			if (run && (run->state != "done" || bool(params.get("all", false)))) {
				list.push_back(_run_summary(*run));
			}
		}
		Dictionary result;
		result["runs"] = list;
		result["limit"] = _max_runs();
		server.reply(p_request.client, p_request.id, result);
		return;
	}

	_flush_reloads();
	const String run_id = params.get("id", "");
	Run *run = runs.getptr(run_id);
	if (!run) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, run_id.is_empty() ? String("\"id\" is required: the id of a run, as \"tarragon run\" or \"tarragon run list\" gave it.") : vformat("There is no run \"%s\". \"tarragon run list --all\" shows the runs this owner knows.", run_id), TarragonServer::EXIT_USAGE);
		return;
	}
	const uint64_t now = _msec();

	if (method == "run.status") {
		Dictionary result = run->state == "done" ? run->result.duplicate() : _run_summary(*run);
		server.reply(p_request.client, p_request.id, result);
		return;
	}
	if (method == "run.wait") {
		if (run->state == "done") {
			server.reply(p_request.client, p_request.id, run->result, bool(run->result.get("ok", false)) ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
			return;
		}
		RunWaiter waiter;
		waiter.client = p_request.client;
		waiter.id = p_request.id;
		waiter.run = run->id;
		if (params.has("wait_ms")) {
			waiter.deadline_msec = now + uint64_t(MAX(int64_t(0), int64_t(params["wait_ms"])));
		}
		run_waiters.push_back(waiter);
		return;
	}

	// From here on the request changes the run.
	const bool changes = method == "run.stop" || method == "run.input" || method == "run.restart" || method == "run.play";
	const String caller = _client_name(params, p_request.client, p_request.mcp);
	if (changes && caller != run->owner_name && !bool(params.get("force", false))) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, vformat("Run %s belongs to \"%s\" and this request comes from \"%s\". Pass --force to act on it anyway.", run->id, run->owner_name, caller), TarragonServer::EXIT_PROJECT_ERRORS);
		return;
	}

	if (method == "run.stop") {
		if (run->state == "queued") {
			_end_run(*run, "stopped");
		} else if (run->state == "running" && !run->stop_requested) {
			run->stop_requested = true;
			run->kill_at_msec = now + (run->connected ? STOP_GRACE_MSEC : 0);
			Dictionary command;
			command["name"] = "stop";
			_queue_run_command(*run, command);
		}
		if (run->state == "done") {
			server.reply(p_request.client, p_request.id, run->result);
			return;
		}
		RunWaiter waiter;
		waiter.client = p_request.client;
		waiter.id = p_request.id;
		waiter.run = run->id;
		waiter.extra["stop"] = true;
		run_waiters.push_back(waiter);
		return;
	}

	if (run->state != "running") {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("Run %s is %s.", run->id, run->state == "done" ? String("over") : String("waiting to start")), TarragonServer::EXIT_PROJECT_ERRORS);
		return;
	}

	Dictionary command;
	if (method == "run.capture") {
		command["name"] = "capture";
		command["label"] = params.get("name", "");
	} else if (method == "run.eval") {
		command["name"] = "eval";
		command["expression"] = params.get("expression", "");
	} else if (method == "run.input") {
		command["name"] = "input";
		command["events"] = params.get("events", Array());
	} else if (method == "run.restart") {
		command["name"] = "restart";
	} else if (method == "run.leaks") {
		command["name"] = "leaks";
		command["reset"] = params.get("reset", false);
	} else if (method == "run.play") {
		command["name"] = "verb";
		command["verb"] = params.get("verb", "");
		command["args"] = params.get("args", Variant());
	} else {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_METHOD_NOT_FOUND, vformat("Unknown method \"%s\". For a run: run.list, run.status, run.wait, run.stop, run.capture, run.eval, run.input, run.play, run.restart, run.leaks.", method), TarragonServer::EXIT_USAGE);
		return;
	}
	RunWaiter waiter;
	waiter.client = p_request.client;
	waiter.id = p_request.id;
	waiter.run = run->id;
	waiter.command = _queue_run_command(*run, command);
	waiter.deadline_msec = now + (method == "run.play" ? uint64_t(CLAMP(double(params.get("timeout", 60.0)), 1.0, 3600.0) * 1000.0) : COMMAND_TIMEOUT_MSEC);
	run_waiters.push_back(waiter);
}

/* Tests */

TarragonOwner::Run *TarragonOwner::_host_for(const String &p_mode, bool p_fresh, bool &r_started) {
	r_started = false;
	for (const String &run_id : run_order) {
		Run *run = runs.getptr(run_id);
		if (!run || run->kind != "host" || run->host_mode != p_mode || run->state == "done") {
			continue;
		}
		const bool replace = (p_fresh || bool(run->spec.get("stale", false))) && run->busy_command == 0;
		if (!replace) {
			return run;
		}
		if (run->state == "running") {
			OS::get_singleton()->kill(run->pid);
		}
		_end_run(*run, "stopped");
	}

	const String host_scene_path = ProjectSettings::get_singleton()->globalize_path(HOST_SCENE);
	if (!FileAccess::exists(host_scene_path)) {
		Ref<FileAccess> file = FileAccess::open(host_scene_path, FileAccess::WRITE);
		if (file.is_valid()) {
			file->store_string("[gd_scene format=3]\n\n[node name=\"TarragonTestHost\" type=\"Node\"]\n");
		}
	}

	Run *run = _create_run("host", "tarragon");
	run->target = HOST_SCENE;
	run->host_mode = p_mode;
	run->timeout_sec = 0.0;
	const int ticks_per_second = MAX(1, int(GLOBAL_GET("physics/common/physics_ticks_per_second")));
	run->spec["target"] = HOST_SCENE;
	run->spec["fps"] = ticks_per_second;
	run->spec["timeout"] = 0.0;

	const String user_dir = run->dir.path_join("user");
	DirAccess::make_dir_recursive_absolute(user_dir);
	Vector<String> &args = run->process_args;
	args.push_back("--path");
	args.push_back(root_dir);
	args.push_back("--tarragon-run");
	args.push_back(run->dir.path_join("spec.json"));
	args.push_back("--log-file");
	args.push_back(run->dir.path_join("log.txt"));
	args.push_back("--tarragon-user-dir");
	args.push_back(user_dir);
	args.push_back("--tarragon-shader-cache");
	args.push_back(data_dir);
	args.push_back("--fixed-fps");
	args.push_back(itos(ticks_per_second));
	if (p_mode == "preview") {
		// Its own window is never looked at.
		args.push_back("--resolution");
		args.push_back("64x64");
	}
	if (p_mode == "render" || p_mode == "preview") {
		args.push_back("--tarragon-hidden");
		args.push_back("--disable-vsync");
	} else {
		args.push_back("--headless");
	}
	args.push_back("--scene");
	args.push_back(HOST_SCENE);

	r_started = true; // It waits in the queue for the next tick, as a run does.
	return run;
}

Dictionary TarragonOwner::_op_test(PendingSync &r_sync) {
	const Dictionary &params = r_sync.op_params;

	PackedStringArray roots;
	for (const Variant &path : Array(params.get("paths", Array()))) {
		roots.push_back(_res_path(path));
	}
	if (roots.is_empty()) {
		roots.push_back(DirAccess::exists("res://tests") ? "res://tests" : "res://");
	}

	Vector<String> files;
	for (const String &root : roots) {
		if (FileAccess::exists(root)) {
			if (!files.has(root)) {
				files.push_back(root);
			}
			continue;
		}
		if (!DirAccess::exists(root)) {
			return _refusal(vformat("%s does not exist.", root));
		}
		Vector<String> found;
		Vector<String> folders;
		_list_folder(root, found, folders);
		for (const String &path : found) {
			// In a folder, a test file is one that is named like one.
			const String name = path.get_file().get_basename();
			const bool named_test = name.begins_with("test_") || name.ends_with("_test") || name.ends_with("_tests") || name.ends_with("_cases") || name.ends_with("Test");
			if (path.get_extension() != "gd" || !named_test || path.contains("/.") || path.contains("/addons/")) {
				continue;
			}
			if (!files.has(path)) {
				files.push_back(path);
			}
		}
	}
	files.sort();
	if (files.is_empty()) {
		return _refusal(vformat("No test files under %s. In a folder, a test file is a .gd file named test_*, *_test, *_cases or *Test.", String(", ").join(roots)));
	}

	TestRequest request;
	request.client = r_sync.client;
	request.id = r_sync.id;
	request.host_mode = bool(params.get("render", false)) ? "render" : "headless";
	request.params = params.duplicate();
	request.started_msec = _msec();
	request.deadline_msec = request.started_msec + uint64_t(CLAMP(double(params.get("timeout", 300.0)), 1.0, 3600.0) * 1000.0);
	for (const String &path : files) {
		// A script with errors is not reloaded into the host, which would then
		// run the code it had before. It fails here with the reason.
		const Vector<Diagnostic> *found_errors = script_errors.getptr(path);
		if (found_errors && !found_errors->is_empty()) {
			const Diagnostic &first = (*found_errors)[0];
			Dictionary failure;
			failure["file"] = path;
			failure["case"] = "";
			failure["message"] = first.message;
			failure["at"] = vformat("%s:%d", path, first.line);
			failure["errors"] = Array();
			request.failures.push_back(failure);
		} else {
			request.files.push_back(path);
		}
	}
	test_requests.push_back(request);
	r_sync.op_async = true;
	return Dictionary();
}

void TarragonOwner::_process_test_requests(uint64_t p_now) {
	HashSet<String> modes_served;
	for (int i = 0; i < test_requests.size(); i++) {
		TestRequest &request = test_requests.write[i];
		if (modes_served.has(request.host_mode)) {
			continue; // One at a time for each host, in the order they came.
		}
		modes_served.insert(request.host_mode);

		const bool draws = !request.preview.is_empty();
		if (request.files.is_empty() && !draws) {
			Dictionary result;
			result["ok"] = false;
			result["files"] = request.failures.size();
			result["cases"] = 0;
			result["passed"] = 0;
			result["failed"] = request.failures.size();
			result["failures"] = request.failures;
			result["suites"] = Array();
			result["skipped"] = Array();
			server.reply(request.client, request.id, result, TarragonServer::EXIT_PROJECT_ERRORS);
			test_requests.remove_at(i--);
			continue;
		}

		bool started = false;
		const bool fresh = request.params.get("fresh", false);
		request.params.erase("fresh");
		// One that ended before it was ready would end the same way again.
		Run *host = runs.getptr(request.host_id);
		if (!host || host->state != "done" || host->game_state == "ready" || String(host->result.get("reason", "")) == "stopped") {
			host = _host_for(request.host_mode, fresh, started);
		}
		request.host_id = host->id;
		request.started_host = request.started_host || started;

		if (host->state == "done" || p_now > request.deadline_msec) {
			const String what = draws ? "preview process" : "test host";
			Dictionary result = host->state == "done" ? host->result.duplicate() : Dictionary();
			result["ok"] = false;
			if (!result.has("message")) {
				result["message"] = host->state == "done" ? vformat("The %s ended while it was starting. Its log tail is in log_tail.", what) : (host->state == "queued" ? vformat("The %s was not started in time: %s.", what, _memory_text(*host)) : vformat("The %s did not become ready in time.", what));
			}
			if (host->state != "done") {
				if (host->state == "running") {
					OS::get_singleton()->kill(host->pid);
				}
				_end_run(*host, "timeout");
				result["log_tail"] = host->result.get("log_tail", Array());
			}
			server.reply(request.client, request.id, result, TarragonServer::EXIT_PROJECT_ERRORS);
			test_requests.remove_at(i--);
			continue;
		}
		if (!host->connected || host->game_state != "ready" || host->busy_command != 0) {
			continue;
		}

		Dictionary command;
		command["name"] = "test";
		command["files"] = request.files;
		command["case"] = request.params.get("case", "");
		command["case_timeout"] = request.params.get("case_timeout", 10.0);
		if (draws) {
			command = request.preview;
		}

		Dictionary host_info;
		host_info["id"] = host->id;
		host_info["pid"] = host->pid;
		host_info["mode"] = host->host_mode;
		host_info["started"] = request.started_host;
		host_info["age_seconds"] = double(p_now - host->started_msec) / 1000.0;

		RunWaiter waiter;
		waiter.client = request.client;
		waiter.id = request.id;
		waiter.run = host->id;
		waiter.command = _queue_run_command(*host, command);
		waiter.deadline_msec = request.deadline_msec;
		waiter.extra[draws ? "render" : "test"] = true;
		waiter.extra["failures"] = request.failures;
		waiter.extra["host"] = host_info;
		waiter.extra["started_msec"] = int64_t(request.started_msec);
		host->busy_command = waiter.command;
		host->last_used_msec = p_now;
		run_waiters.push_back(waiter);
		test_requests.remove_at(i--);
	}
}

/* Each frame, and after each scan */

void TarragonOwner::_after_scan_stage4() {
	const HashMap<StringName, ProjectSettings::AutoloadInfo> &autoloads = ProjectSettings::get_singleton()->get_autoload_list();
	for (const String &path : inflight_paths) {
		if (path == "res://project.godot") {
			hosts_stale = true;
			continue;
		}
		if (!FileAccess::exists(path) || path.ends_with(".import") || path.ends_with(".uid")) {
			continue;
		}
		if (_language_for(path)) {
			reload_scripts.insert(path);
		} else {
			reload_resources.insert(path);
		}
		for (const KeyValue<StringName, ProjectSettings::AutoloadInfo> &E : autoloads) {
			if (E.value.path == path) {
				hosts_stale = true;
			}
		}
	}
}

// Changed files go to the live processes once the scan is over and the scripts
// have been checked. This runs before a sync is answered and before a command
// for a run is queued, so a command sent after a sync finds the new code.
void TarragonOwner::_flush_reloads() {
	if (reload_scripts.is_empty() && reload_resources.is_empty() && !hosts_stale) {
		return;
	}
	if (!validate_queue.is_empty() || scan_in_flight || EditorFileSystem::get_singleton()->is_scanning() || EditorFileSystem::get_singleton()->is_importing()) {
		return;
	}
	{
		Array scripts;
		for (const String &path : reload_scripts) {
			const Vector<Diagnostic> *found_errors = script_errors.getptr(path);
			if (!found_errors || found_errors->is_empty()) {
				scripts.push_back(path);
			}
		}
		Array resources;
		for (const String &path : reload_resources) {
			resources.push_back(path);
		}
		for (KeyValue<String, Run> &E : runs) {
			Run &run = E.value;
			if (run.state != "running") {
				continue;
			}
			if (run.kind == "host" && hosts_stale) {
				run.spec["stale"] = true; // Replaced before its next test.
			}
			if (!scripts.is_empty() || !resources.is_empty()) {
				Dictionary command;
				command["name"] = "reload";
				command["scripts"] = scripts;
				command["resources"] = resources;
				_queue_run_command(run, command);
			}
		}
		reload_scripts.clear();
		reload_resources.clear();
		hosts_stale = false;
	}
}

void TarragonOwner::_process_runs() {
	_flush_reloads();
	const uint64_t now = _msec();
	if (now - last_runs_tick_msec < RUNS_TICK_MSEC) {
		return;
	}
	last_runs_tick_msec = now;

	int running = 0;
	for (const KeyValue<String, Run> &E : runs) {
		if (E.value.kind == "run" && E.value.state == "running") {
			running++;
		}
	}
	const int limit = _max_runs();
	int done = 0;
	for (const String &run_id : run_order) {
		Run &run = runs[run_id];
		if (run.state == "queued") {
			const bool host = run.kind == "host";
			if (!host && running >= limit) {
				run.waits_for_turn = false;
				continue;
			}
			// As many may start at once as there is memory for, in all projects together.
			run.waits_for_turn = true;
			if (!TarragonStartPlaces::open()) {
				continue;
			}
			const int starting = TarragonStartPlaces::taken();
			const MemoryAnswer memory = _memory_for_run(run, starting);
			run.waits_for_turn = memory == MEMORY_OTHERS_START || (memory == MEMORY_ENOUGH && starting >= TarragonStartPlaces::COUNT);
			if (memory == MEMORY_ENOUGH && !run.waits_for_turn) {
				run.start_place = TarragonStartPlaces::take();
				run.place_until_msec = now + PLACE_MSEC;
				run.memory_slot = TarragonMemory::reserve(run.reserved_mb, host, _memory_key(run), root_dir.get_file());
			}
			TarragonStartPlaces::close();
			if (run.waits_for_turn) {
				continue;
			}
			if (memory != MEMORY_ENOUGH) {
				if (run.memory_held_msec == 0) {
					run.memory_held_msec = now;
				}
				run.memory_waited_msec = now - run.memory_held_msec;
				if (memory == MEMORY_RESERVED) {
					run.memory_wait_msec = 0; // It comes back when those runs end, and they have time limits.
				} else if (run.memory_wait_msec == 0) {
					run.memory_wait_msec = now;
				}
				if (run.memory_wait_msec > 0 && now - run.memory_wait_msec >= _memory_wait_msec()) {
					_end_run(run, "no_memory");
					run.result["message"] = vformat("Not started: %s. It waited %d s. The largest processes are listed.%s", _memory_text(run), run.memory_waited_msec / 1000, run.kind == "run" && run.reserved_mb > _min_free_mb() ? String(" --memory MB starts it with less.") : String());
					run.result["largest_processes"] = TarragonSystem::largest_processes(5);
				}
				continue;
			}
			run.memory_wait_msec = 0;
			running += host ? 0 : 1;
			run.memory_held_msec = 0;
			if (!_start_run(run)) {
				_end_run(run, "failed_to_start");
			}
		} else if (run.state == "running") {
			int64_t used_mb = 0;
			int64_t peak_mb = 0;
			if (TarragonSystem::process_memory(run.pid, used_mb, peak_mb)) {
				run.peak_mb = MAX(run.peak_mb, peak_mb);
			}
			if (run.place_until_msec > 0 && (now >= run.place_until_msec || FileAccess::exists(run.dir.path_join("began")))) {
				_leave_start_place(run);
				run.place_until_msec = 0;
			}
			if (FileAccess::exists(run.dir.path_join("result.json"))) {
				// The file is complete once it has its name, but a virus scanner can
				// hold it for a moment. A result that cannot be read is no success.
				if (run.result_seen_msec == 0) {
					run.result_seen_msec = now;
				}
				if (now - run.result_seen_msec < RESULT_READ_MSEC && _read_json(run.dir.path_join("result.json")).is_empty()) {
					continue;
				}
				if (_seeks_leaks(run.spec) && now - run.result_seen_msec < LEAVE_MSEC && OS::get_singleton()->is_process_running(run.pid)) {
					continue; // What it leaves behind belongs to the answer.
				}
				// The game wrote its result and is closing. Freeing a renderer can
				// take seconds, and nobody has to wait for that.
				leaving.push_back(Pair<int64_t, uint64_t>(run.pid, now + LEAVE_MSEC));
				_end_run(run, "result_unreadable");
			} else if (!OS::get_singleton()->is_process_running(run.pid)) {
				const int exit_code = OS::get_singleton()->get_process_exit_code(run.pid);
				// Graphics drivers crash now and then while a device is created.
				// Nothing of the game has run by then, so it starts once more.
				if (!run.restarted && !run.stop_requested && !run.timed_out && !FileAccess::exists(run.dir.path_join("began"))) {
					DirAccess::rename_absolute(run.dir.path_join("log.txt"), run.dir.path_join("log.first.txt"));
					_leave_start_place(run);
					TarragonMemory::release(run.memory_slot);
					run.memory_slot = -1;
					run.restarted = true;
					run.state = "queued";
					run.started_msec = 0;
					run.pid = 0;
					continue;
				}
				_end_run(run, run.stop_requested ? "stopped" : (run.timed_out ? "timeout" : "crashed"));
				if (exit_code >= 0 && !run.result.has("exit_code")) {
					run.result["exit_code"] = exit_code;
				}
			} else if (run.stop_requested && now >= run.kill_at_msec) {
				OS::get_singleton()->kill(run.pid);
				_end_run(run, "stopped");
			} else if (run.kind == "run" && now > (run.first_poll_msec ? run.first_poll_msec : run.started_msec + STARTUP_ALLOWANCE_MSEC) + uint64_t(run.timeout_sec * 1000.0) + TIMEOUT_GRACE_MSEC) {
				// The game counts its timeout from its own start and ends itself
				// with a result. This one did not: it is stuck.
				run.timed_out = true;
				OS::get_singleton()->kill(run.pid);
				_end_run(run, "timeout");
			} else if (run.kind == "host" && run.busy_command == 0 && now - run.last_used_msec > (run.host_mode == "preview" ? PREVIEW_IDLE_MSEC : HOST_IDLE_MSEC)) {
				OS::get_singleton()->kill(run.pid);
				_end_run(run, "stopped");
			}
		}
		if (run.state == "done") {
			done++;
		}
	}

	for (int i = 0; i < leaving.size(); i++) {
		const int64_t pid = leaving[i].first;
		if (!OS::get_singleton()->is_process_running(pid)) {
			OS::get_singleton()->get_process_exit_code(pid); // Lets go of the process handle.
			leaving.remove_at(i--);
		} else if (now > leaving[i].second) {
			OS::get_singleton()->kill(pid);
			leaving.remove_at(i--);
		}
	}

	for (int i = 0; i < run_waiters.size(); i++) {
		const RunWaiter &waiter = run_waiters[i];
		Run *run = runs.getptr(waiter.run);
		bool answered = false;
		if (!run) {
			server.reply_error(waiter.client, waiter.id, TarragonServer::RPC_NOT_FOUND, "The run is gone.", TarragonServer::EXIT_PROJECT_ERRORS);
			answered = true;
		} else if (run->state == "done") {
			if (waiter.command == 0) {
				server.reply(waiter.client, waiter.id, run->result, (bool(run->result.get("ok", false)) || waiter.extra.has("stop")) ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
			} else {
				Dictionary result = run->result.duplicate();
				result["ok"] = false;
				result["message"] = waiter.extra.has("test") ? String("The test host ended while the tests ran. \"current\" names the case it was in, and log_tail holds the end of its log.") : (waiter.extra.has("render") ? String("The preview process ended while it was drawing. log_tail holds the end of its log.") : String("The run ended before the command was done."));
				server.reply(waiter.client, waiter.id, result, TarragonServer::EXIT_PROJECT_ERRORS);
			}
			answered = true;
		} else if (waiter.deadline_msec && now > waiter.deadline_msec) {
			if (waiter.extra.has("test") || waiter.extra.has("render")) {
				// A case that never returns control cannot be given up on from inside.
				OS::get_singleton()->kill(run->pid);
				_end_run(*run, "timeout");
				Dictionary result = run->result.duplicate();
				result["ok"] = false;
				result["message"] = waiter.extra.has("render") ? "The pictures were not done in time and the preview process was ended." : "The tests did not finish in time and the host was ended. \"current\" names the case it was in.";
				server.reply(waiter.client, waiter.id, result, TarragonServer::EXIT_TIMEOUT);
			} else {
				const String why = run->state == "queued" ? vformat("Run %s has not started. It waits for %s.", run->id, String(_run_summary(*run)["waiting_for"])) : vformat("Run %s has not answered yet.", run->id);
				server.reply_error(waiter.client, waiter.id, TarragonServer::RPC_TIMEOUT, vformat("%s \"tarragon run status %s\" shows where it is.", why, run->id), TarragonServer::EXIT_TIMEOUT);
			}
			answered = true;
		}
		if (answered) {
			run_waiters.remove_at(i--);
		}
	}

	_process_test_requests(now);

	// The oldest finished runs go, with their folders.
	for (int i = 0; i < run_order.size() && done > KEPT_DONE_RUNS; i++) {
		const String run_id = run_order[i];
		const Run *run = runs.getptr(run_id);
		if (run && run->state == "done") {
			if (run->dir.begins_with(data_dir.path_join("runs"))) {
				_remove_tree(run->dir);
			}
			runs.erase(run_id);
			run_order.remove_at(i--);
			done--;
		}
	}
}
