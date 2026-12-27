/**************************************************************************/
/*  tarragon_rows.cpp                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_rows.h"

#include "core/math/math_funcs.h"
#include "core/variant/variant_parser.h"

static const int ROWS_SHOWN = 200;
static const int CELLS_SHOWN = 2000;
static const int EDITS_SHOWN = 200;
static const int PROBLEMS_SHOWN = 100;

/* Helpers */

bool TarragonRows::within(const String &p_path, const PackedStringArray &p_given) {
	if (p_given.is_empty()) {
		return true;
	}
	for (const String &each : p_given) {
		String wanted = each.replace("\\", "/").trim_prefix("res://").trim_prefix("./").trim_suffix("/");
		if (wanted.is_empty() || wanted == ".") {
			return true;
		}
		wanted = "res://" + wanted;
		if (wanted.contains_char('*') || wanted.contains_char('?')) {
			if (p_path.matchn(wanted)) {
				return true;
			}
		} else if (p_path == wanted || p_path.begins_with(wanted.ends_with("/") ? wanted : wanted + "/")) {
			return true;
		}
	}
	return false;
}

PackedStringArray TarragonRows::strings(const Variant &p_value) {
	PackedStringArray out;
	if (p_value.is_array()) {
		for (const Variant &each : Array(p_value)) {
			out.push_back(each);
		}
	} else if (p_value.is_string() && !String(p_value).is_empty()) {
		out = String(p_value).split(",", false);
	}
	return out;
}

Variant TarragonRows::to_json(const Variant &p_value) {
	switch (p_value.get_type()) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::FLOAT:
		case Variant::STRING:
			return p_value;
		case Variant::STRING_NAME:
		case Variant::NODE_PATH:
			return String(p_value);
		case Variant::ARRAY: {
			Array out;
			for (const Variant &item : Array(p_value)) {
				out.push_back(to_json(item));
			}
			return out;
		}
		case Variant::DICTIONARY: {
			Dictionary out;
			for (const KeyValue<Variant, Variant> &E : Dictionary(p_value)) {
				out[String(E.key)] = to_json(E.value);
			}
			return out;
		}
		case Variant::OBJECT: {
			const Ref<Resource> resource = p_value;
			if (resource.is_valid() && !resource->get_path().is_empty()) {
				return resource->get_path();
			}
			Object *object = p_value;
			return object ? Variant("<" + object->get_class() + ">") : Variant();
		}
		default: {
			String text;
			VariantWriter::write_to_string(p_value, text);
			return text;
		}
	}
}

/* Expressions */

static bool _is_name_char(char32_t p_c) {
	return is_ascii_identifier_char(p_c);
}

