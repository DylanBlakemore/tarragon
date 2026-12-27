/**************************************************************************/
/*  tarragon_owner_ignored.cpp                                            */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 12: pictures and other files that end up in the project and are no assets.
//
// A sync that imported many new files which nothing refers to names their folder. With
// "git config tarragon.skipIgnored true" the folders that git ignores are not scanned.
// It is off by default, because a project can keep assets it uses in such a folder.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"
#include "editor/file_system/editor_file_system.h"

static const int MANY_FILES = 100;

static bool _git(const String &p_root, const Vector<String> &p_arguments, String &r_out) {
	List<String> arguments;
	for (const char *fixed : { "--no-optional-locks", "-c", "core.quotePath=false", "-C" }) {
		arguments.push_back(fixed);
	}
	arguments.push_back(p_root);
	for (const String &argument : p_arguments) {
		arguments.push_back(argument);
	}
	int code = -1;
	return OS::get_singleton()->execute("git", arguments, &r_out, &code, false) == OK && code == 0;
}

static bool _in_repository(const String &p_root) {
	for (String dir = p_root; !dir.is_empty(); dir = dir.get_base_dir()) {
		if (DirAccess::exists(dir.path_join(".git")) || FileAccess::exists(dir.path_join(".git"))) {
			return true;
		}
		if (dir == dir.get_base_dir()) {
			break;
		}
	}
	return false;
}

// Folders all of whose files git ignores, as res:// paths.
static HashSet<String> _ignored_folders(const String &p_root) {
	HashSet<String> folders;
	String out;
	if (_in_repository(p_root) && _git(p_root, { "ls-files", "--others", "--ignored", "--exclude-standard", "--directory" }, out)) {
		for (const String &line : out.replace("\r", "").split("\n", false)) {
			if (line.ends_with("/") && !line.begins_with(".godot/")) {
				folders.insert("res://" + line.trim_suffix("/"));
			}
		}
	}
	return folders;
}

bool TarragonOwner::_hook_skip_folder(const String &p_path) {
	TarragonOwner *owner = serving_owner;
	if (!owner || !owner->skip_ignored) {
		return false;
	}
	MutexLock lock(owner->ignored_mutex);
	return owner->ignored_folders.has(p_path.trim_suffix("/"));
}

// Before the first scan, and before each one that meets something new.
void TarragonOwner::_read_ignored_folders(bool p_first) {
	if (p_first) {
		for (const String &name : DirAccess::get_files_at("res://.godot/editor")) {
			had_file_cache = had_file_cache || name.begins_with("filesystem_cache");
		}
		String value;
		skip_ignored = _in_repository(root_dir) && ::_git(root_dir, { "config", "--type=bool", "--get", "tarragon.skipIgnored" }, value) && value.strip_edges() == "true";
	}
	if (!skip_ignored) {
		return;
	}
	const HashSet<String> folders = _ignored_folders(root_dir);
	MutexLock lock(ignored_mutex);
	ignored_folders = folders;
}

void TarragonOwner::_refresh_ignored_folders() {
	if (!skip_ignored) {
		return;
	}
	bool look = dirty_overflow;
	for (const String &path : dirty_paths) {
		look = look || path.get_file() == ".gitignore" || (FileAccess::exists(path) ? !EditorFileSystem::get_singleton()->find_file(path, nullptr) : DirAccess::exists(path) && !EditorFileSystem::get_singleton()->get_filesystem_path(path));
	}
	if (look) {
		_read_ignored_folders(false);
	}
}

static void _count_below(EditorFileSystemDirectory *p_dir, const HashSet<String> &p_new, HashMap<String, Pair<int, int>> &r_counts) {
	Pair<int, int> count;
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		count.first++;
		count.second += p_new.has(p_dir->get_file_path(i)) ? 1 : 0;
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_count_below(p_dir->get_subdir(i), p_new, r_counts);
		const Pair<int, int> &below = r_counts[p_dir->get_subdir(i)->get_path().trim_suffix("/")];
		count.first += below.first;
		count.second += below.second;
	}
	r_counts[p_dir->get_path().trim_suffix("/")] = count;
}

void TarragonOwner::_find_unused_imports() {
	HashSet<String> fresh;
	{
		MutexLock lock(ignored_mutex);
		SWAP(fresh, new_files);
	}
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (fresh.size() < MANY_FILES && had_file_cache) {
		return;
	}
	HashSet<String> imported;
	for (const String &path : fresh) {
		if (FileAccess::exists(path + ".import")) {
			imported.insert(path);
		}
	}
	if (!had_file_cache) {
		had_file_cache = true;
		return; // The project was never opened here, so all of it is new.
	}
	if (imported.size() < MANY_FILES) {
		return;
	}
	index.refresh();
	HashSet<String> named;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		for (const TarragonIndex::Site &site : E.value.sites) {
			const String target = TarragonIndex::resolve(site);
			// An .import file names its own source.
			if (E.key != target + ".import" && E.key != target) {
				named.insert(target);
				named.insert(site.target.trim_suffix("/"));
				// The start of a path, or a pattern for one: "res://art/tile_%02d.png".
				if (site.kind == TarragonIndex::Site::PATH && (site.target.contains_char('%') || site.target.contains_char('{') || (site.target.get_extension().is_empty() && !DirAccess::exists(site.target)))) {
					named.insert(site.target.get_base_dir());
				}
			}
		}
	}
	HashSet<String> unused;
	for (const String &path : imported) {
		bool used = named.has(path);
		for (String dir = path.get_base_dir(); !used && dir != "res://" && dir.length() > 6; dir = dir.get_base_dir()) {
			used = named.has(dir); // A script puts names together from it.
		}
		if (!used) {
			unused.insert(path);
		}
	}
	if (unused.size() < MANY_FILES) {
		return;
	}

	// The highest folder that holds nothing else.
	HashMap<String, Pair<int, int>> counts;
	_count_below(efs->get_filesystem(), unused, counts);
	HashMap<String, int> folders;
	for (const String &path : unused) {
		String folder = path.get_base_dir();
		while (folder.length() > 6) {
			const String above = folder.get_base_dir();
			const Pair<int, int> *count = counts.getptr(above.trim_suffix("/"));
			if (above.length() <= 6 || !count || count->first != count->second) {
				break;
			}
			folder = above;
		}
		folders[folder]++;
	}
	HashSet<String> ignored;
	bool asked = false;
	for (const KeyValue<String, int> &E : folders) {
		if (E.value < MANY_FILES) {
			continue;
		}
		if (!asked) {
			ignored = _ignored_folders(root_dir);
			asked = true;
		}
		bool by_git = false;
		for (String dir = E.key; dir.length() > 6; dir = dir.get_base_dir()) {
			by_git = by_git || ignored.has(dir);
		}
		Dictionary item;
		item["folder"] = E.key;
		item["files"] = E.value;
		item["ignored_by_git"] = by_git;
		item["hint"] = String("Nothing refers to them. An empty .gdignore file in the folder keeps it from being imported") + (by_git ? ", and \"git config tarragon.skipIgnored true\" does so for every folder git ignores, from the next start of the owner." : ".");
		_journal("unused_imports", E.key, JSON::stringify(item));
	}
}
