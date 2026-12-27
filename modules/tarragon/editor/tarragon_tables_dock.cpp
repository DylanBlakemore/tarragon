/**************************************************************************/
/*  tarragon_tables_dock.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_tables_dock.h"

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "editor/docks/editor_dock_manager.h"
#include "editor/editor_node.h"
#include "editor/editor_string_names.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_paths.h"
#include "editor/gui/editor_quick_open_dialog.h"
#include "editor/gui/editor_toaster.h"
#include "editor/inspector/editor_resource_preview.h"
#include "editor/themes/editor_scale.h"
#include "scene/audio/audio_stream_player.h"
#include "scene/gui/box_container.h"
#include "scene/gui/button.h"
#include "scene/gui/check_box.h"
#include "scene/gui/dialogs.h"
#include "scene/gui/label.h"
#include "scene/gui/line_edit.h"
#include "scene/gui/option_button.h"
#include "scene/gui/tree.h"
#include "scene/main/window.h"
#include "scene/resources/texture.h"

static const int THUMBNAIL_WIDTH = 32;

static bool _is_sound(const String &p_path) {
	const String extension = p_path.get_extension().to_lower();
	return p_path.begins_with("res://") && (extension == "wav" || extension == "ogg" || extension == "mp3");
}

// The sound a cell stands for. Of a list, the first.
static String _sound_in(const Variant &p_value) {
	const Variant value = p_value.get_type() == Variant::ARRAY && !Array(p_value).is_empty() ? Array(p_value)[0] : p_value;
	return value.is_string() && _is_sound(value) ? String(value) : String();
}

static bool _is_path(const Variant &p_value) {
	return p_value.is_string() && String(p_value).begins_with("res://");
}

String TarragonTablesDock::_text(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::NIL:
			return String();
		case Variant::ARRAY:
		case Variant::DICTIONARY:
			return JSON::stringify(p_value, "", false);
		case Variant::FLOAT:
			return String::num(p_value, 6);
		default:
			return p_value;
	}
}

/* Requests */

void TarragonTablesDock::_call(const String &p_method, const Dictionary &p_params, const Callable &p_then) {
	requests++;
	owner->call_local(p_method, p_params, p_then);
}

void TarragonTablesDock::_tell(const String &p_message, bool p_error) {
	EditorToaster::get_singleton()->popup_str(p_message, p_error ? EditorToaster::SEVERITY_ERROR : EditorToaster::SEVERITY_INFO);
}

// What the picker says: { "method": "table", "class": ... } or { "method":
// "import", "importer": ... }.
Dictionary TarragonTablesDock::_source() const {
	const int index = picker->get_selected();
	return index >= 0 && picker->get_item_metadata(index).get_type() == Variant::DICTIONARY ? Dictionary(picker->get_item_metadata(index)) : Dictionary();
}

String TarragonTablesDock::_method(const String &p_suffix) const {
	return String(_source().get("method", "table")) + p_suffix;
}

Dictionary TarragonTablesDock::_question() const {
	Dictionary params = _source().duplicate();
	params.erase("method");
	if (inside->is_pressed() && _method() == "table") {
		params["inline"] = true;
	}
	if (!where->get_text().strip_edges().is_empty()) {
		params["where"] = where->get_text().strip_edges();
	}
	return params;
}

/* What there is to show */

void TarragonTablesDock::_load_sources() {
	loaded = true;
	picker->clear();
	_call("table", Dictionary(), callable_mp(this, &TarragonTablesDock::_sources_loaded).bind(false));
}

