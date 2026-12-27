/**************************************************************************/
/*  tarragon_tables_dock.h                                                */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "editor/docks/editor_dock.h"

class AudioStreamPlayer;
class Button;
class CheckBox;
class ConfirmationDialog;
class Label;
class LineEdit;
class TarragonOwner;
class OptionButton;
class Tree;
class TreeItem;

// The Tables screen of the editor window: resources, scenes and import settings
// as rows. It sends the owner the same requests as "tarragon table" and "tarragon import",
// so it shows and writes what the command line does.
class TarragonTablesDock : public EditorDock {
	GDCLASS(TarragonTablesDock, EditorDock);

	enum {
		BUTTON_CHOOSE,
		BUTTON_PLAY,
	};

	TarragonOwner *owner = nullptr;

	OptionButton *picker = nullptr;
	CheckBox *inside = nullptr;
	LineEdit *where = nullptr;
	OptionButton *more_columns = nullptr;
	Label *count = nullptr;
	OptionButton *bulk_column = nullptr;
	OptionButton *bulk_kind = nullptr;
	LineEdit *bulk_value = nullptr;
	Button *bulk_button = nullptr;
	Tree *tree = nullptr;
	ConfirmationDialog *confirm = nullptr;
	AudioStreamPlayer *player = nullptr;

	Dictionary data; // The last answer.
	Array shown_ids; // What the tree was built from.
	Array shown_columns;
	PackedStringArray extra;
	String sort;
	int limit = 0;
	bool filling = false;
	bool loaded = false;
	uint64_t changes_shown = 0;
	int requests = 0;
	uint64_t generation = 0; // Answers to an older question are dropped.
	Dictionary bulk_request;

	// An edit in the editor's undo history. The owner's id for taking it back
	// changes each time it is undone or redone.
	struct Step {
		String method;
		String undo;
	};
	Vector<Step> steps;

	Dictionary _source() const;
	String _method(const String &p_suffix = "") const;
	Dictionary _question() const;
	void _call(const String &p_method, const Dictionary &p_params, const Callable &p_then);
	void _tell(const String &p_message, bool p_error);

	void _load_sources();
	void _sources_loaded(const Dictionary &p_result, bool p_imports);
	void _source_picked(int p_index);
	void _load();
	void _table_loaded(const Dictionary &p_result, uint64_t p_generation);
	void _columns_loaded(const Dictionary &p_result, uint64_t p_generation, const Array &p_unset);
	void _show();
	void _fill(TreeItem *p_item, const Dictionary &p_row);
	void _preview_ready(const String &p_path, const Ref<Texture2D> &p_preview, const Ref<Texture2D> &p_small, ObjectID p_item, uint64_t p_generation);

	void _title_clicked(int p_column, int p_button);
	void _column_added(int p_index);
	void _cell_edited();
	void _take(TreeItem *p_item, int p_column);
	void _activated();
	void _button_clicked(TreeItem *p_item, int p_column, int p_id, int p_button);
	void _file_chosen(const String &p_path, const String &p_row, const String &p_column);
	void _set_cell(const String &p_row, const String &p_column, const Variant &p_value);

	void _bulk_pressed();
	void _bulk_checked(const Dictionary &p_result);
	void _bulk_confirmed();

	void _written(const Dictionary &p_result, const String &p_what, const String &p_method);
	void _revert(int p_step);
	void _reverted(const Dictionary &p_result, int p_step);

	static String _text(const Variant &p_value);

protected:
	void _notification(int p_what);
	static void _bind_methods();

public:
	void follow(uint64_t p_changes);
	// For the tests, which have no hands.
	Dictionary drive(const Dictionary &p_params);

	TarragonTablesDock(TarragonOwner *p_owner = nullptr);
};
