/**************************************************************************/
/*  tarragon_owner_rename.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// "rename": gives a class, a member of a class, an autoload, an input action,
// a group or a node a new name and rewrites what refers to it, in scripts,
// scenes, resources and project.godot.
//
// A name is rewritten only where it is certain what it refers to. For a use in
// a script the engine is asked, with the same lookup the script editor's own
// Rename Symbol uses. A use it cannot place (a member read from an untyped
// value, a name inside a string) is listed under "unresolved" and left alone.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/editor_language.h"
#include "core/object/script_language.h"
#include "scene/main/node.h"
#include "scene/resources/packed_scene.h"

namespace {

const int UNRESOLVED_SHOWN = 200;

struct ScriptFile {
	String path;
	String text;
	String md5;
	Vector<TarragonScan::Token> tokens;
	String base; // The script this one extends, when that is a script of the project.
};

struct TextRes {
	String path;
	String text;
	String md5;
	TarragonScan::TextFile parsed;
	HashMap<String, String> ext; // The id of each ext_resource and the file it leads to.
};

struct Plan {
	HashMap<String, Vector<TarragonScan::Edit>> edits;
	HashMap<String, String> expect;
	HashSet<String> placed; // One edit a place.
	Array listed;
	Array unresolved;
	int unresolved_count = 0;
	Array notes;
	String refusal;

	bool has(const String &p_file, int p_start) const {
		return placed.has(p_file + ":" + itos(p_start));
	}

	void edit(const String &p_file, const String &p_md5, int p_start, int p_end, const String &p_text, int p_line, const String &p_kind, const String &p_from) {
		if (has(p_file, p_start)) {
			return;
		}
		placed.insert(p_file + ":" + itos(p_start));
		TarragonScan::Edit change;
		change.start = p_start;
		change.end = p_end;
		change.text = p_text;
		edits[p_file].push_back(change);
		expect[p_file] = p_md5;

		Dictionary item;
		item["path"] = p_file;
		item["line"] = p_line;
		item["kind"] = p_kind;
		item["from"] = p_from;
		item["to"] = p_text;
		listed.push_back(item);
	}

	void doubt(const String &p_file, int p_line, const String &p_text, const String &p_reason) {
		unresolved_count++;
		if (unresolved.size() >= UNRESOLVED_SHOWN) {
			return;
		}
		Dictionary item;
		item["path"] = p_file;
		item["line"] = p_line;
		item["text"] = p_text;
		item["reason"] = p_reason;
		unresolved.push_back(item);
	}
};

bool _is_symbol(const TarragonScan::Token &p_token, const char *p_text) {
	return p_token.type == TarragonScan::Token::SYMBOL && p_token.text == p_text;
}

bool _is_word(const TarragonScan::Token &p_token, const char *p_text) {
	return p_token.type == TarragonScan::Token::IDENTIFIER && p_token.text == p_text;
}

bool _declares(const TarragonScan::Token &p_token) {
	return p_token.type == TarragonScan::Token::IDENTIFIER && (p_token.text == "var" || p_token.text == "const" || p_token.text == "func" || p_token.text == "signal");
}

// True when the line holding p_offset starts in the first column, which is
// where a class puts its own members.
bool _at_class_level(const String &p_text, int p_offset) {
	int start = p_offset;
	while (start > 0 && p_text[start - 1] != '\n') {
		start--;
	}
	return start < p_text.length() && p_text[start] != ' ' && p_text[start] != '\t';
}

// The name of the function whose argument list holds token p_index.
// r_on_other is set when the call is made on some other value (a.f(...)).
String _enclosing_call(const Vector<TarragonScan::Token> &p_tokens, int p_index, bool *r_on_other = nullptr) {
	int depth = 0;
	for (int j = p_index - 1; j >= 0; j--) {
		const TarragonScan::Token &token = p_tokens[j];
		if (token.type != TarragonScan::Token::SYMBOL) {
			continue;
		}
		if (token.text == ")" || token.text == "]" || token.text == "}") {
			depth++;
		} else if (token.text == "(" || token.text == "[" || token.text == "{") {
			if (depth > 0) {
				depth--;
				continue;
			}
			if (token.text != "(" || j == 0 || p_tokens[j - 1].type != TarragonScan::Token::IDENTIFIER) {
				return String();
			}
			if (r_on_other) {
				*r_on_other = j >= 2 && _is_symbol(p_tokens[j - 2], ".") && !(j >= 3 && _is_word(p_tokens[j - 3], "self"));
			}
			return p_tokens[j - 1].text;
		}
	}
	return String();
}

bool _one_of(const String &p_word, const char **p_list) {
	for (int i = 0; p_list[i]; i++) {
		if (p_word == p_list[i]) {
			return true;
		}
	}
	return false;
}

const char *ACTION_CALLS[] = { "is_action_pressed", "is_action_just_pressed", "is_action_just_released", "is_action_released", "get_action_strength", "get_action_raw_strength", "action_press", "action_release", "is_action", "get_axis", "get_vector", "has_action", "add_action", "erase_action", "action_add_event", "action_get_events", "action_erase_event", "action_erase_events", "action_has_event", "action_set_deadzone", "action_get_deadzone", "event_is_action", nullptr };
const char *GROUP_CALLS[] = { "add_to_group", "remove_from_group", "is_in_group", "get_nodes_in_group", "get_first_node_in_group", "get_node_count_in_group", "call_group", "call_group_flags", "notify_group", "notify_group_flags", "set_group", "set_group_flags", "has_group", nullptr };
const char *NODE_CALLS[] = { "get_node", "get_node_or_null", "has_node", "get_node_and_resource", "has_node_and_resource", nullptr };

void _load_scripts(const TarragonIndex &p_index, Vector<ScriptFile> &r_scripts) {
	Vector<String> paths;
	for (const KeyValue<String, TarragonIndex::File> &E : p_index.get_files()) {
		if (E.key.get_extension().to_lower() == "gd") {
			paths.push_back(E.key);
		}
	}
	paths.sort();
	for (const String &path : paths) {
		ScriptFile file;
		file.path = path;
		if (!TarragonIndex::read_text(path, file.text, &file.md5)) {
			continue;
		}
		file.tokens = TarragonScan::gdscript(file.text);
		for (int i = 0; i + 1 < file.tokens.size(); i++) {
			if (!_is_word(file.tokens[i], "extends") || !_at_class_level(file.text, file.tokens[i].start)) {
				continue;
			}
			const TarragonScan::Token &base = file.tokens[i + 1];
			if (base.type == TarragonScan::Token::STRING) {
				if (base.text.begins_with("uid://")) {
					file.base = TarragonIndex::uid_path(base.text);
				} else if (base.text.begins_with("res://")) {
					file.base = base.text.simplify_path();
				} else {
					file.base = path.get_base_dir().path_join(base.text).simplify_path();
				}
			} else if (base.type == TarragonScan::Token::IDENTIFIER && ScriptServer::is_global_class(base.text)) {
				file.base = ScriptServer::get_global_class_path(base.text);
			}
			break;
		}
		r_scripts.push_back(file);
	}
}

void _load_text_resources(const TarragonIndex &p_index, const String &p_must_contain, Vector<TextRes> &r_files) {
	Vector<String> paths;
	for (const KeyValue<String, TarragonIndex::File> &E : p_index.get_files()) {
		const String extension = E.key.get_extension().to_lower();
		if ((extension == "tscn" || extension == "tres") && E.value.positions) {
			paths.push_back(E.key);
		}
	}
	paths.sort();
	for (const String &path : paths) {
		TextRes file;
		file.path = path;
		if (!TarragonIndex::read_text(path, file.text, &file.md5)) {
			continue;
		}
		if (!p_must_contain.is_empty() && !file.text.contains(p_must_contain)) {
			continue;
		}
		file.parsed = TarragonScan::text(file.text);
		for (int s = 0; s < file.parsed.sections.size(); s++) {
			if (file.parsed.sections[s].tag != "ext_resource") {
				continue;
			}
			String target = TarragonIndex::uid_path(file.parsed.string(s, "uid"));
			if (target.is_empty()) {
				const String written = file.parsed.string(s, "path");
				target = written.begins_with("res://") ? written.simplify_path() : path.get_base_dir().path_join(written).simplify_path();
			}
			file.ext[file.parsed.string(s, "id")] = target;
		}
		r_files.push_back(file);
	}
}

// The file an entry such as script = ExtResource("1_abc") leads to.
String _ext_target(const TextRes &p_file, int p_section, const String &p_key) {
	const TarragonScan::TextEntry *entry = p_file.parsed.find(p_section, p_key);
	if (!entry || entry->string_count != 1) {
		return String();
	}
	const TarragonScan::TextString &id = p_file.parsed.strings[entry->first_string];
	if (id.wrapper != "ExtResource") {
		return String();
	}
	const String *target = p_file.ext.getptr(id.value);
	return target ? *target : String();
}

// The path of a [node] section from the scene's root. The root is ".".
String _node_path(const TarragonScan::TextFile &p_parsed, int p_section) {
	if (!p_parsed.find(p_section, "parent")) {
		return ".";
	}
	const String parent = p_parsed.string(p_section, "parent");
	const String name = p_parsed.string(p_section, "name");
	return parent == "." ? name : parent + "/" + name;
}

String _join(const Vector<String> &p_parts) {
	String out;
	for (int i = 0; i < p_parts.size(); i++) {
		out += (i > 0 ? "/" : "") + p_parts[i];
	}
	return out.is_empty() ? String(".") : out;
}

Vector<String> _split(const String &p_node_path) {
	Vector<String> out;
	if (p_node_path != "." && !p_node_path.is_empty()) {
		for (const String &part : p_node_path.split("/")) {
			out.push_back(part);
		}
	}
	return out;
}

// Follows a node path written at p_holder, name by name. Where a step lands on
// the node at p_target, that name is replaced. Returns true when one was.
// r_resolved is the node the path ends at, or empty when it cannot be followed.
bool _respell(const String &p_text, const String &p_holder, const String &p_target, const String &p_old, const String &p_new, bool p_unique, String &r_respelled, String *r_resolved = nullptr) {
	String node_part = p_text;
	String rest;
	const int colon = p_text.find_char(':');
	if (colon >= 0) {
		node_part = p_text.left(colon);
		rest = p_text.substr(colon);
	}
	if (r_resolved) {
		*r_resolved = String();
	}
	if (node_part.begins_with("/")) {
		return false; // From the root of the running tree. No scene file decides that.
	}

	PackedStringArray names = node_part.split("/");
	Vector<String> current = _split(p_holder);
	bool changed = false;
	bool lost = false;
	for (int k = 0; k < names.size() && !lost; k++) {
		const String name = names[k];
		if (name.is_empty() || name == ".") {
			continue;
		}
		if (name == "..") {
			if (current.is_empty()) {
				lost = true;
			} else {
				current.resize(current.size() - 1);
			}
			continue;
		}
		if (name.begins_with("%")) {
			if (p_unique && name == "%" + p_old) {
				names.set(k, "%" + p_new);
				changed = true;
				current = _split(p_target);
			} else {
				lost = true;
			}
			continue;
		}
		current.push_back(name);
		if (_join(current) == p_target) {
			names.set(k, p_new);
			changed = true;
		}
	}
	r_respelled = String("/").join(names) + rest;
	if (r_resolved && !lost) {
		*r_resolved = _join(current);
	}
	return changed;
}

// The nodes of a scene whose script is one of p_family or extends one, found by
// instancing the scene. That covers nodes that get their script from an
// instanced or inherited scene, which the text of this file does not show.
bool _nodes_with_scripts(const String &p_scene, const HashSet<String> &p_family, HashSet<String> &r_nodes) {
	TarragonGuard::begin_collect(p_scene);
	Ref<PackedScene> packed = ResourceLoader::load(p_scene, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	Node *root = (packed.is_valid() && packed->can_instantiate()) ? packed->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE) : nullptr;
	if (root) {
		List<Node *> queue;
		queue.push_back(root);
		while (!queue.is_empty()) {
			Node *node = queue.front()->get();
			queue.pop_front();
			Ref<Script> script = node->get_script();
			while (script.is_valid()) {
				if (p_family.has(script->get_path())) {
					r_nodes.insert(String(root->get_path_to(node)));
					break;
				}
				script = script->get_base_script();
			}
			for (int i = 0; i < node->get_child_count(); i++) {
				queue.push_back(node->get_child(i));
			}
		}
		memdelete(root);
	}
	TarragonGuard::end_collect();
	return root != nullptr;
}

/* A name that is global in scripts: a class, an autoload */

