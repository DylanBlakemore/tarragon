/**************************************************************************/
/*  tarragon_cli.cpp                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// "tarragon": the command-line client of a project's owner process.
//
// It finds the project, reads .godot/tarragon/endpoint.json, starts a headless owner
// when none is running, sends one JSON-RPC request and prints the answer. Standard
// output always carries exactly one JSON document. The exit code is the one the
// owner put in the response envelope:
//   0 ok, 1 the project has errors, 2 usage, 3 owner unavailable, 4 timeout.
//
// This file uses no engine code, so the program starts in a few milliseconds.

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <windows.h>

#include <shellapi.h>

#include <fcntl.h>
#include <io.h>
typedef SOCKET socket_t;
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <cerrno>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <climits>
typedef int socket_t;
#define INVALID_SOCKET (-1)
#endif

enum {
	EXIT_OK = 0,
	EXIT_PROJECT_ERRORS = 1,
	EXIT_USAGE = 2,
	EXIT_UNAVAILABLE = 3,
	EXIT_TIMEOUT = 4,
};

static const int64_t LONG_TIMEOUT_MS = 10 * 60 * 1000;
static const int64_t SHORT_TIMEOUT_MS = 30 * 1000;
static const unsigned long LOG_MAX_BYTES = 4 * 1024 * 1024;

static const char *USAGE =
		"tarragon: client of a Tarragon project owner.\n"
		"\n"
		"Usage: tarragon [--project <dir>] [--timeout-ms <n>] [--no-start] <command> [arguments]\n"
		"\n"
		"Commands:\n"
		"  sync [--full] [--warnings] [--since <cursor>]\n"
		"                    Bring the owner up to date with the files on disk and\n"
		"                    report what changed: imports, classes, errors. Checks the\n"
		"                    changed scripts and the scripts that use them.\n"
		"  check [--full] [--warnings] [--retry]\n"
		"                    sync, then validate every script, shader, scene and\n"
		"                    resource. One that was checked before is checked again\n"
		"                    when it or something it uses has changed; --full checks\n"
		"                    them all. A file that crashed the engine is skipped until\n"
		"                    it changes; --retry tries those again.\n"
		"  check --staged | --commit <ref>\n"
		"                    Check what is staged in git, or a commit, in place of the\n"
		"                    files on disk: scripts, shaders, and references to files\n"
		"                    that are left out. Exits 1 when the change breaks\n"
		"                    something, for use in a git hook. Neither the files nor\n"
		"                    the index are touched.\n"
		"  fmt [--check] [path ...]\n"
		"                    sync, then rewrite scenes and resources (.tscn, .tres) in\n"
		"                    the engine's own form. Paths are files or folders; the\n"
		"                    whole project without one. --check writes nothing and\n"
		"                    exits 1 when a file would change.\n"
		"  refs <path>       Every place that refers to a file or to anything under a\n"
		"                    folder, with file and line, and what the file refers to.\n"
		"  mv [--dry-run] <from> [from ...] <to>\n"
		"                    Move or rename files and folders. Sidecars follow, UIDs\n"
		"                    stay, and every reference in scripts, scenes, resources,\n"
		"                    project.godot and export presets is rewritten.\n"
		"  cp [--dry-run] <from> <to>\n"
		"                    Copy a file or folder. The copies get UIDs of their own\n"
		"                    and references between copied files lead to the copies.\n"
		"  rm [--force] [--permanent] [--dry-run] <path> [path ...]\n"
		"                    Delete files and folders. Refuses and lists the referrers\n"
		"                    while something still refers to them; --force deletes\n"
		"                    anyway. Goes to the trash unless --permanent is given.\n"
		"  rename [--dry-run] <kind> <from> <to>\n"
		"                    Rename a class, property, signal, method, autoload,\n"
		"                    action or group and rewrite its uses. A member is written\n"
		"                    Class.member or res://script.gd:member.\n"
		"  rename [--dry-run] node <scene> <node-path> <new-name>\n"
		"                    Rename a node and rewrite the node paths that name it.\n"
		"  doctor [--fix] [path ...]\n"
		"                    Find references and UIDs that no longer hold. --fix\n"
		"                    repairs the ones that have one right answer.\n"
		"  run <scene|script|gym> [options] [-- game arguments]\n"
		"                    Run the game in a process of its own, with a window that\n"
		"                    is never shown, at a fixed step as fast as it goes.\n"
		"                    Prints what happened: errors, captures, report values.\n"
		"                      --set name=value      A property of the scene's root.\n"
		"                      --frames N | --seconds S | --until EXPR\n"
		"                      --start-when EXPR     Tick 0 is when this is true.\n"
		"                      --timeout S           Wall-clock limit, default 120.\n"
		"                      --seed N              Seed of the global RNG.\n"
		"                      --capture F,F  --capture-every N  --no-capture-end\n"
		"                      --film FROM-TO/EVERY  Frames as one contact sheet PNG,\n"
		"                                            for example 40-160/4. With:\n"
		"                        --film-while EXPR   Film while this is true.\n"
		"                        --label EXPR        Written on each frame.\n"
		"                        --crop NODE         The area around a node.\n"
		"                        --film-size WxH     Of one frame, default 400 wide.\n"
		"                        --video             An animated WebP as well.\n"
		"                        --draw filmed       Draw only the filmed ticks.\n"
		"                      --play SCRIPT         A script with play(play: TarragonPlay)\n"
		"                                            that drives the scene.\n"
		"                      --input JSON|@file    A timeline of input events, or a\n"
		"                                            recording to replay.\n"
		"                      --record FILE         Write the input to a recording.\n"
		"                      --checkpoint EXPR     A value a replay must repeat.\n"
		"                      --checkpoint-every N  Default 30 ticks.\n"
		"                      --report name=EXPR    A value to read at the end.\n"
		"                      --expect name=EXPR    Must be true at the end.\n"
		"                      --resolution WxH  --show  --real-user-dir\n"
		"                      --leaks               Play the scene three times and name\n"
		"                                            the objects that became more each\n"
		"                                            time, with what keeps them.\n"
		"                      --leak-passes N       As often as this instead.\n"
		"                      --leak-marks T,T      Compare two ticks of one play.\n"
		"                      --memory MB           Start with this much to be had, in\n"
		"                                            place of the most it used before.\n"
		"                      --detach              Print the id and return. The run\n"
		"                                            then keeps real time (--fast\n"
		"                                            steps it as fast as it goes).\n"
		"                      --as NAME             Who owns the run (or TARRAGON_CLIENT).\n"
		"                      --as-exported         The run finds the project as an\n"
		"                                            exported game does: res:// cannot be\n"
		"                                            written, folders list the names an\n"
		"                                            export has, and files the preset\n"
		"                                            leaves out are not there.\n"
		"                      --preset NAME         Of this export preset. Default: the\n"
		"                                            first runnable one of this system.\n"
		"  run list [--all]  The runs of this project.\n"
		"  run status|wait|stop|restart <id> [--force]\n"
		"  run capture <id> [name]\n"
		"  run eval <id> <expression>\n"
		"  run leaks <id> [--reset]\n"
		"                    The first time takes a mark in a live run. After that:\n"
		"                    which objects became more since, and what keeps them.\n"
		"  run input <id> <JSON|@file> [--force]\n"
		"  play verbs        The game's own commands, from its TarragonPlayDriver script.\n"
		"  play call <id> <verb> [JSON|@file] [--timeout S] [--force]\n"
		"                    Call one in a live run and wait until it is done.\n"
		"  diff <run|folder> <run|folder> [--tolerance N] [--share F] [--out DIR]\n"
		"                    Compare the pictures of two runs by file name.\n"
		"  render anim <scene|model|SpriteFrames> [options]\n"
		"                    A contact sheet of an animation. Every animation of the\n"
		"                    scene gets a row when none is named.\n"
		"                      --anim NAME           May be given more than once.\n"
		"                      --clips FILE          Animations of another file.\n"
		"                      --frames N            Default 12, or 8 in a row.\n"
		"                      --from S  --to S      A part of the animation.\n"
		"                      --video               An animated WebP as well.\n"
		"  render scene <scene|model|mesh|material|texture|folder> [more ...] [options]\n"
		"                    A picture of each, with the scene's own camera if it has\n"
		"                    one. Several share a sheet.\n"
		"                      --at S                After S seconds of play.\n"
		"                    Both take:\n"
		"                      --view V,V            corner, front, back, side,\n"
		"                                            other_side, top or YAW:PITCH.\n"
		"                      --node PATH           Only this node of the scene.\n"
		"                      --size N|WxH          Of one picture.\n"
		"                      --scripts             Run the scene's scripts.\n"
		"                      --out DIR  --timeout S\n"
		"  table [<class>|<file> ...] [options]\n"
		"                    The resources of a class, or the scenes whose root has it,\n"
		"                    as rows. Without a class: which classes there are.\n"
		"                      --columns A,B         combat.max_range follows a reference.\n"
		"                      --where EXPR          For example \"tier >= 2 and boss\".\n"
		"                      --sort [-]COLUMN  --limit N  --offset N\n"
		"                      --in PATH             Only below a folder.\n"
		"                      --inline              The ones inside other files.\n"
		"  table set <class|file ...> COLUMN=VALUE COLUMN:=EXPR ... [options]\n"
		"                    Change cells. All of them or none are written.\n"
		"                      --where EXPR  --in PATH  --inline\n"
		"                      --reset COLUMN        Back to the default.\n"
		"                      --edits JSON|@file    [{row, column, value, was}]\n"
		"                      --dry-run  --any-range\n"
		"  table undo <id>   Take back an edit. The answer to a set has its id.\n"
		"  import [<path> ...] [--importer NAME] [--parts KIND] [options]\n"
		"                    Import settings as rows, with the options of table. Parts\n"
		"                    of models are nodes, meshes, materials and animations.\n"
		"  import set <path> ... OPTION=VALUE OPTION:=EXPR ... [options]\n"
		"                    Change import settings and import again.\n"
		"                      --preset NAME  --as IMPORTER  and those of table set.\n"
		"  gym list          The gyms of the project (resources of class TarragonGym).\n"
		"  gym run <id> [options]\n"
		"                    The same as \"run <id>\".\n"
		"  test [path ...] [--case NAME] [--fresh] [--render] [--timeout S]\n"
		"                    Run test scripts in a game process that stays up between\n"
		"                    calls, gdUnit4 suites included. Default path: res://tests.\n"
		"  bake [<id|path> ...] [--list] [--force] [--accept]\n"
		"                    Run the bakes (resources of class TarragonBake) whose\n"
		"                    inputs changed. sync names them under \"stale_bakes\".\n"
		"                    --list runs none. --force runs those that are up to date\n"
		"                    too, and writes over outputs that were edited. --accept\n"
		"                    takes the outputs as they are for up to date.\n"
		"  export [<preset>] [<file>] [options]\n"
		"                    Build the game with an export preset, start it for a few\n"
		"                    seconds and report the errors it logged.\n"
		"                      --release             Default: a debug build.\n"
		"                      --template FILE       In place of the installed one.\n"
		"                      --seconds S           How long it runs, default 5.\n"
		"                      --no-check            Do not start it.\n"
		"  ui                Open the page of this project in the browser: tables and\n"
		"                    import settings to edit, pictures, runs and problems.\n"
		"  status            What the owner is doing. Does not start one.\n"
		"  cache [clear]     The store of imports that all projects of this user share:\n"
		"                    its folder, size and limit. A new git worktree takes its\n"
		"                    imports from there and from the other checkouts. status\n"
		"                    lists what was not stored and why. clear empties it.\n"
		"                    TARRAGON_IMPORT_CACHE names another folder, or 0 for none.\n"
		"  serve             Start a headless owner if none is running.\n"
		"  open [--recovery] Open the editor window and wait until the project is\n"
		"                    loaded. It takes over from a headless owner. When the\n"
		"                    project crashes the editor it opens in recovery mode,\n"
		"                    without tool scripts, plugins and extensions.\n"
		"  stop [--force]    Stop the owner. --force also quits an editor window.\n"
		"  read <path> [property ...]\n"
		"                    A resource as the owner has it loaded.\n"
		"  stat <path>       What the owner knows about one file.\n"
		"  class <Name> [member] [--inherited] [--brief]\n"
		"                    The documented API of an engine class in this build.\n"
		"  call <method> [json-params]\n"
		"                    Any owner method.\n"
		"  mcp               Serve the Model Context Protocol on standard input and\n"
		"                    output. The engine implements the protocol; this joins a\n"
		"                    client to it. Any number can run against one project.\n"
		"\n"
		"The project is the nearest folder at or above the current one that holds\n"
		"project.godot. Paths may be res:// paths or file paths.\n"
		"Output is one JSON document. Exit codes: 0 ok, 1 project errors, 2 usage,\n"
		"3 owner unavailable, 4 timeout.\n"
		"An owner that crashes is started again, and a command that only reads or syncs\n"
		"is sent to the new one. Answers carry \"recovery\" while the engine runs in\n"
		"recovery mode.\n"
		"The engine binary is TARRAGON_ENGINE, or the editor binary next to this program.\n";

/* Platform helpers */

