/**************************************************************************/
/*  tarragon_leaks.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/object/object_id.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/variant/dictionary.h"

class Object;

// Compares the objects that are alive at several moments, and says what keeps the
// ones that became more.
class TarragonLeaks {
	struct Moment {
		String label;
		int objects = 0;
		HashMap<int, int> counts; // Objects of each group.
	};
	HashMap<String, int> groups; // Class, script and scene file, joined.
	LocalVector<Moment> moments;
	HashMap<ObjectID, int> born; // The first moment at which each was alive.
	LocalVector<Pair<ObjectID, int>> last; // Alive at the last one, with their groups.

public:
	void take(const String &p_label);
	void clear();
	int get_moment_count() const { return moments.size(); }
	int get_object_count() const { return moments.is_empty() ? 0 : moments[moments.size() - 1].objects; }

	// What is alive at the last moment and was not at the first, of the kinds that
	// became more. p_every_time: only kinds that grew between every two moments.
	Dictionary compare(bool p_every_time) const;

	// "Lost" (Node, res://lost.gd), for a message.
	static String describe(Object *p_object);

	// Names what is left when the process ends, in place of the engine's count.
	static void install();
};
