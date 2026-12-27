/**************************************************************************/
/*  tarragon_scan.cpp                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_scan.h"

#include "core/string/char_utils.h"

namespace TarragonScan {

// Reads a quoted string that opens at p_at and returns the position after it.
// r_line is advanced past every line break inside.
static int _read_string(const String &p_source, int p_at, bool p_allow_triple, bool p_raw, int &r_content_start, int &r_content_end, String &r_value, int &r_line) {
	const int length = p_source.length();
	const char32_t quote = p_source[p_at];
	const bool triple = p_allow_triple && p_at + 2 < length && p_source[p_at + 1] == quote && p_source[p_at + 2] == quote;
	int i = p_at + (triple ? 3 : 1);
	r_content_start = i;

	String value;
	while (i < length) {
		const char32_t c = p_source[i];
		if (c == '\\' && i + 1 < length) {
			const char32_t next = p_source[i + 1];
			if (next == '\n') {
				r_line++;
			}
			if (p_raw) {
				value += c;
				value += next;
				i += 2;
				continue;
			}
			i += 2;
			switch (next) {
				case 'n':
					value += U'\n';
					break;
				case 't':
					value += U'\t';
					break;
				case 'r':
					value += U'\r';
					break;
				case 'a':
					value += U'\a';
					break;
				case 'b':
					value += U'\b';
					break;
				case 'f':
					value += U'\f';
					break;
				case 'v':
					value += U'\v';
					break;
				case '\n':
					break; // A line continued inside the string.
				case 'u':
				case 'U': {
					const int digits = next == 'u' ? 4 : 6;
					char32_t code = 0;
					int read = 0;
					while (read < digits && i < length && is_hex_digit(p_source[i])) {
						const char32_t d = p_source[i];
						code = code * 16 + (is_digit(d) ? d - '0' : (d | 0x20) - 'a' + 10);
						i++;
						read++;
					}
					if (code != 0) {
						value += code;
					}
				} break;
				default:
					value += next;
					break;
			}
			continue;
		}
		if (c == quote) {
			if (!triple) {
				r_content_end = i;
				r_value = value;
				return i + 1;
			}
			if (i + 2 < length && p_source[i + 1] == quote && p_source[i + 2] == quote) {
				r_content_end = i;
				r_value = value;
				return i + 3;
			}
		}
		if (c == '\n') {
			r_line++;
		}
		value += c;
		i++;
	}
	// The string never closes.
	r_content_end = length;
	r_value = value;
	return length;
}

/* GDScript */

// Words after which an expression starts, so that a following "%" opens a node
// name and is no operator.
static bool _starts_expression(const String &p_word) {
	static const char *words[] = { "return", "in", "and", "or", "not", "if", "elif", "else", "while", "for", "await", "match", "when", "assert", "is", "as", nullptr };
	for (int i = 0; words[i]; i++) {
		if (p_word == words[i]) {
			return true;
		}
	}
	return false;
}

// True when nothing but indentation comes before p_at on its line. A "%" there
// opens a statement, so it is a node name.
static bool _first_on_line(const String &p_source, int p_at) {
	for (int k = p_at - 1; k >= 0; k--) {
		if (p_source[k] == '\n') {
			return true;
		}
		if (p_source[k] != ' ' && p_source[k] != '\t') {
			return false;
		}
	}
	return true;
}

static bool _after_operand(const Vector<Token> &p_tokens, int p_count) {
	if (p_count <= 0) {
		return false;
	}
	const Token &last = p_tokens[p_count - 1];
	switch (last.type) {
		case Token::IDENTIFIER:
			return !_starts_expression(last.text);
		case Token::NUMBER:
		case Token::STRING:
		case Token::GET_NODE:
			return true;
		case Token::SYMBOL:
			return last.text == ")" || last.text == "]" || last.text == "}";
	}
	return false;
}

