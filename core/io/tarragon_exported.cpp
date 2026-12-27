/**************************************************************************/
/*  tarragon_exported.cpp                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_exported.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/file_access_memory.h"
#include "core/io/file_access_pack.h"
#include "core/os/os.h"

bool TarragonExported::active = false;
String TarragonExported::project_dir;
String TarragonExported::run_dir;
Vector<uint8_t> (*TarragonExported::script_tokens)(const Vector<uint8_t> &) = nullptr;

namespace {

// A file that exists only while it is read.
class FileAccessMade : public FileAccessMemory {
	GDSOFTCLASS(FileAccessMade, FileAccessMemory);
	Vector<uint8_t> bytes;
	String path;

public:
	virtual String get_path() const override { return path; }
	virtual String get_path_absolute() const override { return path; }

	void open_made(const String &p_path, const Vector<uint8_t> &p_bytes) {
		path = p_path;
		bytes = p_bytes;
		open_custom(bytes.ptr(), bytes.size());
	}
};

struct Made {
	bool script = false;
	String source; // The script, or the text of a .remap file.
};
HashMap<String, Made> made_files;

// Names one file in the project instead of a place in a pack.
class PackSourceProject : public PackSource {
public:
	virtual bool try_open_pack(const String &p_path, bool p_replace_files, uint64_t p_offset, const Vector<uint8_t> &p_decryption_key) override {
		return false;
	}

	virtual Ref<FileAccess> get_file(const String &p_path, PackedData::PackedFile *p_file, const Vector<uint8_t> &p_decryption_key) override {
		if (const Made *made = made_files.getptr(p_file->pack)) {
			Vector<uint8_t> bytes;
			if (made->script) {
				const Vector<uint8_t> source = FileAccess::get_file_as_bytes(made->source);
				if (TarragonExported::script_tokens) {
					bytes = TarragonExported::script_tokens(source);
				}
			} else {
				bytes = made->source.to_utf8_buffer();
			}
			Ref<FileAccessMade> file;
			file.instantiate();
			file->open_made(p_path, bytes);
			return file;
		}
		const int64_t size = FileAccess::get_size(p_file->pack);
		if (size < 0) {
			return Ref<FileAccess>(); // Deleted since the run was started.
		}
		PackedData::PackedFile file = *p_file;
		file.size = uint64_t(size);
		return memnew(FileAccessPack(p_path, file));
	}
};

} // namespace

bool TarragonExported::begin(const String &p_dir) {
	run_dir = p_dir.replace_char('\\', '/');
	if (!FileAccess::exists(run_dir.path_join("files.txt"))) {
		return false;
	}
	active = true;
	PackedStringArray features;
	for (const String &line : FileAccess::get_file_as_string(run_dir.path_join("files.txt")).split("\n", false)) {
		if (!line.begins_with("C\t")) {
			break; // They come first.
		}
		features.push_back(line.substr(2));
	}
	if (!features.is_empty()) {
		// Settings are chosen by them while they are read.
		ProjectSettings::get_singleton()->set("_custom_features", String(",").join(features));
	}
	return true;
}

void TarragonExported::apply() {
	Error err = OK;
	const String text = FileAccess::get_file_as_string(run_dir.path_join("files.txt"), &err);
	ERR_FAIL_COND_MSG(err != OK, vformat("Cannot read the list of exported files in \"%s\".", run_dir));

	ProjectSettings *settings = ProjectSettings::get_singleton();
	project_dir = settings->get_resource_path();

	PackedData *packed = PackedData::get_singleton();
	PackSource *source = memnew(PackSourceProject);
	packed->add_pack_source(source); // It is freed with the others.
	const uint8_t no_md5[16] = {};
	auto place_of = [](const String &p_path) {
		return p_path.begins_with("res://") ? project_dir.path_join(p_path.trim_prefix("res://")) : p_path;
	};
	// The settings were read from project.godot. Here it is only a name in a listing.
	made_files["res://project.binary"] = Made();
	packed->add_path("res://project.binary", "res://project.binary", 0, 0, no_md5, source, true);
	for (const String &line : text.split("\n", false)) {
		const Vector<String> fields = line.split("\t");
		if (fields.size() < 2) {
			continue;
		}
		const char32_t kind = fields[0][0];
		const String &path = fields[1];
		if (kind == 'F') {
			packed->add_path(place_of(path), path, 0, 0, no_md5, source, true);
		} else if (kind == 'A' && fields.size() > 2) {
			packed->add_path(place_of(fields[2]), path, 0, 0, no_md5, source, true);
		} else if ((kind == 'S' || kind == 'R') && fields.size() > 2) {
			Made made;
			made.script = kind == 'S';
			made.source = made.script ? place_of(fields[2]) : "[remap]\n\npath=\"" + fields[2].c_escape() + "\"\n";
			made_files[path] = made;
			packed->add_path(path, path, 0, 0, no_md5, source, true);
		}
	}

	// A game is not started from the folder it was made in. What it writes by a
	// relative path lands here.
	const String folder = run_dir.path_join("folder");
	DirAccess::make_dir_recursive_absolute(folder);
	OS::get_singleton()->set_cwd(folder);
	settings->tarragon_use_pack();
}

void TarragonExported::refuse_write(const String &p_path, const char *p_what) {
	ERR_PRINT(vformat("%s \"%s\": an exported game cannot change files under res://. Save to user:// instead.", p_what, p_path));
}

bool TarragonExported::decides_feature(const String &p_feature, bool &r_has) {
	if (p_feature == "editor" || p_feature == "editor_hint" || p_feature == "editor_runtime" || p_feature == "embedded_in_editor") {
		r_has = false;
		return true;
	}
	if (p_feature == "template" || p_feature == "template_debug") {
		r_has = true;
		return true;
	}
	return false;
}

String TarragonExported::library_path(const String &p_path, const String &p_globalized) {
	return active && p_path.begins_with("res://") ? project_dir.path_join(p_path.trim_prefix("res://")) : p_globalized;
}
