/**************************************************************************/
/*  tarragon_tree_check.h                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/variant/dictionary.h"

// The process that checks scripts and shaders of a commit or of the git index.
//
// It runs on the project itself, so that imports, extensions and every file that
// is the same in both are where they always are. The files that differ are read
// from a scratch folder, and those the tree does not hold seem missing (see
// TarragonHooks::file_view). It writes nothing but its answer.
//
// The owner starts it with --tarragon-tree <dir> (tarragon_owner_tree.cpp):
//   view.txt     which file is read from where.
//   spec.bin     what to check, and what the owner knows about each script.
//   result.json  the answer.
class TarragonTreeCheck {
	static void _stage(int p_stage);
	static Dictionary _run(const Dictionary &p_spec);

public:
	static void create();
};
