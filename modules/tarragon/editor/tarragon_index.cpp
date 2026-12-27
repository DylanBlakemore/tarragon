/**************************************************************************/
/*  tarragon_index.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_index.h"

#include "tarragon_read_ahead.h"

#include "tarragon_crash.h"

#include "core/crypto/crypto_core.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/string/char_utils.h"
#include "editor/file_system/editor_file_system.h"

// A text file larger than this is handled through the engine's own dependency
// list, which gives no positions.
static const int64_t TEXT_LIMIT_BYTES = 32 * 1024 * 1024;

bool TarragonIndex::reads_as_text(const String &p_path) {
	static const char *extensions[] = { "gd", "tscn", "tres", "gdshader", "gdshaderinc", "cfg", "godot", "import", "json", "txt", "md", "yml", "yaml", "toml", "xml", "ini", "csv", nullptr };
	const String extension = p_path.get_extension().to_lower();
	for (int i = 0; extensions[i]; i++) {
		if (extension == extensions[i]) {
			return true;
		}
	}
	return false;
}

bool TarragonIndex::read_text(const String &p_path, String &r_text, String *r_md5, bool *r_bom) {
	Error err = OK;
	const Vector<uint8_t> bytes = FileAccess::get_file_as_bytes(p_path, &err);
	if (err != OK) {
		return false;
	}
	if (r_md5) {
		uint8_t hash[16];
		CryptoCore::md5(bytes.ptr(), bytes.size(), hash);
		*r_md5 = String::hex_encode_buffer(hash, 16);
	}
	int offset = 0;
	if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
		offset = 3;
	}
	if (r_bom) {
		*r_bom = offset == 3;
	}
	r_text = String();
	if (bytes.size() > offset) {
		// Text that is no valid UTF-8 would come back changed from a rewrite.
		if (r_text.append_utf8((const char *)bytes.ptr() + offset, bytes.size() - offset) != OK) {
			return false;
		}
	}
	return true;
}

Error TarragonIndex::write_text(const String &p_path, const String &p_text, bool p_bom) {
	Error err = OK;
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE, &err);
	if (file.is_null()) {
		return err == OK ? ERR_CANT_OPEN : err;
	}
	if (p_bom) {
		file->store_8(0xEF);
		file->store_8(0xBB);
		file->store_8(0xBF);
	}
	TarragonCrash::wrote("wrote " + p_path);
	file->store_string(p_text);
	return file->get_error() == OK || file->get_error() == ERR_FILE_EOF ? OK : file->get_error();
}

String TarragonIndex::role_name(Site::Role p_role) {
	switch (p_role) {
		case Site::EXT_RESOURCE:
			return "ext_resource";
		case Site::PRELOAD:
			return "preload";
		case Site::EXTENDS:
			return "extends";
		case Site::INCLUDE:
			return "include";
		case Site::STRING:
			return "string";
		case Site::SETTING:
			return "setting";
		case Site::IMPORT:
			return "import";
		case Site::BINARY:
			return "binary";
		case Site::MENTION:
			return "mention";
	}
	return String();
}

String TarragonIndex::uid_path(const String &p_uid_text) {
	if (!p_uid_text.begins_with("uid://")) {
		return String();
	}
	const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(p_uid_text);
	if (id == ResourceUID::INVALID_ID || !ResourceUID::get_singleton()->has_id(id)) {
		return String();
	}
	return ResourceUID::get_singleton()->get_id_path(id);
}

String TarragonIndex::resolve(const Site &p_site) {
	if (p_site.kind == Site::UID) {
		return uid_path(p_site.target);
	}
	if (!p_site.ext_uid.is_empty()) {
		const String by_uid = uid_path(p_site.ext_uid);
		if (!by_uid.is_empty()) {
			return by_uid;
		}
	}
	return p_site.target;
}

// p_target as written from a file in p_from_dir. String::path_to_file() is not
// used: it answers "./name" for a file in the same folder and goes up one
// folder too many from the project root.
static String _relative_path(const String &p_from_dir, const String &p_target) {
	const Vector<String> from = p_from_dir.trim_prefix("res://").split("/", false);
	const Vector<String> to = p_target.trim_prefix("res://").split("/", false);
	int common = 0;
	while (common < from.size() && common < to.size() - 1 && from[common] == to[common]) {
		common++;
	}
	String out;
	for (int i = common; i < from.size(); i++) {
		out += "../";
	}
	for (int i = common; i < to.size(); i++) {
		out += (i > common ? "/" : "") + to[i];
	}
	return out;
}

String TarragonIndex::spell(const Site &p_site, const String &p_holder, const String &p_target) {
	String out = p_target;
	if (p_site.relative) {
		out = _relative_path(p_holder.get_base_dir(), p_target);
		if (p_site.raw.begins_with("./") && !out.begins_with(".")) {
			out = "./" + out;
		}
	}
	return (p_site.raw_string || p_site.role == Site::MENTION) ? out : TarragonScan::escape(out);
}

/* Reading one file */

