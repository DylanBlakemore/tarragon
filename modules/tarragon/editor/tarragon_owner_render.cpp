/**************************************************************************/
/*  tarragon_owner_render.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 5: pictures of scenes and animations.
//
// The owner has no renderer, so it hands the request to a preview host: a game
// process that stays up between requests, as a test host does (tarragon_owner_runs.cpp).
// What happens there is in runtime/tarragon_preview.cpp.

#include "tarragon_owner.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "editor/file_system/editor_file_system.h"

static const int KEPT_RENDERS = 40;

// The oldest folders of pictures go. Folders are named p<number>-<name>.
void TarragonOwner::_prune_renders(const String &p_folder) const {
	Ref<DirAccess> dir = DirAccess::open(p_folder);
	if (dir.is_null()) {
		return;
	}
	struct Entry {
		uint64_t modified = 0;
		String path;
		bool operator<(const Entry &p_other) const { return modified < p_other.modified; }
	};
	Vector<Entry> entries;
	for (const String &name : dir->get_directories()) {
		Entry entry;
		entry.path = p_folder.path_join(name);
		entry.modified = FileAccess::get_modified_time(entry.path);
		entries.push_back(entry);
	}
	entries.sort();
	for (int i = 0; i + KEPT_RENDERS <= entries.size(); i++) {
		Ref<DirAccess> old = DirAccess::open(entries[i].path);
		if (old.is_valid()) {
			old->erase_contents_recursive();
		}
		DirAccess::remove_absolute(entries[i].path);
	}
}

Dictionary TarragonOwner::_op_render(PendingSync &r_sync, bool p_animations) {
	const Dictionary &params = r_sync.op_params;
	Array given = params.get("targets", Array());
	if (params.has("target")) {
		given.push_back(params["target"]);
	}
	if (given.is_empty()) {
		return _refusal(p_animations ? "\"target\" is required: a scene, a model file or a SpriteFrames." : "\"targets\" is required: scenes, model files, meshes, materials or textures, or a folder of them.");
	}
	if (p_animations && given.size() > 1) {
		return _refusal("The animations of one scene are drawn at a time.");
	}

	Array targets;
	for (const Variant &each : given) {
		const String path = _res_path(each);
		if (FileAccess::exists(path)) {
			targets.push_back(path);
			continue;
		}
		if (!DirAccess::exists(path) || p_animations) {
			return _refusal(vformat("%s does not exist.", path));
		}
		// The scenes and models that are directly in the folder.
		Vector<String> found;
		for (const String &name : DirAccess::get_files_at(path)) {
			const String file = path.path_join(name);
			if (EditorFileSystem::get_singleton()->get_file_type(file) == "PackedScene") {
				found.push_back(file);
			}
		}
		if (found.is_empty()) {
			return _refusal(vformat("There are no scenes or models directly in %s.", path));
		}
		found.sort();
		for (const String &file : found) {
			targets.push_back(file);
		}
	}

	Dictionary command;
	command["name"] = "preview";
	command["what"] = p_animations ? "anim" : "scene";
	command["targets"] = targets;
	for (const char *name : { "animations", "views", "frames", "from", "to", "at", "node", "video", "scripts" }) {
		if (params.has(name)) {
			command[name] = params[name];
		}
	}
	if (params.has("clips")) {
		const String clips = _res_path(params["clips"]);
		if (!FileAccess::exists(clips)) {
			return _refusal(vformat("%s does not exist.", clips));
		}
		command["clips"] = clips;
	}
	if (params.has("size")) {
		// A number, or "WIDTHxHEIGHT".
		const String size = String(params["size"]).to_lower();
		const PackedStringArray parts = size.split("x");
		if (parts.size() == 2 && parts[0].is_valid_int() && parts[1].is_valid_int()) {
			command["size"] = Array{ parts[0].to_int(), parts[1].to_int() };
		} else if (size.is_valid_float()) {
			command["size"] = int(size.to_float());
		} else {
			return _refusal("\"size\" is a number of pixels for the longer side of a picture, or \"WIDTHxHEIGHT\".");
		}
	}

	String dir;
	if (params.has("out")) {
		dir = _os_path(params["out"]);
	} else {
		const String folder = data_dir.path_join("renders");
		_prune_renders(folder);
		do {
			dir = folder.path_join(vformat("p%d", next_render_number++));
		} while (DirAccess::exists(dir));
	}
	if (DirAccess::make_dir_recursive_absolute(dir) != OK) {
		return _refusal(vformat("The folder %s could not be made.", dir));
	}
	command["dir"] = dir;

	TestRequest request;
	request.client = r_sync.client;
	request.id = r_sync.id;
	request.host_mode = "preview";
	request.preview = command;
	request.params = params.duplicate();
	request.started_msec = OS::get_singleton()->get_ticks_msec();
	request.deadline_msec = request.started_msec + uint64_t(CLAMP(double(params.get("timeout", 180.0)), 1.0, 3600.0) * 1000.0);
	test_requests.push_back(request);
	r_sync.op_async = true;
	return Dictionary();
}
