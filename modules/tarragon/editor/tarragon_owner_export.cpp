/**************************************************************************/
/*  tarragon_owner_export.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 12: runs that find the project as an export does, and exports.
//
// "run --as-exported" gives the process the list of files that an export with the same
// preset holds (core/io/tarragon_exported.h). Nothing is packed for it. "export" builds
// the game with the engine's own exporter and starts it once.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/os/os.h"
#include "editor/export/editor_export.h"
#include "editor/file_system/editor_file_system.h"

static const uint64_t CHECK_START_MSEC = 60000; // A first start compiles shaders.
static const int CHECK_FPS = 60;
static const int CHECK_ERRORS_SHOWN = 20;

static uint64_t _msec() {
	return OS::get_singleton()->get_ticks_msec();
}

// The preset with this name, or the first one for this system that can be run.
Ref<EditorExportPreset> TarragonOwner::_export_preset(const String &p_name, String &r_error) const {
	EditorExport *exporter = EditorExport::get_singleton();
	PackedStringArray known;
	Ref<EditorExportPreset> fitting;
	for (int i = 0; exporter && i < exporter->get_export_preset_count(); i++) {
		const Ref<EditorExportPreset> preset = exporter->get_export_preset(i);
		known.push_back(preset->get_name());
		if (!p_name.is_empty() && preset->get_name() == p_name) {
			return preset;
		}
		if (fitting.is_null() && preset->is_runnable() && preset->get_platform().is_valid() && preset->get_platform()->get_os_name() == OS::get_singleton()->get_name()) {
			fitting = preset;
		}
	}
	if (!p_name.is_empty()) {
		r_error = known.is_empty() ? String("The project has no export presets.") : vformat("No export preset is called \"%s\". Presets: %s.", p_name, String(", ").join(known));
		return Ref<EditorExportPreset>();
	}
	if (fitting.is_null()) {
		r_error = known.is_empty() ? String("The project has no export presets.") : vformat("No preset is runnable on %s. Name one: %s.", OS::get_singleton()->get_name(), String(", ").join(known));
	}
	return fitting;
}

// keep and skip are import settings of files that are not imported.
static String _kept_importer(const String &p_path) {
	Ref<FileAccess> file = FileAccess::open(p_path + ".import", FileAccess::READ);
	for (int i = 0; file.is_valid() && i < 8 && !file->eof_reached(); i++) {
		const String line = file->get_line();
		if (line.begins_with("importer=")) {
			return line.get_slicec('"', 1);
		}
	}
	return String();
}

static void _with_dependencies(const String &p_path, HashSet<String> &r_paths) {
	if (p_path.is_empty() || r_paths.has(p_path) || !FileAccess::exists(p_path)) {
		return;
	}
	r_paths.insert(p_path);
	List<String> dependencies;
	ResourceLoader::get_dependencies(p_path, &dependencies);
	for (const String &dependency : dependencies) {
		String path = ResourceUID::ensure_path(dependency.get_slice("::", 0));
		if (!path.begins_with("res://") && dependency.get_slice_count("::") > 2) {
			path = dependency.get_slice("::", 2);
		}
		_with_dependencies(path, r_paths);
	}
}

bool TarragonOwner::_list_exported_files(const String &p_dir, const String &p_preset, const Vector<String> &p_needed, Dictionary &r_info, String &r_error) {
	EditorExport *exporter = EditorExport::get_singleton();
	if (!exporter || exporter->get_export_platform_count() == 0) {
		r_error = "Export platforms are not loaded in this process.";
		return false;
	}
	Ref<EditorExportPreset> preset = _export_preset(p_preset, r_error);
	if (preset.is_null()) {
		if (!p_preset.is_empty()) {
			return false;
		}
		// What a new preset exports.
		r_error = String();
		Ref<EditorExportPlatform> platform = exporter->get_export_platform(0);
		for (int i = 0; i < exporter->get_export_platform_count(); i++) {
			if (exporter->get_export_platform(i)->get_os_name() == OS::get_singleton()->get_name()) {
				platform = exporter->get_export_platform(i);
				break;
			}
		}
		preset = platform->create_preset();
		r_info["preset"] = Variant();
	} else {
		r_info["preset"] = preset->get_name();
	}

	HashSet<String> paths;
	preset->get_platform()->tarragon_find_files(preset, paths);
	const int found = paths.size();
	Array added;
	{
		HashSet<String> needed;
		for (const String &path : p_needed) {
			_with_dependencies(path, needed);
		}
		for (const String &path : needed) {
			if (!paths.has(path)) {
				paths.insert(path);
				added.push_back(path);
			}
		}
		added.sort();
	}

	const bool to_binary = GLOBAL_GET("editor/export/convert_text_resources_to_binary");
	const bool scripts_as_text = preset->get_script_export_mode() == EditorExportPreset::MODE_SCRIPT_TEXT;
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	Vector<String> order;
	for (const String &path : paths) {
		order.push_back(path);
	}
	order.sort();

	Ref<FileAccess> file = FileAccess::open(p_dir.path_join("files.txt"), FileAccess::WRITE);
	if (file.is_null()) {
		r_error = vformat("%s cannot be written.", p_dir.path_join("files.txt"));
		return false;
	}
	for (const String &feature : preset->get_custom_features().split(",", false)) {
		file->store_line("C\t" + feature.strip_edges());
	}
	for (const String &path : order) {
		const String extension = path.get_extension();
		if (FileAccess::exists(path + ".import")) {
			const String type = efs->get_file_type(path);
			const String importer = type.is_empty() || type == "OtherFile" || type == "TextFile" || type == "Resource" ? _kept_importer(path) : String();
			if (importer == "keep") {
				file->store_line("F\t" + path);
			} else if (importer != "skip") {
				file->store_line("F\t" + path + ".import");
			}
		} else if (extension == "gd" && !scripts_as_text && FileAccess::get_size(path) > 0) {
			const String tokens = path.get_basename() + ".gdc";
			file->store_line("S\t" + tokens + "\t" + path);
			file->store_line("R\t" + path + ".remap\t" + tokens);
		} else if (to_binary && (extension == "tres" || extension == "tscn")) {
			// An export has a binary file there. The text is read in its place.
			const String place = vformat("res://.godot/exported/tarragon/export-%s-%s", path.md5_text(), path.get_file());
			file->store_line("A\t" + place + "\t" + path);
			file->store_line("R\t" + path + ".remap\t" + place);
		} else {
			file->store_line("F\t" + path);
		}
	}

	const String imported_dir = ProjectSettings::get_singleton()->get_imported_files_path();
	Ref<DirAccess> imported = DirAccess::open(imported_dir);
	if (imported.is_valid()) {
		for (const String &name : imported->get_files()) {
			if (!name.ends_with(".md5")) {
				file->store_line("F\t" + imported_dir.path_join(name));
			}
		}
	}
	for (const String &path : EditorExportPlatform::get_forced_export_files(preset)) {
		file->store_line("F\t" + path);
	}
	file->store_line("F\t" + ResourceUID::get_cache_file());
	r_info["files"] = found;
	if (!added.is_empty()) {
		r_info["not_exported"] = added;
	}
	return true;
}

/* tarragon export */