// Records p_value as a reference when it is a project path or a uid.
// p_content_start is where the value starts in the file, or -1 when the text
// in the file is spelled differently from the value (it has escapes).
bool TarragonIndex::_add_path(File &r_file, Site p_site, const String &p_holder, const String &p_value, int p_content_start, bool p_may_be_relative) {
	String value = p_value;
	int offset = 0;
	if (value.begins_with("*")) { // An autoload that is a singleton.
		value = value.substr(1);
		offset = 1;
	}

	const int sub = value.find("::");
	String base = sub >= 0 ? value.left(sub) : value;

	if (base.begins_with("uid://")) {
		if (base.length() <= 6) {
			return false;
		}
		// A uid is lower-case letters and digits. Anything else is text that
		// starts the same way, such as a pattern that matches uids.
		for (int i = 6; i < base.length(); i++) {
			if (!is_ascii_lower_case(base[i]) && !is_digit(base[i])) {
				return false;
			}
		}
		p_site.kind = Site::UID;
		p_site.target = base;
	} else {
		const bool absolute = base.begins_with("res://");
		if (!absolute && (!p_may_be_relative || base.is_empty() || base.contains("://") || base.begins_with("/"))) {
			return false;
		}
		while (base.length() > (absolute ? 6 : 1) && base.ends_with("/")) {
			base = base.left(base.length() - 1);
		}
		if (absolute && (base.length() <= 6 || base[6] == ' ')) {
			return false; // The project root itself, or a sentence about paths.
		}
		p_site.kind = Site::PATH;
		p_site.relative = !absolute;
		p_site.target = absolute ? base.simplify_path() : p_holder.get_base_dir().path_join(base).simplify_path();
	}
	p_site.raw = base;
	if (p_content_start >= 0) {
		p_site.start = p_content_start + offset;
		p_site.end = p_site.start + base.length();
	}
	r_file.sites.push_back(p_site);
	return true;
}

void TarragonIndex::_scan_script(const String &p_path, const String &p_text, File &r_file) {
	const Vector<TarragonScan::Token> tokens = TarragonScan::gdscript(p_text);
	for (int i = 0; i < tokens.size(); i++) {
		const TarragonScan::Token &token = tokens[i];
		if (token.type != TarragonScan::Token::STRING || token.prefix == '$' || token.prefix == '%' || token.prefix == '^') {
			continue;
		}
		const TarragonScan::Token *before = i > 0 ? &tokens[i - 1] : nullptr;
		const TarragonScan::Token *before2 = i > 1 ? &tokens[i - 2] : nullptr;
		const TarragonScan::Token *after = i + 1 < tokens.size() ? &tokens[i + 1] : nullptr;
		const TarragonScan::Token *after2 = i + 2 < tokens.size() ? &tokens[i + 2] : nullptr;

		const bool preload = before && before2 && before->type == TarragonScan::Token::SYMBOL && before->text == "(" && before2->type == TarragonScan::Token::IDENTIFIER && before2->text == "preload";
		const bool extends = before && before->type == TarragonScan::Token::IDENTIFIER && before->text == "extends";

		Site site;
		site.line = token.line;
		site.raw_string = token.raw;
		site.role = preload ? Site::PRELOAD : (extends ? Site::EXTENDS : Site::STRING);

		const bool joined_before = before && before->type == TarragonScan::Token::SYMBOL && (before->text == "+" || before->text == "%");
		const bool joined_after = after && after->type == TarragonScan::Token::SYMBOL && (after->text == "+" || after->text == "%");
		const bool built_after = after && after2 && after->type == TarragonScan::Token::SYMBOL && after->text == "." && after2->type == TarragonScan::Token::IDENTIFIER && (after2->text == "format" || after2->text == "path_join" || after2->text == "replace");
		site.dynamic = joined_before || joined_after || built_after || token.text.contains("%s") || token.text.contains("%d") || token.text.contains("{");

		const bool plain = token.content_end - token.content_start == token.text.length();
		_add_path(r_file, site, p_path, token.text, plain ? token.content_start : -1, preload || extends);
	}
}