bool TarragonRows::compile(const String &p_text, Formula &r_formula, String &r_error) {
	HashSet<String> known;
	Vector<String> slashed; // Import options, such as compress/mode.
	HashSet<String> types_seen;
	for (const Row &row : rows) {
		if (types_seen.has(row.type)) {
			continue;
		}
		types_seen.insert(row.type);
		Vector<PropertyInfo> list;
		list_columns(row, true, list);
		for (const PropertyInfo &info : list) {
			if (!known.has(info.name)) {
				known.insert(info.name);
				if (info.name.contains_char('/')) {
					slashed.push_back(info.name);
				}
			}
		}
	}
	struct Longest {
		bool operator()(const String &p_a, const String &p_b) const { return p_a.length() > p_b.length(); }
	};
	slashed.sort_custom<Longest>();

	r_formula = Formula();
	String out;
	Vector<String> names;
	auto use = [&](const String &p_column) {
		int at = r_formula.columns.find(p_column);
		if (at < 0) {
			at = r_formula.columns.size();
			r_formula.columns.push_back(p_column);
			names.push_back("column_" + itos(at));
		}
		out += "column_" + itos(at);
	};
	// Whether a "." after this column goes on into another file.
	auto refers = [&](const String &p_column) {
		int looked = 0;
		for (const Row &row : rows) {
			const TarragonTable::Cell sample = cell(row, p_column);
			if (sample.state != TarragonTable::Cell::MISSING) {
				if (sample.info.type == Variant::OBJECT) {
					return true;
				}
				const String text = sample.value.is_string() ? String(sample.value) : String();
				if (text.begins_with("uid://") || text.begins_with("res://")) {
					return true;
				}
				if (!sample.value.is_string() || ++looked > 20) {
					return false;
				}
			}
		}
		return false;
	};

	int i = 0;
	while (i < p_text.length()) {
		const char32_t c = p_text[i];
		if (c == '"' || c == '\'') {
			int end = i + 1;
			while (end < p_text.length() && p_text[end] != c) {
				end += p_text[end] == '\\' ? 2 : 1;
			}
			end = MIN(end + 1, p_text.length());
			out += p_text.substr(i, end - i);
			i = end;
			continue;
		}
		const char32_t before = i > 0 ? p_text[i - 1] : ' ';
		const bool starts = (is_ascii_identifier_char(c) && !is_digit(c)) || c == '$';
		if (!starts || _is_name_char(before) || before == '.') {
			out += c;
			i++;
			continue;
		}
		bool matched = false;
		for (const String &name : slashed) {
			if (p_text.substr(i, name.length()) == name && (i + name.length() >= p_text.length() || !_is_name_char(p_text[i + name.length()]))) {
				use(name);
				i += name.length();
				matched = true;
				break;
			}
		}
		if (matched) {
			continue;
		}
		auto read = [&p_text](int p_from) {
			int end = p_from;
			const bool node = end < p_text.length() && p_text[end] == '$';
			end += node ? 1 : 0;
			while (end < p_text.length() && (_is_name_char(p_text[end]) || (node && p_text[end] == '/'))) {
				end++;
			}
			return end;
		};
		int end = read(i);
		String column = p_text.substr(i, end - i);
		if (!column.begins_with("$") && !known.has(column)) {
			if (column == "path" || column == "name" || column == "id" || column == "type") {
				use("@" + column);
			} else {
				out += column;
			}
			i = end;
			continue;
		}
		while (end < p_text.length() && p_text[end] == '.') {
			const int next = read(end + 1);
			if (next == end + 1 || (next < p_text.length() && p_text[next] == '(')) {
				break; // A call, such as display_name.begins_with("Big").
			}
			if (column.get_slicec('.', column.get_slice_count(".") - 1).begins_with("$") || refers(column)) {
				column += p_text.substr(end, next - end);
				end = next;
			} else {
				break; // A member, such as size.x.
			}
		}
		use(column);
		i = end;
	}

	r_formula.expression.instantiate();
	if (r_formula.expression->parse(out, names) != OK) {
		r_error = vformat("The expression \"%s\" cannot be read: %s", p_text, r_formula.expression->get_error_text());
		return false;
	}
	return true;
}

bool TarragonRows::evaluate(const Formula &p_formula, const Row &p_row, Variant &r_value, bool &r_missing, String &r_error) {
	Array inputs;
	r_missing = false;
	for (const String &column : p_formula.columns) {
		if (column == "@path") {
			inputs.push_back(p_row.path);
		} else if (column == "@name") {
			inputs.push_back(p_row.name);
		} else if (column == "@id") {
			inputs.push_back(p_row.id);
		} else if (column == "@type") {
			inputs.push_back(p_row.type);
		} else {
			const TarragonTable::Cell each = cell(p_row, column);
			r_missing = r_missing || each.state == TarragonTable::Cell::MISSING;
			inputs.push_back(each.value.get_type() == Variant::OBJECT ? to_json(each.value) : each.value);
		}
	}
	r_value = p_formula.expression->execute(inputs, nullptr, false);
	if (p_formula.expression->has_execute_failed()) {
		r_error = p_formula.expression->get_error_text();
		return false;
	}
	return true;
}

bool TarragonRows::filter(const String &p_where, String &r_error) {
	if (p_where.strip_edges().is_empty()) {
		return true;
	}
	Formula formula;
	if (!compile(p_where, formula, r_error)) {
		return false;
	}
	Vector<Row> kept;
	int failed = 0;
	String failure;
	for (const Row &row : rows) {
		Variant value;
		bool missing = false;
		if (!evaluate(formula, row, value, missing, failure)) {
			if (!missing) {
				failed++; // A row that lacks a column does not match.
			}
			continue;
		}
		if (value.booleanize()) {
			kept.push_back(row);
		}
	}
	if (failed > 0) {
		r_error = vformat("The expression \"%s\" failed on %d of %d rows: %s", p_where, failed, rows.size(), failure);
		return false;
	}
	rows = kept;
	return true;
}

