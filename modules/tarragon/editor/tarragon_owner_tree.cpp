/**************************************************************************/
/*  tarragon_owner_tree.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 10: checks of a commit or of the git index.
//
// The working copy is in sync and checked when this runs. What git holds differs
// from it in a few files, so only those are taken out of git, into a folder under
// .godot/tarragon/trees. The references are looked up here with the index of the
// project. The scripts and shaders that could differ are checked by a second
// process that sees the project with those files in place (tarragon_tree_check.h).
//
// Nothing here writes to the working copy or to the user's index.

#include "tarragon_owner.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"

static const uint64_t TREE_TIMEOUT_MSEC = 30 * 60 * 1000;
static const int OTHER_ERRORS_SHOWN = 20;
static const int PATHS_AT_ONCE = 100; // In one command line.
static const int ARGUMENTS_MAX = 20000; // Characters. Windows allows 32767 for a whole command line.
static const char *EMPTY_TREE = "4b825dc642cb6eb9a060e54bf8d69288fbee4904";

/* git */

// Variables a hook has around it. They name the repository of the process that
// runs the hook, and an owner started from a hook outlives it.
static const char *GIT_VARIABLES[] = { "GIT_DIR", "GIT_WORK_TREE", "GIT_PREFIX", "GIT_INDEX_FILE", "GIT_COMMON_DIR", "GIT_OBJECT_DIRECTORY", nullptr };

void TarragonOwner::_forget_git_environment() {
	for (int i = 0; GIT_VARIABLES[i]; i++) {
		if (OS::get_singleton()->has_environment(GIT_VARIABLES[i])) {
			OS::get_singleton()->unset_environment(GIT_VARIABLES[i]);
		}
	}
}

struct GitCaller {
	String root;
	String index_file;
	String error;

	bool call(const Vector<String> &p_arguments, String *r_out = nullptr, const String &p_index_file = String()) {
		List<String> arguments;
		for (const char *fixed : { "--no-optional-locks", "--literal-pathspecs", "-c", "core.quotePath=false", "-c", "core.longpaths=true", "-C" }) {
			arguments.push_back(fixed);
		}
		arguments.push_back(root);
		for (const String &argument : p_arguments) {
			arguments.push_back(argument);
		}
		const String index = p_index_file.is_empty() ? index_file : p_index_file;
		if (!index.is_empty()) {
			OS::get_singleton()->set_environment("GIT_INDEX_FILE", index);
		}
		String output;
		int code = -1;
		const Error err = OS::get_singleton()->execute("git", arguments, &output, &code, r_out == nullptr);
		if (!index.is_empty()) {
			OS::get_singleton()->unset_environment("GIT_INDEX_FILE");
		}
		if (err != OK) {
			error = "git could not be started. It has to be on the PATH of the owner.";
			return false;
		}
		if (code != 0) {
			error = vformat("git %s failed: %s", p_arguments[0], output.strip_edges().is_empty() ? "exit code " + itos(code) : output.strip_edges());
			return false;
		}
		if (r_out) {
			*r_out = output;
		}
		return true;
	}

	// Writes files of a commit, or of the index when there is none, below a folder.
	bool write_out(const String &p_commit, const Vector<String> &p_paths, const String &p_to, const String &p_index) {
		if (!p_commit.is_empty() && !call({ "read-tree", p_commit }, nullptr, p_index)) {
			return false;
		}
		for (int at = 0; at < p_paths.size();) {
			Vector<String> arguments = { "checkout-index", "--force", "--prefix=" + p_to, "--" };
			int length = 0;
			while (at < p_paths.size() && length < ARGUMENTS_MAX) {
				const String name = p_paths[at++].trim_prefix("res://");
				arguments.push_back(name);
				length += name.length() + 3;
			}
			if (!call(arguments, nullptr, p_commit.is_empty() ? String() : p_index)) {
				return false;
			}
		}
		return true;
	}

	// git writes a name with a quote, a tab or a line end in it as a C string.
	static String name_of(const String &p_text) {
		const String text = p_text.trim_suffix("\r");
		return text.begins_with("\"") && text.ends_with("\"") && text.length() > 1 ? text.substr(1, text.length() - 2).c_unescape() : text;
	}

	// The files in which two states differ, with a letter for each: A, D, M, T, U.
	bool differences(const Vector<String> &p_which, HashMap<String, char32_t> &r_files) {
		Vector<String> arguments = { "diff", "--no-ext-diff", "--no-color", "--no-renames", "--name-status", "--relative", "--ignore-submodules" };
		arguments.append_array(p_which);
		arguments.push_back("--");
		String output;
		if (!call(arguments, &output)) {
			return false;
		}
		for (const String &line : output.split("\n", false)) {
			const int tab = line.find_char('\t');
			if (tab > 0) {
				r_files["res://" + name_of(line.substr(tab + 1))] = line[0];
			}
		}
		return true;
	}
};