void TarragonTablesDock::_sources_loaded(const Dictionary &p_result, bool p_imports) {
	requests--;
	if (!p_result.get("ok", false)) {
		_tell(p_result.get("message", "The list of classes failed."), true);
		return;
	}
	auto add = [&](const String &p_text, const Dictionary &p_metadata) {
		picker->add_item(p_text);
		picker->set_item_metadata(picker->get_item_count() - 1, p_metadata);
	};
	if (p_imports) {
		bool first = true;
		for (const Variant &each : Array(p_result.get("importers", Array()))) {
			const Dictionary item = each;
			if (first) {
				picker->add_separator("Import settings");
				first = false;
			}
			Dictionary metadata;
			metadata["method"] = "import";
			metadata["importer"] = item["importer"];
			add(vformat("%s (%d)", item["importer"], item["files"]), metadata);
		}
		for (int i = 0; i < picker->get_item_count(); i++) {
			if (!picker->is_item_separator(i)) {
				picker->select(i);
				_load();
				break;
			}
		}
		if (picker->get_selected() < 0) {
			count->set_text("The project has no resources, scenes or assets to show yet.");
		}
		return;
	}
	const Array classes = p_result.get("classes", Array());
	const char *titles[] = { "Resources", "Scenes", "Engine resources" };
	for (int kind = 0; kind < 3; kind++) {
		bool first = true;
		for (const Variant &each : classes) {
			const Dictionary item = each;
			const int of = item.get("engine", false) ? 2 : (String(item.get("kind", "")) == "scene" ? 1 : 0);
			if (of != kind) {
				continue;
			}
			if (first) {
				picker->add_separator(titles[kind]);
				first = false;
			}
			Dictionary metadata;
			metadata["method"] = "table";
			metadata["class"] = item["class"];
			add(vformat("%s (%d)", String(item["class"]).get_file(), item["rows"]), metadata);
			picker->set_item_tooltip(picker->get_item_count() - 1, item["class"]);
		}
	}
	_call("import", Dictionary(), callable_mp(this, &TarragonTablesDock::_sources_loaded).bind(true));
}

void TarragonTablesDock::_source_picked(int p_index) {
	sort = String();
	extra.clear();
	limit = 0;
	where->set_text(String());
	_load();
}

void TarragonTablesDock::_load() {
	if (_source().is_empty()) {
		return;
	}
	inside->set_visible(_method() == "table");
	Dictionary params = _question();
	if (!sort.is_empty()) {
		params["sort"] = sort;
	}
	if (limit > 0) {
		params["limit"] = limit;
	}
	_call(_method(), params, callable_mp(this, &TarragonTablesDock::_table_loaded).bind(++generation));
}

void TarragonTablesDock::_table_loaded(const Dictionary &p_result, uint64_t p_generation) {
	requests--;
	if (p_generation != generation) {
		return;
	}
	if (!p_result.get("ok", false)) {
		_tell(p_result.get("message", "The table could not be read."), true);
		return;
	}
	if (!extra.is_empty()) {
		// The columns the owner chose, and those that were asked for.
		PackedStringArray columns;
		for (const Variant &column : Array(p_result.get("columns", Array()))) {
			columns.push_back(Dictionary(column)["name"]);
		}
		for (const String &name : extra) {
			if (!columns.has(name)) {
				columns.push_back(name);
			}
		}
		Dictionary params = _question();
		params["columns"] = columns;
		if (!sort.is_empty()) {
			params["sort"] = sort;
		}
		if (limit > 0) {
			params["limit"] = limit;
		}
		Array unset;
		for (const Variant &name : Array(p_result.get("unset_columns", Array()))) {
			if (!extra.has(name)) {
				unset.push_back(name);
			}
		}
		_call(_method(), params, callable_mp(this, &TarragonTablesDock::_columns_loaded).bind(p_generation, unset));
		return;
	}
	data = p_result;
	_show();
}

void TarragonTablesDock::_columns_loaded(const Dictionary &p_result, uint64_t p_generation, const Array &p_unset) {
	requests--;
	if (p_generation != generation) {
		return;
	}
	if (!p_result.get("ok", false)) {
		extra.clear();
		_tell(p_result.get("message", "The columns could not be read."), true);
		return;
	}
	data = p_result;
	data["unset_columns"] = p_unset;
	_show();
}

/* The tree */

