/**************************************************************************/
/*  neo_hooks.cpp                                                         */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "neo_hooks.h"

#include "core/io/file_access.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"

void (*NeoHooks::resource_loading)(const String &) = nullptr;
Error (*NeoHooks::resource_saving)(const Resource *, const String &) = nullptr;
void (*NeoHooks::resource_saved)(const String &) = nullptr;
void (*NeoHooks::load_issue)(const String &, const char *, const String &, const String &) = nullptr;
bool (*NeoHooks::config_saving)(const String &, String &) = nullptr;
void (*NeoHooks::config_loading)(const String &) = nullptr;
bool (*NeoHooks::window_showing)(Object *) = nullptr;
bool (*NeoHooks::editor_external_changes)() = nullptr;
bool (*NeoHooks::editor_message)(const String &, const String &) = nullptr;
void (*NeoHooks::overwrite_allowed)(const String &) = nullptr;
void (*NeoHooks::scene_instantiating)(const String &) = nullptr;
void (*NeoHooks::scan_identity)(const String &, bool) = nullptr;
bool (*NeoHooks::file_work)(const String &, const char *, bool) = nullptr;
void (*NeoHooks::crashed)(uint32_t) = nullptr;
bool NeoHooks::unattended = false;
bool NeoHooks::hidden_window = false;
String NeoHooks::user_dir;
String NeoHooks::cache_dir;
String NeoHooks::run_spec;
String NeoHooks::tree_dir;
HashMap<String, String> *NeoHooks::file_view = nullptr;
Vector<String> NeoHooks::arguments_shown;
void (*NeoHooks::game_stage)(int) = nullptr;
void (*NeoHooks::leaving)() = nullptr;
bool (*NeoHooks::objects_left)(const uint64_t *, uint32_t) = nullptr;
LocalVector<uint8_t> *NeoHooks::text_save_buffer = nullptr;
String NeoHooks::project_text_at_load;
bool NeoHooks::project_text_at_load_valid = false;
bool (*NeoHooks::import_restore)(NeoImportJob &) = nullptr;
void (*NeoHooks::import_started)(NeoImportJob &) = nullptr;
void (*NeoHooks::import_ended)(NeoImportJob &, Error) = nullptr;
void (*NeoHooks::import_done)(NeoImportJob &, const Vector<String> &) = nullptr;
void (*NeoHooks::import_batch_ended)() = nullptr;

SafeNumeric<uint32_t> NeoInputs::traces;
void (*NeoInputs::path_noted)(Kind, const String &) = nullptr;
void (*NeoInputs::setting_noted)(const StringName &, const Variant &) = nullptr;
void (*NeoInputs::held)(bool) = nullptr;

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

void NeoHooks::report_value_set(const String &p_file, Object *p_object, const String &p_where, const StringName &p_name, const Variant &p_value, bool p_valid) {
	if (!load_issue) {
		return;
	}
	if (p_value.get_type() == Variant::NIL) {
		Variant::Type type = Variant::NIL;
		if (_declared_type(p_object, p_name, type) && type != Variant::NIL && type != Variant::OBJECT) {
			load_issue(p_file, NEO_LOSS_NULL_VALUE, p_where, vformat("%s: %s", p_name, Variant::get_type_name(type)));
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
		load_issue(p_file, NEO_LOSS_UNKNOWN_PROPERTY, p_where, p_name);
	}
}

// One line for each file: its path, a tab, and where to read it.
bool NeoHooks::load_file_view(const String &p_path) {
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