Vector<Token> gdscript(const String &p_source) {
	Vector<Token> out;
	const int length = p_source.length();
	int i = 0;
	int line = 1;

	while (i < length) {
		const char32_t c = p_source[i];
		if (c == '\n') {
			line++;
			i++;
			continue;
		}
		if (c == ' ' || c == '\t' || c == '\r' || c == '\\') {
			i++;
			continue;
		}
		if (c == '#') {
			while (i < length && p_source[i] != '\n') {
				i++;
			}
			continue;
		}

		if (c == '"' || c == '\'') {
			Token token;
			token.type = Token::STRING;
			token.start = i;
			token.line = line;
			// A sign right in front of the quote belongs to the literal.
			if (!out.is_empty()) {
				const Token &before = out[out.size() - 1];
				if (before.type == Token::SYMBOL && before.end == i) {
					const char32_t sign = before.text[0];
					const bool takes = sign == '&' || sign == '^' || sign == '$' || (sign == '%' && !_after_operand(out, out.size() - 1));
					if (takes) {
						token.prefix = sign;
						token.start = before.start;
						token.line = before.line;
						out.resize(out.size() - 1);
					}
				}
			}
			i = _read_string(p_source, i, true, false, token.content_start, token.content_end, token.text, line);
			token.end = i;
			out.push_back(token);
			continue;
		}

		if (is_unicode_identifier_start(c)) {
			const int start = i;
			while (i < length && is_unicode_identifier_continue(p_source[i])) {
				i++;
			}
			Token token;
			token.start = start;
			token.line = line;
			if (i - start == 1 && c == 'r' && i < length && (p_source[i] == '"' || p_source[i] == '\'')) {
				token.type = Token::STRING;
				token.raw = true;
				i = _read_string(p_source, i, true, true, token.content_start, token.content_end, token.text, line);
			} else {
				token.type = Token::IDENTIFIER;
				token.text = p_source.substr(start, i - start);
				token.content_start = start;
				token.content_end = i;
			}
			token.end = i;
			out.push_back(token);
			continue;
		}

		if (is_digit(c)) {
			Token token;
			token.type = Token::NUMBER;
			token.start = i;
			token.line = line;
			while (i < length && (is_ascii_identifier_char(p_source[i]) || (p_source[i] == '.' && i + 1 < length && is_digit(p_source[i + 1])))) {
				i++;
			}
			token.end = i;
			token.text = p_source.substr(token.start, i - token.start);
			out.push_back(token);
			continue;
		}

		if (c == '$' && i + 1 < length && (is_unicode_identifier_start(p_source[i + 1]) || p_source[i + 1] == '%' || p_source[i + 1] == '/')) {
			Token token;
			token.type = Token::GET_NODE;
			token.start = i;
			token.line = line;
			i++;
			token.content_start = i;
			while (i < length && (is_unicode_identifier_continue(p_source[i]) || p_source[i] == '/' || p_source[i] == '%')) {
				i++;
			}
			token.content_end = i;
			token.end = i;
			token.text = p_source.substr(token.content_start, i - token.content_start);
			out.push_back(token);
			continue;
		}

		if (c == '%' && i + 1 < length && is_unicode_identifier_start(p_source[i + 1]) && (!_after_operand(out, out.size()) || _first_on_line(p_source, i))) {
			Token token;
			token.type = Token::GET_NODE;
			token.start = i;
			token.line = line;
			token.content_start = i;
			i++;
			while (i < length && is_unicode_identifier_continue(p_source[i])) {
				i++;
			}
			token.content_end = i;
			token.end = i;
			token.text = p_source.substr(token.start, i - token.start);
			out.push_back(token);
			continue;
		}

		Token token;
		token.type = Token::SYMBOL;
		token.start = i;
		token.end = i + 1;
		token.line = line;
		token.text = String::chr(c);
		out.push_back(token);
		i++;
	}
	return out;
}

/* The engine's text format */

// Reads one value and records the strings in it. A header attribute ends at
// a space or at the closing bracket, a body property at the end of its line.
// Both run on while a bracket of the value is open.
static int _read_value(const String &p_source, int p_at, bool p_header, int p_entry, TextFile &r_file, int &r_line) {
	const int length = p_source.length();
	int i = p_at;
	Vector<String> open; // What opened each bracket: the name before "(", or nothing.
	String word;

	while (i < length) {
		const char32_t c = p_source[i];
		if (open.is_empty()) {
			if (p_header && (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ']')) {
				break;
			}
			if (!p_header && c == '\n') {
				break;
			}
		}
		if (c == '"') {
			TextString string;
			string.entry = p_entry;
			string.start = i;
			string.line = r_line;
			if (i > p_at && (p_source[i - 1] == '&' || p_source[i - 1] == '^')) {
				string.prefix = p_source[i - 1];
			}
			if (!open.is_empty()) {
				string.wrapper = open[open.size() - 1];
			}
			i = _read_string(p_source, i, false, false, string.content_start, string.content_end, string.value, r_line);
			string.end = i;
			r_file.strings.push_back(string);
			word = String();
			continue;
		}
		if (c == ';') {
			while (i < length && p_source[i] != '\n') {
				i++;
			}
			continue;
		}
		if (c == '\n') {
			r_line++;
		}
		if (c == '(') {
			open.push_back(word);
		} else if (c == '[' || c == '{') {
			open.push_back(String());
		} else if (c == ')' || c == ']' || c == '}') {
			if (!open.is_empty()) {
				open.resize(open.size() - 1);
			}
		}
		if (is_ascii_identifier_char(c)) {
			word += c;
		} else {
			word = String();
		}
		i++;
	}
	return i;
}

