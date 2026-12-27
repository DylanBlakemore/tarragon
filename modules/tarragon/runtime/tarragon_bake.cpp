/**************************************************************************/
/*  tarragon_bake.cpp                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_bake.h"

#include "core/object/class_db.h"

#define TARRAGON_BAKE_BIND(m_variant, m_name, m_hint, m_hint_string)                        \
	ClassDB::bind_method(D_METHOD("set_" #m_name, "value"), &TarragonBake::set_##m_name);   \
	ClassDB::bind_method(D_METHOD("get_" #m_name), &TarragonBake::get_##m_name);            \
	ADD_PROPERTY(PropertyInfo(m_variant, #m_name, m_hint, m_hint_string), "set_" #m_name, "get_" #m_name);

void TarragonBake::_bind_methods() {
	TARRAGON_BAKE_BIND(Variant::STRING, description, PROPERTY_HINT_MULTILINE_TEXT, "")
	TARRAGON_BAKE_BIND(Variant::PACKED_STRING_ARRAY, inputs, PROPERTY_HINT_NONE, "")
	TARRAGON_BAKE_BIND(Variant::PACKED_STRING_ARRAY, outputs, PROPERTY_HINT_NONE, "")
	TARRAGON_BAKE_BIND(Variant::STRING, script_path, PROPERTY_HINT_FILE, "*.gd,*.tscn")
	TARRAGON_BAKE_BIND(Variant::PACKED_STRING_ARRAY, command, PROPERTY_HINT_NONE, "")
	TARRAGON_BAKE_BIND(Variant::PACKED_STRING_ARRAY, args, PROPERTY_HINT_NONE, "")
	TARRAGON_BAKE_BIND(Variant::FLOAT, timeout, PROPERTY_HINT_RANGE, "1,3600,1,suffix:s")
}