void _plan_global_name(Plan &r_plan, const Vector<ScriptFile> &p_scripts, const String &p_old, const String &p_new, const String &p_kind) {
	for (const ScriptFile &script : p_scripts) {
		bool shadowed = false;
		for (int i = 1; i < script.tokens.size(); i++) {
			if (script.tokens[i].type == TarragonScan::Token::IDENTIFIER && script.tokens[i].text == p_old) {
				const TarragonScan::Token &before = script.tokens[i - 1];
				if (_declares(before) || _is_word(before, "class") || _is_word(before, "enum") || _is_word(before, "for")) {
					shadowed = true;
					break;
				}
			}
		}
		for (int i = 0; i < script.tokens.size(); i++) {
			const TarragonScan::Token &token = script.tokens[i];
			if (token.type != TarragonScan::Token::IDENTIFIER || token.text != p_old) {
				continue;
			}
			if (i > 0 && _is_symbol(script.tokens[i - 1], ".")) {
				r_plan.doubt(script.path, token.line, "." + p_old, "Read from another value with a dot, so it is a member of that value. Left as it is.");
			} else if (shadowed) {
				r_plan.doubt(script.path, token.line, p_old, "This script declares a name of its own that is spelled the same. Left as it is.");
			} else {
				r_plan.edit(script.path, script.md5, token.start, token.end, p_new, token.line, p_kind, p_old);
			}
		}
	}
}