void TarragonTablesDock::_show() {
	const Array rows = data.get("rows", Array());
	const Array columns = data.get("columns", Array());
	const Array unset = data.get("unset_columns", Array());
	const int total = data.get("total", rows.size());
	count->set_text(rows.size() < total ? vformat("%d of %d rows", rows.size(), total) : vformat("%d rows", total));

	Array ids;
	for (const Variant &row : rows) {
		ids.push_back(Dictionary(row)["id"]);
	}
	Array names;
	for (const Variant &column : columns) {
		names.push_back(Dictionary(column)["name"]);
	}

	filling = true;
	if (ids != shown_ids || names != shown_columns || !tree->get_root()) {
		shown_ids = ids;
		shown_columns = names;
		tree->clear();
		tree->set_columns(columns.size() + 1);
		tree->set_column_expand(0, false);
		tree->set_column_custom_minimum_width(0, 220 * EDSCALE);
		for (int i = 0; i < columns.size(); i++) {
			tree->set_column_expand(i + 1, false);
			tree->set_column_clip_content(i + 1, true);
			int letters = String(names[i]).length() + 1;
			for (int j = 0; j < MIN(rows.size(), 100); j++) {
				const Variant value = Dictionary(Dictionary(rows[j])["values"]).get(names[i], Variant());
				letters = MAX(letters, (_is_path(value) ? String(value).get_file() : _text(value)).length() + (_is_path(value) ? 3 : 0));
			}
			tree->set_column_custom_minimum_width(i + 1, CLAMP(letters * 8 + 30, 90, 320) * EDSCALE);
		}
		TreeItem *root = tree->create_item();
		for (int i = 0; i < rows.size(); i++) {
			tree->create_item(root);
		}
		if (rows.size() < total) {
			TreeItem *more = tree->create_item(root);
			more->set_text(0, "Show more");
			more->set_selectable(0, true);
		}
	}
	auto arrow = [&](const String &p_name) {
		return sort == p_name ? String(U" ↑") : (sort == "-" + p_name ? String(U" ↓") : String());
	};
	tree->set_column_title(0, "name" + arrow("name"));
	for (int i = 0; i < columns.size(); i++) {
		const Dictionary column = columns[i];
		const String name = column["name"];
		tree->set_column_title(i + 1, name + (column.has("unit") ? " (" + String(column["unit"]) + ")" : String()) + arrow(name));
		String tooltip = column["type"];
		if (column.has("min")) {
			tooltip += vformat("\nFrom %s to %s", _text(column["min"]), _text(column["max"]));
		}
		if (column.has("default")) {
			tooltip += "\nDefault: " + _text(column["default"]);
		}
		tree->set_column_title_tooltip_text(i + 1, tooltip);
	}
	TreeItem *item = tree->get_root()->get_first_child();
	for (int i = 0; i < rows.size() && item; i++) {
		_fill(item, rows[i]);
		item = item->get_next();
	}

	more_columns->clear();
	more_columns->add_item(vformat("+ column (%d at default)", unset.size()));
	bulk_column->clear();
	for (const Variant &name : names) {
		bulk_column->add_item(name);
	}
	for (const Variant &name : unset) {
		more_columns->add_item(name);
		bulk_column->add_item(name);
	}
	more_columns->set_visible(!unset.is_empty());
	bulk_button->set_disabled(rows.is_empty());
	filling = false;
}