// A scanner or indexer can hold a new file for a moment, and Windows does not
// remove it then.
static void _remove_folder(const String &p_dir) {
	for (int i = 0; i < 20 && DirAccess::dir_exists_absolute(p_dir); i++) {
		if (i > 0) {
			OS::get_singleton()->delay_usec(25000);
		}
		Ref<DirAccess> dir = DirAccess::open(p_dir);
		if (dir.is_valid()) {
			dir->erase_contents_recursive();
		}
		dir.unref(); // It can hold the folder itself.
		DirAccess::remove_absolute(p_dir);
	}
}

static bool _comes_from_git(const String &p_path) {
	return TarragonIndex::reads_as_text(p_path) || p_path.has_extension("uid") || p_path.has_extension("gdextension");
}

/* Starting a check */

// The project as the tree has it.
struct TreeView {
	const TarragonIndex *index = nullptr;
	HashMap<String, String> shown; // Read from the scratch folder: res:// path to absolute path.
	HashSet<String> hidden; // On disk and not in the tree.
	HashSet<String> only_there; // In the tree and not on disk, and not needed as text.
	HashMap<ResourceUID::ID, String> uids; // Of the files that are shown.
	HashSet<ResourceUID::ID> uids_gone;

	bool has(const String &p_path) const {
		if (hidden.has(p_path)) {
			return false;
		}
		return shown.has(p_path) || only_there.has(p_path) || FileAccess::exists(p_path) || DirAccess::exists(p_path);
	}
	String uid_path(const String &p_text) const {
		const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(p_text);
		if (const String *path = uids.getptr(id)) {
			return *path;
		}
		if (uids_gone.has(id)) {
			return String();
		}
		return TarragonIndex::uid_path(p_text);
	}
	String resolve(const TarragonIndex::Site &p_site) const {
		if (p_site.kind == TarragonIndex::Site::UID) {
			return uid_path(p_site.target);
		}
		if (!p_site.ext_uid.is_empty()) {
			const String by_uid = uid_path(p_site.ext_uid);
			if (!by_uid.is_empty() && has(by_uid)) {
				return by_uid;
			}
		}
		return p_site.target;
	}
	bool sites_of(const String &p_path, Vector<TarragonIndex::Site> &r_sites) const {
		if (const String *path = shown.getptr(p_path)) {
			String text;
			if (!TarragonIndex::reads_as_text(p_path) || !TarragonIndex::read_text(*path, text)) {
				return false;
			}
			r_sites = TarragonIndex::scan_text(p_path, text);
			return true;
		}
		const TarragonIndex::File *file = hidden.has(p_path) ? nullptr : index->get_file(p_path);
		if (!file) {
			return false;
		}
		r_sites = file->sites;
		return true;
	}
};

static ResourceUID::ID _uid_in_text(const String &p_text, bool p_whole) {
	const String text = p_whole ? p_text.strip_edges() : p_text.get_slice("uid=\"", 1).get_slicec('"', 0);
	return text.begins_with("uid://") ? ResourceUID::get_singleton()->text_to_id(text) : ResourceUID::INVALID_ID;
}

static String _class_in_text(const String &p_text) {
	if (!p_text.contains("class_name")) {
		return String();
	}
	const Vector<TarragonScan::Token> tokens = TarragonScan::gdscript(p_text);
	for (int i = 0; i + 1 < tokens.size(); i++) {
		if (tokens[i].type == TarragonScan::Token::IDENTIFIER && tokens[i].text == "class_name" && tokens[i + 1].type == TarragonScan::Token::IDENTIFIER) {
			return tokens[i + 1].text;
		}
	}
	return String();
}

static HashMap<String, String> _autoloads_in_text(const String &p_text) {
	HashMap<String, String> found;
	const TarragonScan::TextFile parsed = TarragonScan::text(p_text);
	for (const TarragonScan::TextEntry &entry : parsed.entries) {
		if (!entry.header && entry.section >= 0 && parsed.sections[entry.section].tag == "autoload") {
			found[entry.key] = p_text.substr(entry.value_start, entry.value_end - entry.value_start);
		}
	}
	return found;
}

