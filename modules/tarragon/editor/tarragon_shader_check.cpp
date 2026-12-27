/**************************************************************************/
/*  tarragon_shader_check.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_shader_check.h"

#include "core/io/file_access.h"
#include "core/io/resource.h"
#include "scene/resources/shader_include.h"
#include "servers/rendering/rendering_server.h"
#include "servers/rendering/shader_language.h"
#include "servers/rendering/shader_preprocessor.h"
#include "servers/rendering/shader_types.h"

static ShaderLanguage::DataType _global_uniform_type(const StringName &p_name) {
	return (ShaderLanguage::DataType)RS::global_shader_uniform_type_get_shader_datatype(RS::get_singleton()->global_shader_parameter_get_type(p_name));
}

// As Shader::set_code() does. The compiler names a type it does not know.
static RSE::ShaderMode _mode_of(const String &p_code) {
	const String type = ShaderLanguage::get_shader_type(p_code);
	if (type == "canvas_item") {
		return RSE::SHADER_CANVAS_ITEM;
	}
	if (type == "particles") {
		return RSE::SHADER_PARTICLES;
	}
	if (type == "sky") {
		return RSE::SHADER_SKY;
	}
	if (type == "fog") {
		return RSE::SHADER_FOG;
	}
	if (type == "texture_blit") {
		return RSE::SHADER_TEXTURE_BLIT;
	}
	return RSE::SHADER_SPATIAL;
}

String TarragonShaderCheck::Result::text(const String &p_shader) const {
	return source == p_shader ? message : vformat("%s (in %s:%d)", message, source, source_line);
}

bool TarragonShaderCheck::handles(const String &p_path) {
	return p_path.has_extension("gdshader");
}

bool TarragonShaderCheck::is_include(const String &p_path) {
	return p_path.has_extension("gdshaderinc");
}

void TarragonShaderCheck::refresh_include(const String &p_path) {
	Ref<ShaderInclude> include = ResourceCache::get_ref(p_path);
	if (include.is_null() || !FileAccess::exists(p_path)) {
		return;
	}
	Error err = OK;
	const String code = FileAccess::get_file_as_string(p_path, &err);
	if (err == OK && code != include->get_code()) {
		include->set_code(code);
	}
}

// Follows ShaderTextEditor::_validate_script().
TarragonShaderCheck::Result TarragonShaderCheck::check(const String &p_path) {
	Result result;
	result.source = p_path;

	Error err = OK;
	const String code = FileAccess::get_file_as_string(p_path, &err);
	if (err != OK) {
		result.valid = false;
		result.message = "The file could not be read.";
		return result;
	}

	String processed;
	String error_text;
	List<ShaderPreprocessor::FilePosition> positions;
	ShaderPreprocessor preprocessor;
	if (preprocessor.preprocess_for_editor(code, p_path, processed, &error_text, &positions) != OK) {
		result.valid = false;
		result.message = error_text;
		if (!positions.is_empty()) {
			result.line = positions.front()->get().line;
			result.source_line = positions.back()->get().line;
			if (positions.size() > 1) {
				result.source = positions.back()->get().file;
			}
		}
		return result;
	}

	const RSE::ShaderMode mode = _mode_of(processed);
	ShaderLanguage::ShaderCompileInfo info;
	info.global_shader_uniform_type_func = _global_uniform_type;
	info.functions = ShaderTypes::get_singleton()->get_functions(mode);
	info.render_modes = ShaderTypes::get_singleton()->get_modes(mode);
	info.stencil_modes = ShaderTypes::get_singleton()->get_stencil_modes(mode);
	info.shader_types = ShaderTypes::get_singleton()->get_types();

	ShaderLanguage language;
	if (language.compile(processed, info) != OK) {
		result.valid = false;
		result.message = language.get_error_text();
		const Vector<ShaderLanguage::FilePosition> includes = language.get_include_positions();
		if (includes.size() > 1) {
			result.line = includes[0].line;
			result.source = includes[includes.size() - 1].file;
			result.source_line = includes[includes.size() - 1].line;
		} else {
			result.line = language.get_error_line();
			result.source_line = result.line;
		}
	}
	return result;
}