bool TarragonRows::sort(const String &p_column, String &r_error) {
	const bool down = p_column.begins_with("-");
	const String column = p_column.trim_prefix("-");
	struct Key {
		Variant value;
		int row = 0;
		bool down = false;
		bool operator<(const Key &p_other) const {
			const bool none = value.get_type() == Variant::NIL;
			const bool other_none = p_other.value.get_type() == Variant::NIL;
			if (none || other_none) {
				return none == other_none ? row < p_other.row : other_none; // Empty cells last.
			}
			int order = 0;
			if (value.is_num() && p_other.value.is_num()) {
				order = double(value) < double(p_other.value) ? -1 : (double(value) > double(p_other.value) ? 1 : 0);
			} else {
				order = String(value).naturalnocasecmp_to(String(p_other.value));
			}
			return order == 0 ? row < p_other.row : (down ? order > 0 : order < 0);
		}
	};
	Vector<Key> keys;
	bool any = rows.is_empty();
	for (int i = 0; i < rows.size(); i++) {
		Key key;
		key.row = i;
		key.down = down;
		if (column == "path" || column == "name" || column == "id" || column == "type") {
			key.value = column == "path" ? rows[i].path : (column == "name" ? rows[i].name : (column == "id" ? rows[i].id : rows[i].type));
			any = true;
		} else {
			const TarragonTable::Cell each = cell(rows[i], column);
			any = any || each.state != TarragonTable::Cell::MISSING;
			key.value = to_json(each.value);
			if (key.value.get_type() == Variant::BOOL) {
				key.value = int(bool(key.value));
			}
		}
		keys.push_back(key);
	}
	if (!any) {
		r_error = vformat("No row has the column \"%s\" to sort by.", column);
		return false;
	}
	keys.sort();
	Vector<Row> sorted;
	for (const Key &key : keys) {
		sorted.push_back(rows[key.row]);
	}
	rows = sorted;
	return true;
}

/* The answer */

Dictionary TarragonRows::describe_column(const String &p_name, const TarragonTable::Cell &p_sample) {
	const PropertyInfo &info = p_sample.info;
	Dictionary out;
	out["name"] = p_name;
	out["type"] = info.type == Variant::NIL ? String("Variant") : Variant::get_type_name(info.type);
	if (info.type == Variant::OBJECT) {
		out["type"] = info.hint_string.is_empty() ? String("Resource") : info.hint_string;
		out["resource"] = true;
	}
	const TarragonTable::Range range = TarragonTable::range_of(info);
	if (range.valid) {
		out["min"] = range.min;
		out["max"] = range.max;
		if (range.step > 0) {
			out["step"] = range.step;
		}
		if (range.or_greater) {
			out["or_greater"] = true;
		}
		if (range.or_less) {
			out["or_less"] = true;
		}
	}
	if (range.degrees) {
		out["note"] = "Stored in radians. The bounds are in degrees.";
	}
	if (!range.unit.is_empty()) {
		out["unit"] = range.unit;
	}
	const Vector<Pair<String, Variant>> names = TarragonTable::names_of(info);
	if (!names.is_empty()) {
		Dictionary legend;
		for (const Pair<String, Variant> &name : names) {
			legend[name.first] = name.second;
		}
		out[info.hint == PROPERTY_HINT_FLAGS ? "flags" : "names"] = legend;
	}
	if (info.type == Variant::ARRAY) {
		const PropertyInfo element = TarragonTable::element_of(info);
		if (element.type != Variant::NIL) {
			out["type"] = "Array[" + (element.type == Variant::OBJECT && !element.hint_string.is_empty() ? element.hint_string : Variant::get_type_name(element.type)) + "]";
		}
	}
	if (info.hint == PROPERTY_HINT_MULTILINE_TEXT) {
		out["multiline"] = true;
	}
	if (p_sample.state != TarragonTable::Cell::INHERITED) {
		const Variant fallback = to_json(p_sample.fallback);
		if (fallback.get_type() != Variant::NIL) {
			out["default"] = fallback;
		}
	}
	return out;
}