Dictionary TarragonOwner::_op_check_tree(PendingSync &r_sync) {
	const Dictionary &params = r_sync.op_params;
	const String commit = String(params.get("commit", "")).strip_edges();
	const bool staged = commit.is_empty();

	GitCaller git;
	git.root = root_dir;
	String prefix;
	if (!git.call({ "rev-parse", "--show-prefix" }, &prefix)) {
		return _refusal(git.error);
	}
	prefix = GitCaller::name_of(prefix.strip_edges());

	/* What the tree changes, and how the disk differs from it */

	HashMap<String, char32_t> changed;
	HashMap<String, char32_t> differs;
	String sha;
	String base;
	bool ok = true;
	if (staged) {
		git.index_file = params.get("index_file", "");
		if (!git.call({ "rev-parse", "--verify", "--quiet", "HEAD^{commit}" }, &base)) {
			base = EMPTY_TREE; // The first commit.
		}
		base = base.strip_edges();
		ok = git.differences({ "--cached", base }, changed) && git.differences({}, differs);
	} else {
		if (!git.call({ "rev-parse", "--verify", "--quiet", "--end-of-options", commit + "^{commit}" }, &sha)) {
			return _refusal(vformat("\"%s\" is no commit of this repository.", commit));
		}
		sha = sha.strip_edges();
		if (!git.call({ "rev-parse", "--verify", "--quiet", sha + "^1^{commit}" }, &base)) {
			base = EMPTY_TREE;
		}
		base = base.strip_edges();
		ok = git.differences({ base, sha }, changed) && git.differences({ sha }, differs);
	}
	String untracked;
	ok = ok && git.call({ "ls-files", "--others", "--exclude-standard" }, &untracked);
	if (!ok) {
		return _refusal(git.error);
	}

	TreeView view;
	view.index = &index;
	Vector<String> to_write;
	for (const KeyValue<String, char32_t> &E : differs) {
		if (E.value == 'U') {
			return _refusal(vformat("\"%s\" has a merge conflict, so the index holds no single version of it.", E.key));
		}
		if (E.value == 'A') {
			view.hidden.insert(E.key);
		} else if (_comes_from_git(E.key)) {
			to_write.push_back(E.key);
		} else if (E.value == 'D') {
			view.only_there.insert(E.key);
		}
	}
	for (const String &line : untracked.split("\n", false)) {
		const String path = "res://" + GitCaller::name_of(line);
		if (!differs.has(path)) {
			view.hidden.insert(path);
		}
	}

	/* The files that differ */

	const String dir = data_dir.path_join("trees").path_join(vformat("%d-%d", OS::get_singleton()->get_process_id(), next_tree_check++));
	const String files_dir = dir.path_join("files") + "/";
	DirAccess::make_dir_recursive_absolute(files_dir);
	if (!to_write.is_empty() && !git.write_out(staged ? String() : sha, to_write, files_dir, dir.path_join("index"))) {
		_remove_folder(dir);
		return _refusal(git.error);
	}
	for (const String &path : to_write) {
		const String at = files_dir + prefix + path.trim_prefix("res://");
		if (FileAccess::exists(at)) {
			view.shown[path] = at;
		} else {
			view.only_there.insert(path);
		}
	}

	// A sidecar that is left out says nothing against its file: a fresh checkout
	// makes a new one. That one has another uid, which is worth a warning.
	Array warnings;
	{
		Vector<String> sidecars;
		for (const String &path : view.hidden) {
			if ((path.has_extension("uid") || path.has_extension("import")) && !view.hidden.has(path.get_basename()) && view.has(path.get_basename())) {
				sidecars.push_back(path);
			}
		}
		sidecars.sort();
		for (const String &path : sidecars) {
			view.hidden.erase(path);
			if (changed.has(path.get_basename())) {
				Dictionary item;
				item["kind"] = "sidecar_left_out";
				item["path"] = path;
				item["message"] = vformat("\"%s\" is in the tree and this file is not. Another checkout makes one with a different uid.", path.get_basename());
				warnings.push_back(item);
			}
		}
	}

	/* Identities */

	HashSet<String> not_imported; // In the tree, with an import this project does not have.
	for (const String &path : view.hidden) {
		const TarragonIndex::File *file = index.get_file(path);
		if (file && file->uid != ResourceUID::INVALID_ID) {
			view.uids_gone.insert(file->uid);
		}
	}
	for (const KeyValue<String, String> &E : view.shown) {
		const bool sidecar = E.key.has_extension("uid") || E.key.has_extension("import");
		if (!sidecar && !_is_text_resource(E.key)) {
			continue;
		}
		const String owner = sidecar ? E.key.get_basename() : E.key;
		const String text = FileAccess::get_file_as_string(E.value);
		const ResourceUID::ID uid = _uid_in_text(sidecar ? text : text.get_slicec('\n', 0), E.key.has_extension("uid"));
		const TarragonIndex::File *file = index.get_file(owner);
		if (file && file->uid != ResourceUID::INVALID_ID && file->uid != uid) {
			view.uids_gone.insert(file->uid);
		}
		if (uid != ResourceUID::INVALID_ID) {
			view.uids[uid] = owner;
		}
		if (E.key.has_extension("import")) {
			const String output = text.contains("\npath=\"") ? text.get_slice("\npath=\"", 1).get_slicec('"', 0) : String();
			if (!output.is_empty() && !FileAccess::exists(output)) {
				not_imported.insert(owner);
			}
		}
	}
	for (const KeyValue<ResourceUID::ID, String> &E : view.uids) {
		view.uids_gone.erase(E.key);
	}

	/* References */

	HashSet<String> removed;
	for (const KeyValue<String, char32_t> &E : changed) {
		if (E.value == 'D') {
			removed.insert(E.key);
		}
	}
	Array reference_errors;
	{
		HashSet<String> holders;
		for (const KeyValue<String, char32_t> &E : changed) {
			holders.insert(E.key);
		}
		if (!view.hidden.is_empty() || !removed.is_empty()) {
			for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
				holders.insert(E.key);
			}
		}
		Vector<String> order;
		for (const String &holder : holders) {
			if (view.shown.has(holder) || index.get_file(holder)) {
				order.push_back(holder);
			}
		}
		order.sort();
		for (const String &holder : order) {
			Vector<TarragonIndex::Site> sites;
			if (!view.sites_of(holder, sites)) {
				continue;
			}
			const bool in_change = changed.has(holder);
			for (const TarragonIndex::Site &site : sites) {
				if (site.dynamic || site.role == TarragonIndex::Site::MENTION) {
					continue;
				}
				const String target = view.resolve(site);
				if (!target.is_empty() && view.has(target)) {
					continue;
				}
				const String wanted = !target.is_empty() ? target : TarragonIndex::resolve(site);
				const bool left_out = view.hidden.has(wanted);
				const bool taken_away = removed.has(wanted);
				const bool needed = site.role == TarragonIndex::Site::EXT_RESOURCE || site.role == TarragonIndex::Site::PRELOAD || site.role == TarragonIndex::Site::EXTENDS || site.role == TarragonIndex::Site::INCLUDE || (site.role == TarragonIndex::Site::SETTING && holder == "res://project.godot");
				// Any other string may name a file that is made later, unless it is there now.
				if (!left_out && !taken_away && !(needed && in_change)) {
					continue;
				}
				if (left_out && !in_change && !changed.has(wanted)) {
					continue; // The commit before this one had the same gap.
				}
				const String name = !wanted.is_empty() ? wanted : site.target;
				Dictionary item;
				item["kind"] = "reference";
				item["path"] = holder;
				item["line"] = site.line;
				item["column"] = -1;
				item["target"] = name;
				if (left_out) {
					item["message"] = vformat("This %s names \"%s\", which is on disk and %s.", TarragonIndex::role_name(site.role), name, staged ? "not staged" : "not in the commit");
				} else if (taken_away) {
					item["message"] = vformat("This %s names \"%s\", which %s.", TarragonIndex::role_name(site.role), name, staged ? "is staged for deletion" : "the commit deletes");
				} else {
					item["message"] = vformat("This %s names \"%s\", which does not exist.", TarragonIndex::role_name(site.role), name);
				}
				reference_errors.push_back(item);
			}
		}
	}

	/* What the other process has to check */

	PackedStringArray scripts_differ;
	HashSet<String> start;
	HashSet<String> resources_differ;
	HashSet<String> names;
	HashSet<String> names_gone;
	HashMap<String, String> class_at; // Path to name, of the classes the engine knows.
	for (const KeyValue<StringName, String> &E : known_classes) {
		class_at[E.value] = E.key;
	}
	const auto note_script = [&](const String &p_path, const String &p_class) {
		scripts_differ.push_back(p_path);
		const String *before = class_at.getptr(p_path);
		if ((before ? *before : String()) != p_class) {
			names.insert(before ? *before : String());
			names.insert(p_class);
		}
	};
	for (const KeyValue<String, String> &E : view.shown) {
		if (TarragonScriptCheck::handles(E.key)) {
			start.insert(E.key);
			note_script(E.key, _class_in_text(FileAccess::get_file_as_string(E.value)));
		} else {
			resources_differ.insert(E.key);
		}
	}
	for (const String &path : view.hidden) {
		if (TarragonScriptCheck::handles(path)) {
			note_script(path, String());
			for (const KeyValue<String, ScriptFacts> &E : script_facts) {
				if (E.value.used.has(path)) {
					start.insert(E.key);
				}
			}
		} else {
			resources_differ.insert(path);
		}
	}
	if (const String *project = view.shown.getptr("res://project.godot")) {
		const HashMap<String, String> there = _autoloads_in_text(FileAccess::get_file_as_string(*project));
		const HashMap<String, String> here = _autoloads_in_text(FileAccess::get_file_as_string("res://project.godot"));
		for (const KeyValue<String, String> &E : there) {
			if (!here.has(E.key) || here[E.key] != E.value) {
				names.insert(E.key);
			}
		}
		for (const KeyValue<String, String> &E : here) {
			if (!there.has(E.key)) {
				names.insert(E.key);
			}
		}
	}
	// Scripts with an error on disk because one they use is in the middle of an edit there.
	for (const String &path : scripts_differ) {
		const ScriptFacts *facts = script_facts.getptr(path);
		if (!facts || !facts->unusable) {
			continue;
		}
		for (const KeyValue<String, Vector<Diagnostic>> &E : script_errors) {
			if (!E.value.is_empty() && script_facts.has(E.key) && script_facts[E.key].used.has(path)) {
				start.insert(E.key);
			}
		}
	}
	names.erase(String());
	if (!names.is_empty()) {
		Vector<String> naming;
		_find_scripts_naming(names, naming);
		for (const String &path : naming) {
			start.insert(path);
		}
	}
	if (!resources_differ.is_empty()) {
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			if (!TarragonScriptCheck::handles(E.key)) {
				continue;
			}
			for (const TarragonIndex::Site &site : E.value.sites) {
				if (site.role == TarragonIndex::Site::PRELOAD && resources_differ.has(TarragonIndex::resolve(site))) {
					start.insert(E.key);
					break;
				}
			}
		}
	}
	// The names that the tree before this one has and this one does not. An error
	// about one of them comes from this tree, in whichever script it is.
	const auto text_in_tree = [&](const String &p_path) {
		const String *shown = view.shown.getptr(p_path);
		return removed.has(p_path) ? String() : FileAccess::get_file_as_string(shown ? *shown : p_path);
	};
	{
		Vector<String> before;
		for (const KeyValue<String, char32_t> &E : changed) {
			if (E.value != 'A' && TarragonScriptCheck::handles(E.key)) {
				before.push_back(E.key.trim_prefix("res://"));
			}
		}
		for (int from = 0; from < before.size(); from += PATHS_AT_ONCE) {
			Vector<String> arguments = { "grep", "-I", "--no-color", "--full-name", "-E", "^[^#]*class_name[[:space:]]", base, "--" };
			arguments.append_array(before.slice(from, from + PATHS_AT_ONCE));
			String text;
			if (!git.call(arguments, &text)) {
				continue; // None of them has a name.
			}
			for (const String &line : text.split("\n", false)) {
				const String rest = line.trim_prefix(base + ":" + prefix);
				const int colon = rest.find_char(':');
				if (colon < 0) {
					continue;
				}
				const String name = _class_in_text(rest.substr(colon + 1).strip_edges());
				if (name != _class_in_text(text_in_tree("res://" + rest.substr(0, colon)))) {
					names_gone.insert(name);
				}
			}
		}
		String text;
		if (changed.has("res://project.godot") && git.call({ "show", base + ":./project.godot" }, &text)) {
			const HashMap<String, String> there = _autoloads_in_text(text_in_tree("res://project.godot"));
			for (const KeyValue<String, String> &E : _autoloads_in_text(text)) {
				if (!there.has(E.key)) {
					names_gone.insert(E.key);
				}
			}
		}
	}
	names_gone.erase(String());

	// Shaders, with the includes as the tree has them.
	HashSet<String> shaders;
	{
		HashMap<String, LocalVector<String>> users;
		LocalVector<String> open;
		HashSet<String> all;
		const auto is_shader = [](const String &p_path) {
			return TarragonShaderCheck::handles(p_path) || TarragonShaderCheck::is_include(p_path);
		};
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			if (is_shader(E.key)) {
				all.insert(E.key);
			}
		}
		for (const KeyValue<String, String> &E : view.shown) {
			if (is_shader(E.key)) {
				all.insert(E.key);
				open.push_back(E.key);
			}
		}
		for (const String &path : view.hidden) {
			if (is_shader(path)) {
				open.push_back(path);
			}
		}
		if (!open.is_empty()) {
			for (const String &path : all) {
				Vector<TarragonIndex::Site> sites;
				if (view.sites_of(path, sites)) {
					for (const TarragonIndex::Site &site : sites) {
						if (site.role == TarragonIndex::Site::INCLUDE) {
							users[view.resolve(site)].push_back(path);
						}
					}
				}
			}
		}
		HashSet<String> seen;
		while (!open.is_empty()) {
			const String path = open[open.size() - 1];
			open.resize(open.size() - 1);
			if (seen.has(path)) {
				continue;
			}
			seen.insert(path);
			if (TarragonShaderCheck::handles(path) && !view.hidden.has(path)) {
				shaders.insert(path);
			}
			if (const LocalVector<String> *found = users.getptr(path)) {
				for (const String &user : *found) {
					open.push_back(user);
				}
			}
		}
	}

	TreeCheck check;
	check.client = r_sync.client;
	check.id = r_sync.id;
	check.dir = dir;
	check.started_msec = OS::get_singleton()->get_ticks_msec();
	check.asked_msec = check.started_msec;
	check.reference_errors = reference_errors;
	check.warnings = warnings;
	check.hidden = view.hidden;
	check.not_imported = not_imported;
	check.names_gone = names_gone;
	for (const KeyValue<String, char32_t> &E : changed) {
		check.changed.insert(E.key);
		if (E.value != 'D' && FileAccess::exists(E.key + ".import")) {
			check.changed.insert(E.key + ".import");
		}
	}
	check.answer["tree"] = staged ? String("staged") : sha;
	check.answer["base"] = base == EMPTY_TREE ? Variant() : Variant(base);
	check.answer["files"] = changed.size();
	check.answer["differ_from_disk"] = view.shown.size() + view.hidden.size() + view.only_there.size();

	const bool everything = params.get("all", false); // For the tests: every script and shader.
	if (everything) {
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			if (TarragonScriptCheck::handles(E.key) && !view.hidden.has(E.key)) {
				start.insert(E.key);
			} else if (TarragonShaderCheck::handles(E.key) && !view.hidden.has(E.key)) {
				shaders.insert(E.key);
			}
		}
	}

	check.base = base == EMPTY_TREE ? String() : base;
	check.prefix = prefix;
	check.changes = changed;
	for (const KeyValue<String, String> &E : view.shown) {
		check.view[E.key] = E.value;
	}
	for (const String &path : view.hidden) {
		check.view[path] = dir.path_join("absent").path_join(path.trim_prefix("res://"));
	}
	if (!start.is_empty() || !shaders.is_empty()) {
		Dictionary spec;
		PackedStringArray list;
		for (const String &path : start) {
			list.push_back(path);
		}
		list.sort();
		spec["start"] = list;
		list.clear();
		for (const String &path : shaders) {
			list.push_back(path);
		}
		list.sort();
		spec["shaders"] = list;
		list.clear();
		for (const String &path : check.changed) {
			list.push_back(path);
		}
		spec["changed"] = list;
		spec["scripts_differ"] = scripts_differ;

		PackedStringArray known;
		PackedInt64Array hashes;
		HashMap<String, int> place;
		for (const KeyValue<String, ScriptFacts> &E : script_facts) {
			place[E.key] = known.size();
			known.push_back(E.key);
			hashes.push_back(E.value.interface_hash);
		}
		Array used;
		for (const String &path : known) {
			PackedInt32Array targets;
			for (const String &target : script_facts[path].used) {
				if (const int *at = place.getptr(target)) {
					targets.push_back(*at);
				}
			}
			used.push_back(targets);
		}
		spec["known"] = known;
		spec["hashes"] = hashes;
		spec["used"] = used;

		Array uids_gone;
		for (const ResourceUID::ID id : view.uids_gone) {
			uids_gone.push_back(id);
		}
		Dictionary uids;
		for (const KeyValue<ResourceUID::ID, String> &E : view.uids) {
			uids[E.key] = E.value;
		}
		spec["uids_gone"] = uids_gone;
		spec["uids"] = uids;

		if (!_start_tree_process(check, dir, spec)) {
			_remove_folder(dir);
			return _refusal("The process that checks the tree could not be started.");
		}
		check.spec = spec;
	}
	tree_checks.push_back(check);
	r_sync.op_async = true;
	return Dictionary();
}