/* A member of a script class */

void _plan_member(Plan &r_plan, const Vector<ScriptFile> &p_scripts, const TarragonIndex &p_index, EditorLanguage *p_language, const String &p_script, const String &p_old, const String &p_new, const String &p_wanted_kind, String &r_kind) {
	// The class and every script that extends it.
	HashMap<String, Vector<String>> extended_by;
	const ScriptFile *declaring = nullptr;
	for (const ScriptFile &script : p_scripts) {
		if (!script.base.is_empty()) {
			extended_by[script.base].push_back(script.path);
		}
		if (script.path == p_script) {
			declaring = &script;
		}
	}
	if (!declaring) {
		r_plan.refusal = vformat("%s could not be read.", p_script);
		return;
	}
	HashSet<String> family;
	Vector<String> todo;
	todo.push_back(p_script);
	while (!todo.is_empty()) {
		const String path = todo[todo.size() - 1];
		todo.resize(todo.size() - 1);
		if (family.has(path)) {
			continue;
		}
		family.insert(path);
		if (extended_by.has(path)) {
			todo.append_array(extended_by[path]);
		}
	}

	// Where each script of the family declares the name at class level.
	HashMap<String, HashSet<int>> declared_at;
	String keyword;
	for (const ScriptFile &script : p_scripts) {
		if (!family.has(script.path)) {
			continue;
		}
		for (int i = 1; i < script.tokens.size(); i++) {
			const TarragonScan::Token &token = script.tokens[i];
			if (token.type != TarragonScan::Token::IDENTIFIER || !_declares(script.tokens[i - 1]) || !_at_class_level(script.text, token.start)) {
				continue;
			}
			if (token.text == p_old) {
				declared_at[script.path].insert(token.line);
				if (script.path == p_script) {
					keyword = script.tokens[i - 1].text;
				}
			} else if (token.text == p_new) {
				r_plan.refusal = vformat("%s already declares \"%s\" on line %d.", script.path, p_new, token.line);
				return;
			}
		}
	}
	if (keyword.is_empty()) {
		r_plan.refusal = vformat("%s declares no member \"%s\" of its own. A member inherited from another class is renamed on that class.", p_script, p_old);
		return;
	}
	r_kind = keyword == "var" ? "property" : (keyword == "func" ? "method" : (keyword == "signal" ? "signal" : "constant"));
	if (!p_wanted_kind.is_empty() && p_wanted_kind != "member" && p_wanted_kind != r_kind) {
		r_plan.refusal = vformat("\"%s\" is a %s of %s, and a %s was asked for.", p_old, r_kind, p_script, p_wanted_kind);
		return;
	}

	for (const ScriptFile &script : p_scripts) {
		const bool in_family = family.has(script.path);
		for (int i = 0; i < script.tokens.size(); i++) {
			const TarragonScan::Token &token = script.tokens[i];

			if (token.type == TarragonScan::Token::STRING && token.text == p_old && i > 0 && (_is_symbol(script.tokens[i - 1], "(") || _is_symbol(script.tokens[i - 1], ","))) {
				r_plan.doubt(script.path, token.line, "\"" + p_old + "\"", vformat("A string with the old name, passed to %s(). Rewrite it by hand if it names this %s.", _enclosing_call(script.tokens, i), r_kind));
				continue;
			}
			if (token.type != TarragonScan::Token::IDENTIFIER || token.text != p_old) {
				continue;
			}
			if (in_family && i > 0 && _declares(script.tokens[i - 1]) && _at_class_level(script.text, token.start)) {
				r_plan.edit(script.path, script.md5, token.start, token.end, p_new, token.line, r_kind, p_old);
				continue;
			}

			// Ask the engine what this use refers to.
			EditorLanguage::LookupResult found;
			const String code = script.text.insert(token.start, String::chr(0xFFFF));
			const Error err = p_language->lookup_code_for_rename(code, p_old, script.path, found);
			const bool with_dot = i > 0 && _is_symbol(script.tokens[i - 1], ".");
			if (err == OK) {
				bool is_it = false;
				if (!found.script_path.is_empty() && family.has(found.script_path)) {
					switch (found.type) {
						case EditorLanguage::LookupResult::Type::CLASS_PROPERTY:
						case EditorLanguage::LookupResult::Type::CLASS_METHOD:
						case EditorLanguage::LookupResult::Type::CLASS_SIGNAL:
						case EditorLanguage::LookupResult::Type::CLASS_CONSTANT:
							is_it = found.class_member == p_old;
							break;
						case EditorLanguage::LookupResult::Type::SCRIPT_LOCATION:
							is_it = declared_at.has(found.script_path) && (declared_at[found.script_path].has(found.location) || declared_at[found.script_path].has(found.location + 1));
							break;
						default:
							break;
					}
				}
				if (is_it) {
					r_plan.edit(script.path, script.md5, token.start, token.end, p_new, token.line, r_kind, p_old);
				}
			} else if (with_dot) {
				r_plan.doubt(script.path, token.line, "." + p_old, "The value before the dot has no type the engine can tell, so this may or may not be the member. Left as it is.");
			} else if (in_family) {
				r_plan.doubt(script.path, token.line, p_old, "The engine could not tell what this name refers to. Left as it is.");
			}
		}
	}

	// Scenes and resources.
	Vector<TextRes> files;
	_load_text_resources(p_index, p_old, files);
	for (const TextRes &file : files) {
		HashSet<String> family_nodes;
		bool instanced = false;
		bool instance_failed = false;
		auto node_in_family = [&](const String &p_node) {
			if (!instanced) {
				instanced = true;
				instance_failed = !_nodes_with_scripts(file.path, family, family_nodes);
			}
			return family_nodes.has(p_node);
		};

		for (int s = 0; s < file.parsed.sections.size(); s++) {
			const TarragonScan::TextSection &section = file.parsed.sections[s];
			const int first = section.first_entry;
			const int last = section.first_entry + section.entry_count;

			if ((section.tag == "resource" || section.tag == "sub_resource") && r_kind == "property") {
				if (!family.has(_ext_target(file, s, "script"))) {
					continue;
				}
				for (int e = first; e < last; e++) {
					const TarragonScan::TextEntry &entry = file.parsed.entries[e];
					if (!entry.header && entry.key == p_old) {
						r_plan.edit(file.path, file.md5, entry.key_start, entry.key_end, p_new, entry.line, "property", p_old);
					}
				}
			} else if (section.tag == "node" && r_kind == "property") {
				for (int e = first; e < last; e++) {
					const TarragonScan::TextEntry &entry = file.parsed.entries[e];
					if (entry.header || entry.key != p_old) {
						continue;
					}
					const String node = _node_path(file.parsed, s);
					if (node_in_family(node)) {
						r_plan.edit(file.path, file.md5, entry.key_start, entry.key_end, p_new, entry.line, "property", p_old);
					} else if (instance_failed) {
						r_plan.doubt(file.path, entry.line, p_old, "The scene could not be instanced, so the script of this node is unknown. Left as it is.");
					}
				}
			} else if (section.tag == "connection" && (r_kind == "signal" || r_kind == "method")) {
				const TarragonScan::TextEntry *entry = file.parsed.find(s, r_kind == "signal" ? "signal" : "method");
				if (!entry || entry->string_count != 1 || file.parsed.strings[entry->first_string].value != p_old) {
					continue;
				}
				const TarragonScan::TextString &name = file.parsed.strings[entry->first_string];
				const String node = file.parsed.string(s, r_kind == "signal" ? "from" : "to");
				if (node_in_family(node)) {
					r_plan.edit(file.path, file.md5, name.content_start, name.content_end, p_new, name.line, "connection", p_old);
				} else if (instance_failed) {
					r_plan.doubt(file.path, name.line, p_old, "The scene could not be instanced, so the script of the connected node is unknown. Left as it is.");
				}
			}
		}

		for (const TarragonScan::TextString &text : file.parsed.strings) {
			if (r_plan.has(file.path, text.content_start)) {
				continue;
			}
			const bool node_path = text.wrapper == "NodePath" || text.prefix == '^';
			if ((node_path && (text.value.ends_with(":" + p_old) || text.value.contains(":" + p_old + ":"))) || (!node_path && text.value == p_old && file.parsed.entries[text.entry].key != "name")) {
				r_plan.doubt(file.path, text.line, text.value, vformat("A value that spells the old name, such as an animation track. Rewrite it by hand if it names this %s.", r_kind));
			}
		}
	}
}