void TarragonIndex::_scan_text_resource(const String &p_path, const String &p_text, File &r_file) {
	const TarragonScan::TextFile parsed = TarragonScan::text(p_text);
	HashMap<String, int> ids;

	for (int s = 0; s < parsed.sections.size(); s++) {
		const TarragonScan::TextSection &section = parsed.sections[s];
		if (section.tag == "gd_scene" || section.tag == "gd_resource") {
			continue; // The uid there is the file's own.
		}
		if (section.tag == "ext_resource" || section.tag == "sub_resource") {
			const String id = section.tag + " \"" + parsed.string(s, "id") + "\"";
			if (ids.has(id)) {
				Problem problem;
				problem.line = section.line;
				problem.message = vformat("The id of %s is used twice in this file, first on line %d. The engine keeps one of the two.", id, ids[id]);
				r_file.problems.push_back(problem);
			} else {
				ids[id] = section.line;
			}
		}
		if (section.tag == "ext_resource") {
			const TarragonScan::TextEntry *path = parsed.find(s, "path");
			if (path && path->string_count == 1) {
				const TarragonScan::TextString &text = parsed.strings[path->first_string];
				Site site;
				site.role = Site::EXT_RESOURCE;
				site.line = text.line;
				site.where = parsed.string(s, "id");
				const TarragonScan::TextEntry *uid = parsed.find(s, "uid");
				if (uid && uid->string_count == 1) {
					const TarragonScan::TextString &uid_text = parsed.strings[uid->first_string];
					site.ext_uid = uid_text.value;
					site.ext_uid_start = uid_text.content_start;
					site.ext_uid_end = uid_text.content_end;
					site.ext_uid_attr_start = uid->key_start;
					site.ext_uid_attr_end = uid->value_end;
				}
				const bool plain = text.content_end - text.content_start == text.value.length();
				_add_path(r_file, site, p_path, text.value, plain ? text.content_start : -1, true);
			}
			continue;
		}
		for (int e = section.first_entry; e < section.first_entry + section.entry_count; e++) {
			const TarragonScan::TextEntry &entry = parsed.entries[e];
			if (entry.value_end - entry.value_start == 4 && p_text.substr(entry.value_start, 4) == "null") {
				r_file.has_null = true;
			}
			for (int k = entry.first_string; k < entry.first_string + entry.string_count; k++) {
				const TarragonScan::TextString &text = parsed.strings[k];
				if (text.value.length() < 7) {
					continue;
				}
				Site site;
				site.role = Site::STRING;
				site.line = text.line;
				site.where = entry.key;
				const bool plain = text.content_end - text.content_start == text.value.length();
				_add_path(r_file, site, p_path, text.value, plain ? text.content_start : -1, false);
			}
		}
	}
}

