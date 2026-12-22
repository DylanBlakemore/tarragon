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
String NeoHooks::text_save_redirect;
String NeoHooks::project_text_at_load;
bool NeoHooks::project_text_at_load_valid = false;