/* An input action or a group: a name that lives in strings */

void _plan_string_name(Plan &r_plan, const Vector<ScriptFile> &p_scripts, const TarragonIndex &p_index, const String &p_old, const String &p_new, bool p_action) {
	const String kind = p_action ? "action" : "group";
	for (const ScriptFile &script : p_scripts) {
		for (int i = 0; i < script.tokens.size(); i++) {
			const TarragonScan::Token &token = script.tokens[i];
			if (token.type != TarragonScan::Token::STRING || token.text != p_old || (token.prefix != 0 && token.prefix != '&')) {
				continue;
			}
			if (token.content_end - token.content_start != token.text.length()) {
				continue;
			}
			const String call = _enclosing_call(script.tokens, i);
			if (_one_of(call, p_action ? ACTION_CALLS : GROUP_CALLS)) {
				r_plan.edit(script.path, script.md5, token.content_start, token.content_end, p_new, token.line, kind, p_old);
			} else {
				r_plan.doubt(script.path, token.line, "\"" + p_old + "\"", vformat("A string that spells the %s. It is not an argument of a call that takes one, so it was left as it is.", kind));
			}
		}
	}

	Vector<TextRes> files;
	_load_text_resources(p_index, p_old, files);
	for (const TextRes &file : files) {
		for (int s = 0; s < file.parsed.sections.size(); s++) {
			const TarragonScan::TextSection &section = file.parsed.sections[s];
			const TarragonScan::TextEntry *entry = nullptr;
			if (p_action && section.tag == "sub_resource" && file.parsed.string(s, "type") == "InputEventAction") {
				entry = file.parsed.find(s, "action");
			} else if (!p_action && section.tag == "node") {
				entry = file.parsed.find(s, "groups");
			}
			if (!entry) {
				continue;
			}
			for (int k = entry->first_string; k < entry->first_string + entry->string_count; k++) {
				const TarragonScan::TextString &text = file.parsed.strings[k];
				if (text.value == p_old) {
					r_plan.edit(file.path, file.md5, text.content_start, text.content_end, p_new, text.line, kind, p_old);
				}
			}
		}
		for (const TarragonScan::TextString &text : file.parsed.strings) {
			const String &key = file.parsed.entries[text.entry].key;
			if (text.value == p_old && !r_plan.has(file.path, text.content_start) && text.wrapper.is_empty() && key != "name" && key != "id" && key != "type") {
				r_plan.doubt(file.path, text.line, text.value, vformat("A value that spells the %s. Rewrite it by hand if it names it.", kind));
			}
		}
	}
}