void TarragonIndex::_scan_settings(const String &p_path, const String &p_text, File &r_file, Site::Role p_role, const String &p_only_section) {
	const TarragonScan::TextFile parsed = TarragonScan::text(p_text);
	for (const TarragonScan::TextString &text : parsed.strings) {
		if (text.value.length() < 7) {
			continue;
		}
		const TarragonScan::TextEntry &entry = parsed.entries[text.entry];
		const String &tag = parsed.sections[entry.section].tag;
		if (!p_only_section.is_empty() && tag != p_only_section) {
			continue;
		}
		Site site;
		site.role = p_role;
		site.line = text.line;
		site.where = tag.is_empty() ? entry.key : tag + "/" + entry.key;
		const bool plain = text.content_end - text.content_start == text.value.length();
		_add_path(r_file, site, p_path, text.value, plain ? text.content_start : -1, false);
	}
}

void TarragonIndex::_scan_shader(const String &p_path, const String &p_text, File &r_file) {
	for (const TarragonScan::Include &include : TarragonScan::shader_includes(p_text)) {
		Site site;
		site.role = Site::INCLUDE;
		site.line = include.line;
		site.raw_string = true; // Shader strings have no escapes.
		_add_path(r_file, site, p_path, include.value, include.content_start, true);
	}
}

void TarragonIndex::_scan_mentions(const String &p_text, File &r_file) {
	static const String terminators = " \t\r\n\"'`<>()[]{},;|\\*?";
	int at = 0;
	int line = 1;
	int counted_to = 0;
	while (true) {
		const int found = p_text.find("res://", at);
		if (found < 0) {
			break;
		}
		int end = found + 6;
		while (end < p_text.length() && !terminators.contains(String::chr(p_text[end]))) {
			end++;
		}
		while (end > found + 6 && (p_text[end - 1] == '.' || p_text[end - 1] == ':')) {
			end--; // The full stop of a sentence.
		}
		for (int i = counted_to; i < found; i++) {
			if (p_text[i] == '\n') {
				line++;
			}
		}
		counted_to = found;
		Site site;
		site.role = Site::MENTION;
		site.line = line;
		_add_path(r_file, site, String(), p_text.substr(found, end - found), found, false);
		at = MAX(end, found + 6);
	}
}

void TarragonIndex::_scan_binary(const String &p_path, File &r_file) {
	List<String> dependencies;
	ResourceLoader::get_dependencies(p_path, &dependencies, true);
	for (const String &dependency : dependencies) {
		// "uid::type::path", or "path::type" when the file has no uid for it.
		const PackedStringArray parts = dependency.split("::");
		Site site;
		site.role = Site::BINARY;
		String path = parts[0];
		if (parts[0].begins_with("uid://")) {
			site.ext_uid = parts[0];
			path = parts.size() >= 3 ? parts[2] : String();
		}
		if (path.is_empty()) {
			site.kind = Site::UID;
			site.target = site.ext_uid;
			site.raw = site.ext_uid;
			site.ext_uid = String();
			r_file.sites.push_back(site);
		} else {
			_add_path(r_file, site, p_path, path, -1, true);
		}
	}
}

void TarragonIndex::_scan(const String &p_path, const String &p_text, File &r_file) {
	const String extension = p_path.get_extension().to_lower();
	r_file.positions = true;
	if (extension == "gd") {
		_scan_script(p_path, p_text, r_file);
	} else if (extension == "tscn" || extension == "tres") {
		_scan_text_resource(p_path, p_text, r_file);
	} else if (extension == "gdshader" || extension == "gdshaderinc") {
		_scan_shader(p_path, p_text, r_file);
	} else if (extension == "import") {
		_scan_settings(p_path, p_text, r_file, Site::IMPORT, "params");
	} else if (extension == "cfg" || extension == "godot") {
		_scan_settings(p_path, p_text, r_file, Site::SETTING, String());
	} else {
		_scan_mentions(p_text, r_file);
		r_file.rewrite_mentions = extension != "md" && extension != "txt";
	}
}

Vector<TarragonIndex::Site> TarragonIndex::scan_text(const String &p_path, const String &p_text) {
	File file;
	_scan(p_path, p_text, file);
	return file.sites;
}

/* Keeping up with the project */

