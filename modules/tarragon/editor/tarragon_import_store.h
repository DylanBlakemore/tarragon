/**************************************************************************/
/*  tarragon_import_store.h                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/variant/dictionary.h"

// Outputs of imports, kept per user and shared by every project and process.
//
// An entry is found by a key of everything the engine hands to the importer: the
// importer and its version, the path, the hash of the source, the uid and the
// settings. Under a key lie records. Each lists what else one import read, and is
// used only where all of that is the same (see TarragonInputs in core/io/tarragon_hooks.h).
//
//   <store>/v1/entries/<2>/<key>/<record>.json
//   <store>/v1/blobs/<2>/<md5>-<size>
//   <store>/v1/size.json
//
// Files enter the store under a temporary name and are renamed. They leave it as
// copies, and each copy is hashed on the way.
namespace TarragonImportStore {

void install();
void uninstall();

// What this process did, for the status.
Dictionary get_counts();
// The folder, its size and its limit.
Dictionary describe();
// Deletes what the store holds. Returns how much that was, or {error}.
Dictionary clear();

} // namespace TarragonImportStore
