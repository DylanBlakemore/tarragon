/**************************************************************************/
/*  tarragon_owner_play.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 4b, the owner's side: what to film, recordings to replay, the verbs of a
// game, and the comparison of the pictures of two runs.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/doc_data.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"

static const int DEFAULT_TOLERANCE = 2;
static const double DEFAULT_SHARE = 0.00005;
static const uint64_t KEPT_DIFFS = 20;

String TarragonOwner::_os_path(const String &p_path) const {
	if (p_path.begins_with("res://")) {
		return ProjectSettings::get_singleton()->globalize_path(p_path);
	}
	return p_path.is_absolute_path() ? p_path : root_dir.path_join(p_path);
}

/* Films */

// "40-160/4": from tick 40 to 160, every 4th. Each part may be left out.
static bool _parse_film_range(const String &p_text, Dictionary &r_film) {
	String text = p_text.strip_edges();
	const int slash = text.find_char('/');
	if (slash >= 0) {
		const String every = text.substr(slash + 1);
		if (!every.is_valid_int() || every.to_int() < 1) {
			return false;
		}
		r_film["every"] = every.to_int();
		text = text.left(slash);
	}
	if (text.is_empty() || text == "all") {
		return true;
	}
	const int dash = text.find_char('-');
	const String from = dash >= 0 ? text.left(dash) : text;
	const String to = dash >= 0 ? text.substr(dash + 1) : String();
	if ((!from.is_empty() && !from.is_valid_int()) || (!to.is_empty() && !to.is_valid_int()) || (from.is_empty() && to.is_empty())) {
		return false;
	}
	if (!from.is_empty()) {
		r_film["from"] = from.to_int();
	}
	if (!to.is_empty()) {
		r_film["to"] = to.to_int();
		if (to.to_int() < MAX(1, from.to_int())) {
			return false;
		}
	}
	return true;
}

bool TarragonOwner::_films_from_params(const Dictionary &p_params, const Ref<Resource> &p_gym, Array &r_films, String &r_error) {
	if (p_params.has("films")) {
		r_films = p_params["films"];
	} else if (p_params.has("film") || p_params.has("film_while")) {
		Dictionary film;
		const String range = p_params.get("film", "");
		if (!_parse_film_range(range, film)) {
			r_error = vformat("\"%s\" is not a stretch to film. Give ticks as from-to/every, for example 40-160/4.", range);
			return false;
		}
		r_films.push_back(film);
	} else if (p_gym.is_valid()) {
		r_films = Array(p_gym->get("films")).duplicate(true);
	}

	static const char *shared[][2] = { { "film_while", "while" }, { "film_label", "label" }, { "film_crop", "crop" }, { "film_size", "size" }, { "video", "video" } };
	for (const auto &names : shared) {
		if (!p_params.has(names[0])) {
			continue;
		}
		if (r_films.is_empty()) {
			r_error = vformat("\"%s\" says how to film, and nothing is filmed. Give \"film\" too, for example 40-160/4.", names[0]);
			return false;
		}
		for (const Variant &item : r_films) {
			Dictionary film = item; // The same dictionary, not a copy.
			film[names[1]] = p_params[names[0]];
		}
	}
	for (int i = 0; i < r_films.size(); i++) {
		if (r_films[i].get_type() != Variant::DICTIONARY) {
			r_error = vformat("Film %d is not a dictionary.", i + 1);
			return false;
		}
	}
	return true;
}

/* Recordings */

bool TarragonOwner::_recording_from_params(const Dictionary &p_params, Dictionary &r_recording, String &r_error) const {
	const Variant given = p_params.get("replay", Variant());
	if (given.get_type() == Variant::NIL) {
		return true;
	}
	if (given.get_type() == Variant::DICTIONARY) {
		r_recording = given;
	} else {
		const String path = _os_path(given);
		const Variant parsed = JSON::parse_string(FileAccess::get_file_as_string(path));
		if (parsed.get_type() != Variant::DICTIONARY) {
			r_error = vformat("%s is not a recording that \"tarragon run --record\" wrote.", path);
			return false;
		}
		r_recording = parsed;
	}
	if (!r_recording.has("tarragon_recording") || !r_recording.has("events")) {
		r_error = "This is not a recording that \"tarragon run --record\" wrote.";
		return false;
	}
	return true;
}

/* The verbs of the game */