Dictionary TarragonRows::answer(const Dictionary &p_params) {
	Dictionary result;
	String error;
	result["ok"] = false;
	const int found = rows.size();
	if (!filter(p_params.get("where", ""), error)) {
		result["message"] = error;
		return result;
	}
	const String order = p_params.get("sort", "");
	if (!order.is_empty() && !sort(order, error)) {
		result["message"] = error;
		return result;
	}
	const int total = rows.size();
	const int offset = CLAMP(int(p_params.get("offset", 0)), 0, total);

	// Without a choice: every column that a row sets, in the order of the class.
	PackedStringArray columns = strings(p_params.get("columns", Variant()));
	const bool chosen = !columns.is_empty();
	Array unset;
	HashMap<String, TarragonTable::Cell> samples;
	if (!chosen) {
		HashSet<String> set;
		HashSet<String> types_seen;
		Vector<String> all;
		for (int i = 0; i < rows.size(); i++) {
			Vector<PropertyInfo> list;
			list_columns(rows[i], false, list);
			const bool first = !types_seen.has(rows[i].type);
			types_seen.insert(rows[i].type);
			for (const PropertyInfo &info : list) {
				if (first && !samples.has(info.name)) {
					all.push_back(info.name);
					samples[info.name] = cell(rows[i], info.name);
				}
				if (set.has(info.name)) {
					continue;
				}
				const TarragonTable::Cell::State state = cell(rows[i], info.name).state;
				if (state == TarragonTable::Cell::SET || state == TarragonTable::Cell::INHERITED) {
					set.insert(info.name);
				}
			}
		}
		for (const String &name : all) {
			if (set.has(name)) {
				columns.push_back(name);
			} else {
				unset.push_back(name);
			}
		}
	} else {
		for (const String &name : columns) {
			String reason;
			for (const Row &row : rows) {
				const TarragonTable::Cell each = cell(row, name);
				if (each.state != TarragonTable::Cell::MISSING) {
					samples[name] = each;
					break;
				}
				reason = each.error.is_empty() ? reason : each.error;
			}
			if (!samples.has(name) && !rows.is_empty()) {
				Vector<PropertyInfo> list;
				list_columns(rows[0], false, list);
				PackedStringArray known;
				for (const PropertyInfo &info : list) {
					known.push_back(info.name);
				}
				result["message"] = vformat("No row has the column \"%s\". %s Columns: %s.", name, reason, String(", ").join(known));
				return result;
			}
		}
	}

	// An answer that nobody can read helps nobody.
	const int fitting = CLAMP(CELLS_SHOWN / MAX(1, columns.size()), 10, ROWS_SHOWN);
	const int limit = MAX(0, int(p_params.get("limit", fitting)));
	const int end = MIN(total, offset + limit);

	Array out_columns;
	for (const String &name : columns) {
		if (samples.has(name)) {
			out_columns.push_back(describe_column(name, samples[name]));
		}
	}
	Array out_rows;
	for (int i = offset; i < end; i++) {
		const Row &row = rows[i];
		Dictionary item;
		item["id"] = row.id;
		item["name"] = row.name;
		item["type"] = row.type;
		Dictionary values;
		Array at_default;
		Array inherited;
		Dictionary problems;
		for (const String &name : columns) {
			const TarragonTable::Cell each = cell(row, name);
			if (!each.error.is_empty()) {
				problems[name] = each.error;
			}
			if (each.state == TarragonTable::Cell::MISSING) {
				continue;
			}
			values[name] = to_json(each.value);
			if (each.state == TarragonTable::Cell::DEFAULT) {
				at_default.push_back(name);
			} else if (each.state == TarragonTable::Cell::INHERITED) {
				inherited.push_back(name);
			}
		}
		item["values"] = values;
		if (!at_default.is_empty()) {
			item["at_default"] = at_default;
		}
		if (!inherited.is_empty()) {
			item["inherited"] = inherited;
		}
		if (!problems.is_empty()) {
			item["problems"] = problems;
		}
		out_rows.push_back(item);
	}
	result["ok"] = true;
	result["total"] = total;
	if (total != found) {
		result["of"] = found;
	}
	if (offset > 0) {
		result["offset"] = offset;
	}
	if (end < total) {
		result["note"] = vformat("Rows %d to %d of %d. Ask for more with offset and limit.", offset + 1, end, total);
	}
	result["columns"] = out_columns;
	if (!unset.is_empty()) {
		result["unset_columns"] = unset; // Every row has the default.
	}
	result["rows"] = out_rows;
	return result;
}

