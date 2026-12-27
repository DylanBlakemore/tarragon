/**************************************************************************/
/*  tarragon_owner_doctor.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// "doctor": finds references and identities in the project that no longer
// hold, and repairs the ones that have one right answer.
//
// The rule for repairs is that the path is the reference. A uid that
// disagrees with the path next to it is brought in line with the path, except
// when the path leads nowhere and the uid still finds the file: then the file
// was moved, and the path is brought up to date.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/io/tarragon_hooks.h"
#include "editor/file_system/editor_file_system.h"

static const int CANDIDATES_SHOWN = 3;
static const int UNVERIFIABLE_SHOWN = 100;

// Gives a file a uid of its own, in the place that kind of file keeps it.
static bool _assign_uid(const String &p_path, ResourceUID::ID p_id) {
	const String uid_text = ResourceUID::get_singleton()->id_to_text(p_id);
	if (FileAccess::exists(p_path + ".import")) {
		String options;
		bool bom = false;
		if (!TarragonIndex::read_text(p_path + ".import", options, nullptr, &bom)) {
			return false;
		}
		Vector<TarragonScan::Edit> edits;
		const TarragonScan::TextFile parsed = TarragonScan::text(options);
		for (int s = 0; s < parsed.sections.size(); s++) {
			const TarragonScan::TextEntry *uid = parsed.sections[s].tag == "remap" ? parsed.find(s, "uid") : nullptr;
			if (uid && uid->string_count == 1) {
				TarragonScan::Edit edit;
				edit.start = parsed.strings[uid->first_string].content_start;
				edit.end = parsed.strings[uid->first_string].content_end;
				edit.text = uid_text;
				edits.push_back(edit);
			}
		}
		String out;
		if (edits.is_empty() || !TarragonScan::apply(options, edits, out) || TarragonIndex::write_text(p_path + ".import", out, bom) != OK) {
			return false;
		}
	} else if (FileAccess::exists(p_path + ".uid")) {
		Ref<FileAccess> sidecar = FileAccess::open(p_path + ".uid", FileAccess::WRITE);
		if (sidecar.is_null()) {
			return false;
		}
		sidecar->store_line(uid_text);
	} else if (ResourceSaver::set_uid(p_path, p_id) != OK) {
		return false;
	}
	if (ResourceUID::get_singleton()->has_id(p_id)) {
		ResourceUID::get_singleton()->set_id(p_id, p_path);
	} else {
		ResourceUID::get_singleton()->add_id(p_id, p_path);
	}
	return true;
}

// .import and .uid files whose own file is gone.
static void _find_orphans(const String &p_dir, Vector<String> &r_orphans) {
	if (FileAccess::exists(p_dir.path_join(".gdignore"))) {
		return;
	}
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_null()) {
		return;
	}
	Vector<String> folders;
	dir->list_dir_begin();
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		if (name.begins_with(".")) {
			continue;
		}
		const String path = p_dir.path_join(name);
		if (dir->current_is_dir()) {
			folders.push_back(path);
		} else if (name.ends_with(".import") || name.ends_with(".uid")) {
			if (!FileAccess::exists(path.get_basename())) {
				r_orphans.push_back(path);
			}
		}
	}
	dir->list_dir_end();
	for (const String &folder : folders) {
		_find_orphans(folder, r_orphans);
	}
}

// How many of the leading string arguments of a call name an input action.
static int _action_arguments(const String &p_function) {
	static const char *one[] = { "is_action_pressed", "is_action_just_pressed", "is_action_just_released", "is_action_released", "get_action_strength", "get_action_raw_strength", "action_press", "action_release", "is_action", "is_action_just_pressed_by_event", "is_action_just_released_by_event", nullptr };
	for (int i = 0; one[i]; i++) {
		if (p_function == one[i]) {
			return 1;
		}
	}
	if (p_function == "get_axis") {
		return 2;
	}
	if (p_function == "get_vector") {
		return 4;
	}
	return 0;
}

Dictionary TarragonOwner::_op_doctor(const Dictionary &p_params, bool &r_wrote) {
	const bool fix = p_params.get("fix", false);
	Vector<String> only;
	const Variant paths = p_params.get("paths", Variant());
	if (paths.get_type() == Variant::ARRAY) {
		for (const Variant &item : Array(paths)) {
			only.push_back(_res_path(item));
		}
	}
	auto in_scope = [&](const String &p_path) {
		if (only.is_empty()) {
			return true;
		}
		for (const String &wanted : only) {
			if (p_path == wanted || p_path.begins_with(wanted + "/")) {
				return true;
			}
		}
		return false;
	};

	Array findings;
	Array to_fix; // The findings whose repair is in the rewrite below.
	Array unverifiable;
	int unverifiable_count = 0;
	int references = 0;
	Rewrite rewrite;

	auto add = [&](const String &p_kind, bool p_error, const String &p_path, int p_line, const String &p_message, bool p_fixable) {
		Dictionary finding;
		finding["kind"] = p_kind;
		finding["severity"] = p_error ? "error" : "warning";
		finding["path"] = p_path;
		finding["line"] = p_line;
		finding["message"] = p_message;
		finding["fixable"] = p_fixable;
		findings.push_back(finding);
		return finding;
	};
	auto edit = [&](const String &p_file, int p_start, int p_end, const String &p_text) {
		TarragonScan::Edit change;
		change.start = p_start;
		change.end = p_end;
		change.text = p_text;
		rewrite.edits[p_file].push_back(change);
	};

	Vector<String> holders;
	HashMap<String, Vector<String>> by_name;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		holders.push_back(E.key);
		if (!E.key.ends_with(".import")) {
			by_name[E.key.get_file()].push_back(E.key);
		}
	}
	holders.sort();

	/* Identities */

	struct Reassign {
		String path;
		Dictionary finding;
	};
	Vector<Reassign> reassign;
	{
		HashMap<ResourceUID::ID, Vector<String>> owners;
		for (const String &path : holders) {
			const TarragonIndex::File &file = *index.get_file(path);
			if (file.uid != ResourceUID::INVALID_ID) {
				owners[file.uid].push_back(path);
			}
		}
		for (const KeyValue<ResourceUID::ID, Vector<String>> &E : owners) {
			if (E.value.size() < 2) {
				continue;
			}
			// The file the engine has under the uid keeps it.
			String keeper = ResourceUID::get_singleton()->has_id(E.key) ? ResourceUID::get_singleton()->get_id_path(E.key) : String();
			if (!E.value.has(keeper)) {
				keeper = E.value[0];
			}
			for (const String &path : E.value) {
				if (path == keeper || !in_scope(path)) {
					continue;
				}
				Reassign item;
				item.path = path;
				item.finding = add("duplicate_uid", true, path, 0, vformat("This file has the uid %s, which is also the uid of \"%s\". A reference by that uid reaches only one of them.", ResourceUID::get_singleton()->id_to_text(E.key), keeper), true);
				item.finding["fix"] = "This file gets a new uid. The other keeps the one they shared.";
				reassign.push_back(item);
			}
		}
	}

	// These repairs come before the references are looked at, so that a
	// reference to a file that gets a new uid is judged against that uid.
	int fixed = 0;
	if (fix && !reassign.is_empty()) {
		for (Reassign &item : reassign) {
			const ResourceUID::ID fresh = ResourceUID::get_singleton()->create_id_for_path(item.path);
			if (_assign_uid(item.path, fresh)) {
				item.finding["fixed"] = true;
				item.finding["new_uid"] = ResourceUID::get_singleton()->id_to_text(fresh);
				fixed++;
				// A scan reloads a changed file and keeps the uid it knew. This tells it.
				EditorFileSystem::get_singleton()->update_file(item.path);
				index.invalidate(item.path);
				_mark_dirty(item.path);
				r_wrote = true;
			}
		}
		index.refresh();
	}

	/* References */

	const String project_file = TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT);
	for (const String &holder : holders) {
		if (!in_scope(holder)) {
			continue;
		}
		const TarragonIndex::File &file = *index.get_file(holder);
		for (const TarragonIndex::Site &site : file.sites) {
			if (site.role == TarragonIndex::Site::MENTION && !file.rewrite_mentions) {
				continue;
			}
			references++;

			if (site.kind == TarragonIndex::Site::UID) {
				if (TarragonIndex::uid_path(site.target).is_empty()) {
					// A preload or extends fails to compile. A plain string may never be loaded.
					add("dangling_uid", site.role != TarragonIndex::Site::STRING && site.role != TarragonIndex::Site::IMPORT, holder, site.line, vformat("%s is the uid of no file in the project.", site.target), false);
				}
				continue;
			}

			const bool exists = FileAccess::exists(site.target) || DirAccess::exists(site.target);
			if (!site.ext_uid.is_empty()) {
				const String by_uid = TarragonIndex::uid_path(site.ext_uid);
				if (!by_uid.is_empty() && by_uid == site.target) {
					continue;
				}
				if (!by_uid.is_empty() && !exists) {
					// The file was moved and the path was left behind.
					Dictionary finding = add("stale_path", false, holder, site.line, vformat("This names \"%s\", which is gone. Its uid finds the file at \"%s\", and the engine follows the uid.", site.target, by_uid), true);
					finding["moved_to"] = by_uid;
					if (site.start >= 0) {
						edit(holder, site.start, site.end, TarragonIndex::spell(site, holder, by_uid));
					} else {
						rewrite.binary[holder][site.target] = by_uid;
					}
					to_fix.push_back(finding);
					continue;
				}
				if (exists) {
					// The uid is wrong for this path: unknown, or the uid of another file.
					const bool fixable = site.ext_uid_start >= 0;
					Dictionary finding = by_uid.is_empty()
							? add("unknown_uid", false, holder, site.line, vformat("The uid %s written next to \"%s\" is the uid of no file. The engine warns and uses the path.", site.ext_uid, site.target), fixable)
							: add("uid_mismatch", true, holder, site.line, vformat("The path says \"%s\" and the uid next to it is the uid of \"%s\". The engine loads \"%s\".", site.target, by_uid, by_uid), fixable);
					if (fixable) {
						const ResourceUID::ID right = ResourceLoader::get_resource_uid(site.target);
						if (right != ResourceUID::INVALID_ID) {
							edit(holder, site.ext_uid_start, site.ext_uid_end, ResourceUID::get_singleton()->id_to_text(right));
						} else {
							edit(holder, site.ext_uid_attr_start - 1, site.ext_uid_attr_end, String());
						}
						finding["fix"] = "The uid is replaced with the uid of the file at the path.";
						to_fix.push_back(finding);
					}
					continue;
				}
			}
			if (exists) {
				continue;
			}

			if (site.dynamic) {
				unverifiable_count++;
				if (unverifiable.size() < UNVERIFIABLE_SHOWN) {
					unverifiable.push_back(_site_entry(holder, site));
				}
				continue;
			}

			const bool hard = site.role == TarragonIndex::Site::EXT_RESOURCE || site.role == TarragonIndex::Site::PRELOAD || site.role == TarragonIndex::Site::EXTENDS || site.role == TarragonIndex::Site::INCLUDE || site.role == TarragonIndex::Site::BINARY || (site.role == TarragonIndex::Site::SETTING && holder == project_file);
			const String *moved_to = observed_moves.getptr(site.target);
			const bool fixable = moved_to && (site.start >= 0 || site.role == TarragonIndex::Site::BINARY);
			Dictionary finding = add("dangling_path", hard, holder, site.line, vformat("This %s names \"%s\", which does not exist.", TarragonIndex::role_name(site.role), site.target), fixable);
			if (moved_to) {
				finding["moved_to"] = *moved_to;
				if (site.start >= 0) {
					edit(holder, site.start, site.end, TarragonIndex::spell(site, holder, *moved_to));
					to_fix.push_back(finding);
				} else if (site.role == TarragonIndex::Site::BINARY) {
					rewrite.binary[holder][site.target] = *moved_to;
					to_fix.push_back(finding);
				}
			} else {
				const Vector<String> *same_name = by_name.getptr(site.target.get_file());
				if (same_name) {
					Array candidates;
					for (int i = 0; i < same_name->size() && i < CANDIDATES_SHOWN; i++) {
						candidates.push_back((*same_name)[i]);
					}
					finding["candidates"] = candidates;
				}
			}
		}

		for (const TarragonIndex::Problem &problem : file.problems) {
			add("duplicate_id", true, holder, problem.line, problem.message, false);
		}

		if (file.has_null) {
			ResourceReport report;
			_inspect_resource(holder, report);
			String text;
			TarragonScan::TextFile parsed;
			for (const TarragonGuard::Issue &issue : report.issues) {
				if (issue.kind != TARRAGON_LOSS_NULL_VALUE) {
					continue;
				}
				if (text.is_empty() && TarragonIndex::read_text(holder, text)) {
					parsed = TarragonScan::text(text);
				}
				const TarragonScan::TextEntry *entry = TarragonScan::find_property(parsed, issue.where, issue.detail.get_slice(": ", 0));
				Dictionary finding = add(TARRAGON_LOSS_NULL_VALUE, true, holder, issue.line, issue.message(), entry != nullptr);
				finding["node"] = issue.where;
				if (entry) {
					const int start = text.rfind_char('\n', entry->key_start) + 1;
					const int end = text.find_char('\n', entry->value_end);
					edit(holder, start, end < 0 ? text.length() : end + 1, String());
					finding["fix"] = "The line is removed, and the property has its default.";
					to_fix.push_back(finding);
				}
			}
		}
	}

	struct Orphan {
		String path;
		String adopt_to;
		Dictionary finding;
	};
	Vector<Orphan> orphans;
	{
		Vector<String> found;
		_find_orphans("res://", found);
		found.sort();
		for (const String &path : found) {
			if (!in_scope(path)) {
				continue;
			}
			const String source = path.get_basename();
			Orphan item;
			item.path = path;
			const String *moved_to = observed_moves.getptr(source);
			const String suffix = "." + path.get_extension();
			if (moved_to && FileAccess::exists(*moved_to) && !FileAccess::exists(*moved_to + suffix)) {
				item.adopt_to = *moved_to + suffix;
			}
			const bool is_uid = suffix == ".uid";
			const bool fixable = is_uid || !item.adopt_to.is_empty();
			item.finding = add("orphan_sidecar", false, path, 0, vformat("\"%s\" does not exist, so this file belongs to nothing.", source), fixable);
			if (!item.adopt_to.is_empty()) {
				item.finding["fix"] = vformat("It is moved to \"%s\", where the file went.", item.adopt_to);
			} else if (is_uid) {
				item.finding["fix"] = "It is deleted.";
			}
			orphans.push_back(item);
		}
	}

	/* Input actions */

	{
		struct Use {
			String path;
			int line = 0;
			String action;
		};
		Vector<Use> uses;
		HashSet<String> added_in_code;
		for (const String &holder : holders) {
			if (holder.get_extension().to_lower() != "gd") {
				continue;
			}
			String text;
			if (!TarragonIndex::read_text(holder, text)) {
				continue;
			}
			const Vector<TarragonScan::Token> tokens = TarragonScan::gdscript(text);
			for (int i = 0; i + 2 < tokens.size(); i++) {
				if (tokens[i].type != TarragonScan::Token::IDENTIFIER || tokens[i + 1].type != TarragonScan::Token::SYMBOL || tokens[i + 1].text != "(") {
					continue;
				}
				const bool adds = tokens[i].text == "add_action";
				const int wanted = adds ? 1 : _action_arguments(tokens[i].text);
				if (wanted == 0) {
					continue;
				}
				// The string literals that are direct arguments, in order.
				int depth = 0;
				int argument = 0;
				for (int k = i + 1; k < tokens.size() && argument < wanted; k++) {
					const TarragonScan::Token &part = tokens[k];
					if (part.type == TarragonScan::Token::SYMBOL) {
						if (part.text == "(" || part.text == "[" || part.text == "{") {
							depth++;
						} else if (part.text == ")" || part.text == "]" || part.text == "}") {
							depth--;
							if (depth == 0) {
								break;
							}
						} else if (part.text == "," && depth == 1) {
							argument++;
						}
						continue;
					}
					const bool alone = tokens[k - 1].type == TarragonScan::Token::SYMBOL && (tokens[k - 1].text == "(" || tokens[k - 1].text == ",") && k + 1 < tokens.size() && tokens[k + 1].type == TarragonScan::Token::SYMBOL && (tokens[k + 1].text == ")" || tokens[k + 1].text == ",");
					if (depth == 1 && part.type == TarragonScan::Token::STRING && alone && (part.prefix == 0 || part.prefix == '&')) {
						if (adds) {
							added_in_code.insert(part.text);
						} else if (in_scope(holder)) {
							Use use;
							use.path = holder;
							use.line = part.line;
							use.action = part.text;
							uses.push_back(use);
						}
					}
				}
			}
		}
		for (const Use &use : uses) {
			if (!ProjectSettings::get_singleton()->has_setting("input/" + use.action) && !added_in_code.has(use.action)) {
				add("unknown_action", false, use.path, use.line, vformat("The input action \"%s\" is not defined in project.godot and no script adds it. The call fails at run time.", use.action), false);
			}
		}
	}

	/* Repairs */

	if (fix) {
		Vector<Written> written;
		String error;
		if (!rewrite.edits.is_empty() || !rewrite.binary.is_empty()) {
			if (_apply_rewrite(rewrite, written, error)) {
				for (int i = 0; i < to_fix.size(); i++) {
					Dictionary finding = to_fix[i];
					finding["fixed"] = true;
					fixed++;
				}
				r_wrote = true;
			} else {
				_restore(written);
				Dictionary result = _refusal(error);
				result["findings"] = findings;
				return result;
			}
		}
		Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
		for (Orphan &item : orphans) {
			Error err = ERR_SKIP;
			if (!item.adopt_to.is_empty()) {
				err = access->rename(item.path, item.adopt_to);
				_mark_dirty(item.adopt_to.get_basename());
			} else if (item.path.ends_with(".uid")) {
				err = access->remove(item.path);
			}
			if (err == OK) {
				item.finding["fixed"] = true;
				fixed++;
				r_wrote = true;
			}
		}
	}

	int errors_left = 0;
	int fixable = 0;
	Dictionary counts;
	for (int i = 0; i < findings.size(); i++) {
		const Dictionary finding = findings[i];
		const String kind = finding["kind"];
		counts[kind] = int(counts.get(kind, 0)) + 1;
		const bool was_fixed = finding.get("fixed", false);
		if (!was_fixed && bool(finding["fixable"])) {
			fixable++;
		}
		if (!was_fixed && String(finding["severity"]) == "error") {
			errors_left++;
		}
	}

	Dictionary result;
	result["ok"] = errors_left == 0;
	result["fix"] = fix;
	result["findings"] = findings;
	result["counts"] = counts;
	result["fixed"] = fixed;
	result["fixable"] = fixable;
	result["unverifiable"] = unverifiable;
	result["unverifiable_count"] = unverifiable_count;
	result["files_checked"] = holders.size();
	result["references_checked"] = references;
	return result;
}