bool TarragonOwner::_start_tree_process(TreeCheck &r_check, const String &p_dir, const Dictionary &p_spec) {
	String lines;
	for (const KeyValue<String, String> &E : r_check.view) {
		lines += E.key + "\t" + E.value + "\n";
		if (E.key == "res://project.godot") {
			lines += root_dir.path_join("project.godot") + "\t" + E.value + "\n";
		}
	}
	{
		Ref<FileAccess> view_file = FileAccess::open(p_dir.path_join("view.txt"), FileAccess::WRITE);
		Ref<FileAccess> spec_file = FileAccess::open(p_dir.path_join("spec.bin"), FileAccess::WRITE);
		if (view_file.is_null() || spec_file.is_null()) {
			return false;
		}
		view_file->store_string(lines);
		spec_file->store_var(p_spec);
	}
	List<String> arguments;
	for (const String &argument : { String("--headless"), String("--path"), root_dir, String("--log-file"), p_dir.path_join("log.txt"), String("--tarragon-user-dir"), p_dir.path_join("user"), String("--tarragon-tree"), p_dir }) {
		arguments.push_back(argument);
	}
	ProcessID pid = 0;
	if (OS::get_singleton()->create_process(OS::get_singleton()->get_executable_path(), arguments, &pid) != OK) {
		return false;
	}
	r_check.pid = pid;
	return true;
}

