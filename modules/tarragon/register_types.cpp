/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "register_types.h"

#include "runtime/tarragon_bake.h"
#include "runtime/tarragon_gym.h"
#include "runtime/tarragon_leaks.h"
#include "runtime/tarragon_play.h"
#include "runtime/tarragon_preview.h"
#include "runtime/tarragon_run_driver.h"

#include "core/config/project_settings.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/class_db.h"

#ifdef TOOLS_ENABLED
#include "editor/tarragon_import_store.h"
#include "editor/tarragon_owner.h"
#include "editor/tarragon_tree_check.h"

#include "editor/plugins/editor_plugin.h"
#endif

void initialize_tarragon_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		GDREGISTER_CLASS(TarragonBake);
		GDREGISTER_CLASS(TarragonGym);
		GDREGISTER_CLASS(TarragonPlay);
		GDREGISTER_CLASS(TarragonPlayDriver);
		GDREGISTER_ABSTRACT_CLASS(TarragonPlayCamera);
		GDREGISTER_ABSTRACT_CLASS(TarragonFilm);
		GDREGISTER_INTERNAL_CLASS(TarragonPlayWait);
		GDREGISTER_INTERNAL_CLASS(TarragonFilmCamera);
		GDREGISTER_INTERNAL_CLASS(TarragonPreview);
		GDREGISTER_INTERNAL_CLASS(TarragonRunDriver);
		TarragonLeaks::install();
		// The script with the game's verbs. Unset in a project that has none, and then
		// nothing is written to project.godot.
		GLOBAL_DEF(PropertyInfo(Variant::STRING, "tarragon/play/driver", PROPERTY_HINT_FILE, "*.gd"), "");
		// A game process that the owner started as a run.
		if (!TarragonHooks::run_spec.is_empty()) {
			TarragonRunDriver::create();
		}
#ifdef TOOLS_ENABLED
		if (!TarragonHooks::tree_dir.is_empty()) {
			TarragonTreeCheck::create();
		}
#endif
	}
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		EditorPlugins::add_by_type<TarragonOwner>();
		TarragonImportStore::install();
	}
#endif
}

void uninitialize_tarragon_module(ModuleInitializationLevel p_level) {
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		TarragonImportStore::uninstall();
	}
#endif
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		TarragonRunDriver::destroy();
	}
}