/* A node */

struct ScriptUse {
	String script;
	String holder; // The node the script is on, from the root of the scene.
	String target; // The renamed node, from the same root.
	String scene;
};

// Rewrites, in one scene, everything that names the node at p_target: the
// section that defines it, or the section with which a scene that instances
// or inherits the defining scene changes it.
void _plan_node_in_scene(Plan &r_plan, const TextRes &p_scene, const String &p_target, const String &p_old, const String &p_new, bool p_unique, Vector<ScriptUse> &r_scripts) {
	const String target_after = p_target.contains("/") ? p_target.get_base_dir().path_join(p_new) : p_new;
	const String under = p_target + "/";

	auto moved = [&](const String &p_path, String &r_after) {
		if (p_path == p_target) {
			r_after = target_after;
			return true;
		}
		if (p_path.begins_with(under)) {
			r_after = target_after + p_path.substr(p_target.length());
			return true;
		}
		return false;
	};
	auto edit_path_attribute = [&](int p_section, const String &p_key) {
		const TarragonScan::TextEntry *entry = p_scene.parsed.find(p_section, p_key);
		if (!entry || entry->string_count != 1) {
			return;
		}
		const TarragonScan::TextString &text = p_scene.parsed.strings[entry->first_string];
		String after;
		if (moved(text.value, after)) {
			r_plan.edit(p_scene.path, p_scene.md5, text.content_start, text.content_end, after, text.line, "node path", text.value);
		}
	};

	HashMap<String, int> sub_resources;
	HashMap<String, Vector<String>> library_roots; // The id of an animation library and the nodes its tracks start from.

	for (int s = 0; s < p_scene.parsed.sections.size(); s++) {
		const TarragonScan::TextSection &section = p_scene.parsed.sections[s];
		if (section.tag == "sub_resource") {
			sub_resources[p_scene.parsed.string(s, "id")] = s;
		} else if (section.tag == "connection") {
			edit_path_attribute(s, "from");
			edit_path_attribute(s, "to");
		} else if (section.tag == "editable") {
			edit_path_attribute(s, "path");
		} else if (section.tag == "node") {
			const String holder = _node_path(p_scene.parsed, s);
			if (holder == p_target) {
				const TarragonScan::TextEntry *name = p_scene.parsed.find(s, "name");
				if (name && name->string_count == 1) {
					const TarragonScan::TextString &text = p_scene.parsed.strings[name->first_string];
					r_plan.edit(p_scene.path, p_scene.md5, text.content_start, text.content_end, p_new, text.line, "node", p_old);
				}
			}
			edit_path_attribute(s, "parent");

			String animation_root = "..";
			Vector<String> libraries;
			for (int e = section.first_entry; e < section.first_entry + section.entry_count; e++) {
				const TarragonScan::TextEntry &entry = p_scene.parsed.entries[e];
				if (entry.header) {
					continue;
				}
				for (int k = entry.first_string; k < entry.first_string + entry.string_count; k++) {
					const TarragonScan::TextString &text = p_scene.parsed.strings[k];
					if (text.wrapper == "NodePath" || text.prefix == '^') {
						if (entry.key == "root_node") {
							animation_root = text.value;
						}
						String respelled;
						if (text.content_end - text.content_start == text.value.length() && _respell(text.value, holder, p_target, p_old, p_new, p_unique, respelled)) {
							r_plan.edit(p_scene.path, p_scene.md5, text.content_start, text.content_end, respelled, text.line, "node path", text.value);
						}
					} else if (text.wrapper == "SubResource" && entry.key.begins_with("libraries")) {
						libraries.push_back(text.value);
					}
				}
			}
			if (!libraries.is_empty()) {
				String unused;
				String root;
				_respell(animation_root, holder, p_target, p_old, p_new, p_unique, unused, &root);
				if (!root.is_empty()) {
					for (const String &library : libraries) {
						library_roots[library].push_back(root);
					}
				}
			}
			const String script = _ext_target(p_scene, s, "script");
			if (!script.is_empty()) {
				ScriptUse use;
				use.script = script;
				use.holder = holder;
				use.target = p_target;
				use.scene = p_scene.path;
				r_scripts.push_back(use);
			}
		}
	}

	// Animation tracks name nodes from the animation player's root node.
	for (const KeyValue<String, Vector<String>> &E : library_roots) {
		if (!sub_resources.has(E.key)) {
			continue;
		}
		const TarragonScan::TextSection &library = p_scene.parsed.sections[sub_resources[E.key]];
		for (int e = library.first_entry; e < library.first_entry + library.entry_count; e++) {
			const TarragonScan::TextEntry &entry = p_scene.parsed.entries[e];
			for (int k = entry.first_string; k < entry.first_string + entry.string_count; k++) {
				const TarragonScan::TextString &animation_id = p_scene.parsed.strings[k];
				if (animation_id.wrapper != "SubResource" || !sub_resources.has(animation_id.value)) {
					continue;
				}
				const TarragonScan::TextSection &animation = p_scene.parsed.sections[sub_resources[animation_id.value]];
				for (int a = animation.first_entry; a < animation.first_entry + animation.entry_count; a++) {
					const TarragonScan::TextEntry &track = p_scene.parsed.entries[a];
					if (!track.key.begins_with("tracks/") || !track.key.ends_with("/path") || track.string_count != 1) {
						continue;
					}
					const TarragonScan::TextString &text = p_scene.parsed.strings[track.first_string];
					for (const String &root : E.value) {
						String respelled;
						if (text.content_end - text.content_start == text.value.length() && _respell(text.value, root, p_target, p_old, p_new, p_unique, respelled)) {
							r_plan.edit(p_scene.path, p_scene.md5, text.content_start, text.content_end, respelled, text.line, "animation track", text.value);
						}
					}
				}
			}
		}
	}
}

