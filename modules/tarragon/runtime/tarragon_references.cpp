/**************************************************************************/
/*  tarragon_references.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_references.h"

#include "modules/modules_enabled.gen.h" // For gdscript.

#ifdef MODULE_GDSCRIPT_ENABLED

#include "modules/gdscript/gdscript.h"
#include "modules/gdscript/gdscript_function.h"
#include "modules/gdscript/gdscript_lambda_callable.h"

bool TarragonReferences::visit_instance(const Object *p_object, TarragonReferenceVisitor &r_visitor) {
	ScriptInstance *script_instance = p_object->get_script_instance();
	if (!script_instance || script_instance->is_placeholder() || script_instance->get_language() != GDScriptLanguage::get_singleton()) {
		return false;
	}
	const GDScriptInstance *instance = static_cast<const GDScriptInstance *>(script_instance);
	if (instance->script.is_null()) {
		return true;
	}
	for (const KeyValue<StringName, GDScript::MemberInfo> &E : instance->script->member_indices) {
		if (E.value.index >= 0 && E.value.index < instance->members.size()) {
			r_visitor.visit("", E.key, instance->members[E.value.index]);
		}
	}
	return true;
}

void TarragonReferences::visit_object(const Object *p_object, TarragonReferenceVisitor &r_visitor) {
	const GDScript *script = Object::cast_to<GDScript>(p_object);
	if (script) {
		for (const KeyValue<StringName, GDScript::MemberInfo> &E : script->static_variables_indices) {
			if (E.value.index >= 0 && E.value.index < script->static_variables.size()) {
				r_visitor.visit("static var", E.key, script->static_variables[E.value.index]);
			}
		}
		return;
	}
	const GDScriptFunctionState *state = Object::cast_to<GDScriptFunctionState>(p_object);
	if (!state || state->cleared || !state->state.stack_size) {
		return;
	}
	HashMap<int, StringName> names;
#ifdef DEBUG_ENABLED
	if (state->function) {
		List<Pair<StringName, int>> locals;
		state->function->debug_get_stack_member_state(state->state.line, &locals);
		for (const Pair<StringName, int> &local : locals) {
			names[local.second] = local.first;
		}
	}
#endif
	const Variant *stack = (const Variant *)state->state.stack.ptr();
	for (int i = GDScriptFunction::FIXED_ADDRESSES_MAX; i < state->state.stack_size; i++) {
		const StringName *name = names.getptr(i);
		r_visitor.visit("local", name ? *name : StringName(), stack[i]);
	}
}

void TarragonReferences::visit_callable(const CallableCustom *p_callable, TarragonReferenceVisitor &r_visitor) {
	const Vector<Variant> *captures = nullptr;
	if (p_callable->get_compare_equal_func() == &GDScriptLambdaCallable::compare_equal) {
		captures = &static_cast<const GDScriptLambdaCallable *>(p_callable)->captures;
	} else if (p_callable->get_compare_equal_func() == &GDScriptLambdaSelfCallable::compare_equal) {
		const GDScriptLambdaSelfCallable *lambda = static_cast<const GDScriptLambdaSelfCallable *>(p_callable);
		captures = &lambda->captures;
		if (lambda->reference.is_valid()) {
			r_visitor.visit("captured", SNAME("self"), lambda->reference);
		}
	}
	if (captures) {
		for (const Variant &value : *captures) {
			r_visitor.visit("captured", StringName(), value);
		}
	}
}

String TarragonReferences::script_name(const Script *p_script) {
	const GDScript *script = Object::cast_to<GDScript>(p_script);
	if (script && !script->is_root_script()) {
		return script->get_fully_qualified_name();
	}
	return p_script->get_path();
}

String TarragonReferences::awaiting_call(const Object *p_object) {
#ifdef DEBUG_ENABLED
	const GDScriptFunctionState *state = Object::cast_to<GDScriptFunctionState>(p_object);
	if (state && !state->cleared && state->state.stack_size) {
		return vformat("%s:%d in %s()", state->state.script_path, state->state.line, state->state.function_name);
	}
#endif
	return String();
}

#endif // MODULE_GDSCRIPT_ENABLED