void TarragonTablesDock::_fill(TreeItem *p_item, const Dictionary &p_row) {
	const Array columns = data["columns"];
	const Dictionary values = p_row["values"];
	const Array at_default = p_row.get("at_default", Array());
	const Array inherited = p_row.get("inherited", Array());
	const Color dim = get_theme_color(SNAME("font_disabled_color"), EditorStringName(Editor));
	const Color normal = get_theme_color(SceneStringName(font_color), SNAME("Tree"));

	const String id = p_row["id"];
	p_item->set_text(0, p_row["name"]);
	p_item->set_tooltip_text(0, id + "\nDouble-click to open");
	p_item->set_metadata(0, id);
	if (p_item->get_button_count(0) == 0 && _is_sound(id)) {
		p_item->add_button(0, get_editor_theme_icon(SNAME("Play")), BUTTON_PLAY, false, "Play");
	}
	if (!id.contains("::")) {
		p_item->set_icon_max_width(0, THUMBNAIL_WIDTH * EDSCALE);
		EditorResourcePreview::get_singleton()->queue_resource_preview(id, callable_mp(this, &TarragonTablesDock::_preview_ready).bind(p_item->get_instance_id(), generation));
	}

	for (int i = 0; i < columns.size(); i++) {
		const int at = i + 1;
		const Dictionary column = columns[i];
		const String name = column["name"];
		while (p_item->get_button_count(at) > 0) {
			p_item->erase_button(at, 0);
		}
		if (!values.has(name)) {
			p_item->set_cell_mode(at, TreeItem::CELL_MODE_STRING);
			p_item->set_text(at, String());
			p_item->set_tooltip_text(at, "This row has no such property.");
			p_item->set_editable(at, false);
			p_item->set_selectable(at, false);
			continue;
		}
		const Variant value = values[name];
		const Dictionary legend = column.get("names", Dictionary());
		bool numbers = !legend.is_empty();
		String choices;
		for (const KeyValue<Variant, Variant> &E : legend) {
			numbers = numbers && E.value.is_num() && !String(E.key).contains_char(',') && !String(E.key).contains_char(':');
			choices += (choices.is_empty() ? "" : ",") + String(E.key) + ":" + itos(E.value);
		}
		String shown = _text(value);
		if (value.get_type() == Variant::BOOL) {
			p_item->set_cell_mode(at, TreeItem::CELL_MODE_CHECK);
			p_item->set_checked(at, value);
			shown = bool(value) ? "on" : "off";
		} else if (numbers && value.is_num()) {
			p_item->set_cell_mode(at, TreeItem::CELL_MODE_RANGE);
			p_item->set_text(at, choices);
			p_item->set_range(at, value);
		} else {
			p_item->set_cell_mode(at, TreeItem::CELL_MODE_STRING);
			if (column.has("flags") && value.is_num()) {
				PackedStringArray on;
				for (const KeyValue<Variant, Variant> &E : Dictionary(column["flags"])) {
					if (int64_t(E.value) != 0 && (int64_t(value) & int64_t(E.value)) == int64_t(E.value)) {
						on.push_back(E.key);
					}
				}
				shown = String(", ").join(on);
			}
			p_item->set_text(at, _is_path(value) ? shown.get_file() : shown); // The tooltip has all of a path.
			p_item->set_edit_multiline(at, column.has("multiline"));
			p_item->set_text_alignment(at, value.is_num() && !column.has("flags") ? HORIZONTAL_ALIGNMENT_RIGHT : HORIZONTAL_ALIGNMENT_LEFT);
			if (column.has("resource")) {
				p_item->add_button(at, get_editor_theme_icon(SNAME("Folder")), BUTTON_CHOOSE, false, "Choose a file");
			}
			if (!_sound_in(value).is_empty()) {
				p_item->add_button(at, get_editor_theme_icon(SNAME("Play")), BUTTON_PLAY, false, "Play");
			}
		}
		p_item->set_metadata(at, value);
		p_item->set_selectable(at, true);
		p_item->set_editable(at, true);
		p_item->set_custom_color(at, at_default.has(name) ? dim : normal);
		p_item->set_tooltip_text(at, shown + (at_default.has(name) ? " (default)" : (inherited.has(name) ? " (from the scene it inherits)" : "")));
	}
}

void TarragonTablesDock::_preview_ready(const String &p_path, const Ref<Texture2D> &p_preview, const Ref<Texture2D> &p_small, ObjectID p_item, uint64_t p_generation) {
	TreeItem *item = ObjectDB::get_instance<TreeItem>(p_item);
	if (item && p_preview.is_valid()) {
		item->set_icon(0, p_preview);
	}
}

// p_changes counts the files that changed on disk, whoever changed them. The
// table is read again once nothing is under way and somebody can see it.
void TarragonTablesDock::follow(uint64_t p_changes) {
	if (loaded && requests == 0 && p_changes != changes_shown && is_visible_in_tree()) {
		changes_shown = p_changes;
		_load();
	}
}

void TarragonTablesDock::_title_clicked(int p_column, int p_button) {
	if (p_button != int(MouseButton::LEFT)) {
		return;
	}
	const String name = p_column == 0 ? String("name") : String(shown_columns[p_column - 1]);
	sort = sort == name ? "-" + name : name;
	_load();
}

