/**************************************************************************/
/*  tarragon_config_patch.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_config_patch.h"

#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/variant/variant_parser.h"

const TarragonConfigPatch::Entry *TarragonConfigPatch::Document::find(const String &p_section, const String &p_key) const {
	for (const Entry &entry : entries) {
		if (entry.key == p_key && entry.section == p_section) {
			return &entry;
		}
	}
	return nullptr;
}

static bool _parse_value(const String &p_raw, Variant &r_value) {
	VariantParser::StreamString stream;
	stream.s = p_raw;
	String error;
	int line = 0;
	return VariantParser::parse(&stream, r_value, error, line) == OK;
}

// The engine's own spelling of a value, so that "1.0" and "1" or two layouts
// of one dictionary compare equal. A value the parser cannot read on its own
// (one that refers to resources) is compared as written.
static String _normalize(const String &p_raw) {
	Variant value;
	if (!_parse_value(p_raw, value)) {
		return p_raw.strip_edges();
	}
	String text;
	VariantWriter::write_to_string(value, text);
	return text;
}

// Skips a double-quoted string that starts at p_from. Returns the index one
// past its closing quote, or -1 when it never closes.
static int _skip_string(const String &p_text, int p_from) {
	const int length = p_text.length();
	for (int i = p_from + 1; i < length; i++) {
		const char32_t c = p_text[i];
		if (c == '\\') {
			i++;
		} else if (c == '"') {
			return i + 1;
		}
	}
	return -1;
}

static int _line_end(const String &p_text, int p_from) {
	const int newline = p_text.find_char('\n', p_from);
	return newline == -1 ? p_text.length() : newline + 1;
}

bool TarragonConfigPatch::scan(const String &p_text, Document &r_document, String &r_error) {
	r_document.entries.clear();
	r_document.sections.clear();
	r_document.newline = p_text.contains("\r\n") ? "\r\n" : "\n";

	const int length = p_text.length();
	String section;
	int i = 0;
	int line = 1;

	auto count_lines = [&](int p_from, int p_to) {
		for (int k = p_from; k < p_to; k++) {
			if (p_text[k] == '\n') {
				line++;
			}
		}
	};

	while (i < length) {
		const char32_t c = p_text[i];
		if (c == '\n') {
			line++;
			i++;
		} else if (c == ' ' || c == '\t' || c == '\r' || c == 0xFEFF) {
			i++;
		} else if (c == ';') {
			i = _line_end(p_text, i);
			line++;
		} else if (c == '[') {
			// A section header. Its name ends at the first space or bracket.
			int close = i + 1;
			while (close < length && p_text[close] != ']' && p_text[close] != '\n') {
				if (p_text[close] == '"') {
					close = _skip_string(p_text, close);
					if (close == -1) {
						r_error = vformat("Line %d: a quoted string in a section header never closes.", line);
						return false;
					}
				} else {
					close++;
				}
			}
			if (close >= length || p_text[close] != ']') {
				r_error = vformat("Line %d: a section header has no closing bracket.", line);
				return false;
			}
			Section found;
			found.name = p_text.substr(i + 1, close - i - 1).strip_edges();
			found.header_start = i;
			found.header_end = _line_end(p_text, close);
			section = found.name;
			r_document.sections.push_back(found);
			i = found.header_end;
			line++;
		} else {
			Entry entry;
			entry.section = section;
			entry.start = i;

			// The key runs to the equals sign and may be quoted.
			int equals = i;
			while (equals < length && p_text[equals] != '=' && p_text[equals] != '\n') {
				if (p_text[equals] == '"') {
					equals = _skip_string(p_text, equals);
					if (equals == -1) {
						r_error = vformat("Line %d: a quoted key never closes.", line);
						return false;
					}
				} else {
					equals++;
				}
			}
			if (equals >= length || p_text[equals] != '=') {
				r_error = vformat("Line %d: expected \"key=value\", a [section] or a ; comment.", line);
				return false;
			}
			entry.key = p_text.substr(i, equals - i).strip_edges();
			if (entry.key.length() >= 2 && entry.key.begins_with("\"") && entry.key.ends_with("\"")) {
				entry.key = entry.key.substr(1, entry.key.length() - 2).c_unescape();
			}

			// The value ends at the first line end outside brackets and strings.
			int k = equals + 1;
			while (k < length && (p_text[k] == ' ' || p_text[k] == '\t')) {
				k++;
			}
			entry.value_start = k;
			int depth = 0;
			int value_end = -1;
			while (k < length) {
				const char32_t v = p_text[k];
				if (v == '"') {
					k = _skip_string(p_text, k);
					if (k == -1) {
						r_error = vformat("Line %d: the value of \"%s\" has a string that never closes.", line, entry.key);
						return false;
					}
					continue;
				}
				if (v == '(' || v == '[' || v == '{') {
					depth++;
				} else if (v == ')' || v == ']' || v == '}') {
					depth--;
				} else if (v == ';' && depth <= 0) {
					value_end = k; // A comment after the value.
					break;
				} else if (v == '\n' && depth <= 0) {
					value_end = k;
					break;
				} else if (v == ';') {
					// A comment inside a bracketed value runs to the end of its line.
					k = _line_end(p_text, k) - 1;
					continue;
				}
				k++;
			}
			if (value_end == -1) {
				if (depth > 0) {
					r_error = vformat("Line %d: the value of \"%s\" has a bracket that never closes.", line, entry.key);
					return false;
				}
				value_end = length;
			}
			while (value_end > entry.value_start && (p_text[value_end - 1] == ' ' || p_text[value_end - 1] == '\t' || p_text[value_end - 1] == '\r')) {
				value_end--;
			}
			entry.value_end = value_end;
			entry.line_end = _line_end(p_text, value_end);
			entry.raw = p_text.substr(entry.value_start, entry.value_end - entry.value_start);
			if (entry.raw.is_empty()) {
				r_error = vformat("Line %d: \"%s\" has no value.", line, entry.key);
				return false;
			}
			entry.normal = _normalize(entry.raw);
			r_document.entries.push_back(entry);

			count_lines(i, entry.line_end);
			i = entry.line_end;
		}
	}
	return true;
}

bool TarragonConfigPatch::diff(const String &p_from, const String &p_to, Vector<Difference> &r_differences, String &r_error) {
	Document from;
	Document to;
	if (!scan(p_from, from, r_error) || !scan(p_to, to, r_error)) {
		return false;
	}
	for (const Entry &entry : to.entries) {
		const Entry *before = from.find(entry.section, entry.key);
		if (before && before->normal == entry.normal) {
			continue;
		}
		Difference difference;
		difference.section = entry.section;
		difference.key = entry.key;
		difference.value_valid = _parse_value(entry.raw, difference.value);
		r_differences.push_back(difference);
	}
	for (const Entry &entry : from.entries) {
		if (!to.find(entry.section, entry.key)) {
			Difference difference;
			difference.section = entry.section;
			difference.key = entry.key;
			difference.removed = true;
			r_differences.push_back(difference);
		}
	}
	return true;
}

static String _encode_key(const String &p_key) {
	return p_key.property_name_encode();
}

bool TarragonConfigPatch::patch(const String &p_disk, const String &p_base, const String &p_new, String &r_out, PackedStringArray &r_changed, String &r_error, WasRemoved p_was_removed) {
	Document base;
	Document wanted;
	Document disk;
	String error;
	if (!scan(p_new, wanted, error)) {
		r_error = "The text to save is malformed: " + error;
		return false;
	}
	if (p_disk.strip_edges().is_empty()) {
		r_out = p_new; // Nothing on disk to keep.
		return true;
	}
	if (!scan(p_disk, disk, error)) {
		r_error = "The file on disk is malformed, so it was left alone. " + error;
		return false;
	}
	if (!scan(p_base, base, error)) {
		// Without a readable base every key counts as changed by this process.
		base = Document();
	}

	struct Edit {
		int position = 0;
		int length = 0;
		String text;
		int order = 0; // Keeps insertions at one position in their original order.
	};
	Vector<Edit> edits;
	const String &newline = disk.newline;

	// New keys are grouped per section, then added after the section's last entry.
	HashMap<String, Vector<String>> additions;
	Vector<String> addition_order;

	for (const Entry &entry : wanted.entries) {
		const Entry *before = base.find(entry.section, entry.key);
		if (before && before->normal == entry.normal) {
			continue; // This process did not change it. Whatever disk says stands.
		}
		const Entry *on_disk = disk.find(entry.section, entry.key);
		if (on_disk) {
			if (on_disk->normal == entry.normal) {
				continue;
			}
			Edit edit;
			edit.position = on_disk->value_start;
			edit.length = on_disk->value_end - on_disk->value_start;
			edit.text = entry.raw.replace("\r\n", "\n").replace("\n", newline);
			edits.push_back(edit);
		} else {
			if (!additions.has(entry.section)) {
				addition_order.push_back(entry.section);
			}
			additions[entry.section].push_back(_encode_key(entry.key) + "=" + entry.raw.replace("\r\n", "\n").replace("\n", newline) + newline);
		}
		r_changed.push_back(entry.section.is_empty() ? entry.key : entry.section + "/" + entry.key);
	}

	HashSet<String> emptied;
	for (const Entry &entry : base.entries) {
		if (wanted.find(entry.section, entry.key)) {
			continue;
		}
		if (p_was_removed && !p_was_removed(entry.section, entry.key, entry.normal)) {
			continue;
		}
		// This process had the key and dropped it, which is how a value set back
		// to its default is written.
		const Entry *on_disk = disk.find(entry.section, entry.key);
		if (!on_disk) {
			continue;
		}
		Edit edit;
		edit.position = on_disk->start;
		edit.length = on_disk->line_end - on_disk->start;
		edits.push_back(edit);
		emptied.insert(entry.section);
		r_changed.push_back(entry.section.is_empty() ? entry.key : entry.section + "/" + entry.key);
	}

	int order = 0;
	for (const String &section : addition_order) {
		String block;
		for (const String &line : additions[section]) {
			block += line;
		}
		emptied.erase(section);

		int position = -1;
		for (const Entry &entry : disk.entries) {
			if (entry.section == section) {
				position = entry.line_end;
			}
		}
		if (position == -1) {
			for (const Section &found : disk.sections) {
				if (found.name == section) {
					position = found.header_end;
					block = newline + block;
				}
			}
		}
		Edit edit;
		edit.order = ++order;
		if (position != -1) {
			edit.position = position;
			// The last line of the file may lack its newline.
			if (position == p_disk.length() && !p_disk.ends_with("\n")) {
				block = newline + block;
			}
		} else if (section.is_empty()) {
			// Keys outside any section go ahead of the first section.
			edit.position = disk.sections.is_empty() ? p_disk.length() : disk.sections[0].header_start;
			block += newline;
			if (edit.position == p_disk.length() && !p_disk.ends_with("\n")) {
				block = newline + block;
			}
		} else {
			edit.position = p_disk.length();
			block = (p_disk.ends_with("\n") ? String() : newline) + newline + "[" + section + "]" + newline + newline + block;
		}
		edit.text = block;
		edits.push_back(edit);
	}

	// A section this process emptied loses its header, when nothing but blank
	// lines would be left under it.
	for (const String &section : emptied) {
		bool keeps_an_entry = false;
		for (const Entry &entry : disk.entries) {
			if (entry.section != section) {
				continue;
			}
			bool removed = false;
			for (const Edit &edit : edits) {
				if (edit.position == entry.start && edit.length == entry.line_end - entry.start) {
					removed = true;
				}
			}
			keeps_an_entry = keeps_an_entry || !removed;
		}
		if (keeps_an_entry || section.is_empty()) {
			continue;
		}
		for (int s = 0; s < disk.sections.size(); s++) {
			if (disk.sections[s].name != section) {
				continue;
			}
			const int body_start = disk.sections[s].header_end;
			const int body_end = s + 1 < disk.sections.size() ? disk.sections[s + 1].header_start : p_disk.length();
			// Only blank lines and the removed entries may sit under the header.
			String rest = p_disk.substr(body_start, body_end - body_start);
			for (const Entry &entry : disk.entries) {
				if (entry.section == section) {
					rest = rest.replace(p_disk.substr(entry.start, entry.line_end - entry.start), "");
				}
			}
			if (!rest.strip_edges().is_empty()) {
				continue; // A comment lives there.
			}
			for (int e = edits.size() - 1; e >= 0; e--) {
				if (edits[e].position >= body_start && edits[e].position < body_end && edits[e].text.is_empty()) {
					edits.remove_at(e);
				}
			}
			Edit edit;
			edit.position = disk.sections[s].header_start;
			edit.length = body_end - disk.sections[s].header_start;
			edits.push_back(edit);
		}
	}

	if (edits.is_empty()) {
		r_out = p_disk;
		return true;
	}

	struct LaterFirst {
		bool operator()(const Edit &p_a, const Edit &p_b) const {
			return p_a.position == p_b.position ? p_a.order > p_b.order : p_a.position > p_b.position;
		}
	};
	edits.sort_custom<LaterFirst>();

	r_out = p_disk;
	for (const Edit &edit : edits) {
		r_out = r_out.substr(0, edit.position) + edit.text + r_out.substr(edit.position + edit.length);
	}
	return true;
}