/* Edits */

// 0.1 + 0.2 is 0.30000000000000004, and nobody wants to read that in a file.
static double _without_noise(double p_value) {
	if (p_value == 0 || !Math::is_finite(p_value)) {
		return p_value;
	}
	const int decimals = 13 - int(Math::floor(Math::log(Math::abs(p_value)) / Math::log(10.0)));
	return decimals < 0 || decimals > 14 ? p_value : String::num(p_value, decimals).to_float();
}

void TarragonRows::gather(const Dictionary &p_params, Vector<Edit> &r_edits, Array &r_problems) {
	const bool any_range = p_params.get("any_range", false);
	HashMap<String, int> by_key; // Rows can share a cell.
	int more = 0;

	auto refuse = [&](const String &p_row, const String &p_column, const String &p_message) {
		if (r_problems.size() >= PROBLEMS_SHOWN) {
			more++;
			return;
		}
		Dictionary problem;
		problem["row"] = p_row;
		problem["column"] = p_column;
		problem["message"] = p_message;
		r_problems.push_back(problem);
	};
	auto take = [&](int p_row, const String &p_column, const TarragonTable::Cell &p_cell, const Variant &p_value) {
		const String key = cell_key(rows[p_row], p_column, p_cell);
		if (const int *known = by_key.getptr(key)) {
			if (!TarragonTable::same(r_edits[*known].value, p_value)) {
				refuse(rows[p_row].id, p_column, vformat("It is the same value as %s of %s, and the two would get different values.", r_edits[*known].column, rows[r_edits[*known].row].id));
			}
			return;
		}
		by_key[key] = r_edits.size();
		Edit edit;
		edit.row = p_row;
		edit.column = p_column;
		edit.cell = p_cell;
		edit.value = p_value;
		r_edits.push_back(edit);
	};
	auto set = [&](int p_row, const String &p_column, const Variant &p_given) {
		const TarragonTable::Cell each = cell(rows[p_row], p_column);
		if (each.state == TarragonTable::Cell::MISSING) {
			refuse(rows[p_row].id, p_column, each.error.is_empty() ? vformat("A %s has no property \"%s\".", rows[p_row].type, p_column) : each.error);
			return;
		}
		if (!each.locked.is_empty()) {
			refuse(rows[p_row].id, p_column, each.locked);
			return;
		}
		Variant value;
		String error;
		if (!TarragonTable::convert(each.info, p_given, any_range, value, error)) {
			refuse(rows[p_row].id, p_column, error);
			return;
		}
		take(p_row, p_column, each, value);
	};
	auto reset = [&](int p_row, const String &p_column) {
		const TarragonTable::Cell each = cell(rows[p_row], p_column);
		if (each.state == TarragonTable::Cell::MISSING) {
			refuse(rows[p_row].id, p_column, each.error.is_empty() ? vformat("A %s has no property \"%s\".", rows[p_row].type, p_column) : each.error);
			return;
		}
		if (!each.locked.is_empty()) {
			refuse(rows[p_row].id, p_column, each.locked);
			return;
		}
		take(p_row, p_column, each, each.fallback);
	};

	// Single cells.
	HashMap<String, int> by_id;
	for (int i = 0; i < rows.size(); i++) {
		by_id[rows[i].id] = i;
	}
	const Variant given = p_params.get("edits", Array());
	if (given.is_array()) {
		for (const Variant &entry : Array(given)) {
			const Dictionary edit = entry.get_type() == Variant::DICTIONARY ? Dictionary(entry) : Dictionary();
			const String id = edit.get("row", "");
			const String column = edit.get("column", "");
			const int *row = by_id.getptr(id);
			if (!row || column.is_empty()) {
				refuse(id, column, id.is_empty() || column.is_empty() ? "An edit needs \"row\", \"column\" and \"value\"." : "There is no such row.");
				continue;
			}
			if (edit.has("was")) {
				const TarragonTable::Cell now = cell(rows[*row], column);
				if (!TarragonTable::same(to_json(now.value), edit["was"])) {
					refuse(id, column, vformat("It has changed since it was read. It is %s now.", String(to_json(now.value))));
					continue;
				}
			}
			if (edit.get("reset", false)) {
				reset(*row, column);
			} else if (edit.has("value")) {
				set(*row, column, edit["value"]);
			} else {
				refuse(id, column, "An edit needs \"value\", or \"reset\": true.");
			}
		}
	}

	// The same for every row. Subclasses can have columns that the others lack.
	auto lacks = [&](int p_row, const String &p_column) {
		return !p_column.begins_with("$") && cell(rows[p_row], p_column.get_slicec('.', 0)).state == TarragonTable::Cell::MISSING;
	};
	auto each_row = [&](const String &p_column, auto p_do) {
		int lacking = 0;
		for (int i = 0; i < rows.size(); i++) {
			lacking += lacks(i, p_column) ? 1 : 0;
		}
		for (int i = 0; i < rows.size(); i++) {
			if (lacking == rows.size() || !lacks(i, p_column)) { // When none has it, each says so.
				p_do(i);
			}
		}
		if (lacking > 0) {
			without_column[p_column] = lacking;
		}
	};
	const Variant values = p_params.get("set", Dictionary());
	if (values.get_type() == Variant::DICTIONARY) {
		for (const KeyValue<Variant, Variant> &E : Dictionary(values)) {
			each_row(E.key, [&](int p_row) { set(p_row, E.key, E.value); });
		}
	}
	for (const String &column : strings(p_params.get("reset", Variant()))) {
		each_row(column, [&](int p_row) { reset(p_row, column); });
	}
	const Variant formulas = p_params.get("expr", Dictionary());
	if (formulas.get_type() == Variant::DICTIONARY) {
		for (const KeyValue<Variant, Variant> &E : Dictionary(formulas)) {
			Formula formula;
			String error;
			if (!compile(E.value, formula, error)) {
				refuse(String(), E.key, error);
				continue;
			}
			each_row(E.key, [&](int i) {
				Variant value;
				bool missing = false;
				if (!evaluate(formula, rows[i], value, missing, error)) {
					refuse(rows[i].id, E.key, error);
					return;
				}
				// The editor steps a number to its range and an int is whole.
				if (value.is_num()) {
					const TarragonTable::Cell each = cell(rows[i], E.key);
					const TarragonTable::Range range = TarragonTable::range_of(each.info);
					if (range.step > 0 && !range.degrees) {
						value = Math::snapped(double(value), range.step);
					}
					value = each.info.type == Variant::INT ? Variant(int64_t(Math::round(double(value)))) : Variant(_without_noise(value));
				}
				set(i, E.key, value);
			});
		}
	}
	if (more > 0) {
		refuse(String(), String(), vformat("And %d more.", more));
	}
	if (r_problems.is_empty()) {
		// What already has the value stays out of the files.
		Vector<Edit> changed;
		for (const Edit &edit : r_edits) {
			if (!TarragonTable::same(edit.value, edit.cell.value) || (edit.cell.state == TarragonTable::Cell::SET && TarragonTable::same(edit.value, edit.cell.fallback))) {
				changed.push_back(edit);
			}
		}
		r_edits = changed;
	}
}

Array TarragonRows::describe_edits(const Vector<Edit> &p_edits) {
	Array out;
	for (int i = 0; i < MIN(p_edits.size(), EDITS_SHOWN); i++) {
		const Edit &edit = p_edits[i];
		Dictionary item;
		item["row"] = rows[edit.row].id;
		item["column"] = edit.column;
		item["from"] = to_json(edit.cell.value);
		item["to"] = to_json(edit.value);
		if (edit.cell.place.file && edit.cell.place.file->path != rows[edit.row].path) {
			item["file"] = edit.cell.place.file->path;
		}
		out.push_back(item);
	}
	return out;
}