void TarragonTablesDock::_column_added(int p_index) {
	if (p_index > 0) {
		extra.push_back(more_columns->get_item_text(p_index));
		_load();
	}
}

void TarragonTablesDock::_activated() {
	TreeItem *item = tree->get_selected();
	if (!item || tree->get_selected_column() != 0) {
		return;
	}
	const String id = item->get_metadata(0);
	if (id.is_empty()) {
		limit = shown_ids.size() + 200;
		_load();
		return;
	}
	EditorNode::get_singleton()->load_scene_or_resource(id.get_slice("::", 0));
}

/* Edits */

void TarragonTablesDock::_cell_edited() {
	if (!filling && tree->get_edited() && tree->get_edited_column() > 0) {
		_take(tree->get_edited(), tree->get_edited_column());
	}
}

void TarragonTablesDock::_take(TreeItem *p_item, int p_column) {
	Variant value;
	switch (p_item->get_cell_mode(p_column)) {
		case TreeItem::CELL_MODE_CHECK:
			value = p_item->is_checked(p_column);
			break;
		case TreeItem::CELL_MODE_RANGE:
			value = int64_t(p_item->get_range(p_column));
			break;
		default: {
			const String text = p_item->get_text(p_column);
			value = text; // The owner reads it as the type of the property asks.
			const Variant old = p_item->get_metadata(p_column);
			if (_is_path(old) && !text.is_empty() && !text.contains_char('/')) {
				// The cell shows the name alone, and a name stands for a file beside the old one.
				if (text == String(old).get_file()) {
					return;
				}
				const String beside = String(old).get_slice("::", 0).get_base_dir().path_join(text);
				if (FileAccess::exists(beside)) {
					value = beside;
				}
			}
			if (text.begins_with("[") || text.begins_with("{")) {
				JSON json;
				if (json.parse(text) == OK) {
					value = json.get_data();
				}
			} else if (text.is_empty() && Dictionary(Array(data["columns"])[p_column - 1]).has("resource")) {
				value = Variant();
			}
		}
	}
	_set_cell(p_item->get_metadata(0), shown_columns[p_column - 1], value);
}

void TarragonTablesDock::_button_clicked(TreeItem *p_item, int p_column, int p_id, int p_button) {
	if (p_id == BUTTON_PLAY) {
		const String path = _sound_in(p_item->get_metadata(p_column));
		const Ref<AudioStream> stream = ResourceLoader::load(path, "AudioStream");
		const bool same = player->is_playing() && player->get_stream() == stream;
		player->stop();
		if (!same && stream.is_valid()) {
			player->set_stream(stream);
			player->play();
		}
		return;
	}
	Vector<StringName> types;
	for (const String &type : String(Dictionary(Array(data["columns"])[p_column - 1])["type"]).split(",", false)) {
		types.push_back(type.strip_edges());
	}
	EditorNode::get_singleton()->get_quick_open_dialog()->popup_dialog(types, callable_mp(this, &TarragonTablesDock::_file_chosen).bind(p_item->get_metadata(0), shown_columns[p_column - 1]));
}

void TarragonTablesDock::_file_chosen(const String &p_path, const String &p_row, const String &p_column) {
	if (!p_path.is_empty()) {
		_set_cell(p_row, p_column, p_path);
	}
}

void TarragonTablesDock::_set_cell(const String &p_row, const String &p_column, const Variant &p_value) {
	Dictionary edit;
	edit["row"] = p_row;
	edit["column"] = p_column;
	edit["value"] = p_value;
	for (const Variant &each : Array(data.get("rows", Array()))) {
		const Dictionary row = each;
		if (String(row["id"]) == p_row) {
			edit["was"] = Dictionary(row["values"]).get(p_column, Variant()); // Refused if somebody else was faster.
		}
	}
	Array edits;
	edits.push_back(edit);
	Dictionary params = _source().duplicate();
	params.erase("method");
	if (inside->is_pressed() && _method() == "table") {
		params["inline"] = true;
	}
	params["edits"] = edits;
	const String what = vformat("Set %s of %s", p_column, p_row.get_file());
	_call(_method(".set"), params, callable_mp(this, &TarragonTablesDock::_written).bind(what, _method(".set")));
}

