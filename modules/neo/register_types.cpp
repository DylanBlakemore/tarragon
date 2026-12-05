/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "register_types.h"

#ifdef TOOLS_ENABLED
#include "editor/neo_owner.h"

#include "editor/plugins/editor_plugin.h"
#endif

void initialize_neo_module(ModuleInitializationLevel p_level) {
#ifdef TOOLS_ENABLED
	if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		EditorPlugins::add_by_type<NeoOwner>();
	}
#endif
}

void uninitialize_neo_module(ModuleInitializationLevel p_level) {
}
