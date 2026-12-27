/**************************************************************************/
/*  tarragon_references.h                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/string_name.h"
#include "core/variant/variant.h"

class CallableCustom;
class Object;
class Script;

// Takes the values that GDScript keeps for an object.
class TarragonReferenceVisitor {
public:
	// p_kind is empty for a member variable, and otherwise what kind of place it is.
	virtual void visit(const char *p_kind, const StringName &p_name, const Variant &p_value) = 0;
	virtual ~TarragonReferenceVisitor() = default;
};

// What GDScript keeps alive beyond the properties an object shows: values are read
// where they lie, so no getter runs.
struct TarragonReferences {
	// The members of the object's script instance. False when it has none of GDScript's.
	static bool visit_instance(const Object *p_object, TarragonReferenceVisitor &r_visitor);
	// Static variables of a script, or the locals of a call that awaits.
	static void visit_object(const Object *p_object, TarragonReferenceVisitor &r_visitor);
	// What a lambda captured.
	static void visit_callable(const CallableCustom *p_callable, TarragonReferenceVisitor &r_visitor);
	// "res://a.gd", or "res://a.gd::Inner" for a class inside it.
	static String script_name(const Script *p_script);
	// "res://a.gd:12 in run()" for a call that awaits, and empty for any other object.
	static String awaiting_call(const Object *p_object);
};