void TarragonTablesDock::_bulk_pressed() {
	if (bulk_column->get_selected() < 0) {
		return;
	}
	const String column = bulk_column->get_item_text(bulk_column->get_selected());
	Dictionary params = _question();
	Dictionary values;
	switch (bulk_kind->get_selected()) {
		case 0: {
			const String text = bulk_value->get_text();
			JSON json;
			values[column] = (text.begins_with("[") || text.begins_with("{")) && json.parse(text) == OK ? json.get_data() : Variant(text);
			params["set"] = values;
		} break;
		case 1:
			values[column] = bulk_value->get_text();
			params["expr"] = values;
			break;
		default: {
			Array columns;
			columns.push_back(column);
			params["reset"] = columns;
		}
	}
	bulk_request = params.duplicate();
	bulk_request["_method"] = _method(".set");
	bulk_request["_what"] = "Change " + column;
	params["dry_run"] = true;
	_call(_method(".set"), params, callable_mp(this, &TarragonTablesDock::_bulk_checked));
}

void TarragonTablesDock::_bulk_checked(const Dictionary &p_result) {
	requests--;
	if (!p_result.get("ok", false)) {
		_written(p_result, String(), String());
		requests++; // _written() counted an answer as well.
		return;
	}
	const Array changed = p_result.get("changed", Array());
	if (changed.is_empty()) {
		_tell("Every row already has that value.", false);
		return;
	}
	String text = vformat("%d cells in %d files:\n", changed.size(), Array(p_result.get("files", Array())).size());
	for (int i = 0; i < MIN(12, changed.size()); i++) {
		const Dictionary change = changed[i];
		text += vformat("\n%s: %s to %s", String(change["row"]).get_file(), _text(change.get("from", Variant())), _text(change.get("to", Variant())));
	}
	if (changed.size() > 12) {
		text += "\n...";
	}
	confirm->set_text(text);
	confirm->popup_centered();
}

void TarragonTablesDock::_bulk_confirmed() {
	Dictionary params = bulk_request.duplicate();
	const String method = params["_method"];
	const String what = params["_what"];
	params.erase("_method");
	params.erase("_what");
	_call(method, params, callable_mp(this, &TarragonTablesDock::_written).bind(what, method));
}

void TarragonTablesDock::_written(const Dictionary &p_result, const String &p_what, const String &p_method) {
	requests--;
	const String undo = p_result.get("undo", "");
	if (undo.is_empty()) {
		if (!p_result.get("ok", false)) {
			String message = p_result.get("message", "The change failed.");
			const Array problems = p_result.get("problems", Array());
			if (!problems.is_empty()) {
				const Dictionary problem = problems[0];
				message = vformat("%s: %s", problem.get("column", problem.get("row", "")), problem.get("message", ""));
				if (problems.size() > 1) {
					message += vformat(" (and %d more)", problems.size() - 1);
				}
			}
			_tell(message, true);
		}
		_show(); // The cell goes back to what the file says.
		return;
	}
	Step step;
	step.method = p_method;
	step.undo = undo;
	steps.push_back(step);
	EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
	// The files are written already, so no scene is left unsaved.
	undo_redo->create_action_for_history(p_what, EditorUndoRedoManager::GLOBAL_HISTORY, UndoRedo::MERGE_DISABLE, false, false);
	undo_redo->add_do_method(this, "_revert", steps.size() - 1);
	undo_redo->add_undo_method(this, "_revert", steps.size() - 1);
	undo_redo->commit_action(false);
	if (!p_result.get("ok", false)) {
		_tell(p_result.get("message", "The change was written, and the project has errors."), true);
	}
	_load();
}

// Undo and redo are the same request: the owner answers each with the id that
// takes it back.
void TarragonTablesDock::_revert(int p_step) {
	ERR_FAIL_INDEX(p_step, steps.size());
	Dictionary params;
	params["undo"] = steps[p_step].undo;
	_call(steps[p_step].method, params, callable_mp(this, &TarragonTablesDock::_reverted).bind(p_step));
}