// Node paths in a script are read from the node the script is on.
void _plan_node_in_script(Plan &r_plan, const ScriptFile &p_script, const ScriptUse &p_use, const String &p_old, const String &p_new, bool p_unique) {
	for (int i = 0; i < p_script.tokens.size(); i++) {
		const TarragonScan::Token &token = p_script.tokens[i];
		String written;
		bool percent_prefix = false;
		if (token.type == TarragonScan::Token::GET_NODE) {
			written = token.text;
		} else if (token.type == TarragonScan::Token::STRING && token.content_end - token.content_start == token.text.length()) {
			if (token.prefix == '$' || token.prefix == '^') {
				written = token.text;
			} else if (token.prefix == '%') {
				written = "%" + token.text;
				percent_prefix = true;
			} else {
				bool on_other = false;
				if (!_one_of(_enclosing_call(p_script.tokens, i, &on_other), NODE_CALLS) || on_other) {
					continue;
				}
				written = token.text;
			}
		} else {
			continue;
		}
		String respelled;
		if (!_respell(written, p_use.holder, p_use.target, p_old, p_new, p_unique, respelled)) {
			continue;
		}
		if (percent_prefix) {
			respelled = respelled.substr(1);
		}
		r_plan.edit(p_script.path, p_script.md5, token.content_start, token.content_end, respelled, token.line, "node path", token.text);
	}
}