bool TarragonIndex::_update(const String &p_path, ResourceUID::ID p_uid, uint64_t p_modified, bool p_imported) {
	File *known = files.getptr(p_path);
	if (known && !stale.has(p_path) && known->modified == p_modified) {
		known->seen = true;
		known->uid = p_uid;
		return false;
	}

	File file;
	file.modified = p_modified;
	file.uid = p_uid;
	file.seen = true;

	const String extension = p_path.get_extension().to_lower();
	const bool text_resource = extension == "tscn" || extension == "tres";
	bool as_text = reads_as_text(p_path);
	if (as_text && text_resource && FileAccess::get_size(p_path) > TEXT_LIMIT_BYTES) {
		as_text = false;
	}

	if (as_text) {
		String text;
		if (read_text(p_path, text, &file.md5)) {
			_scan(p_path, text, file);
		}
	} else if (!p_imported) {
		// A binary resource starts with one of two four-letter marks. The source of
		// an import never is one, and opening every image and sound of a large
		// project takes minutes when a virus scanner looks at each of them.
		bool resource = text_resource;
		if (!resource) {
			Ref<FileAccess> probe = FileAccess::open(p_path, FileAccess::READ);
			if (probe.is_valid() && probe->get_length() >= 4) {
				uint8_t mark[4];
				probe->get_buffer(mark, 4);
				resource = mark[0] == 'R' && mark[1] == 'S' && (mark[2] == 'R' || mark[2] == 'C') && mark[3] == 'C';
			}
		}
		if (resource) {
			_scan_binary(p_path, file);
		}
	}
	files[p_path] = file;
	files_read++;
	return true;
}

void TarragonIndex::_visit(EditorFileSystemDirectory *p_dir, Vector<String> *r_added) {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		const String path = p_dir->get_file_path(i);
		const bool known = files.has(path);
		const bool as_text = reads_as_text(path);
		const String sidecar = path + ".import";
		const bool side_known = !as_text && files.has(sidecar) && !stale.has(sidecar);
		const bool has_side = !as_text && (side_known || FileAccess::exists(sidecar));
		const bool read = _update(path, p_dir->get_file_uid(i), p_dir->get_file_modified_time(i), has_side);
		if (!known && r_added) {
			r_added->push_back(path);
		}
		if (as_text) {
			continue;
		}
		// The import options of an asset can name other files.
		if (side_known && !read) {
			files[sidecar].seen = true;
		} else if (FileAccess::exists(sidecar)) {
			_update(sidecar, ResourceUID::INVALID_ID, FileAccess::get_modified_time(sidecar));
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_visit(p_dir->get_subdir(i), r_added);
	}
}

// The files the first refresh reads, in its order.
void TarragonIndex::_list(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		const String path = p_dir->get_file_path(i);
		r_paths.push_back(reads_as_text(path) ? path : path + ".import");
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_list(p_dir->get_subdir(i), r_paths);
	}
}

void TarragonIndex::refresh(Vector<Gone> *r_gone, Vector<String> *r_added) {
	TarragonReadAhead ahead;
	if (!built) {
		Vector<String> paths;
		_list(EditorFileSystem::get_singleton()->get_filesystem(), paths);
		ahead.start(paths);
	}
	for (KeyValue<String, File> &E : files) {
		E.value.seen = false;
	}
	files_read = 0;

	_visit(EditorFileSystem::get_singleton()->get_filesystem(), r_added);
	if (FileAccess::exists("res://project.godot")) {
		_update("res://project.godot", ResourceUID::INVALID_ID, FileAccess::get_modified_time("res://project.godot"));
	}

	Vector<String> gone;
	for (const KeyValue<String, File> &E : files) {
		if (!E.value.seen) {
			gone.push_back(E.key);
		}
	}
	for (const String &path : gone) {
		if (r_gone && !path.ends_with(".import")) {
			Gone item;
			item.path = path;
			item.uid = files[path].uid;
			item.md5 = files[path].md5;
			r_gone->push_back(item);
		}
		files.erase(path);
	}
	stale.clear();
	built = true;
}

void TarragonIndex::invalidate(const String &p_path) {
	stale.insert(p_path);
}