void TarragonTablesDock::_reverted(const Dictionary &p_result, int p_step) {
	requests--;
	if (p_result.has("undo")) {
		steps.write[p_step].undo = p_result["undo"];
	} else {
		_tell(p_result.get("message", "The change could not be taken back."), true);
	}
	_load();
}

/* The window */

// Does what a person would, and says what is on the screen.
Dictionary TarragonTablesDock::drive(const Dictionary &p_params) {
	Dictionary result;
	const String act = p_params.get("act", "");
	if (act == "open") {
		EditorDockManager::get_singleton()->focus_dock(this);
	} else if (act == "pick") {
		for (int i = 0; i < picker->get_item_count(); i++) {
			const Dictionary metadata = picker->is_item_separator(i) ? Dictionary() : Dictionary(picker->get_item_metadata(i));
			if (!metadata.is_empty() && (metadata.get("class", "") == p_params["what"] || metadata.get("importer", "") == p_params["what"])) {
				picker->select(i);
				_source_picked(i);
				result["picked"] = true;
				break;
			}
		}
	} else if (act == "filter") {
		where->set_text(p_params["text"]);
		_load();
	} else if (act == "edit") {
		// As if the cell had been typed into.
		const int column = shown_columns.find(p_params["column"]) + 1;
		for (TreeItem *item = tree->get_root() ? tree->get_root()->get_first_child() : nullptr; item && column > 0; item = item->get_next()) {
			if (item->get_metadata(0) != p_params["row"]) {
				continue;
			}
			const int mode = item->get_cell_mode(column);
			if (mode == TreeItem::CELL_MODE_CHECK) {
				item->set_checked(column, p_params["value"]);
			} else if (mode == TreeItem::CELL_MODE_RANGE) {
				item->set_range(column, p_params["value"]);
			} else {
				item->set_text(column, p_params["value"]);
			}
			_take(item, column);
			result["edited"] = true;
		}
	} else if (act == "bulk") {
		for (int i = 0; i < bulk_column->get_item_count(); i++) {
			if (bulk_column->get_item_text(i) == String(p_params["column"])) {
				bulk_column->select(i);
			}
		}
		bulk_kind->select(1);
		bulk_value->set_text(p_params["expr"]);
		_bulk_pressed();
	} else if (act == "confirm") {
		if (confirm->is_visible()) {
			result["asked"] = confirm->get_text();
			confirm->hide();
			_bulk_confirmed();
		}
	} else if (act == "undo") {
		EditorUndoRedoManager::get_singleton()->undo_history(EditorUndoRedoManager::GLOBAL_HISTORY);
	} else if (act == "redo") {
		EditorUndoRedoManager::get_singleton()->redo_history(EditorUndoRedoManager::GLOBAL_HISTORY);
	} else if (act == "picture") {
		// What the window shows, as a file for whoever cannot see it.
		const Ref<Image> image = get_window()->get_texture()->get_image();
		const String path = EditorPaths::get_singleton()->get_project_data_dir().path_join("tarragon/tables.png");
		if (image.is_valid() && image->save_png(path) == OK) {
			result["picture"] = ProjectSettings::get_singleton()->globalize_path(path);
		}
	}
	result["ok"] = true;
	result["visible"] = is_visible_in_tree();
	result["busy"] = requests > 0;
	result["count"] = count->get_text();
	Array sources;
	for (int i = 0; i < picker->get_item_count(); i++) {
		sources.push_back(picker->get_item_text(i));
	}
	result["sources"] = sources;
	result["columns"] = shown_columns;
	Array rows;
	for (TreeItem *item = tree->get_root() ? tree->get_root()->get_first_child() : nullptr; item; item = item->get_next()) {
		Array cells;
		for (int i = 0; i < tree->get_columns(); i++) {
			const int mode = item->get_cell_mode(i);
			cells.push_back(mode == TreeItem::CELL_MODE_CHECK ? Variant(item->is_checked(i)) : (mode == TreeItem::CELL_MODE_RANGE ? Variant(item->get_range(i)) : Variant(item->get_text(i))));
		}
		rows.push_back(cells);
	}
	result["rows"] = rows;
	return result;
}