void _plan_node(Plan &r_plan, const Vector<ScriptFile> &p_scripts, const TarragonIndex &p_index, const String &p_scene, const String &p_node, const String &p_new) {
	Vector<TextRes> scenes;
	_load_text_resources(p_index, String(), scenes);
	HashMap<String, int> scene_at;
	for (int i = 0; i < scenes.size(); i++) {
		scene_at[scenes[i].path] = i;
	}
	if (!scene_at.has(p_scene)) {
		r_plan.refusal = vformat("%s is no scene in text form that could be read.", p_scene);
		return;
	}
	const TextRes &scene = scenes[scene_at[p_scene]];

	// The node has to be defined here, with no sibling already called the new name.
	int own_section = -1;
	const String parent = p_node.contains("/") ? p_node.get_base_dir() : String(".");
	for (int s = 0; s < scene.parsed.sections.size(); s++) {
		if (scene.parsed.sections[s].tag != "node") {
			continue;
		}
		const String path = _node_path(scene.parsed, s);
		if (path == p_node) {
			own_section = s;
		} else if (path != "." && p_node != "." && (path.contains("/") ? path.get_base_dir() : String(".")) == parent && path.get_file() == p_new) {
			r_plan.refusal = vformat("\"%s\" already has a child called \"%s\".", parent, p_new);
			return;
		}
	}
	if (own_section < 0) {
		r_plan.refusal = vformat("%s has no node \"%s\" of its own. A node that comes from an instanced or inherited scene is renamed in the scene that defines it.", p_scene, p_node);
		return;
	}
	const String old_name = scene.parsed.string(own_section, "name");
	const bool unique = scene.parsed.raw(scene.text, own_section, "unique_name_in_owner") == "true";

	Vector<ScriptUse> uses;
	_plan_node_in_scene(r_plan, scene, p_node, old_name, p_new, unique, uses);

	// Scenes that instance or inherit this one name its nodes through the
	// instance, and so do the scenes that instance those.
	if (p_node != ".") {
		struct Pending {
			String scene;
			String target;
		};
		Vector<Pending> pending;
		HashSet<String> visited;
		Pending start;
		start.scene = p_scene;
		start.target = p_node;
		pending.push_back(start);
		while (!pending.is_empty()) {
			const Pending current = pending[pending.size() - 1];
			pending.resize(pending.size() - 1);
			for (const TextRes &other : scenes) {
				if (!other.path.ends_with(".tscn")) {
					continue;
				}
				for (int s = 0; s < other.parsed.sections.size(); s++) {
					if (other.parsed.sections[s].tag != "node" || _ext_target(other, s, "instance") != current.scene) {
						continue;
					}
					const String instance = _node_path(other.parsed, s);
					Pending next;
					next.scene = other.path;
					next.target = instance == "." ? current.target : instance + "/" + current.target;
					if (visited.has(next.scene + "\n" + next.target)) {
						continue;
					}
					visited.insert(next.scene + "\n" + next.target);
					_plan_node_in_scene(r_plan, other, next.target, old_name, p_new, false, uses);
					pending.push_back(next);
				}
			}
		}
	}

	// Scripts on nodes of those scenes.
	HashMap<String, HashSet<String>> attached_in;
	for (const TextRes &other : scenes) {
		for (int s = 0; s < other.parsed.sections.size(); s++) {
			if (other.parsed.sections[s].tag == "node") {
				const String script = _ext_target(other, s, "script");
				if (!script.is_empty()) {
					attached_in[script].insert(other.path);
				}
			}
		}
	}
	HashSet<String> noted;
	for (const ScriptUse &use : uses) {
		for (const ScriptFile &script : p_scripts) {
			if (script.path != use.script) {
				continue;
			}
			const int before = r_plan.listed.size();
			_plan_node_in_script(r_plan, script, use, old_name, p_new, unique && use.scene == p_scene);
			if (r_plan.listed.size() > before && attached_in[script.path].size() > 1 && !noted.has(script.path)) {
				noted.insert(script.path);
				Dictionary note;
				note["path"] = script.path;
				note["message"] = vformat("This script is attached to nodes in %d scenes. Its node paths were rewritten for %s. Check that they still fit the others.", attached_in[script.path].size(), use.scene);
				r_plan.notes.push_back(note);
			}
			break;
		}
	}
}

} // namespace

