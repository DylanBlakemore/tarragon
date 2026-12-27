# Tarragon

A fork of [Godot Engine](https://godotengine.org) 4.8 for working with coding agents.

An agent can change, check, run and look at a game from a terminal or over MCP. The editor window does not need focus, and it does not need to be open. Several agents can work on one project at once, and several projects can be open at once.

Tarragon is not affiliated with or endorsed by the Godot Foundation. This is an independent, experimental project, developed and tested on Windows only.

## How it works

Each project has one engine process, called its owner. The owner watches the project's files, imports what changed and answers questions about the project. It starts by itself, with no window, the first time something needs it. If the editor window is open, that is the owner.

Everything else is a client of the owner: the `tarragon` command, and any number of MCP connections. Files on disk are the source of truth, so an agent edits scripts and scenes with its own tools and then runs `tarragon sync`.

Existing Godot 4.8 projects open without a conversion step. A sync never rewrites a source file, and the project still opens in the official Godot.

## What it adds

| Command | What it does |
|---|---|
| `tarragon sync` | Imports what changed, registers classes, and reports script, shader and scene errors with file and line |
| `tarragon check` | Checks the whole project, or with `--staged` what is about to be committed |
| `tarragon refs`, `mv`, `cp`, `rm`, `rename` | Finds and moves files, classes, members and nodes, and rewrites every reference |
| `tarragon doctor` | Finds broken references and UIDs, and repairs those with one right answer |
| `tarragon fmt` | Writes scenes and resources in the form the editor would save |
| `tarragon run` | Plays a scene in a hidden window, with scripted input, captures, contact sheets and video. `--leaks` names the objects that stay after the scene is freed, and what keeps them. `--as-exported` gives the scene the files an exported game has |
| `tarragon test` | Runs test scripts and gdUnit4 suites in a process that stays up between calls |
| `tarragon render` | Draws animations, effects, models and scenes as pictures |
| `tarragon table`, `import` | Lists and edits resources and import settings in bulk |
| `tarragon bake` | Runs the scripts that make files from other files, when their inputs changed |
| `tarragon export` | Builds the game, starts it for a few seconds and reports the errors it logged |
| `tarragon ui` | Opens a page with tables, pictures, runs and problems |

Imports are kept in a store that all projects of a user share, so a second checkout or a git worktree does not import everything again.

Run `tarragon --help` for all commands and options. Every command prints one JSON document. The exit code is 0 for success, 1 for errors in the project, 2 for wrong usage, 3 when no owner could be reached and 4 for a timeout.

## Building

There are no downloads yet. On Windows you need Python, [SCons](https://scons.org) and MinGW-w64 GCC. The first build takes a while: about 45 minutes on a 12-core PC.

```sh
git clone --branch neo https://github.com/DylanBlakemore/tarragon.git
cd tarragon
scons platform=windows use_mingw=yes target=editor arch=x86_64 d3d12=no debug_symbols=no
```

This makes the editor, `bin/godot.windows.editor.x86_64.exe`, and the client, `bin/tarragon.exe`. Keep them in the same folder and add it to your `PATH`. Godot's [building guide](https://docs.godotengine.org/en/latest/engine_details/development/compiling/index.html) covers the tools in more detail.

## Using it

Run these inside a Godot project:

```sh
tarragon sync
tarragon check
tarragon refs res://scripts/player.gd
tarragon mv --dry-run res://scripts/player.gd res://actors/player.gd
tarragon run res://main.tscn --seconds 5 --capture 60,120
tarragon render scene res://main.tscn
tarragon open
```

### With an MCP client

The engine has an MCP server built in, and `tarragon mcp` connects a client to it. For a client that reads `.mcp.json` from the project folder:

```json
{
  "mcpServers": {
    "tarragon": {
      "command": "C:/path/to/tarragon/bin/tarragon.exe",
      "args": ["mcp"]
    }
  }
}
```

A client that starts its servers in another folder needs `"args": ["--project", "C:/path/to/project", "mcp"]`.

### Files made from other files

A resource of class `TarragonBake` names the inputs, the outputs, and the script or program that makes them:

```
[gd_resource type="TarragonBake" format=3]

[resource]
inputs = PackedStringArray("res://levels/*.json")
outputs = PackedStringArray("res://levels/index.tres")
script_path = "res://tools/make_index.gd"
```

`tarragon sync` lists it under `stale_bakes` when an input changed, and `tarragon bake` runs it. Files that the script reads without naming them count as inputs too. For a program in place of a script, set `command` to the program and its arguments. Commit the `.lock` file that appears beside the resource, so that other checkouts know what is up to date.

### Folders git ignores

A sync that imported 100 or more new files that nothing refers to names their folder under `unused_imports`. This leaves every folder that git ignores out of the project, for one clone:

```sh
git config tarragon.skipIgnored true
tarragon stop
```

It is off by default, because a project can use files that git ignores.

### As a git hook

This refuses a commit that breaks a script, a shader or a reference. Save it as `.git/hooks/pre-commit`:

```sh
#!/bin/sh
exec tarragon check --staged
```

## Limits

- Only Windows has been tried. Parts of the Linux code have never been compiled, and Linux and macOS have no file watcher of their own, so they look for changes once a second.
- The first sync of a very large project takes minutes, and so does its first `tarragon check`.
- Shaders written inside a scene or resource file are not checked.
- `tarragon test` does not run GUT suites.
- `tarragon export` needs an export template of this engine version. Build one with `target=template_debug` and it is found in `bin/`.
- `tarragon run --as-exported` does not ask export plugins of the project what they add or leave out.

## Where the code is

Most of it is in [`modules/tarragon`](../modules/tarragon), with small hooks in the engine marked `tarragon:`. The tests are in [`modules/tarragon/tests`](../modules/tarragon/tests).

## License

Tarragon has the same [MIT license](../LICENSE.txt) as Godot Engine, and that covers the additions too. [COPYRIGHT.txt](../COPYRIGHT.txt) lists the third-party code in the engine. For Godot itself, see [its own readme](../README.md) and the [official repository](https://github.com/godotengine/godot).

GODOT is a trademark of the Godot Foundation.
