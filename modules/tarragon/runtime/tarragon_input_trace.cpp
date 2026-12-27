/**************************************************************************/
/*  tarragon_input_trace.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_input_trace.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/io/tarragon_hooks.h"
#include "core/os/mutex.h"
#include "core/templates/hash_set.h"

namespace {

Mutex trace_mutex;
bool tracing = false;
bool paused = false;
HashSet<String> reads;
HashSet<String> loads;
HashSet<String> folders;
HashSet<String> writes;

void _held(bool p_held) {} // A resource that another one loads is an input as well.
void _setting_noted(const StringName &p_name, const Variant &p_value) {}

void _path_noted(TarragonInputs::Kind p_kind, const String &p_path) {
	if (p_kind == TarragonInputs::FILE_PROBED || p_kind == TarragonInputs::RESOURCE_REFERRED || p_kind == TarragonInputs::OTHER_IMPORT) {
		return;
	}
	MutexLock lock(trace_mutex);
	if (!tracing || (paused && p_kind != TarragonInputs::FILE_WRITTEN)) {
		return;
	}
	switch (p_kind) {
		case TarragonInputs::FILE_WRITTEN:
			writes.insert(p_path);
			break;
		case TarragonInputs::FOLDER_LISTED:
			folders.insert(p_path);
			break;
		case TarragonInputs::RESOURCE_LOADED:
			loads.insert(p_path);
			break;
		default:
			reads.insert(p_path);
			break;
	}
}

// Empty for what is no file of the project's own.
String _project_path(const String &p_path) {
	String path = p_path.get_slice("::", 0);
	if (path.begins_with("uid://")) {
		path = ResourceUID::uid_to_path(path);
	}
	path = ProjectSettings::get_singleton()->localize_path(path.replace_char('\\', '/'));
	if (!path.begins_with("res://") || path.begins_with(ProjectSettings::get_singleton()->get_project_data_path())) {
		return String();
	}
	return path;
}

PackedStringArray _sorted(const HashSet<String> &p_paths, bool p_files) {
	HashSet<String> kept;
	for (const String &given : p_paths) {
		const String path = _project_path(given);
		if (path.is_empty()) {
			continue;
		}
		if (p_files) {
			const String extension = path.get_extension();
			if (extension == "import" || extension == "uid" || extension == "remap" || path == "res://project.godot" || !FileAccess::exists(path)) {
				continue;
			}
		}
		kept.insert(path);
	}
	PackedStringArray list;
	for (const String &path : kept) {
		list.push_back(path);
	}
	list.sort();
	return list;
}

void _add_dependencies(const String &p_path, HashSet<String> &r_paths) {
	if (r_paths.has(p_path) || !FileAccess::exists(p_path)) {
		return;
	}
	r_paths.insert(p_path);
	List<String> dependencies;
	ResourceLoader::get_dependencies(p_path, &dependencies);
	for (const String &dependency : dependencies) {
		// "uid::type::path", or a path.
		String path = dependency.get_slice("::", 0);
		if (path.begins_with("uid://")) {
			const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(path);
			path = ResourceUID::get_singleton()->has_id(id) ? ResourceUID::get_singleton()->get_id_path(id) : dependency.get_slice("::", 2);
		}
		if (path.begins_with("res://")) {
			_add_dependencies(path, r_paths);
		}
	}
}

} // namespace

void TarragonInputTrace::start() {
	tracing = true;
	TarragonInputs::held = _held;
	TarragonInputs::setting_noted = _setting_noted;
	TarragonInputs::path_noted = _path_noted;
	TarragonInputs::traces.increment();
}

void TarragonInputTrace::pause(bool p_paused) {
	MutexLock lock(trace_mutex);
	paused = p_paused;
}

Dictionary TarragonInputTrace::take(const String &p_target) {
	{
		MutexLock lock(trace_mutex);
		tracing = false;
	}
	_add_dependencies(p_target, loads);
	Dictionary result;
	result["reads"] = _sorted(reads, true);
	result["loads"] = _sorted(loads, true);
	result["folders"] = _sorted(folders, false);
	result["writes"] = _sorted(writes, true);
	return result;
}