Dictionary TarragonOwner::_op_rename(const Dictionary &p_params, bool &r_wrote) {
	String kind = String(p_params.get("kind", "")).to_lower();
	String old_name = String(p_params.get("from", "")).strip_edges();
	const String new_name = String(p_params.get("to", "")).strip_edges();
	const bool dry_run = p_params.get("dry_run", false);

	static const char *kinds[] = { "class", "property", "signal", "method", "member", "autoload", "action", "group", "node", nullptr };
	if (!_one_of(kind, kinds)) {
		return _refusal("\"kind\" is required: class, property, signal, method, autoload, action, group or node.");
	}
	if (old_name.is_empty() || new_name.is_empty()) {
		return _refusal("\"from\" and \"to\" are required: the name as it is and the name it gets.");
	}
	if (old_name == new_name) {
		return _refusal("The new name is the old name.");
	}

	const String project_file = TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT);
	Plan plan;
	Vector<ScriptFile> scripts;
	_load_scripts(index, scripts);

	// The key of a section of project.godot, such as an autoload's name.
	auto rename_setting = [&](const String &p_section, const String &p_kind) {
		String text;
		String md5;
		if (!TarragonIndex::read_text(project_file, text, &md5)) {
			return false;
		}
		const TarragonScan::TextFile parsed = TarragonScan::text(text);
		bool found = false;
		for (const TarragonScan::TextEntry &entry : parsed.entries) {
			if (!entry.header && parsed.sections[entry.section].tag == p_section && entry.key == old_name) {
				plan.edit(project_file, md5, entry.key_start, entry.key_end, new_name, entry.line, p_kind, old_name);
				found = true;
			}
		}
		return found;
	};

	if (kind == "class") {
		if (!ScriptServer::is_global_class(old_name)) {
			return _refusal(vformat("No script declares class_name %s.", old_name));
		}
		if (!new_name.is_valid_unicode_identifier()) {
			return _refusal(vformat("\"%s\" is no valid class name.", new_name));
		}
		if (ScriptServer::is_global_class(new_name) || ClassDB::class_exists(new_name) || ProjectSettings::get_singleton()->has_setting("autoload/" + new_name)) {
			return _refusal(vformat("\"%s\" is already the name of a class or an autoload.", new_name));
		}
		_plan_global_name(plan, scripts, old_name, new_name, "class");
		Vector<TextRes> files;
		_load_text_resources(index, old_name, files);
		for (const TextRes &file : files) {
			for (int s = 0; s < file.parsed.sections.size(); s++) {
				if (file.parsed.sections[s].tag != "gd_resource") {
					continue;
				}
				const TarragonScan::TextEntry *entry = file.parsed.find(s, "script_class");
				if (entry && entry->string_count == 1 && file.parsed.strings[entry->first_string].value == old_name) {
					const TarragonScan::TextString &text = file.parsed.strings[entry->first_string];
					plan.edit(file.path, file.md5, text.content_start, text.content_end, new_name, text.line, "script_class", old_name);
				}
			}
		}
	} else if (kind == "property" || kind == "signal" || kind == "method" || kind == "member") {
		// "Enemy.hp", or "res://enemy.gd:hp" for a script with no class_name.
		String script_path;
		String member;
		const int colon = old_name.rfind_char(':');
		const int dot = old_name.rfind_char('.');
		if (old_name.begins_with("res://") && colon > 5) {
			script_path = old_name.left(colon);
			member = old_name.substr(colon + 1);
		} else if (dot > 0) {
			const String class_name = old_name.left(dot);
			member = old_name.substr(dot + 1);
			if (!ScriptServer::is_global_class(class_name)) {
				return _refusal(vformat("No script declares class_name %s. Write the member as Class.member, or as res://script.gd:member.", class_name));
			}
			script_path = ScriptServer::get_global_class_path(class_name);
		} else {
			return _refusal("Write the member as Class.member, or as res://script.gd:member for a script with no class_name.");
		}
		if (!new_name.is_valid_unicode_identifier()) {
			return _refusal(vformat("\"%s\" is no valid name.", new_name));
		}
		ScriptLanguage *language = _language_for(script_path);
		if (!language || !language->get_editor_language()) {
			return _refusal(vformat("%s is no script the engine can analyse.", script_path));
		}
		String found_kind;
		_plan_member(plan, scripts, index, language->get_editor_language(), script_path, member, new_name, kind, found_kind);
		if (!found_kind.is_empty()) {
			kind = found_kind;
		}
		old_name = script_path + ":" + member;
	} else if (kind == "autoload") {
		if (!new_name.is_valid_unicode_identifier()) {
			return _refusal(vformat("\"%s\" is no valid autoload name.", new_name));
		}
		if (ScriptServer::is_global_class(new_name) || ClassDB::class_exists(new_name) || ProjectSettings::get_singleton()->has_setting("autoload/" + new_name)) {
			return _refusal(vformat("\"%s\" is already the name of a class or an autoload.", new_name));
		}
		if (!rename_setting("autoload", "autoload")) {
			return _refusal(vformat("project.godot has no autoload called \"%s\".", old_name));
		}
		_plan_global_name(plan, scripts, old_name, new_name, "autoload");

		// The node of an autoload sits at /root/<name>.
		const String at_root = "/root/" + old_name;
		for (const ScriptFile &script : scripts) {
			for (const TarragonScan::Token &part : script.tokens) {
				const bool is_path = part.type == TarragonScan::Token::GET_NODE || (part.type == TarragonScan::Token::STRING && part.content_end - part.content_start == part.text.length());
				if (is_path && (part.text == at_root || part.text.begins_with(at_root + "/") || part.text.begins_with(at_root + ":"))) {
					plan.edit(script.path, script.md5, part.content_start + 6, part.content_start + 6 + old_name.length(), new_name, part.line, "node path", old_name);
				}
			}
		}
		Vector<TextRes> files;
		_load_text_resources(index, at_root, files);
		for (const TextRes &file : files) {
			for (const TarragonScan::TextString &text : file.parsed.strings) {
				if (text.content_end - text.content_start == text.value.length() && (text.value == at_root || text.value.begins_with(at_root + "/") || text.value.begins_with(at_root + ":"))) {
					plan.edit(file.path, file.md5, text.content_start + 6, text.content_start + 6 + old_name.length(), new_name, text.line, "node path", old_name);
				}
			}
		}
	} else if (kind == "action") {
		if (ProjectSettings::get_singleton()->has_setting("input/" + new_name)) {
			return _refusal(vformat("There already is an input action called \"%s\".", new_name));
		}
		if (!rename_setting("input", "action")) {
			return _refusal(vformat("project.godot defines no input action called \"%s\". An action built into the engine cannot be renamed.", old_name));
		}
		_plan_string_name(plan, scripts, index, old_name, new_name, true);
	} else if (kind == "group") {
		rename_setting("global_group", "group");
		_plan_string_name(plan, scripts, index, old_name, new_name, false);
		if (plan.listed.is_empty() && plan.unresolved.is_empty()) {
			return _refusal(vformat("Nothing in the project names a group called \"%s\".", old_name));
		}
	} else if (kind == "node") {
		const String scene = _res_path(p_params.get("scene", ""));
		if (scene.is_empty()) {
			return _refusal("\"scene\" is required for a node: the res:// path of the scene that defines it.");
		}
		if (new_name.validate_node_name() != new_name || new_name.is_empty()) {
			return _refusal(vformat("\"%s\" is no valid node name.", new_name));
		}
		_plan_node(plan, scripts, index, scene, old_name.trim_prefix("./"), new_name);
	}

	if (!plan.refusal.is_empty()) {
		return _refusal(plan.refusal);
	}

	Rewrite rewrite;
	rewrite.edits = plan.edits;
	rewrite.expect = plan.expect;
	rewrite.listed = plan.listed;

	int count = 0;
	Dictionary result;
	result["ok"] = true;
	result["dry_run"] = dry_run;
	result["kind"] = kind;
	result["from"] = old_name;
	result["to"] = new_name;
	result["rewritten"] = _rewrite_summary(rewrite, count);
	result["references"] = count;
	result["unresolved"] = plan.unresolved;
	result["unresolved_count"] = plan.unresolved_count;
	if (!plan.notes.is_empty()) {
		result["notes"] = plan.notes;
	}
	if (dry_run || rewrite.edits.is_empty()) {
		return result;
	}

	Vector<Written> written;
	String error;
	if (!_apply_rewrite(rewrite, written, error)) {
		_restore(written);
		return _refusal(error);
	}
	r_wrote = true;
	return result;
}