// A script the tree does not touch can have an error because something it uses
// changed, or have had it before. The same scripts are checked with the files of
// the tree before this one to tell. Returns whether a process was started.
bool TarragonOwner::_start_base_check(TreeCheck &r_check) {
	if (r_check.base.is_empty() || r_check.at_base) {
		return false;
	}
	Vector<TreeError> errors;
	Array not_imported;
	_collect_tree_errors(r_check, errors, not_imported);
	HashSet<String> asked;
	PackedStringArray start;
	for (const TreeError &error : errors) {
		if (error.ours && !r_check.changed.has(error.path) && !asked.has(error.path)) {
			asked.insert(error.path);
			start.push_back(error.path);
		}
	}
	if (start.is_empty()) {
		return false;
	}

	const String dir = r_check.dir.path_join("base");
	const String files_dir = dir.path_join("files") + "/";
	DirAccess::make_dir_recursive_absolute(files_dir);
	Vector<String> to_write;
	for (const KeyValue<String, char32_t> &E : r_check.changes) {
		if (E.value == 'A') {
			r_check.view[E.key] = dir.path_join("absent").path_join(E.key.trim_prefix("res://"));
		} else if (_comes_from_git(E.key)) {
			to_write.push_back(E.key);
		} else if (!FileAccess::exists(E.key)) {
			r_check.unknown_at_base.insert(E.key);
		}
	}
	GitCaller git;
	git.root = root_dir;
	if (!to_write.is_empty() && !git.write_out(r_check.base, to_write, files_dir, dir.path_join("index"))) {
		return false; // The errors stay with this tree, which refuses rather than lets through.
	}

	Dictionary uids = r_check.spec.get("uids", Dictionary()).duplicate();
	PackedStringArray scripts_differ = r_check.spec.get("scripts_differ", PackedStringArray());
	for (const String &path : to_write) {
		const String at = files_dir + r_check.prefix + path.trim_prefix("res://");
		if (!FileAccess::exists(at)) {
			r_check.unknown_at_base.insert(path);
			continue;
		}
		r_check.view[path] = at;
		const bool sidecar = path.has_extension("uid") || path.has_extension("import");
		if (sidecar || _is_text_resource(path)) {
			const String text = FileAccess::get_file_as_string(at);
			const ResourceUID::ID uid = _uid_in_text(sidecar ? text : text.get_slicec('\n', 0), path.has_extension("uid"));
			if (uid != ResourceUID::INVALID_ID) {
				uids[uid] = sidecar ? path.get_basename() : path;
			}
		}
	}
	for (const KeyValue<String, char32_t> &E : r_check.changes) {
		if (TarragonScriptCheck::handles(E.key) && !scripts_differ.has(E.key)) {
			scripts_differ.push_back(E.key);
		}
	}
	Dictionary spec;
	spec["start"] = start;
	spec["scripts_differ"] = scripts_differ;
	spec["uids"] = uids;
	r_check.at_base = true;
	r_check.started_msec = OS::get_singleton()->get_ticks_msec(); // Its own time limit.
	return _start_tree_process(r_check, dir, spec);
}

