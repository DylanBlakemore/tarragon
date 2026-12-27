/**************************************************************************/
/*  tarragon_rows.h                                                       */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_table.h"

#include "core/math/expression.h"

// The rows of a table and what every table does with them: choosing rows and
// columns, sorting, the answer to a caller, and turning a caller's edits into
// checked changes. Where a cell comes from is up to the kind of table.
class TarragonRows {
public:
	struct Row {
		String id; // What a caller names it by.
		String path; // The file.
		String name; // Short, for people.
		String type;
		TarragonTable::Place place; // For a table of resources.
		int file = -1; // For a table of import settings: which file,
		int part = -1; // and which part of it. -1 is the file itself.
	};

	// A cell with a new value that has passed every check.
	struct Edit {
		int row = -1;
		String column;
		TarragonTable::Cell cell;
		Variant value;
	};

	// An expression over the columns of a row.
	struct Formula {
		Ref<Expression> expression;
		Vector<String> columns;
	};

	Vector<Row> rows;
	// Of the last gather(): how many rows lack a column that was to be set.
	Dictionary without_column;

	virtual TarragonTable::Cell cell(const Row &p_row, const String &p_column) = 0;
	// The properties a row has, in order.
	// p_all: also those the engine gives every object of the class.
	virtual void list_columns(const Row &p_row, bool p_all, Vector<PropertyInfo> &r_columns) = 0;
	// Two rows with the same key change the same value in the same file.
	virtual String cell_key(const Row &p_row, const String &p_column, const TarragonTable::Cell &p_cell) = 0;

	static bool within(const String &p_path, const PackedStringArray &p_given);
	static PackedStringArray strings(const Variant &p_value);
	static Variant to_json(const Variant &p_value);

	bool compile(const String &p_text, Formula &r_formula, String &r_error);
	// Returns false when the expression fails on this row.
	bool evaluate(const Formula &p_formula, const Row &p_row, Variant &r_value, bool &r_missing, String &r_error);
	bool filter(const String &p_where, String &r_error);
	bool sort(const String &p_column, String &r_error);

	// "columns", "where", "sort", "limit" and "offset" of the request.
	Dictionary answer(const Dictionary &p_params);
	Dictionary describe_column(const String &p_name, const TarragonTable::Cell &p_sample);

	// "edits", "set", "expr" and "reset" of the request. Problems are listed one
	// for each cell, and any of them stops the whole request.
	void gather(const Dictionary &p_params, Vector<Edit> &r_edits, Array &r_problems);
	Array describe_edits(const Vector<Edit> &p_edits);

	virtual ~TarragonRows() {}
};
