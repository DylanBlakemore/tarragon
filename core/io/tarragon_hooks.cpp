/**************************************************************************/
/*  tarragon_hooks.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_hooks.h"

#include "core/io/file_access.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"

void (*TarragonHooks::resource_loading)(const String &) = nullptr;
Error (*TarragonHooks::resource_saving)(const Resource *, const String &) = nullptr;
void (*TarragonHooks::resource_saved)(const String &) = nullptr;
void (*TarragonHooks::load_issue)(const String &, const char *, const String &, const String &) = nullptr;
bool (*TarragonHooks::config_saving)(const String &, String &) = nullptr;
void (*TarragonHooks::config_loading)(const String &) = nullptr;
bool (*TarragonHooks::window_showing)(Object *) = nullptr;
bool (*TarragonHooks::editor_external_changes)() = nullptr;
bool (*TarragonHooks::editor_message)(const String &, const String &) = nullptr;
void (*TarragonHooks::overwrite_allowed)(const String &) = nullptr;
void (*TarragonHooks::scene_instantiating)(const String &) = nullptr;
void (*TarragonHooks::scan_identity)(const String &, bool) = nullptr;
bool (*TarragonHooks::skip_folder)(const String &) = nullptr;
bool (*TarragonHooks::file_work)(const String &, const char *, bool) = nullptr;
void (*TarragonHooks::crashed)(uint32_t) = nullptr;
bool TarragonHooks::unattended = false;
bool TarragonHooks::hidden_window = false;
String TarragonHooks::user_dir;
String TarragonHooks::cache_dir;
String TarragonHooks::run_spec;
String TarragonHooks::tree_dir;
HashMap<String, String> *TarragonHooks::file_view = nullptr;
Vector<String> TarragonHooks::arguments_shown;
void (*TarragonHooks::game_stage)(int) = nullptr;
void (*TarragonHooks::leaving)() = nullptr;
bool (*TarragonHooks::objects_left)(const uint64_t *, uint32_t) = nullptr;
LocalVector<uint8_t> *TarragonHooks::text_save_buffer = nullptr;
String TarragonHooks::project_text_at_load;
bool TarragonHooks::project_text_at_load_valid = false;
bool (*TarragonHooks::import_restore)(TarragonImportJob &) = nullptr;
void (*TarragonHooks::import_started)(TarragonImportJob &) = nullptr;
void (*TarragonHooks::import_ended)(TarragonImportJob &, Error) = nullptr;
void (*TarragonHooks::import_done)(TarragonImportJob &, const Vector<String> &) = nullptr;
void (*TarragonHooks::import_batch_ended)() = nullptr;

SafeNumeric<uint32_t> TarragonInputs::traces;
void (*TarragonInputs::path_noted)(Kind, const String &) = nullptr;
void (*TarragonInputs::setting_noted)(const StringName &, const Variant &) = nullptr;
void (*TarragonInputs::held)(bool) = nullptr;

// The type of a property that the class or the script declares. A property that
// an object makes up in _get_property_list() can take null to mean "unset", as
// the overrides of a theme and the parameters of a material do.
static bool _declared_type(const Object *p_object, const StringName &p_name, Variant::Type &r_type) {
	const Ref<Script> script = p_object->get_script();
	if (script.is_valid()) {
		List<PropertyInfo> properties;
		script->get_script_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if (property.name == p_name && !(property.usage & (PROPERTY_USAGE_CATEGORY | PROPERTY_USAGE_GROUP | PROPERTY_USAGE_SUBGROUP))) {
				r_type = property.type;
				return true;
			}
		}
	}
	bool valid = false;
	r_type = ClassDB::get_property_type(p_object->get_class_name(), p_name, &valid);
	return valid;
}

void TarragonHooks::report_value_set(const String &p_file, Object *p_object, const String &p_where, const StringName &p_name, const Variant &p_value, bool p_valid) {
	if (!load_issue) {
		return;
	}
	if (p_value.get_type() == Variant::NIL) {
		Variant::Type type = Variant::NIL;
		if (_declared_type(p_object, p_name, type) && type != Variant::NIL && type != Variant::OBJECT) {
			load_issue(p_file, TARRAGON_LOSS_NULL_VALUE, p_where, vformat("%s: %s", p_name, Variant::get_type_name(type)));
			return;
		}
	}
	if (!p_valid) {
		// What an object lists as read-only it works out itself. Files of older
		// versions store such values, the bone names of spring joints among them.
		List<PropertyInfo> properties;
		p_object->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if (property.name == p_name && (property.usage & PROPERTY_USAGE_READ_ONLY)) {
				return;
			}
		}
		// The value is gone after the next save.
		load_issue(p_file, TARRAGON_LOSS_UNKNOWN_PROPERTY, p_where, p_name);
	}
}

// One line for each file: its path, a tab, and where to read it.
bool TarragonHooks::load_file_view(const String &p_path) {
	Error err = OK;
	const String text = FileAccess::get_file_as_string(p_path, &err);
	if (err != OK) {
		return false;
	}
	static HashMap<String, String> view;
	for (const String &line : text.split("\n", false)) {
		const int tab = line.find_char('\t');
		if (tab > 0) {
			view[line.substr(0, tab)] = line.substr(tab + 1);
		}
	}
	file_view = &view;
	return true;
}