/* Answering */

void TarragonOwner::_process_tree_checks() {
	for (int i = 0; i < tree_checks.size();) {
		TreeCheck &check = tree_checks.write[i];
		if (check.pid != 0 && OS::get_singleton()->is_process_running(check.pid)) {
			if (OS::get_singleton()->get_ticks_msec() - check.started_msec > TREE_TIMEOUT_MSEC) {
				OS::get_singleton()->kill(check.pid);
				check.timed_out = true;
			}
			i++;
			continue;
		}
		if (!check.has_found) {
			check.has_found = true;
			if (check.pid != 0) {
				const String path = check.dir.path_join("result.json");
				if (FileAccess::exists(path)) {
					check.found = JSON::parse_string(FileAccess::get_file_as_string(path));
				}
			} else {
				check.found["scripts"] = Dictionary(); // Nothing differs from what the owner checked.
			}
			if (check.found.has("scripts") && _start_base_check(check)) {
				i++;
				continue;
			}
		} else if (check.at_base) {
			const String path = check.dir.path_join("base").path_join("result.json");
			if (FileAccess::exists(path)) {
				const Dictionary at_base = JSON::parse_string(FileAccess::get_file_as_string(path));
				check.found_at_base = at_base.get("scripts", Dictionary());
			}
		}
		_finish_tree_check(check);
		tree_checks.remove_at(i);
	}
}