static int64_t now_ms() {
#ifdef _WIN32
	return (int64_t)GetTickCount64();
#else
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

static void sleep_ms(int p_ms) {
#ifdef _WIN32
	Sleep(p_ms);
#else
	usleep(p_ms * 1000);
#endif
}

#ifdef _WIN32
static std::wstring widen(const std::string &p_text) {
	if (p_text.empty()) {
		return std::wstring();
	}
	const int size = MultiByteToWideChar(CP_UTF8, 0, p_text.data(), (int)p_text.size(), nullptr, 0);
	std::wstring out(size, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, p_text.data(), (int)p_text.size(), &out[0], size);
	return out;
}

static std::string narrow(const std::wstring &p_text) {
	if (p_text.empty()) {
		return std::string();
	}
	const int size = WideCharToMultiByte(CP_UTF8, 0, p_text.data(), (int)p_text.size(), nullptr, 0, nullptr, nullptr);
	std::string out(size, '\0');
	WideCharToMultiByte(CP_UTF8, 0, p_text.data(), (int)p_text.size(), &out[0], size, nullptr, nullptr);
	return out;
}
#endif

// Forward slashes, no trailing slash.
static std::string normalize(std::string p_path) {
	for (char &c : p_path) {
		if (c == '\\') {
			c = '/';
		}
	}
	while (p_path.size() > 1 && p_path.back() == '/' && !(p_path.size() == 3 && p_path[1] == ':')) {
		p_path.pop_back();
	}
	return p_path;
}

static std::string absolute_path(const std::string &p_path) {
#ifdef _WIN32
	const std::wstring wide = widen(p_path);
	wchar_t buffer[32768];
	const DWORD length = GetFullPathNameW(wide.c_str(), 32768, buffer, nullptr);
	if (length == 0 || length >= 32768) {
		return normalize(p_path);
	}
	return normalize(narrow(std::wstring(buffer, length)));
#else
	if (!p_path.empty() && p_path[0] == '/') {
		return normalize(p_path);
	}
	char cwd[PATH_MAX];
	if (!getcwd(cwd, sizeof(cwd))) {
		return normalize(p_path);
	}
	// Collapse "." and ".." by hand: the file may not exist yet.
	std::vector<std::string> parts;
	const std::string joined = std::string(cwd) + "/" + p_path;
	size_t start = 0;
	while (start <= joined.size()) {
		size_t end = joined.find('/', start);
		if (end == std::string::npos) {
			end = joined.size();
		}
		const std::string part = joined.substr(start, end - start);
		if (part == "..") {
			if (!parts.empty()) {
				parts.pop_back();
			}
		} else if (!part.empty() && part != ".") {
			parts.push_back(part);
		}
		start = end + 1;
	}
	std::string out;
	for (const std::string &part : parts) {
		out += "/" + part;
	}
	return out.empty() ? "/" : out;
#endif
}

static bool file_exists(const std::string &p_path) {
#ifdef _WIN32
	const DWORD attributes = GetFileAttributesW(widen(p_path).c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
#else
	struct stat st;
	return stat(p_path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static bool read_file(const std::string &p_path, std::string &r_text) {
#ifdef _WIN32
	FILE *file = _wfopen(widen(p_path).c_str(), L"rb");
#else
	FILE *file = fopen(p_path.c_str(), "rb");
#endif
	if (!file) {
		return false;
	}
	r_text.clear();
	char buffer[4096];
	size_t got = 0;
	while ((got = fread(buffer, 1, sizeof(buffer), file)) > 0) {
		r_text.append(buffer, got);
	}
	fclose(file);
	return true;
}

static std::string parent_dir(const std::string &p_path) {
	const size_t slash = p_path.rfind('/');
	if (slash == std::string::npos) {
		return std::string();
	}
	if (slash == 0) {
		return "/";
	}
	if (slash == 2 && p_path[1] == ':') {
		return p_path.substr(0, 3);
	}
	return p_path.substr(0, slash);
}

static std::string join_path(const std::string &p_dir, const std::string &p_name) {
	return (!p_dir.empty() && p_dir.back() == '/') ? p_dir + p_name : p_dir + "/" + p_name;
}

static std::string executable_dir() {
#ifdef _WIN32
	wchar_t buffer[32768];
	const DWORD length = GetModuleFileNameW(nullptr, buffer, 32768);
	return parent_dir(normalize(narrow(std::wstring(buffer, length))));
#else
	char buffer[PATH_MAX];
	const ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
	if (length <= 0) {
		return std::string();
	}
	return parent_dir(std::string(buffer, length));
#endif
}

static std::string get_env(const char *p_name) {
#ifdef _WIN32
	wchar_t buffer[32768];
	const DWORD length = GetEnvironmentVariableW(widen(p_name).c_str(), buffer, 32768);
	return (length == 0 || length >= 32768) ? std::string() : narrow(std::wstring(buffer, length));
#else
	const char *value = getenv(p_name);
	return value ? std::string(value) : std::string();
#endif
}

// The editor binary: TARRAGON_ENGINE, or a "godot*editor*" file beside this program.
static std::string find_engine() {
	const std::string from_env = get_env("TARRAGON_ENGINE");
	if (!from_env.empty()) {
		return absolute_path(from_env);
	}
	const std::string dir = executable_dir();
	if (dir.empty()) {
		return std::string();
	}
#ifdef _WIN32
	WIN32_FIND_DATAW found;
	HANDLE search = FindFirstFileW(widen(join_path(dir, "godot*editor*.exe")).c_str(), &found);
	if (search == INVALID_HANDLE_VALUE) {
		return std::string();
	}
	std::string best;
	do {
		const std::string name = narrow(found.cFileName);
		// The ".console" binary is a wrapper that opens a console window.
		if (name.find(".console.") == std::string::npos && name.find("_console.") == std::string::npos) {
			best = join_path(dir, name);
			break;
		}
	} while (FindNextFileW(search, &found));
	FindClose(search);
	return best;
#else
	DIR *handle = opendir(dir.c_str());
	if (!handle) {
		return std::string();
	}
	std::string best;
	while (struct dirent *entry = readdir(handle)) {
		const std::string name = entry->d_name;
		if (name.rfind("godot", 0) == 0 && name.find("editor") != std::string::npos) {
			best = join_path(dir, name);
			break;
		}
	}
	closedir(handle);
	return best;
#endif
}

/* JSON, as much of it as this program needs */

static std::string json_escape(const std::string &p_text) {
	std::string out = "\"";
	for (const unsigned char c : p_text) {
		switch (c) {
			case '"':
				out += "\\\"";
				break;
			case '\\':
				out += "\\\\";
				break;
			case '\n':
				out += "\\n";
				break;
			case '\r':
				out += "\\r";
				break;
			case '\t':
				out += "\\t";
				break;
			default:
				if (c < 0x20) {
					char buffer[8];
					snprintf(buffer, sizeof(buffer), "\\u%04x", c);
					out += buffer;
				} else {
					out += (char)c;
				}
		}
	}
	return out + "\"";
}

static size_t skip_ws(const std::string &p_json, size_t p_at) {
	while (p_at < p_json.size() && (p_json[p_at] == ' ' || p_json[p_at] == '\t' || p_json[p_at] == '\r' || p_json[p_at] == '\n')) {
		p_at++;
	}
	return p_at;
}

// p_at is at an opening quote. Returns the index after the closing quote.
static size_t skip_string(const std::string &p_json, size_t p_at) {
	for (size_t i = p_at + 1; i < p_json.size(); i++) {
		if (p_json[i] == '\\') {
			i++;
		} else if (p_json[i] == '"') {
			return i + 1;
		}
	}
	return std::string::npos;
}

static size_t skip_value(const std::string &p_json, size_t p_at) {
	p_at = skip_ws(p_json, p_at);
	if (p_at >= p_json.size()) {
		return std::string::npos;
	}
	if (p_json[p_at] == '"') {
		return skip_string(p_json, p_at);
	}
	if (p_json[p_at] == '{' || p_json[p_at] == '[') {
		int depth = 0;
		for (size_t i = p_at; i < p_json.size(); i++) {
			const char c = p_json[i];
			if (c == '"') {
				i = skip_string(p_json, i);
				if (i == std::string::npos) {
					return i;
				}
				i--;
			} else if (c == '{' || c == '[') {
				depth++;
			} else if (c == '}' || c == ']') {
				if (--depth == 0) {
					return i + 1;
				}
			}
		}
		return std::string::npos;
	}
	size_t i = p_at;
	while (i < p_json.size() && !strchr(",}] \t\r\n", p_json[i])) {
		i++;
	}
	return i;
}

// The raw text of one member of a top-level object.
static bool find_member(const std::string &p_json, const char *p_key, std::string &r_raw) {
	size_t i = skip_ws(p_json, 0);
	if (i >= p_json.size() || p_json[i] != '{') {
		return false;
	}
	i++;
	while (true) {
		i = skip_ws(p_json, i);
		if (i >= p_json.size() || p_json[i] != '"') {
			return false;
		}
		const size_t key_end = skip_string(p_json, i);
		if (key_end == std::string::npos) {
			return false;
		}
		const std::string key = p_json.substr(i + 1, key_end - i - 2);
		i = skip_ws(p_json, key_end);
		if (i >= p_json.size() || p_json[i] != ':') {
			return false;
		}
		i = skip_ws(p_json, i + 1);
		const size_t value_end = skip_value(p_json, i);
		if (value_end == std::string::npos) {
			return false;
		}
		if (key == p_key) {
			r_raw = p_json.substr(i, value_end - i);
			return true;
		}
		i = skip_ws(p_json, value_end);
		if (i >= p_json.size() || p_json[i] != ',') {
			return false;
		}
		i++;
	}
}

static std::string unquote(const std::string &p_raw) {
	if (p_raw.size() < 2 || p_raw.front() != '"') {
		return p_raw;
	}
	std::string out;
	for (size_t i = 1; i + 1 < p_raw.size(); i++) {
		if (p_raw[i] == '\\' && i + 2 < p_raw.size()) {
			i++;
		}
		out += p_raw[i];
	}
	return out;
}

static int emit_error(int p_exit, const std::string &p_message) {
	printf("{\"error\":{\"code\":%d,\"message\":%s}}\n", p_exit == EXIT_TIMEOUT ? -32001 : (p_exit == EXIT_USAGE ? -32602 : -32002), json_escape(p_message).c_str());
	return p_exit;
}

/* Connection */

struct Connection {
	socket_t socket = INVALID_SOCKET;
	std::string buffer;

	void close() {
		if (socket != INVALID_SOCKET) {
#ifdef _WIN32
			closesocket(socket);
#else
			::close(socket);
#endif
			socket = INVALID_SOCKET;
		}
	}
	~Connection() { close(); }
};

static bool wait_socket(socket_t p_socket, bool p_for_write, int64_t p_timeout_ms) {
	fd_set set;
	FD_ZERO(&set);
	FD_SET(p_socket, &set);
	fd_set errors;
	FD_ZERO(&errors);
	FD_SET(p_socket, &errors);
	struct timeval tv;
	tv.tv_sec = (long)(p_timeout_ms / 1000);
	tv.tv_usec = (long)((p_timeout_ms % 1000) * 1000);
	const int ready = select((int)p_socket + 1, p_for_write ? nullptr : &set, p_for_write ? &set : nullptr, &errors, &tv);
	if (ready < 0) {
		return true; // The socket is unusable. The call that follows fails and says so.
	}
	return ready > 0 && FD_ISSET(p_socket, &set);
}

// Whether the last call on a socket failed only because it would have to wait.
static bool would_block() {
#ifdef _WIN32
	return WSAGetLastError() == WSAEWOULDBLOCK;
#else
	return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

static bool connect_loopback(Connection &r_connection, int p_port) {
	r_connection.close();
	r_connection.buffer.clear();
	const socket_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET) {
		return false;
	}
	r_connection.socket = s;

#ifdef _WIN32
	u_long non_blocking = 1;
	ioctlsocket(s, FIONBIO, &non_blocking);
#else
	fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif

	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_port = htons((unsigned short)p_port);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	// Nothing listening on a loopback port fails at once on most systems; Windows
	// retries for about two seconds, hence the timeout.
	if (connect(s, (struct sockaddr *)&address, sizeof(address)) != 0) {
		if (!wait_socket(s, true, 700)) {
			r_connection.close();
			return false;
		}
		int error = 0;
		socklen_t length = sizeof(error);
		if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&error, &length) != 0 || error != 0) {
			r_connection.close();
			return false;
		}
	}

	int no_delay = 1;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&no_delay, sizeof(no_delay));
	return true;
}

static bool send_all(Connection &p_connection, const std::string &p_data) {
	size_t sent = 0;
	while (sent < p_data.size()) {
		const int got = (int)send(p_connection.socket, p_data.data() + sent, (int)(p_data.size() - sent), 0);
		if (got > 0) {
			sent += got;
		} else if (!would_block() || !wait_socket(p_connection.socket, true, 5000)) {
			return false; // A connection that was reset also counts as ready to write.
		}
	}
	return true;
}

enum ReadResult {
	READ_LINE,
	READ_TIMEOUT,
	READ_CLOSED,
};

static ReadResult read_line(Connection &p_connection, std::string &r_line, int64_t p_deadline_ms) {
	while (true) {
		const size_t newline = p_connection.buffer.find('\n');
		if (newline != std::string::npos) {
			r_line = p_connection.buffer.substr(0, newline);
			p_connection.buffer.erase(0, newline + 1);
			return READ_LINE;
		}
		const int64_t left = p_deadline_ms - now_ms();
		if (left <= 0) {
			return READ_TIMEOUT;
		}
		if (!wait_socket(p_connection.socket, false, left < 1000 ? left : 1000)) {
			continue;
		}
		char chunk[65536];
		const int got = (int)recv(p_connection.socket, chunk, sizeof(chunk), 0);
		if (got < 0 && would_block()) {
			continue;
		}
		if (got <= 0) {
			return READ_CLOSED;
		}
		p_connection.buffer.append(chunk, got);
	}
}

/* Owner process */

struct Endpoint {
	bool valid = false;
	int port = 0;
	long long pid = 0;
	std::string token;
	std::string mode;
};

static Endpoint read_endpoint(const std::string &p_root) {
	Endpoint endpoint;
	std::string text;
	if (!read_file(p_root + "/.godot/tarragon/endpoint.json", text)) {
		return endpoint;
	}
	std::string port;
	std::string token;
	if (!find_member(text, "port", port) || !find_member(text, "token", token)) {
		return endpoint;
	}
	endpoint.port = atoi(port.c_str());
	endpoint.token = unquote(token);
	std::string raw;
	if (find_member(text, "pid", raw)) {
		endpoint.pid = atoll(raw.c_str());
	}
	if (find_member(text, "mode", raw)) {
		endpoint.mode = unquote(raw);
	}
	endpoint.valid = endpoint.port > 0 && !endpoint.token.empty();
	return endpoint;
}

struct Child {
#ifdef _WIN32
	HANDLE process = nullptr;
#else
	pid_t pid = -1;
#endif
	bool exited = false;
	bool crashed = false; // It ended by a fault.
	int exit_code = 0;

	long long id() const {
#ifdef _WIN32
		return process ? (long long)GetProcessId(process) : 0;
#else
		return (long long)pid;
#endif
	}

	// True once the process has ended.
	bool poll() {
		if (exited) {
			return true;
		}
#ifdef _WIN32
		if (process && WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
			DWORD code = 0;
			GetExitCodeProcess(process, &code);
			exit_code = (int)code;
			crashed = code >= 0xC0000000u;
			exited = true;
		}
#else
		int status = 0;
		if (pid > 0 && waitpid(pid, &status, WNOHANG) == pid) {
			exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
			crashed = WIFSIGNALED(status) && WTERMSIG(status) != SIGKILL && WTERMSIG(status) != SIGTERM;
			exited = true;
		}
#endif
		return exited;
	}
};

// Starts an owner, headless or with the editor window, that outlives this program
// and shares none of its output streams. A caller that reads this program's output through a pipe would
// otherwise wait for the owner to end.
static bool spawn_owner(const std::string &p_engine, const std::string &p_root, bool p_window, bool p_recovery, Child &r_child, std::string &r_error) {
	const std::string log_path = p_root + "/.godot/tarragon/owner.log";
	const char *mode = p_window ? "--tarragon-window" : "--tarragon-serve";
#ifdef _WIN32
	CreateDirectoryW(widen(p_root + "/.godot").c_str(), nullptr);
	CreateDirectoryW(widen(p_root + "/.godot/tarragon").c_str(), nullptr);

	WIN32_FILE_ATTRIBUTE_DATA log_info;
	if (GetFileAttributesExW(widen(log_path).c_str(), GetFileExInfoStandard, &log_info) && log_info.nFileSizeLow > LOG_MAX_BYTES) {
		MoveFileExW(widen(log_path).c_str(), widen(log_path + ".old").c_str(), MOVEFILE_REPLACE_EXISTING);
	}

	SECURITY_ATTRIBUTES inheritable = { sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
	HANDLE log = CreateFileW(widen(log_path).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inheritable, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable, OPEN_EXISTING, 0, nullptr);
	if (log == INVALID_HANDLE_VALUE || nul == INVALID_HANDLE_VALUE) {
		r_error = "Could not open " + log_path + ".";
		return false;
	}

	// Only these two handles are inherited, whatever else this process holds.
	HANDLE inherited[2] = { log, nul };
	SIZE_T attribute_size = 0;
	InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_size);
	LPPROC_THREAD_ATTRIBUTE_LIST attributes = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attribute_size);
	InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_size);
	UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), nullptr, nullptr);

	STARTUPINFOEXW startup;
	memset(&startup, 0, sizeof(startup));
	startup.StartupInfo.cb = sizeof(startup);
	startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	startup.StartupInfo.hStdInput = nul;
	startup.StartupInfo.hStdOutput = log;
	startup.StartupInfo.hStdError = log;
	startup.lpAttributeList = attributes;

	// Tells the owner to let go of this program's console, so that closing the
	// terminal does not end it.
	SetEnvironmentVariableW(L"TARRAGON_DETACHED", L"1");

	std::wstring root = widen(p_root);
	for (wchar_t &c : root) {
		if (c == L'/') {
			c = L'\\';
		}
	}
	std::wstring command = L"\"" + widen(p_engine) + L"\" " + widen(mode) + (p_recovery ? L" --recovery-mode" : L"") + L" --path \"" + root + L"\"";
	std::vector<wchar_t> command_buffer(command.begin(), command.end());
	command_buffer.push_back(L'\0');

	PROCESS_INFORMATION info;
	memset(&info, 0, sizeof(info));
	const DWORD flags = EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
	// Leave the caller's job object when it allows that, so that a harness that
	// ends its job does not end the owner with it.
	BOOL started = CreateProcessW(nullptr, command_buffer.data(), nullptr, nullptr, TRUE, flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, root.c_str(), &startup.StartupInfo, &info);
	if (!started) {
		started = CreateProcessW(nullptr, command_buffer.data(), nullptr, nullptr, TRUE, flags, nullptr, root.c_str(), &startup.StartupInfo, &info);
	}
	const DWORD error = GetLastError();

	DeleteProcThreadAttributeList(attributes);
	free(attributes);
	CloseHandle(log);
	CloseHandle(nul);

	if (!started) {
		r_error = "Could not start " + p_engine + " (Windows error " + std::to_string(error) + ").";
		return false;
	}
	CloseHandle(info.hThread);
	r_child.process = info.hProcess;
	return true;