Dictionary TarragonOwner::_op_export(PendingSync &r_sync) {
	const Dictionary &params = r_sync.op_params;
	String error;
	const Ref<EditorExportPreset> preset = _export_preset(params.get("preset", ""), error);
	if (preset.is_null()) {
		return _refusal(error);
	}
	const Ref<EditorExportPlatform> platform = preset->get_platform();
	if (platform.is_null()) {
		return _refusal(vformat("The preset \"%s\" is for a platform this build does not have.", preset->get_name()));
	}
	const bool debug = !bool(params.get("release", false));

	String path = params.get("path", "");
	path = path.is_empty() ? preset->get_export_path() : path;
	const List<String> extensions = platform->get_binary_extensions(preset);
	if (path.is_empty()) {
		String name = String(GLOBAL_GET("application/config/name")).validate_filename();
		name = name.is_empty() ? String("game") : name;
		path = data_dir.path_join("exports").path_join(preset->get_name().validate_filename()).path_join(name) + (extensions.is_empty() || extensions.front()->get().is_empty() ? String() : "." + extensions.front()->get());
	} else {
		path = _os_path(path);
	}
	if (DirAccess::make_dir_recursive_absolute(path.get_base_dir()) != OK) {
		return _refusal(vformat("The folder %s cannot be made.", path.get_base_dir()));
	}

	// A template that was built along with this engine lies beside it.
	String given = params.get("template", "");
	if (!given.is_empty()) {
		given = _os_path(given);
		if (!FileAccess::exists(given)) {
			return _refusal(vformat("The template %s does not exist.", given));
		}
	} else if (platform->get_os_name() == OS::get_singleton()->get_name()) {
		const String arch = preset->has("binary_format/architecture") ? String(preset->get("binary_format/architecture")) : String("x86_64");
		const String exe = OS::get_singleton()->get_executable_path();
		const String built = exe.get_base_dir().path_join(vformat("%s.template_%s.%s", exe.get_file().get_slicec('.', 0) + "." + exe.get_file().get_slicec('.', 1), debug ? "debug" : "release", arch)) + (exe.has_extension("exe") ? ".exe" : "");
		if (FileAccess::exists(built)) {
			given = built;
		}
	}

	const uint64_t started = _msec();
	platform->clear_messages();
	EditorExportPlatform::tarragon_template = given;
	String config_error;
	bool missing_templates = false;
	Error err = OK;
	const bool can_export = platform->can_export(preset, config_error, missing_templates, debug);
	if (can_export) {
		TarragonCrash::wrote("exporting to " + path);
		err = platform->export_project(preset, debug, path, 0, false);
	}
	EditorExportPlatform::tarragon_template = String();
	if (!can_export) {
		return _refusal(vformat("The preset \"%s\" cannot be exported: %s%s", preset->get_name(), config_error.strip_edges().replace("\n", " "), missing_templates ? String(" Install the export templates of this engine version, or give one with --template FILE.") : String()));
	}

	Dictionary result;
	Array messages;
	bool failed = err != OK;
	for (int i = 0; i < platform->get_message_count(); i++) {
		const EditorExportPlatform::ExportMessage message = platform->get_message(i);
		if (message.msg_type < EditorExportPlatform::EXPORT_MESSAGE_WARNING) {
			continue;
		}
		Dictionary item;
		item["type"] = message.msg_type == EditorExportPlatform::EXPORT_MESSAGE_WARNING ? "warning" : "error";
		item["message"] = message.category.is_empty() ? message.text : message.category + ": " + message.text;
		messages.push_back(item);
		failed = failed || message.msg_type >= EditorExportPlatform::EXPORT_MESSAGE_ERROR;
	}
	result["ok"] = !failed;
	result["preset"] = preset->get_name();
	result["platform"] = platform->get_name();
	result["debug"] = debug;
	result["path"] = path;
	result["messages"] = messages;
	result["export_seconds"] = double(_msec() - started) / 1000.0;
	if (failed || !FileAccess::exists(path)) {
		result["ok"] = false;
		if (messages.is_empty()) {
			result["message"] = vformat("The export failed (error %d). engine_errors of the next sync have the cause.", int(err));
		}
		return result;
	}
	result["size"] = FileAccess::get_size(path);

	const double seconds = CLAMP(double(params.get("seconds", 5.0)), 0.0, 120.0);
	if (seconds <= 0.0 || platform->get_os_name() != OS::get_singleton()->get_name() || !(path.has_extension("exe") || path.get_extension().length() > 3 || path.get_extension().is_empty())) {
		result["started"] = false;
		result["note"] = seconds <= 0.0 ? "It was not started." : "It was not started: it is not a program for this system.";
		return result;
	}
	ExportCheck check;
	check.client = r_sync.client;
	check.id = r_sync.id;
	check.answer = result;
	check.seconds = seconds;
	if (!_start_exported(check, path)) {
		result["ok"] = false;
		result["started"] = false;
		result["message"] = "The exported program could not be started.";
		return result;
	}
	export_checks.push_back(check);
	r_sync.op_async = true;
	return Dictionary();
}