static void _close_entry(const String &p_source, TextEntry &r_entry, int p_value_end, const TextFile &p_file) {
	int end = p_value_end;
	while (end > r_entry.value_start && (p_source[end - 1] == ' ' || p_source[end - 1] == '\t' || p_source[end - 1] == '\r')) {
		end--;
	}
	r_entry.value_end = end;
	r_entry.string_count = p_file.strings.size() - r_entry.first_string;
}

TextFile text(const String &p_source) {
	TextFile file;
	const int length = p_source.length();
	int i = 0;
	int line = 1;

	// What stands before the first header, as project.godot's config_version does.
	TextSection lead;
	file.sections.push_back(lead);

	while (i < length) {
		const char32_t c = p_source[i];
		if (c == '\n') {
			line++;
			i++;
			continue;
		}
		if (c == ' ' || c == '\t' || c == '\r') {
			i++;
			continue;
		}
		if (c == ';') {
			while (i < length && p_source[i] != '\n') {
				i++;
			}
			continue;
		}

		if (c == '[') {
			TextSection section;
			section.start = i;
			section.line = line;
			section.first_entry = file.entries.size();
			i++;
			const int tag_start = i;
			while (i < length && p_source[i] != ' ' && p_source[i] != '\t' && p_source[i] != ']' && p_source[i] != '\n' && p_source[i] != '\r') {
				i++;
			}
			section.tag = p_source.substr(tag_start, i - tag_start);
			const int index = file.sections.size();

			while (i < length) {
				const char32_t h = p_source[i];
				if (h == '\n') {
					line++;
					i++;
					continue;
				}
				if (h == ' ' || h == '\t' || h == '\r') {
					i++;
					continue;
				}
				if (h == ']') {
					i++;
					break;
				}
				TextEntry entry;
				entry.section = index;
				entry.header = true;
				entry.line = line;
				entry.key_start = i;
				while (i < length && p_source[i] != '=' && p_source[i] != ']' && p_source[i] != '\n') {
					i++;
				}
				entry.key_end = i;
				entry.key = p_source.substr(entry.key_start, entry.key_end - entry.key_start).strip_edges();
				if (i >= length || p_source[i] != '=') {
					continue; // A word with no value. Nothing to record.
				}
				i++;
				entry.value_start = i;
				entry.first_string = file.strings.size();
				i = _read_value(p_source, i, true, file.entries.size(), file, line);
				_close_entry(p_source, entry, i, file);
				file.entries.push_back(entry);
			}
			section.header_end = i;
			section.entry_count = file.entries.size() - section.first_entry;
			file.sections.push_back(section);
			continue;
		}

		// A property: everything up to "=" is its name.
		TextEntry entry;
		entry.section = file.sections.size() - 1;
		entry.line = line;
		entry.key_start = i;
		while (i < length && p_source[i] != '=' && p_source[i] != '\n') {
			i++;
		}
		if (i >= length || p_source[i] != '=') {
			continue; // A line that is no property.
		}
		entry.key_end = i;
		while (entry.key_end > entry.key_start && (p_source[entry.key_end - 1] == ' ' || p_source[entry.key_end - 1] == '\t')) {
			entry.key_end--;
		}
		entry.key = p_source.substr(entry.key_start, entry.key_end - entry.key_start);
		i++;
		while (i < length && (p_source[i] == ' ' || p_source[i] == '\t')) {
			i++;
		}
		entry.value_start = i;
		entry.first_string = file.strings.size();
		i = _read_value(p_source, i, false, file.entries.size(), file, line);
		_close_entry(p_source, entry, i, file);
		file.entries.push_back(entry);
		file.sections.write[entry.section].entry_count = file.entries.size() - file.sections[entry.section].first_entry;
	}

	for (int s = 0; s < file.sections.size(); s++) {
		file.sections.write[s].end = s + 1 < file.sections.size() ? file.sections[s + 1].start : length;
	}
	return file;
}