#else
	mkdir((p_root + "/.godot").c_str(), 0755);
	mkdir((p_root + "/.godot/tarragon").c_str(), 0755);

	const pid_t pid = fork();
	if (pid < 0) {
		r_error = "fork failed.";
		return false;
	}
	if (pid == 0) {
		setsid();
		const int log = open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
		const int nul = open("/dev/null", O_RDONLY);
		dup2(nul, 0);
		dup2(log, 1);
		dup2(log, 2);
		for (int fd = 3; fd < 1024; fd++) {
			close(fd);
		}
		if (chdir(p_root.c_str()) != 0) {
			_exit(127);
		}
		execl(p_engine.c_str(), p_engine.c_str(), mode, "--path", p_root.c_str(), p_recovery ? "--recovery-mode" : (char *)nullptr, (char *)nullptr);
		_exit(127);
	}
	r_child.pid = pid;
	return true;
#endif
}

static void wait_for_exit(long long p_pid, int64_t p_timeout_ms) {
	if (p_pid <= 0) {
		return;
	}
#ifdef _WIN32
	HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)p_pid);
	if (process) {
		WaitForSingleObject(process, (DWORD)p_timeout_ms);
		CloseHandle(process);
	}
#else
	const int64_t deadline = now_ms() + p_timeout_ms;
	while (now_ms() < deadline && kill((pid_t)p_pid, 0) == 0) {
		sleep_ms(50);
	}
#endif
}

static bool process_alive(long long p_pid) {
#ifdef _WIN32
	HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)p_pid);
	if (!process) {
		return GetLastError() == ERROR_ACCESS_DENIED;
	}
	const bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
	CloseHandle(process);
	return alive;
#else
	return kill((pid_t)p_pid, 0) == 0 || errno == EPERM;
#endif
}

/* Commands */

static std::string find_project_root(std::string p_start) {
	while (!p_start.empty()) {
		if (file_exists(join_path(p_start, "project.godot"))) {
			return p_start;
		}
		const std::string parent = parent_dir(p_start);
		if (parent == p_start) {
			break;
		}
		p_start = parent;
	}
	return std::string();
}

static std::string to_res_path(const std::string &p_path, const std::string &p_root) {
	if (p_path.rfind("res://", 0) == 0 || p_path.rfind("uid://", 0) == 0) {
		return p_path;
	}
	const std::string absolute = absolute_path(p_path);
	bool inside = absolute.size() > p_root.size() && absolute[p_root.size()] == '/';
	for (size_t i = 0; inside && i < p_root.size(); i++) {
#ifdef _WIN32
		inside = tolower((unsigned char)absolute[i]) == tolower((unsigned char)p_root[i]);
#else
		inside = absolute[i] == p_root[i];
#endif
	}
	if (inside) {
		return "res://" + absolute.substr(p_root.size() + 1);
	}
	return "res://" + normalize(p_path);
}

enum Attempt {
	ATTEMPT_OK,
	ATTEMPT_NO_OWNER, // Nothing answers at the endpoint, or it is another project's owner.
	ATTEMPT_TIMEOUT,
	ATTEMPT_LOST, // The owner closed the connection.
};

// One request to the owner at p_endpoint. r_response is the response envelope.
static Attempt request(const Endpoint &p_endpoint, const std::string &p_request, int64_t p_deadline_ms, std::string &r_response, std::string *r_client = nullptr) {
	Connection connection;
	if (!process_alive(p_endpoint.pid) || !connect_loopback(connection, p_endpoint.port)) {
		return ATTEMPT_NO_OWNER;
	}
	const std::string hello = "{\"tarragon\":1,\"token\":" + json_escape(p_endpoint.token) + "}\n";
	if (!send_all(connection, hello + p_request + "\n")) {
		return ATTEMPT_NO_OWNER;
	}

	std::string line;
	ReadResult read = read_line(connection, line, p_deadline_ms);
	if (read == READ_TIMEOUT) {
		return ATTEMPT_TIMEOUT;
	}
	std::string ok;
	if (read == READ_CLOSED || !find_member(line, "ok", ok) || ok != "true") {
		return ATTEMPT_NO_OWNER;
	}
	if (r_client) {
		find_member(line, "client", *r_client);
	}

	read = read_line(connection, r_response, p_deadline_ms);
	if (read == READ_TIMEOUT) {
		return ATTEMPT_TIMEOUT;
	}
	return read == READ_LINE ? ATTEMPT_OK : ATTEMPT_LOST;
}

/* Crashes */

// An owner that dies leaves .godot/tarragon/session behind, which says what it was
// doing (modules/tarragon/editor/tarragon_crash.h). From that and from the exit code this
// program decides how the next one starts: as before when one file was to blame,
// since the next owner skips it, and in recovery mode when the engine cannot
// start with this project. .godot/tarragon/recovery.json keeps that decision until a
// normal start is due.

// Exit code of an owner in recovery mode that found that a normal start is due.
static const int EXIT_START_NORMALLY = 75;
// JSON-RPC error of a request the owner did not start because it makes way for another.
static const char *CODE_RESTARTING = "-32004";

static const int64_t LOW_MEMORY_MB = 1024;
static const int MAX_NAMED = 30; // Files that may crash the engine one after the other.
static const int64_t REFUSED_WAIT_MS = 30000;

static std::string recovery_path(const std::string &p_root) {
	return p_root + "/.godot/tarragon/recovery.json";
}

static bool remove_file(const std::string &p_path) {
#ifdef _WIN32
	return DeleteFileW(widen(p_path).c_str()) != 0;
#else
	return unlink(p_path.c_str()) == 0;
#endif
}

static std::vector<std::string> split_lines(const std::string &p_text) {
	std::vector<std::string> lines;
	std::string line;
	for (const char c : p_text) {
		if (c == '\n') {
			lines.push_back(line);
			line.clear();
		} else if (c != '\r') {
			line += c;
		}
	}
	if (!line.empty()) {
		lines.push_back(line);
	}
	return lines;
}

static size_t log_size(const std::string &p_root) {
	std::string text;
	return read_file(p_root + "/.godot/tarragon/owner.log", text) ? text.size() : 0;
}

// Terminal colours, which the engine writes into its log as well.
static std::string without_colours(const std::string &p_text) {
	std::string out;
	for (size_t i = 0; i < p_text.size(); i++) {
		if (p_text[i] == '\x1b' && i + 1 < p_text.size() && p_text[i + 1] == '[') {
			i += 2;
			while (i < p_text.size() && !isalpha((unsigned char)p_text[i])) {
				i++;
			}
		} else {
			out += p_text[i];
		}
	}
	return out;
}

// The last lines of the owner's log from p_from on, without progress reports. Of a
// backtrace of the engine it keeps the first eight functions, since what was said
// before the crash has to fit as well.
static std::vector<std::string> log_lines(const std::string &p_root, size_t p_from, size_t p_count) {
	std::string text;
	std::vector<std::string> out;
	if (!read_file(p_root + "/.godot/tarragon/owner.log", text)) {
		return out;
	}
	if (p_from <= text.size()) {
		text = text.substr(p_from);
	}
	int functions = 0;
	for (const std::string &line : split_lines(without_colours(text))) {
		if (line.size() > 1 && line[0] == '[' && isdigit((unsigned char)line[1]) && line.find("] ") != std::string::npos && line.find("% ]") == std::string::npos) {
			const bool nameless = line.size() > 3 && line.compare(line.size() - 3, 3, "???") == 0;
			if (nameless || ++functions > 8) {
				continue;
			}
		} else if (line.find("Dumping the backtrace") == 0) {
			functions = 0;
		}
		const bool progress = line[0] == '[' && (line.find("% ]") < 8 || line.find("DONE ]") < 4);
		if (line.empty() || progress || line.find("no debug info in PE/COFF") != std::string::npos || line.find("====") == 0 || line.find("-- END OF") == 0) {
			continue;
		}
		out.push_back(line.size() > 300 ? line.substr(0, 300) : line);
	}
	if (out.size() > p_count) {
		out.erase(out.begin(), out.end() - p_count);
	}
	return out;
}

static std::string log_tail(const std::string &p_root, size_t p_from = 0) {
	std::string out;
	for (const std::string &line : log_lines(p_root, p_from, 15)) {
		out += (out.empty() ? "" : "\n") + line;
	}
	return out;
}

struct Death {
	bool recorded = false;
	bool recovery = false;
	bool crashed = false; // A fault was caught, and the code is known.
	unsigned long code = 0;
	long long free_mb = -1;
	std::string phase;
	std::string path; // The file it was working on.
	int files = 0;
};

// What the process p_pid left when it died. Nothing is recorded when it ended
// well, or when another owner has started since.
static Death read_death(const std::string &p_root, long long p_pid) {
	Death death;
	std::string text;
	if (!read_file(p_root + "/.godot/tarragon/session", text)) {
		return death;
	}
	unsigned long long crash_thread = 0;
	std::vector<std::pair<unsigned long long, std::string>> files;
	for (std::string line : split_lines(text)) {
		while (!line.empty() && line.back() == ' ') {
			line.pop_back();
		}
		if (line.compare(0, 4, "pid ") == 0) {
			if (atoll(line.c_str() + 4) != p_pid) {
				return death;
			}
			death.recorded = true;
		} else if (line == "recovery 1") {
			death.recovery = true;
		} else if (line.compare(0, 6, "phase ") == 0) {
			death.phase = line.substr(6);
		} else if (line.compare(0, 6, "crash ") == 0) {
			death.crashed = sscanf(line.c_str(), "crash %lu %llu %lld", &death.code, &crash_thread, &death.free_mb) >= 2;
		} else if (line.compare(0, 5, "file ") == 0) {
			const size_t at = line.find("://");
			const size_t start = at == std::string::npos ? at : line.rfind(' ', at);
			if (start != std::string::npos) {
				files.push_back(std::make_pair(strtoull(line.c_str() + 5, nullptr, 10), line.substr(start + 1)));
			}
		}
	}
	death.files = (int)files.size();
	for (const std::pair<unsigned long long, std::string> &file : files) {
		if (death.path.empty() || (death.crashed && file.first == crash_thread)) {
			death.path = file.second;
		}
	}
	return death;
}

static std::string code_text(int p_code) {
	char buffer[32];
	if ((unsigned int)p_code >= 0x80000000u) {
		snprintf(buffer, sizeof(buffer), "0x%08X", (unsigned int)p_code);
	} else {
		snprintf(buffer, sizeof(buffer), "%d", p_code);
	}
	return buffer;
}

static long long free_memory_mb() {
#ifdef _WIN32
	MEMORYSTATUSEX status;
	status.dwLength = sizeof(status);
	return GlobalMemoryStatusEx(&status) ? (long long)(status.ullAvailPageFile / (1024 * 1024)) : -1;
#else
	return -1;
#endif
}

// What has gone wrong so far while one command was served.
struct Restarts {
	int named = 0; // An owner died with a file in hand.
	std::string last_path;
	int same_path = 0; // The same one, and skipping it did not help.
	int unexplained = 0; // One ended while it started, with no fault seen.
	int served = 0; // One died after it had started, with no file in hand.
	int normal_due = 0;
	int replaced = 0;
	int64_t refused_since = 0;
	bool force_recovery = false; // "tarragon open --recovery".
};

static void write_recovery(const std::string &p_root, int p_exit, const std::string &p_reason, size_t p_log_from) {
	std::string lines;
	for (const std::string &line : log_lines(p_root, p_log_from, 20)) {
		lines += (lines.empty() ? "" : ",") + json_escape(line);
	}
	const std::string text = "{\"reason\":" + json_escape(p_reason) + ",\"exit\":" + json_escape(code_text(p_exit)) + ",\"log\":[" + lines + "]}\n";
#ifdef _WIN32
	FILE *file = _wfopen(widen(recovery_path(p_root)).c_str(), L"wb");
#else
	FILE *file = fopen(recovery_path(p_root).c_str(), "wb");
#endif
	if (file) {
		fwrite(text.data(), 1, text.size(), file);
		fclose(file);
	}
}