Dictionary TarragonOwner::_op_play_verbs() {
	const String path = GLOBAL_GET("tarragon/play/driver");
	if (path.is_empty()) {
		return _refusal("This project names no script with verbs. Write one that extends TarragonPlayDriver, with a public method for each verb, and set tarragon/play/driver to its path in project.godot.");
	}
	Ref<Script> script = ResourceLoader::load(path, "Script");
	if (script.is_null() || !script->is_script_valid() || !ClassDB::is_parent_class(script->get_instance_base_type(), "TarragonPlayDriver")) {
		return _refusal(vformat("%s, the setting tarragon/play/driver, is not a script that extends TarragonPlayDriver and loads.", path));
	}

	HashMap<String, DocData::MethodDoc> docs;
	Array verbs;
	HashSet<StringName> seen;
	for (Ref<Script> level = script; level.is_valid(); level = level->get_base_script()) {
		for (const DocData::ClassDoc &doc : level->get_documentation()) {
			if (doc.name.contains_char('.') && !doc.name.begins_with("\"")) {
				continue; // An inner class.
			}
			for (const DocData::MethodDoc &method : doc.methods) {
				if (!docs.has(method.name)) {
					docs[method.name] = method;
				}
			}
		}
	}
	List<MethodInfo> methods;
	script->get_script_method_list(&methods);
	for (const MethodInfo &method : methods) {
		const String name = method.name;
		if (name.begins_with("_") || name.begins_with("@") || seen.has(method.name)) {
			continue;
		}
		seen.insert(method.name);
		const DocData::MethodDoc *doc = docs.getptr(name);
		Dictionary verb;
		verb["name"] = name;
		Array arguments;
		const int first_default = method.arguments.size() - method.default_arguments.size();
		for (int i = 0; i < method.arguments.size(); i++) {
			Dictionary argument;
			argument["name"] = method.arguments[i].name;
			argument["type"] = doc && i < doc->arguments.size() ? doc->arguments[i].type : Variant::get_type_name(method.arguments[i].type);
			if (i >= first_default) {
				argument["default"] = _to_json(method.default_arguments[i - first_default]);
			}
			arguments.push_back(argument);
		}
		verb["arguments"] = arguments;
		verb["description"] = doc ? doc->description.strip_edges() : String();
		verbs.push_back(verb);
	}

	Dictionary result;
	result["ok"] = true;
	result["script"] = path;
	result["verbs"] = verbs;
	return result;
}

/* Comparing the pictures of two runs */

bool TarragonOwner::_diff_folder(const String &p_given, String &r_dir, String &r_error) const {
	if (p_given.is_empty()) {
		r_error = "\"a\" and \"b\" are required: each the id of a run, or a folder of PNG files.";
		return false;
	}
	const Run *run = runs.getptr(p_given);
	if (run) {
		if (run->state != "done") {
			r_error = vformat("Run %s is not over yet.", p_given);
			return false;
		}
		r_dir = run->dir;
		return true;
	}
	r_dir = _os_path(p_given);
	if (!DirAccess::dir_exists_absolute(r_dir)) {
		r_error = vformat("\"%s\" is neither a run this owner knows nor a folder.", p_given);
		return false;
	}
	return true;
}

static PackedStringArray _pictures_in(const String &p_dir) {
	PackedStringArray names;
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_valid()) {
		for (const String &name : dir->get_files()) {
			if (name.get_extension().to_lower() == "png") {
				names.push_back(name);
			}
		}
	}
	names.sort();
	return names;
}

