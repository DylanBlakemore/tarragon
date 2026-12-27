/**************************************************************************/
/*  tarragon_guard.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_guard.h"

#include "tarragon_config_patch.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/resource.h"
#include "core/io/tarragon_hooks.h"
#include "core/os/mutex.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/variant/variant_parser.h"
#include "scene/gui/dialogs.h"

// A file larger than this is compared by size and time, since reading it twice
// on every load would cost more than the check is worth.
static const uint64_t FINGERPRINT_HASH_MAX_BYTES = 32 * 1024 * 1024;
static const int ISSUES_SHOWN_IN_REASON = 5;

namespace {

struct State {
	Mutex mutex;
	bool unattended = false;

	HashMap<String, String> seen; // res:// path -> fingerprint when last read or written here.
	HashSet<String> allowed;
	HashMap<String, String> blocks;
	Vector<TarragonGuard::Refusal> refusals;
	Vector<TarragonGuard::Dialog> dialogs;

	bool collecting = false;
	String probe_path; // A file being loaded only to look at it. That load says nothing about the copy in memory.
	Vector<TarragonGuard::Issue> collected;
	HashMap<String, Vector<TarragonGuard::Issue>> parse_issues;
	HashMap<String, Vector<TarragonGuard::Issue>> instance_issues;

	String config_base[TarragonGuard::CONFIG_MAX];
	bool config_base_valid[TarragonGuard::CONFIG_MAX] = {};
	String config_disk_md5[TarragonGuard::CONFIG_MAX];
	// The last save went into a file that held changes this process has not read.
	bool config_unread[TarragonGuard::CONFIG_MAX] = {};
};

State *state = nullptr;

// The project path of a source file the guard watches, or an empty string.
String _tracked(const String &p_path) {
	if (p_path.is_empty() || p_path.contains("::")) {
		return String();
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (!settings) {
		return String();
	}
	const String path = p_path.begins_with("res://") ? p_path : settings->localize_path(p_path);
	if (!path.begins_with("res://") || path.begins_with(settings->get_project_data_path())) {
		return String();
	}
	// An imported asset is never saved back to its source file, so there is
	// nothing to guard and no reason to hash it on every load.
	if (FileAccess::exists(path + ".import")) {
		return String();
	}
	return path;
}

// Empty when the file does not exist.
String _fingerprint(const String &p_path) {
	if (!FileAccess::exists(p_path)) {
		return String();
	}
	const uint64_t size = FileAccess::get_size(p_path);
	if (size > FINGERPRINT_HASH_MAX_BYTES) {
		return "size:" + itos(size) + ":" + itos(FileAccess::get_modified_time(p_path));
	}
	const String md5 = FileAccess::get_md5(p_path);
	return md5.is_empty() ? "unreadable" : md5;
}

bool _is_instance_kind(const TarragonGuard::Issue &p_issue) {
	return p_issue.where != "resource" && !p_issue.where.begins_with("sub_resource ") && p_issue.kind != TARRAGON_LOSS_MISSING_DEPENDENCY;
}

void _hook_resource_loading(const String &p_path) {
	const String path = _tracked(p_path);
	if (path.is_empty()) {
		return;
	}
	// Taken before the read. If the file changes during the read the mark is
	// older than what was read, which makes a later save refuse, never clobber.
	const String fingerprint = _fingerprint(path);
	MutexLock lock(state->mutex);
	if (path == state->probe_path) {
		return;
	}
	if (fingerprint.is_empty()) {
		state->seen.erase(path);
	} else {
		state->seen[path] = fingerprint;
	}
	state->parse_issues.erase(path);
}

void _hook_scene_instantiating(const String &p_path) {
	if (p_path.is_empty()) {
		return;
	}
	MutexLock lock(state->mutex);
	if (p_path == state->probe_path) {
		return;
	}
	state->instance_issues.erase(p_path);
}

void _hook_resource_saved(const String &p_path) {
	const String path = _tracked(p_path);
	if (path.is_empty()) {
		return;
	}
	const String fingerprint = _fingerprint(path);
	MutexLock lock(state->mutex);
	if (fingerprint.is_empty()) {
		state->seen.erase(path);
	} else {
		state->seen[path] = fingerprint;
	}
	state->parse_issues.erase(path);
	state->instance_issues.erase(path);
}

// Why a save of p_path has to be refused. Empty when it may go ahead.
String _refusal_reason(const Resource *p_resource, const String &p_path) {
	const String on_disk = _fingerprint(p_path);

	MutexLock lock(state->mutex);
	if (state->allowed.erase(p_path)) {
		return String();
	}
	if (const String *block = state->blocks.getptr(p_path)) {
		return *block;
	}
	if (!on_disk.is_empty()) {
		const String *seen = state->seen.getptr(p_path);
		if (seen && *seen != on_disk) {
			return "The file changed on disk after this process read it, and the copy in memory does not have that change. Reload it from disk, then make the edit again.";
		}
	}

	Vector<TarragonGuard::Issue> issues;
	if (const Vector<TarragonGuard::Issue> *found = state->parse_issues.getptr(p_path)) {
		issues.append_array(*found);
	}
	if (const Vector<TarragonGuard::Issue> *found = state->instance_issues.getptr(p_path)) {
		issues.append_array(*found);
	}
	if (!issues.is_empty()) {
		String reason = "Loading it dropped data, and a save would make that permanent:";
		for (int i = 0; i < MIN(issues.size(), ISSUES_SHOWN_IN_REASON); i++) {
			reason += "\n- " + issues[i].message();
		}
		if (issues.size() > ISSUES_SHOWN_IN_REASON) {
			reason += vformat("\n- and %d more.", issues.size() - ISSUES_SHOWN_IN_REASON);
		}
		return reason;
	}
	return String();
}

Error _hook_resource_saving(const Resource *p_resource, const String &p_path) {
	const String path = _tracked(p_path);
	if (path.is_empty()) {
		return OK;
	}
	const String reason = _refusal_reason(p_resource, path);
	if (reason.is_empty()) {
		return OK;
	}
	{
		MutexLock lock(state->mutex);
		TarragonGuard::Refusal refusal;
		refusal.path = path;
		refusal.reason = reason;
		state->refusals.push_back(refusal);
	}
	print_line(vformat("tarragon: did not save %s. %s", path, reason));
	return TARRAGON_ERR_SAVE_REFUSED;
}

void _hook_load_issue(const String &p_file, const char *p_kind, const String &p_where, const String &p_detail) {
	TarragonGuard::Issue issue;
	issue.file = p_file;
	issue.kind = p_kind;
	issue.where = p_where.trim_prefix("./");
	issue.detail = issue.kind == TARRAGON_LOSS_VANISHED_PARENT ? p_detail.trim_prefix("./") : p_detail;

	MutexLock lock(state->mutex);
	if (state->collecting) {
		state->collected.push_back(issue);
	}
	if (p_file.is_empty() || p_file == state->probe_path || issue.kind == TARRAGON_LOSS_NULL_VALUE) {
		return; // A save loses nothing when null goes.
	}
	Vector<TarragonGuard::Issue> &list = _is_instance_kind(issue) ? state->instance_issues[p_file] : state->parse_issues[p_file];
	for (const TarragonGuard::Issue &known : list) {
		if (known.kind == issue.kind && known.where == issue.where && known.detail == issue.detail) {
			return;
		}
	}
	list.push_back(issue);
}

TarragonGuard::ConfigFile _config_of(const String &p_path) {
	const String file = p_path.get_file();
	if (file == "project.godot") {
		return TarragonGuard::CONFIG_PROJECT;
	}
	if (file == "export_presets.cfg") {
		return TarragonGuard::CONFIG_EXPORT_PRESETS;
	}
	return TarragonGuard::CONFIG_MAX;
}

// The project file is read before any module exists, so its text waits in TarragonHooks.
void _ensure_project_base() {
	if (!state->config_base_valid[TarragonGuard::CONFIG_PROJECT] && TarragonHooks::project_text_at_load_valid) {
		state->config_base[TarragonGuard::CONFIG_PROJECT] = TarragonHooks::project_text_at_load;
		state->config_base_valid[TarragonGuard::CONFIG_PROJECT] = true;
		state->config_disk_md5[TarragonGuard::CONFIG_PROJECT] = TarragonHooks::project_text_at_load.md5_text();
	}
}

// The engine leaves a setting out of the text it writes when the value equals
// the default. A key the file has and that text lacks was removed by this
// process only if the value in memory is no longer the one read from the file.
bool _project_key_was_removed(const String &p_section, const String &p_key, const String &p_base_normal) {
	const String name = p_section.is_empty() ? p_key : p_section + "/" + p_key;
	if (name == "config_version" || name == "custom_features") {
		return false;
	}
	ProjectSettings *settings = ProjectSettings::get_singleton();
	if (!settings->has_setting(name)) {
		return true;
	}
	String now;
	VariantWriter::write_to_string(settings->get_setting(name), now);
	return now != p_base_normal;
}

void _hook_config_loading(const String &p_path) {
	const TarragonGuard::ConfigFile file = _config_of(p_path);
	if (file == TarragonGuard::CONFIG_MAX) {
		return;
	}
	MutexLock lock(state->mutex);
	if (file == TarragonGuard::CONFIG_PROJECT) {
		state->config_base_valid[file] = false;
		_ensure_project_base();
		return;
	}
	Error err = OK;
	const String text = FileAccess::get_file_as_string(p_path, &err);
	state->config_base[file] = err == OK ? text : String();
	state->config_base_valid[file] = err == OK;
	state->config_disk_md5[file] = err == OK ? FileAccess::get_md5(p_path) : String();
	state->config_unread[file] = false;
}

bool _hook_config_saving(const String &p_path, String &r_text) {
	const TarragonGuard::ConfigFile file = _config_of(p_path);
	if (file == TarragonGuard::CONFIG_MAX) {
		return true;
	}
	MutexLock lock(state->mutex);
	_ensure_project_base();

	String disk;
	if (FileAccess::exists(p_path)) {
		Error err = OK;
		disk = FileAccess::get_file_as_string(p_path, &err);
		if (err != OK) {
			ERR_PRINT(vformat("tarragon: did not save %s, because the file on disk could not be read first.", p_path));
			return false;
		}
	}

	// Keys that someone else changed in the file since this process read it.
	// The patch leaves them as they are, and they still have to be read in.
	bool unread = false;
	if (state->config_base_valid[file] && disk != state->config_base[file]) {
		Vector<TarragonConfigPatch::Difference> foreign;
		String ignored;
		unread = !TarragonConfigPatch::diff(state->config_base[file], disk, foreign, ignored) || !foreign.is_empty();
	}

	String patched;
	String error;
	PackedStringArray changed;
	if (!TarragonConfigPatch::patch(disk, state->config_base_valid[file] ? state->config_base[file] : String(), r_text, patched, changed, error, file == TarragonGuard::CONFIG_PROJECT ? _project_key_was_removed : nullptr)) {
		ERR_PRINT(vformat("tarragon: did not save %s. %s", p_path, error));
		return false;
	}

	// From here on the text this process would write whole is what it knows of
	// the file. Keys someone else changed on disk are not part of that until
	// they are read back in, so a later save leaves them alone as well.
	state->config_base[file] = r_text;
	state->config_base_valid[file] = true;
	state->config_disk_md5[file] = patched.md5_text();
	state->config_unread[file] = unread;
	r_text = patched;
	return true;
}

bool _hook_window_showing(Object *p_window) {
	if (!state->unattended) {
		return false;
	}
	AcceptDialog *dialog = Object::cast_to<AcceptDialog>(p_window);
	if (!dialog) {
		return false;
	}
	TarragonGuard::Dialog record;
	record.title = dialog->get_title();
	record.text = dialog->get_text();
	{
		MutexLock lock(state->mutex);
		state->dialogs.push_back(record);
	}
	// Whatever waits for an answer gets the one that changes nothing.
	dialog->call_deferred(SNAME("emit_signal"), SNAME("canceled"));
	return true;
}

bool _hook_editor_message(const String &p_title, const String &p_text) {
	if (!state->unattended) {
		return false;
	}
	TarragonGuard::Dialog record;
	record.title = p_title;
	record.text = p_text;
	MutexLock lock(state->mutex);
	state->dialogs.push_back(record);
	return true;
}

void _hook_overwrite_allowed(const String &p_path) {
	TarragonGuard::allow_overwrite(p_path);
}

} // namespace

String TarragonGuard::Issue::message() const {
	const bool in_resource = where == "resource" || where.begins_with("sub_resource ");
	const String subject = in_resource ? (where == "resource" ? String("The resource") : "Sub-resource \"" + where.trim_prefix("sub_resource ") + "\"") : "Node \"" + where + "\"";

	if (kind == TARRAGON_LOSS_UNKNOWN_PROPERTY) {
		return vformat("%s has no property \"%s\". The value is ignored on load and dropped by the next save.", subject, detail);
	}
	if (kind == TARRAGON_LOSS_NULL_VALUE) {
		return vformat("%s stores null for \"%s\", and that type has no null. Remove the line to get the default. \"tarragon doctor --fix\" does it.", subject, detail);
	}
	if (kind == TARRAGON_LOSS_VANISHED_NODE) {
		return vformat("Node \"%s\" is changed here, and the instanced scene no longer has it. The changes are dropped by the next save.", where);
	}
	if (kind == TARRAGON_LOSS_VANISHED_PARENT) {
		return vformat("Node \"%s\" names the parent \"%s\", which no longer exists. It loads under the scene root with a made-up name.", where, detail);
	}
	if (kind == TARRAGON_LOSS_NAME_CLASH) {
		return vformat("Node \"%s\" has the same name as a node from an instanced scene. One of them is renamed on load.", where);
	}
	if (kind == TARRAGON_LOSS_MISSING_DEPENDENCY) {
		return vformat("It refers to \"%s\", which does not load. The reference is empty after the next save.", detail);
	}
	if (kind == "dropped_node") {
		return vformat("Node \"%s\" is changed here and is not written by a save. Its instanced scene needs [editable path=\"...\"] for changes to its children to be kept.", where);
	}
	if (kind == "dropped_connection") {
		return vformat("The connection %s is not written by a save, because one of its nodes does not exist.", detail);
	}
	if (kind == "load_failed" || kind == "crash") {
		return detail;
	}
	return kind + ": " + where + " " + detail;
}

void TarragonGuard::install() {
	if (state) {
		return;
	}
	state = memnew(State);
	TarragonHooks::resource_loading = _hook_resource_loading;
	TarragonHooks::resource_saving = _hook_resource_saving;
	TarragonHooks::resource_saved = _hook_resource_saved;
	TarragonHooks::load_issue = _hook_load_issue;
	TarragonHooks::scene_instantiating = _hook_scene_instantiating;
	TarragonHooks::config_loading = _hook_config_loading;
	TarragonHooks::config_saving = _hook_config_saving;
	TarragonHooks::window_showing = _hook_window_showing;
	TarragonHooks::editor_message = _hook_editor_message;
	TarragonHooks::overwrite_allowed = _hook_overwrite_allowed;
}

void TarragonGuard::uninstall() {
	if (!state) {
		return;
	}
	TarragonHooks::resource_loading = nullptr;
	TarragonHooks::resource_saving = nullptr;
	TarragonHooks::resource_saved = nullptr;
	TarragonHooks::load_issue = nullptr;
	TarragonHooks::scene_instantiating = nullptr;
	TarragonHooks::config_loading = nullptr;
	TarragonHooks::config_saving = nullptr;
	TarragonHooks::window_showing = nullptr;
	TarragonHooks::editor_message = nullptr;
	TarragonHooks::overwrite_allowed = nullptr;
	TarragonHooks::editor_external_changes = nullptr;
	memdelete(state);
	state = nullptr;
}

void TarragonGuard::set_unattended(bool p_unattended) {
	ERR_FAIL_NULL(state);
	state->unattended = p_unattended;
}

bool TarragonGuard::is_stale(const String &p_path) {
	ERR_FAIL_NULL_V(state, false);
	const String path = _tracked(p_path);
	if (path.is_empty()) {
		return false;
	}
	const String on_disk = _fingerprint(path);
	MutexLock lock(state->mutex);
	const String *seen = state->seen.getptr(path);
	return seen && !on_disk.is_empty() && *seen != on_disk;
}

bool TarragonGuard::is_current(const String &p_path) {
	ERR_FAIL_NULL_V(state, false);
	const String path = _tracked(p_path);
	if (path.is_empty()) {
		return false;
	}
	const String on_disk = _fingerprint(path);
	MutexLock lock(state->mutex);
	const String *seen = state->seen.getptr(path);
	return seen && *seen == on_disk;
}

void TarragonGuard::adopt(const String &p_path) {
	ERR_FAIL_NULL(state);
	_hook_resource_saved(p_path);
}

void TarragonGuard::moved(const String &p_from, const String &p_to) {
	ERR_FAIL_NULL(state);
	MutexLock lock(state->mutex);
	if (state->seen.has(p_from)) {
		state->seen[p_to] = state->seen[p_from];
		state->seen.erase(p_from);
	}
	if (state->parse_issues.has(p_from)) {
		state->parse_issues[p_to] = state->parse_issues[p_from];
		state->parse_issues.erase(p_from);
	}
	if (state->instance_issues.has(p_from)) {
		state->instance_issues[p_to] = state->instance_issues[p_from];
		state->instance_issues.erase(p_from);
	}
	state->allowed.erase(p_from);
	state->blocks.erase(p_from);
}

void TarragonGuard::allow_overwrite(const String &p_path) {
	ERR_FAIL_NULL(state);
	const String path = _tracked(p_path);
	if (!path.is_empty()) {
		MutexLock lock(state->mutex);
		state->allowed.insert(path);
	}
}

void TarragonGuard::set_block(const String &p_path, const String &p_reason) {
	ERR_FAIL_NULL(state);
	MutexLock lock(state->mutex);
	if (p_reason.is_empty()) {
		state->blocks.erase(p_path);
	} else {
		state->blocks[p_path] = p_reason;
	}
}

Vector<TarragonGuard::Refusal> TarragonGuard::take_refusals() {
	ERR_FAIL_NULL_V(state, Vector<Refusal>());
	MutexLock lock(state->mutex);
	const Vector<Refusal> taken = state->refusals;
	state->refusals.clear();
	return taken;
}

Vector<TarragonGuard::Dialog> TarragonGuard::take_dialogs() {
	ERR_FAIL_NULL_V(state, Vector<Dialog>());
	MutexLock lock(state->mutex);
	const Vector<Dialog> taken = state->dialogs;
	state->dialogs.clear();
	return taken;
}

void TarragonGuard::begin_collect(const String &p_probe_path) {
	ERR_FAIL_NULL(state);
	MutexLock lock(state->mutex);
	state->collecting = true;
	state->collected.clear();
	state->probe_path = p_probe_path;
}

Vector<TarragonGuard::Issue> TarragonGuard::end_collect() {
	ERR_FAIL_NULL_V(state, Vector<Issue>());
	MutexLock lock(state->mutex);
	state->collecting = false;
	state->probe_path = String();
	const Vector<Issue> taken = state->collected;
	state->collected.clear();
	return taken;
}

Vector<TarragonGuard::Issue> TarragonGuard::get_live_issues(const String &p_path) {
	ERR_FAIL_NULL_V(state, Vector<Issue>());
	MutexLock lock(state->mutex);
	Vector<Issue> issues;
	if (const Vector<Issue> *found = state->parse_issues.getptr(p_path)) {
		issues.append_array(*found);
	}
	if (const Vector<Issue> *found = state->instance_issues.getptr(p_path)) {
		issues.append_array(*found);
	}
	return issues;
}

const char *TarragonGuard::config_path(ConfigFile p_file) {
	return p_file == CONFIG_PROJECT ? "res://project.godot" : "res://export_presets.cfg";
}

bool TarragonGuard::config_is_current(ConfigFile p_file) {
	ERR_FAIL_NULL_V(state, true);
	const String path = config_path(p_file);
	const String on_disk = FileAccess::exists(path) ? FileAccess::get_md5(path) : String();
	MutexLock lock(state->mutex);
	_ensure_project_base();
	return !state->config_unread[p_file] && state->config_disk_md5[p_file] == on_disk;
}

void TarragonGuard::config_adopt(ConfigFile p_file) {
	ERR_FAIL_NULL(state);
	const String path = config_path(p_file);
	Error err = OK;
	const String text = FileAccess::get_file_as_string(path, &err);
	MutexLock lock(state->mutex);
	state->config_base[p_file] = err == OK ? text : String();
	state->config_base_valid[p_file] = err == OK;
	state->config_disk_md5[p_file] = err == OK ? FileAccess::get_md5(path) : String();
	state->config_unread[p_file] = false;
}

bool TarragonGuard::reload_project_settings(PackedStringArray &r_keys, String &r_error) {
	ERR_FAIL_NULL_V(state, false);
	const String path = config_path(CONFIG_PROJECT);
	Error err = OK;
	const String disk = FileAccess::get_file_as_string(path, &err);
	if (err != OK) {
		r_error = "project.godot could not be read.";
		return false;
	}

	String base;
	{
		MutexLock lock(state->mutex);
		_ensure_project_base();
		base = state->config_base[CONFIG_PROJECT];
	}

	Vector<TarragonConfigPatch::Difference> differences;
	if (!TarragonConfigPatch::diff(base, disk, differences, r_error)) {
		// Left as it is in memory. The next save still only touches the keys
		// this process changed, so nothing on disk is at risk.
		MutexLock lock(state->mutex);
		state->config_unread[CONFIG_PROJECT] = false;
		state->config_disk_md5[CONFIG_PROJECT] = FileAccess::get_md5(path);
		return false;
	}

	ProjectSettings *settings = ProjectSettings::get_singleton();
	for (const TarragonConfigPatch::Difference &difference : differences) {
		const String key = difference.section.is_empty() ? difference.key : difference.section + "/" + difference.key;
		if (key == "config_version") {
			continue;
		}
		if (difference.removed) {
			// Gone from the file means back to the default.
			if (settings->property_can_revert(key)) {
				settings->set_setting(key, settings->property_get_revert(key));
			} else if (settings->has_setting(key)) {
				settings->clear(key);
			}
		} else if (difference.value_valid) {
			// The file spells out some values the engine holds anyway.
			if (settings->has_setting(key) && settings->get_setting(key) == difference.value) {
				continue;
			}
			settings->set_setting(key, difference.value);
		} else {
			continue;
		}
		r_keys.push_back(key);
	}

	MutexLock lock(state->mutex);
	state->config_base[CONFIG_PROJECT] = disk;
	state->config_base_valid[CONFIG_PROJECT] = true;
	state->config_disk_md5[CONFIG_PROJECT] = FileAccess::get_md5(path);
	state->config_unread[CONFIG_PROJECT] = false;
	return true;
}