// Whether another owner is to be started after one died. Decides on recovery mode
// by writing recovery.json. p_starting: it died before the project was ready.
static bool start_another(const std::string &p_root, Restarts &r_restarts, const Death &p_death, bool p_starting, bool p_crashed, int p_exit, bool p_was_recovery, size_t p_log_from) {
	if (!p_death.path.empty()) {
		r_restarts.same_path = p_death.path == r_restarts.last_path ? r_restarts.same_path + 1 : 0;
		r_restarts.last_path = p_death.path;
		// The next owner skips the file, at the latest the time after.
		if (r_restarts.same_path < 3 && ++r_restarts.named <= MAX_NAMED) {
			return true;
		}
	}
	if (!p_starting) {
		return ++r_restarts.served <= 1;
	}
	const long long free_mb = p_death.free_mb >= 0 ? p_death.free_mb : free_memory_mb();
	const bool certain = (p_crashed || p_death.crashed) && !(free_mb >= 0 && free_mb < LOW_MEMORY_MB);
	if (!certain && ++r_restarts.unexplained < 2) {
		return true;
	}
	if (p_was_recovery) {
		return false;
	}
	r_restarts.unexplained = 0;
	write_recovery(p_root, p_exit, std::string("The engine ") + (certain ? "crashed" : "ended") + " with code " + code_text(p_exit) + " while it started with this project.", p_log_from);
	return true;
}

static std::string give_up_text(const std::string &p_root, int p_exit, bool p_was_recovery, size_t p_log_from) {
	std::string text = "The engine ended with code " + code_text(p_exit) + " while it started" + (p_was_recovery ? ", in recovery mode as well" : "") + ".";
	const long long free_mb = free_memory_mb();
	if (free_mb >= 0 && free_mb < LOW_MEMORY_MB) {
		text += " Only " + std::to_string(free_mb) + " MB of memory are free.";
	}
	return text + " End of .godot/tarragon/owner.log:\n" + log_tail(p_root, p_log_from);
}

typedef std::function<Attempt(const Endpoint &)> TryOwner;

// Starts an owner, and another when it dies, until p_try reaches one.
// ATTEMPT_NO_OWNER means that none can be had, and r_error says why.
static Attempt start_owner(const std::string &p_root, bool p_window, Restarts &r_restarts, int64_t p_deadline_ms, const TryOwner &p_try, std::string &r_error) {
	const std::string engine = find_engine();
	if (engine.empty() || !file_exists(engine)) {
		r_error = "No owner is running and no editor binary was found to start one. Set TARRAGON_ENGINE to the Tarragon editor binary.";
		return ATTEMPT_NO_OWNER;
	}

	while (true) {
		const bool recovery = r_restarts.force_recovery || file_exists(recovery_path(p_root));
		const size_t log_from = log_size(p_root);
		Child child;
		if (!spawn_owner(engine, p_root, p_window, recovery, child, r_error)) {
			return ATTEMPT_NO_OWNER;
		}
		// The one just started answers, or another that won the project a moment earlier.
		while (true) {
			sleep_ms(50);
			const bool ended = child.poll();
			const Endpoint endpoint = read_endpoint(p_root);
			if (endpoint.valid) {
				const Attempt attempt = p_try(endpoint);
				if (attempt != ATTEMPT_NO_OWNER) {
					return attempt;
				}
			}
			if (ended) {
				break;
			}
			if (now_ms() >= p_deadline_ms) {
				return ATTEMPT_TIMEOUT;
			}
		}

		if (child.exit_code == EXIT_START_NORMALLY && ++r_restarts.normal_due <= 3) {
			remove_file(recovery_path(p_root));
			continue;
		}
		if (child.exit_code == EXIT_UNAVAILABLE && log_tail(p_root, log_from).find("this project is owned by") != std::string::npos) {
			// Another owner has the project. It is about to answer, or about to leave.
			const int64_t now = now_ms();
			if (r_restarts.refused_since == 0) {
				r_restarts.refused_since = now;
			} else if (now - r_restarts.refused_since > REFUSED_WAIT_MS) {
				r_error = "Another process owns this project and does not answer. End of .godot/tarragon/owner.log:\n" + log_tail(p_root, log_from);
				return ATTEMPT_NO_OWNER;
			}
			for (int i = 0; i < 20; i++) {
				sleep_ms(100);
				const Endpoint endpoint = read_endpoint(p_root);
				if (endpoint.valid) {
					const Attempt attempt = p_try(endpoint);
					if (attempt != ATTEMPT_NO_OWNER) {
						return attempt;
					}
				}
			}
			continue;
		}
		const Death death = read_death(p_root, child.id());
		if (!start_another(p_root, r_restarts, death, true, child.crashed, child.exit_code, recovery, log_from)) {
			r_error = give_up_text(p_root, child.exit_code, recovery, log_from);
			return ATTEMPT_NO_OWNER;
		}
	}
}

// What a command had written when its owner died, from .godot/tarragon/ops-<pid>.log.
static std::string describe_written(const std::string &p_root, long long p_pid, const std::string &p_client, const std::string &p_raw_id) {
	std::string text;
	std::vector<std::string> steps;
	bool ours = false;
	bool done = false;
	if (!p_client.empty() && read_file(p_root + "/.godot/tarragon/ops-" + std::to_string(p_pid) + ".log", text)) {
		for (const std::string &line : split_lines(text)) {
			if (line.compare(0, 6, "begin ") == 0) {
				const size_t client_end = line.find(' ', 6);
				const size_t method_end = client_end == std::string::npos ? client_end : line.find(' ', client_end + 1);
				ours = method_end != std::string::npos && line.substr(6, client_end - 6) == p_client && line.substr(method_end + 1) == p_raw_id;
				if (ours) {
					steps.clear();
					done = false;
				}
			} else if (ours && line == "end") {
				done = true;
			} else if (ours && line.compare(0, 2, "- ") == 0) {
				steps.push_back(line.substr(2));
			}
		}
	}
	if (steps.empty()) {
		return "It had written nothing to the project. Run it again.";
	}
	std::string out = done ? "It had written everything it was going to: " : "It was part way through. So far, the last step possibly incomplete: ";
	const size_t shown = 40;
	for (size_t i = 0; i < steps.size() && i < shown; i++) {
		out += (i > 0 ? "; " : "") + steps[i];
	}
	if (steps.size() > shown) {
		out += "; and " + std::to_string(steps.size() - shown) + " more";
	}
	return out + ". Run \"tarragon sync\" for the state of the project.";
}

static std::string describe_death(const Death &p_death) {
	if (!p_death.recorded) {
		return "The engine process that owned this project was stopped or replaced while the command waited.";
	}
	std::string text = p_death.crashed ? "The engine process that owned this project crashed (code " + code_text((int)p_death.code) + ")" : std::string("The engine process that owned this project ended unexpectedly");
	if (!p_death.path.empty()) {
		text += p_death.files > 1 ? " while it worked on " + p_death.path + " and other files" : " while it worked on " + p_death.path;
	}
	return text + ".";
}

// Commands that leave the project as it is, so that one more time does no harm.
static bool is_repeatable(const std::string &p_method, const std::string &p_params) {
	static const char *READS[] = { "sync", "check", "status", "refs", "resource.read", "fs.stat", "class.info", "gym.list", "play.verbs", "render.anim", "render.scene", "project.get", "export.get", "run.list", "table", "import" };
	for (const char *name : READS) {
		if (p_method == name) {
			return true;
		}
	}
	std::string raw;
	if (p_method == "fmt") {
		return find_member(p_params, "check", raw) && raw == "true";
	}
	if (p_method == "doctor") {
		return !find_member(p_params, "fix", raw) || raw == "false";
	}
	if (p_method == "bake") {
		return find_member(p_params, "list", raw) && raw == "true";
	}
	if (p_method == "mv" || p_method == "cp" || p_method == "rm" || p_method == "rename" || p_method == "table.set" || p_method == "import.set") {
		return find_member(p_params, "dry_run", raw) && raw == "true";
	}
	return false;
}

// A request that asks for skipped files to be tried again asks for it once.
static std::string without_retry(std::string p_request) {
	const size_t key = p_request.find("\"retry\"");
	if (key != std::string::npos) {
		size_t at = skip_ws(p_request, key + 7);
		if (at < p_request.size() && p_request[at] == ':') {
			at = skip_ws(p_request, at + 1);
			if (p_request.compare(at, 4, "true") == 0) {
				p_request.replace(at, 4, "false");
			}
		}
	}
	return p_request;
}

// Waits until the owner that announced it has made way for another.
static void wait_for_successor(const std::string &p_root, long long p_pid, bool p_window) {
	wait_for_exit(p_pid, 20000);
	const int64_t deadline = now_ms() + (p_window ? 15000 : 0);
	while (now_ms() < deadline) {
		const Endpoint endpoint = read_endpoint(p_root);
		if (endpoint.valid && endpoint.pid != p_pid) {
			return;
		}
		sleep_ms(100);
	}
}

// Sends one request and sees to it that an owner is there to answer it.
static Attempt perform(const std::string &p_root, const std::string &p_request, bool p_repeatable, bool p_may_start, int64_t p_deadline_ms, Endpoint &r_endpoint, std::string &r_response, std::string &r_error) {
	Restarts restarts;
	std::string line = p_request;
	while (true) {
		std::string client;
		const TryOwner send = [&](const Endpoint &p_endpoint) {
			r_endpoint = p_endpoint;
			return request(p_endpoint, line, p_deadline_ms, r_response, &client);
		};
		Attempt attempt = ATTEMPT_NO_OWNER;
		const Endpoint endpoint = read_endpoint(p_root);
		if (endpoint.valid) {
			attempt = send(endpoint);
		}
		if (attempt == ATTEMPT_NO_OWNER) {
			if (!p_may_start) {
				return attempt;
			}
			attempt = start_owner(p_root, false, restarts, p_deadline_ms, send, r_error);
		}

		if (attempt == ATTEMPT_OK) {
			std::string error;
			std::string raw;
			if (!find_member(r_response, "error", error) || !find_member(error, "code", raw) || raw != CODE_RESTARTING || ++restarts.replaced > 5) {
				return attempt;
			}
			wait_for_successor(p_root, r_endpoint.pid, error.find("window") != std::string::npos);
			continue;
		}
		if (attempt != ATTEMPT_LOST) {
			return attempt;
		}

		wait_for_exit(r_endpoint.pid, 15000);
		const Death death = read_death(p_root, r_endpoint.pid);
		// Commands wait until the project is ready, so none has run before that.
		const bool not_begun = death.recorded && death.phase == "start";
		const bool again = p_may_start && now_ms() < p_deadline_ms && start_another(p_root, restarts, death, not_begun, death.crashed, (int)death.code, death.recovery, 0);
		if (again && (p_repeatable || not_begun)) {
			if (!not_begun) {
				line = without_retry(line);
			}
			continue;
		}
		r_error = describe_death(death) + " " + (p_repeatable ? "It was sent again and the same happened. End of .godot/tarragon/owner.log:\n" + log_tail(p_root) : describe_written(p_root, r_endpoint.pid, client, "1"));
		return attempt;
	}
}

/* tarragon open */

// Opens the editor window, taking over from a headless owner, and returns once
// the project is loaded in it.
static int open_window(const std::string &p_root, bool p_recovery, int64_t p_deadline_ms) {
	static const char *STATUS = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"status\",\"params\":{}}";
	std::string status;
	const auto ask = [&](const Endpoint &p_endpoint) {
		std::string response;
		const int64_t soon = now_ms() + 5000;
		const Attempt attempt = request(p_endpoint, STATUS, soon < p_deadline_ms ? soon : p_deadline_ms, response);
		return attempt == ATTEMPT_OK && find_member(response, "result", status);
	};
	const auto is = [&](const char *p_key) {
		std::string raw;
		return find_member(status, p_key, raw) && raw == "true";
	};
	const auto report = [&](bool p_started) {
		std::string raw;
		std::string pid;
		find_member(status, "pid", pid);
		printf("{\"open\":true,\"started\":%s,\"pid\":%s,\"recovery_mode\":%s,\"status\":%s}\n", p_started ? "true" : "false", pid.c_str(), find_member(status, "recovery", raw) ? "true" : "false", status.c_str());
		return EXIT_OK;
	};

	// A headless owner hands the project over once it is idle.
	while (true) {
		const Endpoint endpoint = read_endpoint(p_root);
		if (!endpoint.valid || !ask(endpoint)) {
			break;
		}
		if (endpoint.mode == "gui") {
			return report(false);
		}
		if (is("ready") && !is("scanning") && !is("importing") && !is("busy")) {
			break;
		}
		if (now_ms() >= p_deadline_ms) {
			return emit_error(EXIT_TIMEOUT, "The headless owner of this project is still busy, so the window was not opened. \"tarragon status\" shows what it is doing.");
		}
		sleep_ms(300);
	}

	Restarts restarts;
	restarts.force_recovery = p_recovery;
	std::string error;
	int64_t ready_since = 0;
	long long ready_pid = 0;
	const TryOwner settled = [&](const Endpoint &p_endpoint) {
		if (p_endpoint.mode != "gui" || !ask(p_endpoint) || !is("ready")) {
			return ATTEMPT_NO_OWNER;
		}
		// The window opens the scenes of the last session after the project is ready.
		if (ready_pid != p_endpoint.pid) {
			ready_pid = p_endpoint.pid;
			ready_since = now_ms();
		}
		return now_ms() - ready_since >= 2500 ? ATTEMPT_OK : ATTEMPT_NO_OWNER;
	};
	const Attempt attempt = start_owner(p_root, true, restarts, p_deadline_ms, settled, error);
	if (attempt == ATTEMPT_OK) {
		return report(true);
	}
	if (attempt == ATTEMPT_TIMEOUT) {
		return emit_error(EXIT_TIMEOUT, "The editor window was started and is not ready yet. \"tarragon status\" shows what it is doing.");
	}
	return emit_error(EXIT_UNAVAILABLE, error);
}

/* MCP bridge */

// "tarragon mcp" joins an MCP client's standard input and output to the owner. The
// owner speaks the protocol itself. This side carries lines, starts an owner
// when none runs, and connects again when the owner dies or is replaced, as
// happens when an editor window takes over from a headless owner. Requests that
// were waiting then are sent again when that is safe.

struct Lock {
#ifdef _WIN32
	CRITICAL_SECTION section;
	Lock() { InitializeCriticalSection(&section); }
	void lock() { EnterCriticalSection(&section); }
	void unlock() { LeaveCriticalSection(&section); }
#else
	pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
	void lock() { pthread_mutex_lock(&mutex); }
	void unlock() { pthread_mutex_unlock(&mutex); }
#endif
};