const TextEntry *TextFile::find(int p_section, const String &p_key) const {
	if (p_section < 0 || p_section >= sections.size()) {
		return nullptr;
	}
	const TextSection &section = sections[p_section];
	for (int i = section.first_entry; i < section.first_entry + section.entry_count; i++) {
		if (entries[i].key == p_key) {
			return &entries[i];
		}
	}
	return nullptr;
}

String TextFile::raw(const String &p_source, int p_section, const String &p_key) const {
	const TextEntry *entry = find(p_section, p_key);
	return entry ? p_source.substr(entry->value_start, entry->value_end - entry->value_start) : String();
}

String TextFile::string(int p_section, const String &p_key) const {
	const TextEntry *entry = find(p_section, p_key);
	if (!entry || entry->string_count != 1) {
		return String();
	}
	const TextString &only = strings[entry->first_string];
	const int start = only.start - (only.prefix ? 1 : 0);
	if (start != entry->value_start || only.end != entry->value_end) {
		return String();
	}
	return only.value;
}

const TextEntry *find_property(const TextFile &p_file, const String &p_where, const String &p_property) {
	const bool in_sub_resource = p_where.begins_with("sub_resource ");
	for (int s = 0; s < p_file.sections.size(); s++) {
		const TextSection &section = p_file.sections[s];
		bool found = false;
		if (in_sub_resource) {
			found = section.tag == "sub_resource" && p_file.string(s, "id") == p_where.trim_prefix("sub_resource ");
		} else if (section.tag == "resource") {
			found = p_where == "resource";
		} else if (section.tag == "node") {
			const String parent = p_file.string(s, "parent");
			const String name = p_file.string(s, "name");
			found = p_where == (parent.is_empty() ? String(".") : (parent == "." ? name : parent.path_join(name)));
		}
		if (!found) {
			continue;
		}
		for (int e = section.first_entry; e < section.first_entry + section.entry_count; e++) {
			if (!p_file.entries[e].header && p_file.entries[e].key == p_property) {
				return &p_file.entries[e];
			}
		}
	}
	return nullptr;
}

/* Shaders */

Vector<Include> shader_includes(const String &p_source) {
	Vector<Include> out;
	const int length = p_source.length();
	int i = 0;
	int line = 1;
	bool in_block_comment = false;

	while (i < length) {
		// One line at a time.
		int end = i;
		while (end < length && p_source[end] != '\n') {
			end++;
		}
		int at = i;
		if (!in_block_comment) {
			while (at < end && (p_source[at] == ' ' || p_source[at] == '\t')) {
				at++;
			}
			if (end - at > 8 && p_source.substr(at, 8) == "#include") {
				int quote = at + 8;
				while (quote < end && p_source[quote] != '"') {
					quote++;
				}
				int close = quote + 1;
				while (close < end && p_source[close] != '"') {
					close++;
				}
				if (quote < end && close < end) {
					Include include;
					include.content_start = quote + 1;
					include.content_end = close;
					include.value = p_source.substr(quote + 1, close - quote - 1);
					include.line = line;
					out.push_back(include);
				}
			}
		}
		for (int k = i; k + 1 < end; k++) {
			if (!in_block_comment && p_source[k] == '/' && p_source[k + 1] == '/') {
				break;
			}
			if (!in_block_comment && p_source[k] == '/' && p_source[k + 1] == '*') {
				in_block_comment = true;
				k++;
			} else if (in_block_comment && p_source[k] == '*' && p_source[k + 1] == '/') {
				in_block_comment = false;
				k++;
			}
		}
		i = end + 1;
		line++;
	}
	return out;
}

/* Rewriting */

struct EditOrder {
	bool operator()(const Edit &p_a, const Edit &p_b) const {
		return p_a.start < p_b.start;
	}
};

bool apply(const String &p_source, Vector<Edit> p_edits, String &r_out) {
	p_edits.sort_custom<EditOrder>();
	String out;
	int at = 0;
	for (const Edit &edit : p_edits) {
		if (edit.start < at || edit.end < edit.start || edit.end > p_source.length()) {
			return false;
		}
		out += p_source.substr(at, edit.start - at);
		out += edit.text;
		at = edit.end;
	}
	out += p_source.substr(at);
	r_out = out;
	return true;
}

String escape(const String &p_value) {
	return p_value.replace("\\", "\\\\").replace("\"", "\\\"");
}

int line_of(const String &p_source, int p_offset) {
	int line = 1;
	const int end = MIN(p_offset, p_source.length());
	for (int i = 0; i < end; i++) {
		if (p_source[i] == '\n') {
			line++;
		}
	}
	return line;
}

} // namespace TarragonScan
