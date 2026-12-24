/**************************************************************************/
/*  neo_gym.cpp                                                           */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "neo_gym.h"

#include "core/object/class_db.h"

#define NEO_GYM_BIND(m_variant, m_name, m_hint, m_hint_string)                                \
	ClassDB::bind_method(D_METHOD("set_" #m_name, "value"), &NeoGym::set_##m_name);           \
	ClassDB::bind_method(D_METHOD("get_" #m_name), &NeoGym::get_##m_name);                    \
	ADD_PROPERTY(PropertyInfo(m_variant, #m_name, m_hint, m_hint_string), "set_" #m_name, "get_" #m_name);

void NeoGym::_bind_methods() {
	NEO_GYM_BIND(Variant::STRING, description, PROPERTY_HINT_MULTILINE_TEXT, "")
	NEO_GYM_BIND(Variant::STRING, scene, PROPERTY_HINT_FILE, "*.tscn,*.scn,*.gd")
	NEO_GYM_BIND(Variant::DICTIONARY, overrides, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::PACKED_STRING_ARRAY, args, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::INT, seed, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::STRING, start_when, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::ARRAY, timeline, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::INT, stop_after_frames, PROPERTY_HINT_RANGE, "0,1000000,1,or_greater")
	NEO_GYM_BIND(Variant::STRING, stop_when, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::FLOAT, timeout, PROPERTY_HINT_RANGE, "0,3600,0.1,or_greater,suffix:s")
	NEO_GYM_BIND(Variant::PACKED_INT32_ARRAY, capture_at, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::INT, capture_every, PROPERTY_HINT_RANGE, "0,100000,1,or_greater")
	NEO_GYM_BIND(Variant::BOOL, capture_at_end, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::ARRAY, films, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::STRING, play, PROPERTY_HINT_FILE, "*.gd")
	NEO_GYM_BIND(Variant::DICTIONARY, report, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::DICTIONARY, expect, PROPERTY_HINT_NONE, "")
	NEO_GYM_BIND(Variant::VECTOR2I, resolution, PROPERTY_HINT_NONE, "")
}

NeoGym::NeoGym() {
	seed = -1;
	stop_after_frames = 0;
	timeout = 0.0;
	capture_every = 0;
	capture_at_end = true;
}