// A request sent and not yet answered.
struct Outstanding {
	std::string id;
	std::string line;
	bool repeatable = false;
	bool postponed = false; // The owner said it did not start it.
};

struct Bridge {
	std::string root;
	bool no_start = false;
	// Set once the client has done the "initialize" handshake of the protocol
	// revisions before 2026-07-28. A new owner has to be told, since that
	// handshake is the one piece of state those revisions keep per connection.
	bool legacy = false;

	Lock connecting; // Held while a connection is made. Taken before the other.
	Restarts restarts; // Guarded by it.

	Lock lock; // Guards the members below and standard output.
	Connection connection;
	bool connected = false;
	bool window_next = false; // The owner makes way for an editor window.
	long long pid = 0;
	std::string client;
	uint64_t generation = 0;
	std::vector<Outstanding> outstanding;
};

struct ReaderArgs {
	Bridge *bridge = nullptr;
	socket_t socket = INVALID_SOCKET;
	uint64_t generation = 0;
};

// Caller holds the lock.
static void write_client(const std::string &p_line) {
	fwrite(p_line.data(), 1, p_line.size(), stdout);
	fputc('\n', stdout);
	fflush(stdout);
}

static std::string error_line(const std::string &p_raw_id, const std::string &p_message) {
	return "{\"jsonrpc\":\"2.0\",\"id\":" + p_raw_id + ",\"error\":{\"code\":-32000,\"message\":" + json_escape(p_message) + "}}";
}

static bool is_repeatable_line(const std::string &p_line, const std::string &p_method) {
	if (p_method != "tools/call") {
		return true; // initialize, tools/list and the like.
	}
	static const char *TOOLS[][2] = {
		{ "tarragon_sync", "sync" }, { "tarragon_check", "check" }, { "tarragon_status", "status" }, { "tarragon_refs", "refs" },
		{ "tarragon_read_resource", "resource.read" }, { "tarragon_stat", "fs.stat" }, { "tarragon_class_info", "class.info" },
		{ "tarragon_gym_list", "gym.list" }, { "tarragon_play_verbs", "play.verbs" }, { "tarragon_run_list", "run.list" },
		{ "tarragon_format", "fmt" }, { "tarragon_doctor", "doctor" }, { "tarragon_move", "mv" }, { "tarragon_copy", "cp" },
		{ "tarragon_remove", "rm" }, { "tarragon_rename", "rename" }, { "tarragon_table", "table" }, { "tarragon_table_set", "table.set" },
		{ "tarragon_import", "import" }, { "tarragon_import_set", "import.set" }
	};
	std::string params;
	std::string name;
	if (!find_member(p_line, "params", params) || !find_member(params, "name", name)) {
		return false;
	}
	std::string arguments = "{}";
	find_member(params, "arguments", arguments);
	name = unquote(name);
	for (const char *const *tool : TOOLS) {
		if (name == tool[0]) {
			return is_repeatable(tool[1], arguments);
		}
	}
	return false;
}

static bool ensure_connected(Bridge &p_bridge, std::string &r_error);
static void resend_outstanding(Bridge &p_bridge, const std::vector<Outstanding> &p_left, long long p_pid, const std::string &p_client, bool p_window_next);

static void reader_main(ReaderArgs *p_args) {
	Bridge *bridge = p_args->bridge;
	Connection reading;
	reading.socket = p_args->socket;

	std::string line;
	while (true) {
		const ReadResult read = read_line(reading, line, now_ms() + 3600000);
		if (read == READ_TIMEOUT) {
			continue;
		}
		if (read == READ_CLOSED) {
			break;
		}
		std::string raw;
		const bool is_response = !find_member(line, "method", raw) && find_member(line, "id", raw);
		std::string error;
		std::string code;
		const bool postponed = is_response && find_member(line, "error", error) && find_member(error, "code", code) && code == CODE_RESTARTING;
		bridge->lock.lock();
		if (is_response) {
			for (size_t i = 0; i < bridge->outstanding.size(); i++) {
				if (bridge->outstanding[i].id == raw) {
					if (postponed) {
						bridge->outstanding[i].postponed = true;
					} else {
						bridge->outstanding.erase(bridge->outstanding.begin() + i);
					}
					break;
				}
			}
		}
		if (postponed) {
			bridge->window_next = error.find("window") != std::string::npos;
		} else {
			write_client(line);
		}
		bridge->lock.unlock();
	}

	// The owner went away. Every request it had not answered is sent to the next
	// one or gets an answer here, so the client does not wait for ever.
	reading.socket = INVALID_SOCKET; // The bridge's connection closes the socket.
	std::vector<Outstanding> left;
	long long pid = 0;
	std::string client;
	bool window_next = false;
	bridge->lock.lock();
	if (bridge->generation == p_args->generation) {
		bridge->connection.close();
		bridge->connected = false;
		left.swap(bridge->outstanding);
		pid = bridge->pid;
		client = bridge->client;
		window_next = bridge->window_next;
		bridge->window_next = false;
	}
	bridge->lock.unlock();
	delete p_args;
	if (!left.empty()) {
		resend_outstanding(*bridge, left, pid, client, window_next);
	}
}

#ifdef _WIN32
static DWORD WINAPI reader_entry(LPVOID p_args) {
	reader_main(static_cast<ReaderArgs *>(p_args));
	return 0;
}
#else
static void *reader_entry(void *p_args) {
	reader_main(static_cast<ReaderArgs *>(p_args));
	return nullptr;
}
#endif

// Opens an MCP connection to the owner at p_endpoint.
static Attempt open_mcp(const Endpoint &p_endpoint, bool p_legacy, Connection &r_connection, int64_t p_deadline_ms, std::string &r_client) {
	if (!process_alive(p_endpoint.pid) || !connect_loopback(r_connection, p_endpoint.port)) {
		return ATTEMPT_NO_OWNER;
	}
	const std::string hello = "{\"tarragon\":1,\"token\":" + json_escape(p_endpoint.token) + ",\"mcp\":true,\"legacy\":" + (p_legacy ? "true" : "false") + "}\n";
	if (!send_all(r_connection, hello)) {
		return ATTEMPT_NO_OWNER;
	}
	std::string line;
	const ReadResult read = read_line(r_connection, line, p_deadline_ms);
	if (read == READ_TIMEOUT) {
		return ATTEMPT_TIMEOUT;
	}
	std::string ok;
	if (read == READ_CLOSED || !find_member(line, "ok", ok) || ok != "true") {
		return ATTEMPT_NO_OWNER;
	}
	find_member(line, "client", r_client);
	return ATTEMPT_OK;
}

// Caller holds "connecting".
static bool connect_bridge(Bridge &p_bridge, std::string &r_error) {
	p_bridge.lock.lock();
	const bool already = p_bridge.connected;
	p_bridge.lock.unlock();
	if (already) {
		return true;
	}

	const int64_t deadline = now_ms() + 120000;
	Connection connection;
	std::string client;
	long long pid = 0;
	const TryOwner join = [&](const Endpoint &p_endpoint) {
		pid = p_endpoint.pid;
		return open_mcp(p_endpoint, p_bridge.legacy, connection, deadline, client);
	};
	const Endpoint endpoint = read_endpoint(p_bridge.root);
	Attempt attempt = endpoint.valid ? join(endpoint) : ATTEMPT_NO_OWNER;
	if (attempt == ATTEMPT_NO_OWNER) {
		if (p_bridge.no_start) {
			r_error = "No engine process owns this project and --no-start was given.";
			return false;
		}
		attempt = start_owner(p_bridge.root, false, p_bridge.restarts, deadline, join, r_error);
		if (attempt == ATTEMPT_NO_OWNER) {
			p_bridge.restarts = Restarts(); // The next request starts over.
			return false;
		}
	}
	if (attempt != ATTEMPT_OK) {
		r_error = "The engine process did not answer within two minutes.";
		return false;
	}

	ReaderArgs *args = new ReaderArgs;
	args->bridge = &p_bridge;
	args->socket = connection.socket;

	p_bridge.lock.lock();
	p_bridge.connection.close();
	p_bridge.connection.socket = connection.socket;
	p_bridge.connection.buffer.clear();
	connection.socket = INVALID_SOCKET;
	p_bridge.connected = true;
	p_bridge.pid = pid;
	p_bridge.client = client;
	args->generation = ++p_bridge.generation;
	p_bridge.lock.unlock();

#ifdef _WIN32
	HANDLE thread = CreateThread(nullptr, 0, reader_entry, args, 0, nullptr);
	if (thread) {
		CloseHandle(thread);
	}
#else
	pthread_t thread;
	if (pthread_create(&thread, nullptr, reader_entry, args) == 0) {
		pthread_detach(thread);
	}
#endif
	return true;
}

static bool ensure_connected(Bridge &p_bridge, std::string &r_error) {
	p_bridge.connecting.lock();
	const bool connected = connect_bridge(p_bridge, r_error);
	p_bridge.connecting.unlock();
	return connected;
}

// Sends one request over the open connection. False when there is none.
static bool send_request(Bridge &p_bridge, const Outstanding &p_request, bool p_expects_answer) {
	p_bridge.lock.lock();
	bool sent = p_bridge.connected;
	if (sent) {
		if (p_expects_answer) {
			p_bridge.outstanding.push_back(p_request);
		}
		sent = send_all(p_bridge.connection, p_request.line + "\n");
		if (!sent && p_expects_answer) {
			p_bridge.outstanding.pop_back();
		}
	}
	p_bridge.lock.unlock();
	return sent;
}

static void resend_outstanding(Bridge &p_bridge, const std::vector<Outstanding> &p_left, long long p_pid, const std::string &p_client, bool p_window_next) {
	p_bridge.connecting.lock();
	bool all_postponed = true;
	for (const Outstanding &item : p_left) {
		all_postponed = all_postponed && item.postponed;
	}
	Death death;
	bool again = true;
	if (all_postponed) {
		wait_for_successor(p_bridge.root, p_pid, p_window_next);
	} else {
		wait_for_exit(p_pid, 15000);
		death = read_death(p_bridge.root, p_pid);
		again = start_another(p_bridge.root, p_bridge.restarts, death, death.recorded && death.phase == "start", death.crashed, (int)death.code, death.recovery, 0);
	}
	const bool not_begun = death.recorded && death.phase == "start";

	std::string error;
	for (const Outstanding &item : p_left) {
		std::string answer;
		if (item.postponed || (again && (item.repeatable || not_begun))) {
			Outstanding next = item;
			next.postponed = false;
			if (!item.postponed && !not_begun) {
				next.line = without_retry(next.line);
			}
			if (!connect_bridge(p_bridge, error)) {
				answer = error;
			} else if (!send_request(p_bridge, next, true)) {
				answer = "The engine process that owns this project went away twice. Send the request again.";
			}
		} else if (item.repeatable) {
			answer = describe_death(death) + " It was sent again and the same happened. End of .godot/tarragon/owner.log:\n" + log_tail(p_bridge.root);
		} else {
			answer = describe_death(death) + " " + describe_written(p_bridge.root, p_pid, p_client, item.id);
		}
		if (!answer.empty()) {
			p_bridge.lock.lock();
			write_client(error_line(item.id, answer));
			p_bridge.lock.unlock();
		}
	}
	if (!again) {
		p_bridge.restarts = Restarts();
	}
	p_bridge.connecting.unlock();
}

static bool read_stdin_line(std::string &r_line) {
	r_line.clear();
	char chunk[65536];
	while (fgets(chunk, sizeof(chunk), stdin)) {
		r_line += chunk;
		if (!r_line.empty() && r_line.back() == '\n') {
			break;
		}
	}
	if (r_line.empty()) {
		return false; // End of input.
	}
	while (!r_line.empty() && (r_line.back() == '\n' || r_line.back() == '\r')) {
		r_line.pop_back();
	}
	return true;
}

static int run_mcp(const std::string &p_root, bool p_no_start) {
#ifdef _WIN32
	// No newline translation in either direction.
	_setmode(_fileno(stdin), _O_BINARY);
	_setmode(_fileno(stdout), _O_BINARY);
#endif
	// Never freed: the reader thread uses it for as long as the process lives.
	Bridge &bridge = *new Bridge;
	bridge.root = p_root;
	bridge.no_start = p_no_start;

	std::string line;
	while (read_stdin_line(line)) {
		if (line.empty()) {
			continue;
		}
		std::string method;
		std::string id;
		const bool has_method = find_member(line, "method", method);
		const bool is_request = has_method && find_member(line, "id", id) && id != "null";
		if (has_method && unquote(method) == "initialize") {
			bridge.legacy = true;
		}

		Outstanding request;
		request.id = id;
		request.line = line;
		request.repeatable = is_request && is_repeatable_line(line, unquote(method));
		std::string error = "The engine process that owns this project went away. Send the request again.";
		bool sent = false;
		for (int i = 0; i < 3 && !sent; i++) {
			if (!ensure_connected(bridge, error)) {
				break;
			}
			sent = send_request(bridge, request, is_request);
		}
		if (!sent && is_request) {
			bridge.lock.lock();
			write_client(error_line(id, error));
			bridge.lock.unlock();
		}
	}
	// The client closed its end. The owner stays up for other clients. The lock is
	// kept, so the reader thread writes nothing while the process exits.
	bridge.lock.lock();
	return EXIT_OK;
}

/* Stage 4: run, gym and test take options of their own */

static bool is_integer_text(const std::string &p_text) {
	if (p_text.empty()) {
		return false;
	}
	for (size_t i = 0; i < p_text.size(); i++) {
		if (!(isdigit((unsigned char)p_text[i]) || (i == 0 && p_text[i] == '-' && p_text.size() > 1))) {
			return false;
		}
	}
	return true;
}

static bool is_number_text(const std::string &p_text) {
	if (p_text.empty()) {
		return false;
	}
	char *end = nullptr;
	strtod(p_text.c_str(), &end);
	return end && *end == 0;
}

// A request is one line. JSON has no raw line breaks inside strings, so any there
// are stand between values.
static std::string one_line(std::string p_json) {
	for (char &c : p_json) {
		if (c == '\n' || c == '\r') {
			c = ' ';
		}
	}
	return p_json;
}

// A JSON array given on the command line or as @file.
static bool read_json_array(const std::string &p_given, std::string &r_json, std::string &r_error) {
	std::string text = p_given;
	if (!p_given.empty() && p_given[0] == '@') {
		if (!read_file(absolute_path(p_given.substr(1)), text)) {
			r_error = "Could not read " + p_given.substr(1) + ".";
			return false;
		}
	}
	const size_t start = skip_ws(text, 0);
	if (start >= text.size() || text[start] != '[' || skip_value(text, start) == std::string::npos) {
		r_error = "The input events must be one JSON array, for example '[{\"at\":10,\"tap\":\"jump\"}]', or @file.";
		return false;
	}
	r_json = one_line(text.substr(start, skip_value(text, start) - start));
	return true;
}

