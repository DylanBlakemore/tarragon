/**************************************************************************/
/*  neo_hooks.cpp                                                         */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "neo_hooks.h"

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
void (*NeoHooks::game_stage)(int) = nullptr;
String NeoHooks::text_save_redirect;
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