void TarragonTablesDock::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_VISIBILITY_CHANGED: {
			if (!is_visible_in_tree()) {
				if (player) {
					player->stop();
				}
			} else if (!loaded) {
				_load_sources();
			}
		} break;
	}
}

void TarragonTablesDock::_bind_methods() {
	ClassDB::bind_method(D_METHOD("_revert", "step"), &TarragonTablesDock::_revert);
}

TarragonTablesDock::TarragonTablesDock(TarragonOwner *p_owner) {
	owner = p_owner;
	set_name("Tables");
	set_icon_name("GridContainer");
	set_available_layouts(DOCK_LAYOUT_MAIN_SCREEN | DOCK_LAYOUT_FLOATING);
	set_default_slot(DOCK_SLOT_MAIN_SCREEN);

	VBoxContainer *box = memnew(VBoxContainer);
	add_child(box);

	HBoxContainer *bar = memnew(HBoxContainer);
	box->add_child(bar);
	picker = memnew(OptionButton);
	picker->set_tooltip_text("The class of resource or scene, or the kind of asset, whose files are the rows.");
	picker->connect(SceneStringName(item_selected), callable_mp(this, &TarragonTablesDock::_source_picked));
	bar->add_child(picker);
	inside = memnew(CheckBox);
	inside->set_text("Inside other files");
	inside->set_tooltip_text("The resources and nodes inside other files instead of whole files.");
	inside->connect(SceneStringName(toggled), callable_mp(this, &TarragonTablesDock::_load).unbind(1));
	bar->add_child(inside);
	where = memnew(LineEdit);
	where->set_placeholder("Filter: tier >= 2 and not flying");
	where->set_h_size_flags(SIZE_EXPAND_FILL);
	where->set_clear_button_enabled(true);
	where->connect(SceneStringName(text_submitted), callable_mp(this, &TarragonTablesDock::_load).unbind(1));
	bar->add_child(where);
	more_columns = memnew(OptionButton);
	more_columns->connect(SceneStringName(item_selected), callable_mp(this, &TarragonTablesDock::_column_added));
	bar->add_child(more_columns);
	count = memnew(Label);
	bar->add_child(count);

	tree = memnew(Tree);
	tree->set_v_size_flags(SIZE_EXPAND_FILL);
	tree->set_hide_root(true);
	tree->set_column_titles_visible(true);
	tree->set_select_mode(Tree::SELECT_SINGLE);
	tree->connect("item_edited", callable_mp(this, &TarragonTablesDock::_cell_edited));
	tree->connect("item_activated", callable_mp(this, &TarragonTablesDock::_activated));
	tree->connect("button_clicked", callable_mp(this, &TarragonTablesDock::_button_clicked));
	tree->connect("column_title_clicked", callable_mp(this, &TarragonTablesDock::_title_clicked));
	box->add_child(tree);

	HBoxContainer *bulk = memnew(HBoxContainer);
	box->add_child(bulk);
	Label *label = memnew(Label);
	label->set_text("All rows that match: set");
	bulk->add_child(label);
	bulk_column = memnew(OptionButton);
	bulk->add_child(bulk_column);
	bulk_kind = memnew(OptionButton);
	bulk_kind->add_item("to");
	bulk_kind->add_item("to the result of");
	bulk_kind->add_item("to the default");
	bulk->add_child(bulk_kind);
	bulk_value = memnew(LineEdit);
	bulk_value->set_placeholder("20, or hp * 1.2");
	bulk_value->set_custom_minimum_size(Size2(200 * EDSCALE, 0));
	bulk->add_child(bulk_value);
	bulk_button = memnew(Button);
	bulk_button->set_text("Preview...");
	bulk_button->connect(SceneStringName(pressed), callable_mp(this, &TarragonTablesDock::_bulk_pressed));
	bulk->add_child(bulk_button);

	confirm = memnew(ConfirmationDialog);
	confirm->set_title("Change these cells?");
	confirm->set_ok_button_text("Change");
	confirm->connect(SceneStringName(confirmed), callable_mp(this, &TarragonTablesDock::_bulk_confirmed));
	add_child(confirm);
	player = memnew(AudioStreamPlayer);
	add_child(player);
}