// A JSON object or array given on the command line or as @file.
static bool read_json_value(const std::string &p_given, std::string &r_json, std::string &r_error) {
	std::string text = p_given;
	if (!p_given.empty() && p_given[0] == '@') {
		if (!read_file(absolute_path(p_given.substr(1)), text)) {
			r_error = "Could not read " + p_given.substr(1) + ".";
			return false;
		}
	}
	const size_t start = skip_ws(text, 0);
	if (start >= text.size() || (text[start] != '{' && text[start] != '[') || skip_value(text, start) == std::string::npos) {
		r_error = "This must be a JSON object or array, or @file.";
		return false;
	}
	r_json = one_line(text.substr(start, skip_value(text, start) - start));
	return true;
}

static bool looks_like_path(const std::string &p_text) {
	if (p_text.find('/') != std::string::npos || p_text.find('\\') != std::string::npos) {
		return true;
	}
	for (const char *extension : { ".tscn", ".scn", ".gd", ".tres", ".res" }) {
		const size_t length = strlen(extension);
		if (p_text.size() > length && p_text.compare(p_text.size() - length, length, extension) == 0) {
			return true;
		}
	}
	return false;
}

static std::vector<std::string> split_commas(const std::string &p_text) {
	std::vector<std::string> out;
	std::string item;
	for (const char c : p_text + ",") {
		if (c != ',') {
			item += c;
		} else if (!item.empty()) {
			out.push_back(item);
			item.clear();
		}
	}
	return out;
}

static std::string json_list(const std::vector<std::string> &p_items) {
	std::string out = "[";
	for (const std::string &item : p_items) {
		out += (out.size() > 1 ? "," : "") + json_escape(item);
	}
	return out + "]";
}

// [1, 2] and {"a": 1} are JSON. Anything else is text, which the owner reads as the
// property's type asks: 5 is a number for hp and a text for title.
static std::string json_value_or_text(const std::string &p_text) {
	const size_t start = skip_ws(p_text, 0);
	if (start < p_text.size() && (p_text[start] == '[' || p_text[start] == '{')) {
		const size_t end = skip_value(p_text, start);
		if (end != std::string::npos && skip_ws(p_text, end) >= p_text.size()) {
			return one_line(p_text);
		}
	}
	return json_escape(p_text);
}

static const char *TABLE_USAGE =
		"Usage: tarragon table [<class> | <file> ...] [--in PATH] [--inline] [--columns A,B] [--where EXPR] [--sort [-]COLUMN] [--limit N] [--offset N]\n"
		"       tarragon table set <class | file ...> COLUMN=VALUE | COLUMN:=EXPR ... [--reset COLUMN] [--where EXPR] [--in PATH] [--inline] [--dry-run] [--any-range]\n"
		"       tarragon table set --edits JSON|@file\n"
		"       tarragon table undo <id>";
static const char *IMPORT_USAGE =
		"Usage: tarragon import [<path> ...] [--importer NAME] [--parts nodes|meshes|materials|animations] [--columns A,B] [--where EXPR] [--sort [-]COLUMN] [--limit N] [--offset N]\n"
		"       tarragon import set <path> ... OPTION=VALUE | OPTION:=EXPR ... [--preset NAME] [--as IMPORTER] [--reset OPTION] [--parts KIND] [--importer NAME] [--where EXPR] [--dry-run] [--any-range]\n"
		"       tarragon import set --edits JSON|@file\n"
		"       tarragon import undo <id>";

// tarragon table and tarragon import.
template <typename F>
static int parse_table(const std::string &p_command, const std::vector<std::string> &p_words, const std::string &p_root, std::string &r_method, const F &p_add) {
	const bool table = p_command == "table";
	const std::string usage = table ? TABLE_USAGE : IMPORT_USAGE;
	const bool set = !p_words.empty() && p_words[0] == "set";
	if (!p_words.empty() && p_words[0] == "undo") {
		if (p_words.size() != 2) {
			return emit_error(EXIT_USAGE, usage);
		}
		r_method = p_command + ".set";
		p_add("undo", json_escape(p_words[1]));
		return EXIT_OK;
	}
	r_method = set ? p_command + ".set" : p_command;

	std::vector<std::string> named;
	std::vector<std::string> within;
	std::vector<std::string> columns;
	std::vector<std::string> reset;
	std::string values;
	std::string formulas;
	bool any_edit = false;
	auto take = [&p_words](size_t &r_at, std::vector<std::string> &r_into) {
		const std::vector<std::string> more = split_commas(p_words[++r_at]);
		r_into.insert(r_into.end(), more.begin(), more.end());
	};
	for (size_t i = set ? 1 : 0; i < p_words.size(); i++) {
		const std::string &word = p_words[i];
		const bool text = word == "--where" || (!set && word == "--sort") || (!table && (word == "--importer" || word == "--parts")) || (!table && set && (word == "--preset" || word == "--as"));
		const bool number = !set && (word == "--limit" || word == "--offset");
		const bool list = word == "--in" || word == "--columns" || word == "--reset" || word == "--edits";
		if ((text || number || list) && i + 1 >= p_words.size()) {
			return emit_error(EXIT_USAGE, word + " needs a value.");
		}
		if (text) {
			p_add(word.substr(2), json_escape(p_words[++i]));
			any_edit = any_edit || word == "--preset" || word == "--as";
		} else if (number) {
			if (!is_integer_text(p_words[++i])) {
				return emit_error(EXIT_USAGE, word + " needs a whole number.");
			}
			p_add(word.substr(2), p_words[i]);
		} else if (word == "--in") {
			within.push_back(to_res_path(p_words[++i], p_root));
		} else if (word == "--columns" && !set) {
			take(i, columns);
		} else if (word == "--reset" && set) {
			take(i, reset);
		} else if (word == "--edits" && set) {
			std::string json;
			std::string error;
			if (!read_json_value(p_words[++i], json, error) || json[0] != '[') {
				return emit_error(EXIT_USAGE, "--edits needs a JSON array such as '[{\"row\":\"res://a.tres\",\"column\":\"hp\",\"value\":5}]', or @file.");
			}
			p_add("edits", json);
			any_edit = true;
		} else if (word == "--inline" && table) {
			p_add("inline", "true");
		} else if (word == "--dry-run" && set) {
			p_add("dry_run", "true");
		} else if (word == "--any-range" && set) {
			p_add("any_range", "true");
		} else if (word.rfind("--", 0) == 0) {
			return emit_error(EXIT_USAGE, "Unknown option " + word + ".\n" + usage);
		} else {
			const size_t equals = word.find('=');
			if (set && equals != std::string::npos && equals > 0) {
				const bool formula = word[equals - 1] == ':';
				const std::string column = word.substr(0, formula ? equals - 1 : equals);
				const std::string value = word.substr(equals + 1);
				std::string &into = formula ? formulas : values;
				into += (into.empty() ? "" : ",") + json_escape(column) + ":" + (formula ? json_escape(value) : json_value_or_text(value));
				any_edit = true;
			} else {
				named.push_back(word);
			}
		}
	}

	std::vector<std::string> rows;
	for (const std::string &name : named) {
		const size_t part = name.find("::");
		if (part != std::string::npos) {
			rows.push_back(to_res_path(name.substr(0, part), p_root) + name.substr(part));
		} else if (!table) {
			within.push_back(to_res_path(name, p_root));
		} else if (looks_like_path(name)) {
			rows.push_back(to_res_path(name, p_root));
		} else if (named.size() == 1) {
			p_add("class", json_escape(name));
		} else {
			return emit_error(EXIT_USAGE, "One class at a time, or files.\n" + usage);
		}
	}
	if (table && rows.size() == 1 && rows[0].size() > 3 && rows[0].compare(rows[0].size() - 3, 3, ".gd") == 0) {
		p_add("class", json_escape(rows[0])); // A script stands for its class.
	} else if (!rows.empty()) {
		p_add("rows", json_list(rows));
	}
	if (!within.empty()) {
		p_add(table ? "in" : "paths", json_list(within));
	}
	if (!columns.empty()) {
		p_add("columns", json_list(columns));
	}
	if (!reset.empty()) {
		p_add("reset", json_list(reset));
		any_edit = true;
	}
	if (!values.empty()) {
		p_add("set", "{" + values + "}");
	}
	if (!formulas.empty()) {
		p_add("expr", "{" + formulas + "}");
	}
	if (set && !any_edit) {
		return emit_error(EXIT_USAGE, usage);
	}
	return EXIT_OK;
}