// A template of this fork can keep its window hidden. Any other one runs headless, as
// a window would take the focus.
static bool _can_hide(const String &p_path) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	const char *wanted = "--tarragon-hidden";
	const uint64_t length = strlen(wanted);
	const uint64_t piece = 1 << 20;
	Vector<uint8_t> bytes;
	bytes.resize(piece + length);
	uint64_t kept = 0;
	while (file.is_valid()) {
		const uint64_t got = file->get_buffer(bytes.ptrw() + kept, piece);
		const uint64_t size = kept + got;
		const uint8_t *at = bytes.ptr();
		const uint8_t *end = at + size;
		while (size >= length && (at = static_cast<const uint8_t *>(memchr(at, '-', end - at))) && uint64_t(end - at) >= length) {
			if (memcmp(at, wanted, length) == 0) {
				return true;
			}
			at++;
		}
		if (got < piece) {
			return false;
		}
		kept = length - 1;
		memmove(bytes.ptrw(), bytes.ptr() + size - kept, kept);
	}
	return false;
}

bool TarragonOwner::_start_exported(ExportCheck &r_check, const String &p_path) {
	r_check.dir = data_dir.path_join("export_check").path_join(itos(next_export_check++));
	const String user = r_check.dir.path_join("user");
	DirAccess::make_dir_recursive_absolute(user);
	r_check.log = r_check.dir.path_join("log.txt");
	if (FileAccess::exists(r_check.log)) {
		DirAccess::remove_absolute(r_check.log);
	}
	List<String> arguments;
	arguments.push_back("--log-file");
	arguments.push_back(r_check.log);
	// Frames and not seconds, so that a slow start does not use up the time. The game
	// closes by itself then, and writes the rest of its log.
	arguments.push_back("--quit-after");
	arguments.push_back(itos(MAX(1, int(r_check.seconds * CHECK_FPS))));
	arguments.push_back("--max-fps");
	arguments.push_back(itos(CHECK_FPS));
	r_check.hidden = _can_hide(p_path);
	if (r_check.hidden) {
		arguments.push_back("--tarragon-hidden");
		arguments.push_back("--tarragon-user-dir");
		arguments.push_back(user);
	} else {
		arguments.push_back("--headless");
	}
	// A game started here must not touch saved games. A stock template has no option
	// for that, and finds its folder through these.
	OS *os = OS::get_singleton();
	HashMap<String, String> before;
	HashSet<String> absent;
	for (const char *name : { "APPDATA", "LOCALAPPDATA", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME" }) {
		if (os->has_environment(name)) {
			before[name] = os->get_environment(name);
		} else {
			absent.insert(name);
		}
		os->set_environment(name, user);
	}
	const Error err = os->create_process(p_path, arguments, &r_check.pid);
	for (const KeyValue<String, String> &E : before) {
		os->set_environment(E.key, E.value);
	}
	for (const String &name : absent) {
		os->unset_environment(name);
	}
	r_check.started_msec = _msec();
	return err == OK;
}

void TarragonOwner::_process_export_checks() {
	for (int i = 0; i < export_checks.size(); i++) {
		ExportCheck &check = export_checks.write[i];
		const uint64_t now = _msec();
		const bool running = OS::get_singleton()->is_process_running(check.pid);
		if (running) {
			if (now - check.started_msec < CHECK_START_MSEC + uint64_t(check.seconds * 10000.0)) {
				continue;
			}
			OS::get_singleton()->kill(check.pid);
		}
		const int exit_code = running ? 0 : OS::get_singleton()->get_process_exit_code(check.pid);
		Array errors;
		Array at_exit; // What it did not free. That says nothing about how it opened.
		int error_count = 0;
		const Vector<String> lines = FileAccess::exists(check.log) ? FileAccess::get_file_as_string(check.log).replace("\r", "").split("\n") : Vector<String>();
		for (int line = 0; line < lines.size(); line++) {
			const String text = lines[line].strip_edges();
			if (!text.contains("ERROR: ") || text.find("ERROR: ") > 20) {
				continue;
			}
			const bool closing = text.contains("at exit");
			error_count += closing ? 0 : 1;
			Array &list = closing ? at_exit : errors;
			if (list.size() < CHECK_ERRORS_SHOWN) {
				Dictionary item;
				item["message"] = text.get_slice("ERROR: ", 1);
				if (line + 1 < lines.size() && lines[line + 1].strip_edges().begins_with("at: ")) {
					item["at"] = lines[line + 1].strip_edges().trim_prefix("at: ");
				}
				list.push_back(item);
			}
		}
		Dictionary &result = check.answer;
		const bool opened = !running && exit_code == 0;
		result["started"] = true;
		result["opened"] = opened;
		result["seconds"] = double(now - check.started_msec) / 1000.0;
		result["rendered"] = check.hidden;
		if (!running) {
			result["exit_code"] = exit_code;
		}
		result["errors"] = errors;
		result["error_count"] = error_count;
		if (!at_exit.is_empty()) {
			result["at_exit"] = at_exit;
		}
		result["log"] = check.log;
		result["log_tail"] = _log_tail(check.log, opened && error_count == 0 ? 8 : 40);
		result["ok"] = opened && error_count == 0;
		if (!opened) {
			result["message"] = running ? vformat("The exported game did not get through %d frames in %d seconds and was ended.", int(check.seconds * CHECK_FPS), int((now - check.started_msec) / 1000)) : vformat("The exported game ended with exit code %d.", exit_code);
		}
		server.reply(check.client, check.id, result, bool(result["ok"]) ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
		export_checks.remove_at(i--);
	}
}