void TarragonOwner::_diff_command(const TarragonServer::Request &p_request) {
	const Dictionary &params = p_request.params;
	String dir_a;
	String dir_b;
	String error;
	if (!_diff_folder(params.get("a", ""), dir_a, error) || !_diff_folder(params.get("b", ""), dir_b, error)) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, error, TarragonServer::EXIT_USAGE);
		return;
	}
	const int tolerance = CLAMP(int(params.get("tolerance", DEFAULT_TOLERANCE)), 0, 255);
	const double allowed_share = CLAMP(double(params.get("share", DEFAULT_SHARE)), 0.0, 1.0);
	const PackedStringArray names_a = _pictures_in(dir_a);
	const PackedStringArray names_b = _pictures_in(dir_b);

	String out_dir = String(params.get("out", ""));
	if (out_dir.is_empty()) {
		const String diffs = data_dir.path_join("diffs");
		if (next_diff_number > KEPT_DIFFS) {
			const String old = diffs.path_join("d" + itos(next_diff_number - KEPT_DIFFS));
			Ref<DirAccess> dir = DirAccess::open(old);
			if (dir.is_valid()) {
				dir->erase_contents_recursive();
				DirAccess::remove_absolute(old);
			}
		}
		out_dir = diffs.path_join("d" + itos(next_diff_number++));
	} else {
		out_dir = _os_path(out_dir);
	}

	Array pictures;
	PackedStringArray only_a;
	PackedStringArray only_b;
	int different = 0;
	for (const String &name : names_b) {
		if (!names_a.has(name)) {
			only_b.push_back(name);
		}
	}
	for (const String &name : names_a) {
		if (!names_b.has(name)) {
			only_a.push_back(name);
			continue;
		}
		Dictionary entry;
		entry["name"] = name;
		Ref<Image> a = Image::load_from_file(dir_a.path_join(name));
		Ref<Image> b = Image::load_from_file(dir_b.path_join(name));
		if (a.is_null() || b.is_null() || a->is_empty() || b->is_empty()) {
			entry["same"] = false;
			entry["message"] = "One of the two could not be read.";
			different++;
			pictures.push_back(entry);
			continue;
		}
		if (a->get_size() != b->get_size()) {
			entry["same"] = false;
			entry["message"] = vformat("The sizes differ: %dx%d and %dx%d.", a->get_width(), a->get_height(), b->get_width(), b->get_height());
			different++;
			pictures.push_back(entry);
			continue;
		}
		a->convert(Image::FORMAT_RGB8);
		b->convert(Image::FORMAT_RGB8);
		const int width = a->get_width();
		const int height = a->get_height();
		const Vector<uint8_t> data_a = a->get_data();
		const Vector<uint8_t> data_b = b->get_data();
		Vector<uint8_t> marked;
		marked.resize(data_a.size());
		const uint8_t *pa = data_a.ptr();
		const uint8_t *pb = data_b.ptr();
		uint8_t *pm = marked.ptrw();
		int64_t changed = 0;
		int largest = 0;
		Point2i low(width, height);
		Point2i high(-1, -1);
		for (int y = 0; y < height; y++) {
			for (int x = 0; x < width; x++) {
				const int64_t i = (int64_t(y) * width + x) * 3;
				int difference = 0;
				for (int c = 0; c < 3; c++) {
					difference = MAX(difference, Math::abs(int(pa[i + c]) - int(pb[i + c])));
				}
				largest = MAX(largest, difference);
				if (difference > tolerance) {
					changed++;
					low = low.min(Point2i(x, y));
					high = high.max(Point2i(x, y));
					pm[i] = 255;
					pm[i + 1] = 40;
					pm[i + 2] = 40;
				} else {
					const uint8_t grey = uint8_t((int(pb[i]) + int(pb[i + 1]) * 2 + int(pb[i + 2])) / 10);
					pm[i] = pm[i + 1] = pm[i + 2] = grey;
				}
			}
		}
		const double share = double(changed) / double(int64_t(width) * height);
		const bool same = share <= allowed_share;
		entry["same"] = same;
		entry["changed_pixels"] = changed;
		entry["share"] = share;
		entry["largest_difference"] = largest;
		if (changed > 0) {
			entry["area"] = Array{ low.x, low.y, high.x - low.x + 1, high.y - low.y + 1 };
		}
		if (!same) {
			different++;
			DirAccess::make_dir_recursive_absolute(out_dir);
			const String path = out_dir.path_join(name);
			if (Image::create_from_data(width, height, false, Image::FORMAT_RGB8, marked)->save_png(path) == OK) {
				entry["difference"] = path;
			}
		}
		pictures.push_back(entry);
	}

	Dictionary result;
	result["ok"] = different == 0 && only_a.is_empty() && only_b.is_empty() && !pictures.is_empty();
	result["a"] = dir_a;
	result["b"] = dir_b;
	result["tolerance"] = tolerance;
	result["allowed_share"] = allowed_share;
	result["compared"] = pictures.size();
	result["different"] = different;
	result["pictures"] = pictures;
	result["only_in_a"] = only_a;
	result["only_in_b"] = only_b;
	if (pictures.is_empty()) {
		result["message"] = "The two have no PNG files of the same name.";
	}
	server.reply(p_request.client, p_request.id, result, bool(result["ok"]) ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
}