// Fills r_method and r_params (a JSON object without its closing brace).
// Returns EXIT_OK, or the exit code after printing what is wrong.
static int parse_stage4(const std::vector<std::string> &p_words, const std::string &p_root, std::string &r_method, std::string &r_params, bool &r_may_start, int64_t &r_wait_seconds) {
	std::vector<std::string> words(p_words.begin() + 1, p_words.end());
	const std::string command = p_words[0];
	r_params = "{";
	r_wait_seconds = 0;
	auto add = [&r_params](const std::string &p_name, const std::string &p_raw) {
		if (r_params.size() > 1) {
			r_params += ",";
		}
		r_params += json_escape(p_name) + ":" + p_raw;
	};
	std::string client = get_env("TARRAGON_CLIENT");

	if (command == "test") {
		std::string paths;
		double timeout = 300.0;
		for (size_t i = 0; i < words.size(); i++) {
			const std::string &word = words[i];
			const bool takes_value = word == "--case" || word == "--timeout" || word == "--case-timeout";
			if (takes_value && i + 1 >= words.size()) {
				return emit_error(EXIT_USAGE, word + " needs a value.");
			}
			if (word == "--fresh") {
				add("fresh", "true");
			} else if (word == "--render") {
				add("render", "true");
			} else if (word == "--case") {
				add("case", json_escape(words[++i]));
			} else if (word == "--timeout" || word == "--case-timeout") {
				const std::string &value = words[++i];
				if (!is_number_text(value)) {
					return emit_error(EXIT_USAGE, word + " needs a number of seconds.");
				}
				add(word == "--timeout" ? "timeout" : "case_timeout", value);
				if (word == "--timeout") {
					timeout = atof(value.c_str());
				}
			} else if (word.rfind("--", 0) == 0) {
				return emit_error(EXIT_USAGE, "Unknown option " + word + ". Usage: tarragon test [path ...] [--case NAME] [--fresh] [--render] [--timeout S] [--case-timeout S]");
			} else {
				paths += (paths.empty() ? "" : ",") + json_escape(to_res_path(word, p_root));
			}
		}
		if (!paths.empty()) {
			add("paths", "[" + paths + "]");
		}
		r_method = "test";
		r_wait_seconds = (int64_t)timeout + 30;
		return EXIT_OK;
	}

	if (command == "bake") {
		std::string bakes;
		for (const std::string &word : words) {
			if (word == "--list" || word == "--force" || word == "--accept") {
				add(word.substr(2), "true");
			} else if (word.rfind("--", 0) == 0) {
				return emit_error(EXIT_USAGE, "Unknown option " + word + ". Usage: tarragon bake [<id|path> ...] [--list] [--force] [--accept]");
			} else {
				bakes += (bakes.empty() ? "" : ",") + json_escape(looks_like_path(word) ? to_res_path(word, p_root) : word);
			}
		}
		if (!bakes.empty()) {
			add("bakes", "[" + bakes + "]");
		}
		r_method = "bake";
		r_wait_seconds = 4 * 3600; // Each bake has a timeout of its own.
		return EXIT_OK;
	}

	if (command == "export") {
		int given = 0;
		for (size_t i = 0; i < words.size(); i++) {
			const std::string word = words[i];
			if (word == "--release") {
				add("release", "true");
			} else if (word == "--no-check") {
				add("seconds", "0");
			} else if (word == "--seconds" || word == "--template") {
				if (i + 1 >= words.size() || (word == "--seconds" && !is_number_text(words[i + 1]))) {
					return emit_error(EXIT_USAGE, word + (word == "--seconds" ? " needs a number." : " needs a file."));
				}
				i++;
				add(word.substr(2), word == "--seconds" ? words[i] : json_escape(absolute_path(words[i])));
			} else if (word.rfind("--", 0) == 0 || given == 2) {
				return emit_error(EXIT_USAGE, "Usage: tarragon export [<preset>] [<file>] [--release] [--template FILE] [--seconds S] [--no-check]");
			} else {
				add(given == 0 ? "preset" : "path", json_escape(given == 0 ? word : absolute_path(word)));
				given++;
			}
		}
		r_method = "export";
		r_wait_seconds = 3600;
		return EXIT_OK;
	}

	if (command == "render") {
		const std::string what = words.empty() ? "" : words[0];
		if (what != "anim" && what != "scene") {
			return emit_error(EXIT_USAGE, "Usage: tarragon render anim <scene> [--anim NAME], or tarragon render scene <scene> [more ...]. Run \"tarragon --help\" for the options.");
		}
		const bool anim = what == "anim";
		std::string targets;
		std::string animations;
		std::string views;
		double timeout = 180.0;
		for (size_t i = 1; i < words.size(); i++) {
			const std::string word = words[i];
			const bool is_number = word == "--timeout" || (anim ? word == "--from" || word == "--to" : word == "--at");
			const bool is_text = word == "--view" || word == "--node" || word == "--size" || word == "--out" || (anim && (word == "--anim" || word == "--clips" || word == "--frames"));
			if ((is_number || is_text) && i + 1 >= words.size()) {
				return emit_error(EXIT_USAGE, word + " needs a value.");
			}
			if (is_number) {
				const std::string &value = words[++i];
				if (!is_number_text(value)) {
					return emit_error(EXIT_USAGE, word + " needs a number of seconds.");
				}
				add(word.substr(2), value);
				if (word == "--timeout") {
					timeout = atof(value.c_str());
				}
			} else if (word == "--frames") {
				if (!is_integer_text(words[++i])) {
					return emit_error(EXIT_USAGE, "--frames needs a whole number.");
				}
				add("frames", words[i]);
			} else if (word == "--anim") {
				animations += (animations.empty() ? "" : ",") + json_escape(words[++i]);
			} else if (word == "--view") {
				std::string item;
				for (const char c : words[++i] + ",") {
					if (c != ',') {
						item += c;
					} else if (!item.empty()) {
						views += (views.empty() ? "" : ",") + json_escape(item);
						item.clear();
					}
				}
			} else if (word == "--clips") {
				add("clips", json_escape(to_res_path(words[++i], p_root)));
			} else if (word == "--node" || word == "--size") {
				add(word.substr(2), json_escape(words[++i]));
			} else if (word == "--out") {
				add("out", json_escape(absolute_path(words[++i])));
			} else if (word == "--scripts" || (anim && word == "--video")) {
				add(word.substr(2), "true");
			} else if (word.rfind("--", 0) == 0) {
				return emit_error(EXIT_USAGE, "Unknown option " + word + " for \"tarragon render " + what + "\". Run \"tarragon --help\".");
			} else {
				targets += (targets.empty() ? "" : ",") + json_escape(to_res_path(word, p_root));
			}
		}
		if (targets.empty()) {
			return emit_error(EXIT_USAGE, "\"tarragon render " + what + "\" needs a file. Run \"tarragon --help\".");
		}
		add("targets", "[" + targets + "]");
		if (!animations.empty()) {
			add("animations", "[" + animations + "]");
		}
		if (!views.empty()) {
			add("views", "[" + views + "]");
		}
		r_method = "render." + what;
		r_wait_seconds = (int64_t)timeout + 30;
		return EXIT_OK;
	}

	if (command == "table" || command == "import") {
		return parse_table(command, words, p_root, r_method, add);
	}

	if (command == "play") {
		if (words.size() == 1 && words[0] == "verbs") {
			r_method = "play.verbs";
			return EXIT_OK;
		}
		std::vector<std::string> positional;
		double timeout = 60.0;
		for (size_t i = 0; i < words.size(); i++) {
			if (words[i] == "--force") {
				add("force", "true");
			} else if ((words[i] == "--as" || words[i] == "--timeout") && i + 1 < words.size()) {
				if (words[i] == "--as") {
					client = words[++i];
				} else if (is_number_text(words[i + 1])) {
					timeout = atof(words[++i].c_str());
					add("timeout", words[i]);
				} else {
					return emit_error(EXIT_USAGE, "--timeout needs a number of seconds.");
				}
			} else {
				positional.push_back(words[i]);
			}
		}
		if (positional.size() < 3 || positional.size() > 4 || positional[0] != "call") {
			return emit_error(EXIT_USAGE, "Usage: tarragon play verbs, or tarragon play call <run id> <verb> ['{\"argument\": value}'] [--timeout S] [--force]");
		}
		add("id", json_escape(positional[1]));
		add("verb", json_escape(positional[2]));
		if (positional.size() == 4) {
			std::string arguments;
			std::string error;
			if (!read_json_value(positional[3], arguments, error)) {
				return emit_error(EXIT_USAGE, "The arguments of a verb: " + error);
			}
			add("args", arguments);
		}
		if (!client.empty()) {
			add("client", json_escape(client));
		}
		r_method = "run.play";
		r_may_start = false;
		r_wait_seconds = (int64_t)timeout + 10;
		return EXIT_OK;
	}

	if (command == "diff") {
		std::vector<std::string> positional;
		for (size_t i = 0; i < words.size(); i++) {
			const std::string word = words[i];
			if (word == "--tolerance" || word == "--share" || word == "--out") {
				if (i + 1 >= words.size() || (word != "--out" && !is_number_text(words[i + 1]))) {
					return emit_error(EXIT_USAGE, word + (word == "--out" ? " needs a folder." : " needs a number."));
				}
				const std::string &value = words[++i];
				add(word.substr(2), word == "--out" ? json_escape(absolute_path(value)) : value);
			} else if (word.rfind("--", 0) == 0) {
				return emit_error(EXIT_USAGE, "Unknown option " + word + " for \"tarragon diff\".");
			} else {
				positional.push_back(word);
			}
		}
		if (positional.size() != 2) {
			return emit_error(EXIT_USAGE, "Usage: tarragon diff <run|folder> <run|folder> [--tolerance N] [--share F] [--out DIR]");
		}
		for (int i = 0; i < 2; i++) {
			// A run's id is r<number>-<four hex digits>.
			const std::string &given = positional[i];
			const size_t dash = given.find('-');
			const bool is_run = given.size() > 3 && given[0] == 'r' && dash != std::string::npos && dash > 1 && is_integer_text(given.substr(1, dash - 1)) && given.size() == dash + 5;
			add(i == 0 ? "a" : "b", json_escape(is_run || given.rfind("res://", 0) == 0 ? given : absolute_path(given)));
		}
		r_method = "diff";
		r_wait_seconds = 300;
		return EXIT_OK;
	}

	if (command == "gym") {
		if (words.size() == 1 && words[0] == "list") {
			r_method = "gym.list";
			return EXIT_OK;
		}
		if (words.size() < 2 || words[0] != "run") {
			return emit_error(EXIT_USAGE, "Usage: tarragon gym list, or tarragon gym run <id> [options]. Run \"tarragon --help\" for the options.");
		}
		words.erase(words.begin()); // "gym run x" is "run x".
	} else if (!words.empty()) {
		const std::string sub = words[0];
		const bool about_one = sub == "status" || sub == "wait" || sub == "stop" || sub == "restart" || sub == "capture" || sub == "eval" || sub == "input" || sub == "leaks";
		if (sub == "list" || about_one) {
			r_may_start = false; // A run lives in its owner: without one there are none.
			std::vector<std::string> positional;
			bool force = false;
			bool all = false;
			for (size_t i = 1; i < words.size(); i++) {
				if (words[i] == "--force") {
					force = true;
				} else if (words[i] == "--all") {
					all = true;
				} else if (words[i] == "--reset" && sub == "leaks") {
					add("reset", "true");
				} else if (words[i] == "--as" && i + 1 < words.size()) {
					client = words[++i];
				} else if (words[i].rfind("--", 0) == 0 && sub != "eval") {
					return emit_error(EXIT_USAGE, "Unknown option " + words[i] + " for \"tarragon run " + sub + "\".");
				} else {
					positional.push_back(words[i]);
				}
			}
			r_method = "run." + sub;
			if (sub == "list") {
				if (all) {
					add("all", "true");
				}
				return EXIT_OK;
			}
			const size_t wanted = (sub == "eval" || sub == "input") ? 2 : 1;
			if (positional.size() < wanted || positional.size() > (sub == "capture" ? 2 : wanted)) {
				return emit_error(EXIT_USAGE, "Usage: tarragon run " + sub + " <id>" + (sub == "eval" ? " <expression>" : sub == "input" ? " <JSON|@file>" : sub == "capture" ? " [name]" : ""));
			}
			add("id", json_escape(positional[0]));
			if (sub == "eval") {
				add("expression", json_escape(positional[1]));
			} else if (sub == "input") {
				std::string events;
				std::string error;
				if (!read_json_array(positional[1], events, error)) {
					return emit_error(EXIT_USAGE, error);
				}
				add("events", events);
			} else if (sub == "capture" && positional.size() == 2) {
				add("name", json_escape(positional[1]));
			}
			if (force) {
				add("force", "true");
			}
			if (!client.empty()) {
				add("client", json_escape(client));
			}
			if (sub == "wait") {
				r_wait_seconds = 3600;
			}
			return EXIT_OK;
		}
	}

	// tarragon run <target> [options] [-- game arguments]
	std::string target;
	std::string set;
	std::string report;
	std::string expect;
	std::string game_args;
	std::string checkpoints;
	std::string export_preset;
	bool as_exported = false;
	bool has_game_args = false;
	bool detach = false;
	double timeout = 120.0;
	for (size_t i = 0; i < words.size(); i++) {
		const std::string word = words[i];
		if (word == "--") {
			has_game_args = true;
			for (size_t j = i + 1; j < words.size(); j++) {
				game_args += (game_args.empty() ? "" : ",") + json_escape(words[j]);
			}
			break;
		}
		const bool is_pair = word == "--set" || word == "--report" || word == "--expect";
		const bool is_integer = word == "--frames" || word == "--seed" || word == "--capture-every" || word == "--fps" || word == "--checkpoint-every" || word == "--memory" || word == "--leak-passes";
		const bool is_number = word == "--seconds" || word == "--timeout";
		const bool is_text = word == "--until" || word == "--start-when" || word == "--resolution" || word == "--as" || word == "--capture" || word == "--leak-marks" || word == "--input" ||
				word == "--film" || word == "--film-while" || word == "--label" || word == "--crop" || word == "--film-size" || word == "--draw" || word == "--play" || word == "--record" || word == "--checkpoint" || word == "--preset";
		if ((is_pair || is_integer || is_number || is_text) && i + 1 >= words.size()) {
			return emit_error(EXIT_USAGE, word + " needs a value.");
		}
		if (is_pair) {
			const std::string &pair = words[++i];
			const size_t equals = pair.find('=');
			if (equals == std::string::npos || equals == 0) {
				return emit_error(EXIT_USAGE, word + " needs name=value, and got \"" + pair + "\".");
			}
			std::string &list = word == "--set" ? set : (word == "--report" ? report : expect);
			list += (list.empty() ? "" : ",") + json_escape(pair.substr(0, equals)) + ":" + json_escape(pair.substr(equals + 1));
		} else if (is_integer) {
			const std::string &value = words[++i];
			if (!is_integer_text(value)) {
				return emit_error(EXIT_USAGE, word + " needs a whole number.");
			}
			add(word == "--capture-every" ? "capture_every" : (word == "--checkpoint-every" ? "checkpoint_every" : (word == "--memory" ? "memory_mb" : (word == "--leak-passes" ? "leak_passes" : word.substr(2)))), value);
		} else if (is_number) {
			const std::string &value = words[++i];
			if (!is_number_text(value)) {
				return emit_error(EXIT_USAGE, word + " needs a number of seconds.");
			}
			add(word.substr(2), value);
			if (word == "--timeout") {
				timeout = atof(value.c_str());
			}
		} else if (word == "--until") {
			add("until", json_escape(words[++i]));
		} else if (word == "--start-when") {
			add("start_when", json_escape(words[++i]));
		} else if (word == "--resolution") {
			add("resolution", json_escape(words[++i]));
		} else if (word == "--as") {
			client = words[++i];
		} else if (word == "--leaks") {
			add("leaks", "true");
		} else if (word == "--capture" || word == "--leak-marks") {
			std::string list;
			std::string item;
			const std::string given = words[++i] + ",";
			for (const char c : given) {
				if (c != ',') {
					item += c;
					continue;
				}
				if (!is_integer_text(item)) {
					return emit_error(EXIT_USAGE, word + " needs tick numbers separated by commas, for example 30,60.");
				}
				list += (list.empty() ? "" : ",") + item;
				item.clear();
			}
			add(word == "--capture" ? "capture" : "leak_marks", "[" + list + "]");
		} else if (word == "--input") {
			std::string events;
			std::string error;
			const std::string &given = words[++i];
			if (read_json_value(given, events, error) && events[0] == '{') {
				add("replay", events); // The owner says so if it is no recording.
			} else if (read_json_array(given, events, error)) {
				add("input", events);
			} else {
				return emit_error(EXIT_USAGE, error);
			}
		} else if (word == "--film") {
			add("film", json_escape(words[++i]));
		} else if (word == "--film-while") {
			add("film_while", json_escape(words[++i]));
		} else if (word == "--label") {
			add("film_label", json_escape(words[++i]));
		} else if (word == "--crop") {
			add("film_crop", json_escape(words[++i]));
		} else if (word == "--film-size") {
			const std::string &value = words[++i];
			add("film_size", is_integer_text(value) ? value : json_escape(value));
		} else if (word == "--video") {
			add("video", "true");
		} else if (word == "--draw") {
			const std::string &value = words[++i];
			if (value != "filmed" && value != "all") {
				return emit_error(EXIT_USAGE, "--draw takes \"all\" or \"filmed\".");
			}
			add("draw", json_escape(value));
		} else if (word == "--play") {
			add("play", json_escape(to_res_path(words[++i], p_root)));
		} else if (word == "--record") {
			add("record", json_escape(absolute_path(words[++i])));
		} else if (word == "--checkpoint") {
			checkpoints += (checkpoints.empty() ? "" : ",") + json_escape(words[++i]);
		} else if (word == "--no-capture-end") {
			add("capture_end", "false");
		} else if (word == "--show") {
			add("show", "true");
		} else if (word == "--as-exported") {
			as_exported = true;
		} else if (word == "--preset") {
			export_preset = words[++i];
		} else if (word == "--real-user-dir") {
			add("real_user_dir", "true");
		} else if (word == "--realtime" || word == "--fast") {
			add("realtime", word == "--realtime" ? "true" : "false");
		} else if (word == "--detach") {
			add("detach", "true");
			detach = true;
		} else if (word.rfind("--", 0) == 0) {
			return emit_error(EXIT_USAGE, "Unknown option " + word + " for \"tarragon run\". Run \"tarragon --help\".");
		} else if (target.empty()) {
			target = word;
		} else {
			return emit_error(EXIT_USAGE, "\"tarragon run\" takes one target, and got \"" + target + "\" and \"" + word + "\". Arguments for the game go after \"--\".");
		}
	}
	if (target.empty()) {
		return emit_error(EXIT_USAGE, "Usage: tarragon run <scene|script|gym> [options] [-- game arguments]. Run \"tarragon --help\" for the options.");
	}
	add("target", json_escape(looks_like_path(target) ? to_res_path(target, p_root) : target));
	if (!export_preset.empty() && !as_exported) {
		return emit_error(EXIT_USAGE, "--preset goes with --as-exported.");
	}
	if (as_exported) {
		add("as_exported", export_preset.empty() ? "true" : json_escape(export_preset));
	}
	if (!set.empty()) {
		add("set", "{" + set + "}");
	}
	if (!report.empty()) {
		add("report", "{" + report + "}");
	}
	if (!expect.empty()) {
		add("expect", "{" + expect + "}");
	}
	if (!checkpoints.empty()) {
		add("checkpoints", "[" + checkpoints + "]");
	}
	if (has_game_args) {
		add("args", "[" + game_args + "]");
	}
	if (!client.empty()) {
		add("client", json_escape(client));
	}
	r_method = "run";
	// A run may wait in the queue before it starts.
	r_wait_seconds = detach ? 0 : (int64_t)timeout + 600;
	return EXIT_OK;
}