// The script errors of the tree: what the other process found, and for scripts it
// had no reason to look at, what the owner knows.
void TarragonOwner::_collect_tree_errors(const TreeCheck &p_check, Vector<TreeError> &r_errors, Array &r_not_imported) const {
	const Dictionary scripts = p_check.found.get("scripts", Dictionary());
	const auto add = [&](TreeError p_error) {
		for (const String &path : p_check.not_imported) {
			if (p_error.message.contains("\"" + path + "\"")) {
				if (!r_not_imported.has(path)) {
					r_not_imported.push_back(path);
				}
				return; // Another version of an asset, which only an import can tell about.
			}
		}
		for (const String &name : p_check.names_gone) {
			p_error.ours = p_error.ours || p_error.message.contains("\"" + name + "\"");
		}
		if (p_error.ours && !p_check.changed.has(p_error.path) && p_check.found_at_base.has(p_error.path)) {
			bool certain = true;
			for (const String &path : p_check.unknown_at_base) {
				certain = certain && !p_error.message.contains(path);
			}
			const Dictionary entry = p_check.found_at_base[p_error.path];
			for (const Variant &error : Array(entry["errors"])) {
				const Dictionary item = error;
				if (certain && int(item["line"]) == p_error.line && String(item["message"]) == p_error.message) {
					p_error.ours = false;
				}
			}
		}
		r_errors.push_back(p_error);
	};

	Vector<String> paths;
	for (const KeyValue<Variant, Variant> &E : scripts) {
		paths.push_back(E.key);
	}
	for (const KeyValue<String, Vector<Diagnostic>> &E : script_errors) {
		if (!scripts.has(E.key) && !p_check.hidden.has(E.key)) {
			paths.push_back(E.key);
		}
	}
	paths.sort();
	for (const String &path : paths) {
		TreeError error;
		error.path = path;
		if (scripts.has(path)) {
			const Dictionary entry = scripts[path];
			error.ours = entry["uses_changed"];
			error.users = entry["users"];
			for (const Variant &found : Array(entry["errors"])) {
				const Dictionary item = found;
				error.line = item["line"];
				error.column = item["column"];
				error.message = item["message"];
				add(error);
				error.users = 0;
			}
			continue;
		}
		error.ours = p_check.changed.has(path);
		if (const ScriptFacts *facts = script_facts.getptr(path)) {
			for (const String &other : facts->used) {
				error.ours = error.ours || p_check.changed.has(other);
			}
		}
		for (const Diagnostic &found : script_errors[path]) {
			error.line = found.line;
			error.column = found.column;
			error.message = found.message;
			add(error);
		}
	}
}

