/**************************************************************************/
/*  tarragon_tree_check.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_tree_check.h"

#include "tarragon_script_check.h"
#include "tarragon_shader_check.h"

#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_uid.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "core/templates/list.h"

#include <cstdlib>

void TarragonTreeCheck::create() {
	TarragonHooks::game_stage = _stage;
}

// Before the main loop and the autoloads, so no code of the project runs.
void TarragonTreeCheck::_stage(int p_stage) {
	if (p_stage != TARRAGON_STAGE_BEGIN) {
		return;
	}
	const String dir = TarragonHooks::tree_dir;
	Dictionary result;
	{
		Ref<FileAccess> file = FileAccess::open(dir.path_join("spec.bin"), FileAccess::READ);
		if (file.is_valid()) {
			result = _run(file->get_var());
		}
	}
	const String done = dir.path_join("result.json");
	{
		Ref<FileAccess> file = FileAccess::open(done, FileAccess::WRITE);
		if (file.is_valid()) {
			file->store_string(JSON::stringify(result));
		}
	}
	fflush(stdout);
	std::_Exit(0); // Nothing was changed that has to be put away.
}

Dictionary TarragonTreeCheck::_run(const Dictionary &p_spec) {
	const uint64_t started = OS::get_singleton()->get_ticks_msec();

	/* Identities */

	ResourceUID *uids = ResourceUID::get_singleton();
	for (const Variant &id : Array(p_spec.get("uids_gone", Array()))) {
		if (uids->has_id(int64_t(id))) {
			uids->remove_id(int64_t(id));
		}
	}
	for (const KeyValue<Variant, Variant> &E : Dictionary(p_spec.get("uids", Dictionary()))) {
		const ResourceUID::ID id = int64_t(E.key);
		if (uids->has_id(id)) {
			uids->set_id(id, E.value);
		} else {
			uids->add_id(id, E.value);
		}
	}

	/* Global classes */

	const PackedStringArray script_files = p_spec.get("scripts_differ", PackedStringArray());
	for (const String &path : script_files) {
		ScriptServer::remove_global_class_by_path(path);
	}
	for (const String &path : script_files) {
		if (!FileAccess::exists(path)) {
			continue;
		}
		ScriptLanguage *language = ScriptServer::get_language_for_extension(path.get_extension().to_lower());
		if (!language) {
			continue;
		}
		String base;
		bool is_abstract = false;
		bool is_tool = false;
		const String name = language->get_global_class_name(path, &base, nullptr, &is_abstract, &is_tool);
		if (!name.is_empty()) {
			ScriptServer::add_global_class(name, base, language->get_name(), path, is_abstract, is_tool);
		}
	}

	/* Scripts */

	// What the owner found in the files on disk: a hash of what others can see of
	// each script, and which ones its check read. A script whose hash is another
	// one here leads to those that use it, as in the owner.
	const PackedStringArray known = p_spec.get("known", PackedStringArray());
	const PackedInt64Array hashes = p_spec.get("hashes", PackedInt64Array());
	const Array used = p_spec.get("used", Array());
	HashMap<String, int> index_of;
	LocalVector<LocalVector<int>> users;
	users.resize(known.size());
	for (int i = 0; i < known.size(); i++) {
		index_of[known[i]] = i;
		for (const int32_t target : PackedInt32Array(used[i])) {
			users[target].push_back(i);
		}
	}
	HashSet<String> changed;
	for (const String &path : PackedStringArray(p_spec.get("changed", PackedStringArray()))) {
		changed.insert(path);
	}

	List<String> queue;
	HashSet<String> queued;
	const auto enqueue = [&](const String &p_path) {
		if (!queued.has(p_path)) {
			queued.insert(p_path);
			queue.push_back(p_path);
		}
	};
	for (const String &path : PackedStringArray(p_spec.get("start", PackedStringArray()))) {
		enqueue(path);
	}

	TarragonScriptCheck check;
	HashMap<String, Dictionary> found;
	HashMap<String, uint32_t> last_hash;
	HashMap<String, int> notices;
	while (!queue.is_empty()) {
		const String path = queue.front()->get();
		queue.pop_front();
		queued.erase(path);
		if (!FileAccess::exists(path) || !TarragonScriptCheck::handles(path)) {
			continue;
		}
		List<EditorLanguage::ScriptError> errors;
		TarragonScriptCheck::Facts facts;
		const bool valid = check.check(FileAccess::get_file_as_string(path), path, &errors, nullptr, facts);

		const int *place = index_of.getptr(path);
		const uint32_t *before = last_hash.getptr(path);
		const bool usable = facts.interface_hash != 0;
		const bool visible = before ? *before != facts.interface_hash : (!place || uint32_t(hashes[*place]) != facts.interface_hash);
		if (usable) { // As in TarragonOwner::_validate().
			last_hash[path] = facts.interface_hash;
		}
		if (usable && (visible || facts.was_outdated) && place && ++notices[path] <= 8) {
			check.forget(path);
			for (const int user : users[*place]) {
				enqueue(known[user]);
			}
		}

		Dictionary entry;
		Array list;
		for (const EditorLanguage::ScriptError &error : errors) {
			Dictionary item;
			item["line"] = error.start_line;
			item["column"] = error.start_column;
			item["message"] = (error.path.is_empty() || error.path == path) ? error.message : vformat("%s (in %s)", error.message, error.path);
			list.push_back(item);
		}
		if (!valid && list.is_empty()) {
			Dictionary item;
			item["line"] = -1;
			item["column"] = -1;
			item["message"] = "The script failed validation and the language reported no detail.";
			list.push_back(item);
		}
		entry["errors"] = list;
		entry["users"] = usable || !place ? 0 : int(users[*place].size());
		bool uses_changed = changed.has(path);
		for (const String &other : facts.used) {
			uses_changed = uses_changed || changed.has(other);
		}
		entry["uses_changed"] = uses_changed;
		found[path] = entry;
	}
	check.release();

	/* Shaders */

	Dictionary shaders;
	for (const String &path : PackedStringArray(p_spec.get("shaders", PackedStringArray()))) {
		if (!FileAccess::exists(path)) {
			continue;
		}
		const TarragonShaderCheck::Result result = TarragonShaderCheck::check(path);
		Dictionary entry;
		entry["valid"] = result.valid;
		if (!result.valid) {
			entry["line"] = result.line;
			entry["message"] = result.text(path);
			entry["source"] = result.source;
			entry["source_line"] = result.source_line;
		}
		shaders[path] = entry;
	}

	Dictionary scripts;
	for (const KeyValue<String, Dictionary> &E : found) {
		scripts[E.key] = E.value;
	}
	Dictionary result;
	result["scripts"] = scripts;
	result["shaders"] = shaders;
	result["ms"] = OS::get_singleton()->get_ticks_msec() - started;
	result["startup_ms"] = started;
	return result;
}