// The system's browser. The address holds the owner's key, so it is not printed.
static bool open_in_browser(const std::string &p_url) {
#ifdef _WIN32
	return (INT_PTR)ShellExecuteW(nullptr, L"open", widen(p_url).c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
#else
#ifdef __APPLE__
	const char *program = "open";
#else
	const char *program = "xdg-open";
#endif
	const pid_t child = fork();
	if (child == 0) {
		execlp(program, program, p_url.c_str(), (char *)nullptr);
		_exit(127);
	}
	int status = 0;
	return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

static int run(const std::vector<std::string> &p_args) {
	std::string project;
	int64_t timeout_ms = -1;
	bool no_start = false;
	std::vector<std::string> words;

	bool game_args = false; // After "--" everything belongs to the game.
	for (size_t i = 0; i < p_args.size(); i++) {
		const std::string &arg = p_args[i];
		if (game_args || arg == "--") {
			game_args = true;
			words.push_back(arg);
		} else if (arg == "--help" || arg == "-h") {
			fputs(USAGE, stdout);
			return EXIT_OK;
		} else if (arg == "--project" || arg == "--timeout-ms") {
			if (i + 1 >= p_args.size()) {
				return emit_error(EXIT_USAGE, arg + " needs a value.");
			}
			if (arg == "--project") {
				project = p_args[++i];
			} else {
				timeout_ms = atoll(p_args[++i].c_str());
				if (timeout_ms <= 0) {
					return emit_error(EXIT_USAGE, "--timeout-ms needs a positive number of milliseconds.");
				}
			}
		} else if (arg == "--no-start") {
			no_start = true;
		} else {
			words.push_back(arg);
		}
	}

	if (words.empty()) {
		fputs(USAGE, stdout);
		return EXIT_USAGE;
	}
	const std::string command = words[0];

	const std::string root = find_project_root(absolute_path(project.empty() ? "." : project));
	if (root.empty()) {
		return emit_error(EXIT_USAGE, "No project.godot at or above " + absolute_path(project.empty() ? "." : project) + ". Run inside a project or pass --project <dir>.");
	}

	if (command == "mcp") {
		return run_mcp(root, no_start);
	}

	// Positional arguments and flags of the command.
	std::vector<std::string> positional;
	bool full = false;
	bool warnings = false;
	bool force = false;
	bool inherited = false;
	bool brief = false;
	bool check_only = false;
	bool dry_run = false;
	bool fix = false;
	bool permanent = false;
	bool retry = false;
	bool recovery = false;
	std::string since;
	bool staged = false;
	std::string commit;
	const bool stage4 = command == "run" || command == "gym" || command == "test" || command == "play" || command == "render" || command == "diff" || command == "table" || command == "import" || command == "bake" || command == "export";
	std::string stage4_method;
	std::string stage4_params;
	bool stage4_may_start = true;
	int64_t stage4_wait_seconds = 0;
	if (stage4) {
		const int parsed = parse_stage4(words, root, stage4_method, stage4_params, stage4_may_start, stage4_wait_seconds);
		if (parsed != EXIT_OK) {
			return parsed;
		}
	}
	for (size_t i = 1; !stage4 && i < words.size(); i++) {
		const std::string &word = words[i];
		if (word == "--full") {
			full = true;
		} else if (word == "--inherited") {
			inherited = true;
		} else if (word == "--brief") {
			brief = true;
		} else if (word == "--check") {
			check_only = true;
		} else if (word == "--dry-run") {
			dry_run = true;
		} else if (word == "--fix") {
			fix = true;
		} else if (word == "--retry") {
			retry = true;
		} else if (word == "--staged" && command == "check") {
			staged = true;
		} else if (word == "--commit" && command == "check") {
			if (i + 1 >= words.size()) {
				return emit_error(EXIT_USAGE, "--commit needs a commit.");
			}
			commit = words[++i];
		} else if (word == "--recovery") {
			recovery = true;
		} else if (word == "--permanent") {
			permanent = true;
		} else if (word == "--warnings") {
			warnings = true;
		} else if (word == "--force") {
			force = true;
		} else if (word == "--since") {
			if (i + 1 >= words.size()) {
				return emit_error(EXIT_USAGE, "--since needs a cursor value.");
			}
			since = words[++i];
		} else if (word.rfind("--", 0) == 0 && command != "call") {
			return emit_error(EXIT_USAGE, "Unknown option " + word + ". Run \"tarragon --help\".");
		} else {
			positional.push_back(word);
		}
	}

	std::string method;
	std::string params = "{";
	bool may_start = !no_start;
	bool long_running = false;
	auto add_param = [&params](const std::string &p_name, const std::string &p_raw) {
		if (params.size() > 1) {
			params += ",";
		}
		params += json_escape(p_name) + ":" + p_raw;
	};

	if (stage4) {
		method = stage4_method;
		params = stage4_params;
		long_running = true;
		may_start = may_start && stage4_may_start;
		if (timeout_ms > 0) {
			// The owner answers with what it has when the caller's time is up.
			if (method == "run" || method == "run.wait") {
				add_param("wait_ms", std::to_string(timeout_ms));
			}
		} else if (stage4_wait_seconds > 0) {
			timeout_ms = stage4_wait_seconds * 1000 > LONG_TIMEOUT_MS ? stage4_wait_seconds * 1000 : LONG_TIMEOUT_MS;
		}
	} else if (command == "sync" || command == "check") {
		method = command;
		long_running = true;
		if (staged && !commit.empty()) {
			return emit_error(EXIT_USAGE, "--staged and --commit are two different checks. Give one of them.");
		}
		if (staged) {
			add_param("staged", "true");
			// "git commit -a" and "git commit <file>" stage into an index of their own
			// and name it to the hook.
			const std::string index_file = get_env("GIT_INDEX_FILE");
			if (!index_file.empty()) {
				add_param("index_file", json_escape(absolute_path(index_file)));
			}
		} else if (!commit.empty()) {
			add_param("commit", json_escape(commit));
		}
		if (full) {
			add_param("full", "true");
		}
		if (warnings) {
			add_param("warnings", "true");
		}
		if (retry) {
			add_param("retry", "true");
		}
		if (!since.empty()) {
			add_param("since", std::to_string(atoll(since.c_str())));
		}
		if (timeout_ms > 0) {
			add_param("timeout_ms", std::to_string(timeout_ms));
		}
	} else if (command == "fmt") {
		method = "fmt";
		long_running = true;
		if (check_only) {
			add_param("check", "true");
		}
		if (!positional.empty()) {
			std::string list = "[";
			for (size_t i = 0; i < positional.size(); i++) {
				list += (i > 0 ? "," : "") + json_escape(to_res_path(positional[i], root));
			}
			add_param("paths", list + "]");
		}
		if (timeout_ms > 0) {
			add_param("timeout_ms", std::to_string(timeout_ms));
		}
	} else if (command == "refs") {
		if (positional.size() != 1) {
			return emit_error(EXIT_USAGE, "Usage: tarragon refs <path>");
		}
		method = "refs";
		long_running = true;
		add_param("path", json_escape(to_res_path(positional[0], root)));
	} else if (command == "mv" || command == "cp") {
		if (positional.size() < 2 || (command == "cp" && positional.size() != 2)) {
			return emit_error(EXIT_USAGE, command == "mv" ? "Usage: tarragon mv [--dry-run] <from> [from ...] <to>" : "Usage: tarragon cp [--dry-run] <from> <to>");
		}
		method = command;
		long_running = true;
		if (positional.size() == 2) {
			add_param("from", json_escape(to_res_path(positional[0], root)));
		} else {
			std::string list = "[";
			for (size_t i = 0; i + 1 < positional.size(); i++) {
				list += (i > 0 ? "," : "") + json_escape(to_res_path(positional[i], root));
			}
			add_param("from", list + "]");
		}
		add_param("to", json_escape(to_res_path(positional.back(), root)));
		if (dry_run) {
			add_param("dry_run", "true");
		}
	} else if (command == "rm") {
		if (positional.empty()) {
			return emit_error(EXIT_USAGE, "Usage: tarragon rm [--force] [--permanent] [--dry-run] <path> [path ...]");
		}
		method = "rm";
		long_running = true;
		std::string list = "[";
		for (size_t i = 0; i < positional.size(); i++) {
			list += (i > 0 ? "," : "") + json_escape(to_res_path(positional[i], root));
		}
		add_param("paths", list + "]");
		if (force) {
			add_param("force", "true");
		}
		if (permanent) {
			add_param("permanent", "true");
		}
		if (dry_run) {
			add_param("dry_run", "true");
		}
	} else if (command == "rename") {
		const bool node = !positional.empty() && positional[0] == "node";
		if (positional.size() != (node ? 4u : 3u)) {
			return emit_error(EXIT_USAGE, "Usage: tarragon rename [--dry-run] <class|property|signal|method|autoload|action|group> <from> <to>\n       tarragon rename [--dry-run] node <scene> <node-path> <new-name>");
		}
		method = "rename";
		long_running = true;
		add_param("kind", json_escape(positional[0]));
		if (node) {
			add_param("scene", json_escape(to_res_path(positional[1], root)));
		}
		add_param("from", json_escape(positional[node ? 2 : 1]));
		add_param("to", json_escape(positional[node ? 3 : 2]));
		if (dry_run) {
			add_param("dry_run", "true");
		}
	} else if (command == "doctor") {
		method = "doctor";
		long_running = true;
		if (fix) {
			add_param("fix", "true");
		}
		if (!positional.empty()) {
			std::string list = "[";
			for (size_t i = 0; i < positional.size(); i++) {
				list += (i > 0 ? "," : "") + json_escape(to_res_path(positional[i], root));
			}
			add_param("paths", list + "]");
		}
	} else if (command == "status") {
		method = "status";
		may_start = false;
	} else if (command == "open") {
		return open_window(root, recovery, now_ms() + (timeout_ms > 0 ? timeout_ms : LONG_TIMEOUT_MS));
	} else if (command == "serve" || command == "ui") {
		method = "status";
		long_running = true;
	} else if (command == "cache") {
		if (positional.size() > 1 || (positional.size() == 1 && positional[0] != "clear")) {
			return emit_error(EXIT_USAGE, "Usage: tarragon cache [clear]");
		}
		method = "cache";
		if (!positional.empty()) {
			add_param("clear", "true");
		}
	} else if (command == "stop") {
		method = "stop";
		may_start = false;
		if (force) {
			add_param("force", "true");
		}
	} else if (command == "read") {
		if (positional.empty()) {
			return emit_error(EXIT_USAGE, "Usage: tarragon read <path> [property ...]");
		}
		method = "resource.read";
		add_param("path", json_escape(to_res_path(positional[0], root)));
		if (positional.size() > 1) {
			std::string list = "[";
			for (size_t i = 1; i < positional.size(); i++) {
				list += (i > 1 ? "," : "") + json_escape(positional[i]);
			}
			add_param("properties", list + "]");
		}
	} else if (command == "stat") {
		if (positional.size() != 1) {
			return emit_error(EXIT_USAGE, "Usage: tarragon stat <path>");
		}
		method = "fs.stat";
		add_param("path", json_escape(to_res_path(positional[0], root)));
	} else if (command == "class") {
		if (positional.empty() || positional.size() > 2) {
			return emit_error(EXIT_USAGE, "Usage: tarragon class <Name> [member] [--inherited] [--brief]");
		}
		method = "class.info";
		add_param("class", json_escape(positional[0]));
		if (positional.size() == 2) {
			add_param("member", json_escape(positional[1]));
		}
		if (inherited) {
			add_param("inherited", "true");
		}
		if (brief) {
			add_param("descriptions", "false");
		}
	} else if (command == "call") {
		if (positional.empty() || positional.size() > 2) {
			return emit_error(EXIT_USAGE, "Usage: tarragon call <method> [json-params]");
		}
		method = positional[0];
		if (positional.size() == 2) {
			const size_t start = skip_ws(positional[1], 0);
			if (start >= positional[1].size() || positional[1][start] != '{' || skip_value(positional[1], start) == std::string::npos) {
				return emit_error(EXIT_USAGE, "The parameters must be one JSON object, for example '{\"path\":\"res://a.gd\"}'.");
			}
			// Without its closing brace, which is added below.
			params = positional[1].substr(start, skip_value(positional[1], start) - start - 1);
		}
	} else {
		return emit_error(EXIT_USAGE, "Unknown command \"" + command + "\". Run \"tarragon --help\".");
	}
	params += "}";

	const std::string request_line = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":" + json_escape(method) + ",\"params\":" + params + "}";

	if (timeout_ms <= 0) {
		timeout_ms = long_running ? LONG_TIMEOUT_MS : SHORT_TIMEOUT_MS;
	}
	// The owner enforces the timeout of a sync itself; allow its answer to arrive.
	const int64_t deadline = now_ms() + timeout_ms + (long_running ? 5000 : 0);

	std::string response;
	std::string error;
	Endpoint endpoint;
	const Attempt attempt = perform(root, request_line, is_repeatable(method, params), may_start, deadline, endpoint, response, error);

	if (attempt == ATTEMPT_NO_OWNER) {
		if (may_start) {
			return emit_error(EXIT_UNAVAILABLE, error);
		}
		if (command == "stop") {
			remove_file(recovery_path(root)); // The next owner tries a normal start.
			printf("{\"stopping\":false,\"running\":false}\n");
			return EXIT_OK;
		}
		printf("{\"running\":false,\"project\":%s}\n", json_escape(root).c_str());
		return EXIT_UNAVAILABLE;
	}

	if (attempt == ATTEMPT_TIMEOUT) {
		return emit_error(EXIT_TIMEOUT, "The owner did not answer within " + std::to_string(timeout_ms) + " ms. A headless owner does not answer while it imports. Try again, or pass a larger --timeout-ms.");
	}
	if (attempt == ATTEMPT_LOST) {
		return emit_error(EXIT_UNAVAILABLE, error);
	}

	std::string raw;
	int exit_code = EXIT_OK;
	const bool has_exit = find_member(response, "exit", raw);
	if (has_exit) {
		exit_code = atoi(raw.c_str());
	}
	if (command == "ui" && find_member(response, "result", raw)) {
		const Endpoint owner = read_endpoint(root);
		const std::string url = "http://127.0.0.1:" + std::to_string(owner.port) + "/#" + owner.token;
		if (!owner.valid || !open_in_browser(url)) {
			return emit_error(EXIT_UNAVAILABLE, "The page could not be opened. The owner's port and key are in .godot/tarragon/endpoint.json: http://127.0.0.1:<port>/#<token>.");
		}
		printf("{\"opened\":true,\"address\":\"http://127.0.0.1:%d/\"}\n", owner.port);
	} else if (find_member(response, "result", raw)) {
		printf("%s\n", raw.c_str());
	} else if (find_member(response, "error", raw)) {
		printf("{\"error\":%s}\n", raw.c_str());
		if (!has_exit) {
			exit_code = EXIT_PROJECT_ERRORS;
		}
	} else {
		return emit_error(EXIT_UNAVAILABLE, "The owner sent a response this client does not understand: " + response);
	}

	if (command == "stop" && exit_code == EXIT_OK) {
		// Return once the owner has let go of the project.
		wait_for_exit(endpoint.pid, 20000);
	}
	return exit_code;
}

int main(int p_argc, char **p_argv) {
	std::vector<std::string> args;
#ifdef _WIN32
	WSADATA wsa;
	WSAStartup(MAKEWORD(2, 2), &wsa);
	SetConsoleOutputCP(CP_UTF8);
	// The processes started from here inherit this: a crash shows no message box
	// that somebody would have to close.
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

	int wide_argc = 0;
	LPWSTR *wide_argv = CommandLineToArgvW(GetCommandLineW(), &wide_argc);
	for (int i = 1; wide_argv && i < wide_argc; i++) {
		args.push_back(narrow(wide_argv[i]));
	}
#else
	signal(SIGPIPE, SIG_IGN);
	for (int i = 1; i < p_argc; i++) {
		args.push_back(p_argv[i]);
	}
#endif
	const int code = run(args);
	fflush(stdout);
	return code;
}
