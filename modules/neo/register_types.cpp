/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "register_types.h"

#include "runtime/neo_gym.h"
#include "runtime/neo_leaks.h"
#include "runtime/neo_play.h"
#include "runtime/neo_preview.h"
#include "runtime/neo_run_driver.h"

#include "core/config/project_settings.h"
#include "core/io/neo_hooks.h"
#include "core/object/class_db.h"

#ifdef TOOLS_ENABLED
#include "editor/neo_import_store.h"
#include "editor/neo_owner.h"
#include "editor/neo_tree_check.h"

#include "editor/plugins/editor_plugin.h"
#endif

void initialize_neo_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		GDREGISTER_CLASS(NeoGym);
		GDREGISTER_CLASS(NeoPlay);
		GDREGISTER_CLASS(NeoPlayDriver);
		GDREGISTER_ABSTRACT_CLASS(NeoPlayCamera);
		GDREGISTER_ABSTRACT_CLASS(NeoFilm);
		GDREGISTER_INTERNAL_CLASS(NeoPlayWait);
		GDREGISTER_INTERNAL_CLASS(NeoFilmCamera);
		GDREGISTER_INTERNAL_CLASS(NeoPreview);
		GDREGISTER_INTERNAL_CLASS(NeoRunDriver);
		NeoLeaks::install();
		// The script with the game's verbs. Unset in a project that has none, and then
		// nothing is written to project.godot.
		GLOBAL_DEF(PropertyInfo(Variant::STRING, "neo/play/driver", PROPERTY_HINT_FILE, "*.gd"), "");
		// A game process that the owner started as a run.
		if (!NeoHooks::run_spec.is_empty()) {
			NeoRunDriver::create();
		}
#ifdef TOOLS_ENABLED
		if (!NeoHooks::tree_dir.is_empty()) {
			NeoTreeCheck::create();
		}
#endif
	}
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		EditorPlugins::add_by_type<NeoOwner>();
		NeoImportStore::install();
	}
#endif
}

void uninitialize_neo_module(ModuleInitializationLevel p_level) {
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		NeoImportStore::uninstall();
	}
#endif
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		NeoRunDriver::destroy();
	}
}