void TarragonOwner::_finish_tree_check(TreeCheck &r_check) {
	const Dictionary &found = r_check.found;
	if (!found.has("scripts")) {
		const Array tail = _log_tail(r_check.dir.path_join("log.txt"), 12);
		String log;
		for (const Variant &line : tail) {
			log += "\n" + String(line);
		}
		_remove_folder(r_check.dir);
		server.reply_error(r_check.client, r_check.id, TarragonServer::RPC_REFUSED, (r_check.timed_out ? String("The check of the tree took too long and was ended.") : String("The process that checked the tree ended without an answer.")) + log, TarragonServer::EXIT_UNAVAILABLE);
		return;
	}
	_remove_folder(r_check.dir); // Before the answer, so that whoever gets it finds no trace.
	const Dictionary scripts = found.get("scripts", Dictionary());
	const Dictionary shaders = found.get("shaders", Dictionary());

	Array errors;
	Array others; // Not the doing of this tree: the one before it has them too.
	int other_count = 0;
	Array not_imported;
	const auto put = [&](const Dictionary &p_item, bool p_ours) {
		if (p_ours) {
			errors.push_back(p_item);
		} else if (other_count++ < OTHER_ERRORS_SHOWN) {
			others.push_back(p_item);
		}
	};
	HashSet<String> said; // path:line of the script and shader errors.

	Vector<TreeError> script_items;
	_collect_tree_errors(r_check, script_items, not_imported);
	for (const TreeError &error : script_items) {
		Dictionary item;
		item["kind"] = "script";
		item["path"] = error.path;
		item["line"] = error.line;
		item["column"] = error.column;
		item["message"] = error.message;
		if (error.users > 0) {
			item["users_not_checked"] = error.users;
		}
		said.insert(error.path + ":" + itos(error.line));
		put(item, error.ours);
	}

	const auto put_shader = [&](const String &p_path, int p_line, const String &p_message, const String &p_source, int p_source_line) {
		Dictionary item;
		item["kind"] = "shader";
		item["path"] = p_path;
		item["line"] = p_line;
		item["column"] = -1;
		item["message"] = p_message;
		if (p_source != p_path) {
			item["source"] = p_source;
			item["source_line"] = p_source_line;
		}
		said.insert(p_path + ":" + itos(p_line));
		// A missing include is named in the message.
		bool ours = r_check.changed.has(p_path) || r_check.changed.has(p_source);
		for (const String &path : r_check.changed) {
			ours = ours || (TarragonShaderCheck::is_include(path) && p_message.contains(path));
		}
		put(item, ours);
	};
	for (const KeyValue<Variant, Variant> &E : shaders) {
		const Dictionary entry = E.value;
		if (!bool(entry["valid"])) {
			put_shader(E.key, entry["line"], entry["message"], entry["source"], entry["source_line"]);
		}
	}
	for (const KeyValue<String, TarragonShaderCheck::Result> &E : shader_errors) {
		if (!shaders.has(E.key) && !r_check.hidden.has(E.key)) {
			put_shader(E.key, E.value.line, E.value.text(E.key), E.value.source, E.value.source_line);
		}
	}

	for (const Variant &error : r_check.reference_errors) {
		const Dictionary item = error;
		if (!said.has(String(item["path"]) + ":" + String(item["line"]))) {
			errors.push_back(item);
		}
	}

	Dictionary answer = r_check.answer;
	answer["ok"] = errors.is_empty();
	answer["errors"] = errors;
	if (other_count > 0) {
		answer["other_errors"] = others;
		answer["other_error_count"] = other_count;
	}
	if (!r_check.warnings.is_empty()) {
		answer["warnings"] = r_check.warnings;
	}
	if (!not_imported.is_empty()) {
		answer["not_imported"] = not_imported;
	}
	Dictionary checked;
	checked["scripts"] = scripts.size();
	checked["shaders"] = shaders.size();
	checked["ms"] = OS::get_singleton()->get_ticks_msec() - r_check.asked_msec;
	answer["checked"] = checked;
	server.reply(r_check.client, r_check.id, answer, errors.is_empty() ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
}
