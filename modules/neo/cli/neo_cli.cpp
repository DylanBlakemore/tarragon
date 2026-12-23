/**************************************************************************/
/*  neo_cli.cpp                                                           */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// "neo": the command-line client of a project's owner process.
//
// It finds the project, reads .godot/neo/endpoint.json, starts a headless owner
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
#include <string>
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

static const char *USAGE =
		"neo: client of a neogodot project owner.\n"
		"\n"
		"Usage: neo [--project <dir>] [--timeout-ms <n>] [--no-start] <command> [arguments]\n"
		"\n"
		"Commands:\n"
		"  sync [--full] [--warnings] [--since <cursor>]\n"
		"                    Bring the owner up to date with the files on disk and\n"
		"                    report what changed: imports, classes, errors.\n"
		"  check [--warnings]\n"
		"                    sync, then validate every script in the project.\n"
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
		"  status            What the owner is doing. Does not start one.\n"
		"  serve             Start a headless owner if none is running.\n"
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
		"The engine binary is NEO_ENGINE, or the editor binary next to this program.\n";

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

// The editor binary: NEO_ENGINE, or a "godot*editor*" file beside this program.
static std::string find_engine() {
	const std::string from_env = get_env("NEO_ENGINE");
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
	return ready > 0 && FD_ISSET(p_socket, &set);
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
		} else if (!wait_socket(p_connection.socket, true, 5000)) {
			return false;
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
	if (!read_file(p_root + "/.godot/neo/endpoint.json", text)) {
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
	int exit_code = 0;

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
			exited = true;
		}
#else
		int status = 0;
		if (pid > 0 && waitpid(pid, &status, WNOHANG) == pid) {
			exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
			exited = true;
		}
#endif
		return exited;
	}
};

// Starts a headless owner that outlives this program and shares none of its
// output streams. A caller that reads this program's output through a pipe would
// otherwise wait for the owner to end.
static bool spawn_owner(const std::string &p_engine, const std::string &p_root, Child &r_child, std::string &r_error) {
	const std::string log_path = p_root + "/.godot/neo/owner.log";
#ifdef _WIN32
	CreateDirectoryW(widen(p_root + "/.godot").c_str(), nullptr);
	CreateDirectoryW(widen(p_root + "/.godot/neo").c_str(), nullptr);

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
	SetEnvironmentVariableW(L"NEO_DETACHED", L"1");

	std::wstring root = widen(p_root);
	for (wchar_t &c : root) {
		if (c == L'/') {
			c = L'\\';
		}
	}
	std::wstring command = L"\"" + widen(p_engine) + L"\" --neo-serve --path \"" + root + L"\"";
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
	mkdir((p_root + "/.godot/neo").c_str(), 0755);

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
		execl(p_engine.c_str(), p_engine.c_str(), "--neo-serve", "--path", p_root.c_str(), (char *)nullptr);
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

static std::string log_tail(const std::string &p_root) {
	std::string text;
	if (!read_file(p_root + "/.godot/neo/owner.log", text)) {
		return std::string();
	}
	if (text.size() > 1500) {
		text = text.substr(text.size() - 1500);
	}
	return text;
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
static Attempt request(const Endpoint &p_endpoint, const std::string &p_request, int64_t p_deadline_ms, std::string &r_response) {
	Connection connection;
	if (!connect_loopback(connection, p_endpoint.port)) {
		return ATTEMPT_NO_OWNER;
	}
	const std::string hello = "{\"neo\":1,\"token\":" + json_escape(p_endpoint.token) + "}\n";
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

	read = read_line(connection, r_response, p_deadline_ms);
	if (read == READ_TIMEOUT) {
		return ATTEMPT_TIMEOUT;
	}
	return read == READ_LINE ? ATTEMPT_OK : ATTEMPT_LOST;
}

/* MCP bridge */

// "neo mcp" joins an MCP client's standard input and output to the owner. The
// owner speaks the protocol itself. This side carries lines, starts an owner
// when none runs, and connects again when the owner is replaced, as happens
// when an editor window takes over from a headless owner.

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

struct Bridge {
	std::string root;
	bool no_start = false;
	// Set once the client has done the "initialize" handshake of the protocol
	// revisions before 2026-07-28. A new owner has to be told, since that
	// handshake is the one piece of state those revisions keep per connection.
	bool legacy = false;

	Lock lock; // Guards the members below and standard output.
	Connection connection;
	bool connected = false;
	uint64_t generation = 0;
	std::vector<std::string> outstanding; // Ids of requests sent and not yet answered.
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
		bridge->lock.lock();
		if (is_response) {
			for (size_t i = 0; i < bridge->outstanding.size(); i++) {
				if (bridge->outstanding[i] == raw) {
					bridge->outstanding.erase(bridge->outstanding.begin() + i);
					break;
				}
			}
		}
		write_client(line);
		bridge->lock.unlock();
	}

	// The owner went away. Every request it had not answered gets an answer
	// here, so the client does not wait for ever.
	reading.socket = INVALID_SOCKET; // The bridge's connection closes the socket.
	bridge->lock.lock();
	if (bridge->generation == p_args->generation) {
		bridge->connection.close();
		bridge->connected = false;
		for (const std::string &id : bridge->outstanding) {
			write_client(error_line(id, "The engine process that owns this project stopped or was replaced while this request was running. Send the request again."));
		}
		bridge->outstanding.clear();
	}
	bridge->lock.unlock();
	delete p_args;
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
static Attempt open_mcp(const Endpoint &p_endpoint, bool p_legacy, Connection &r_connection, int64_t p_deadline_ms) {
	if (!connect_loopback(r_connection, p_endpoint.port)) {
		return ATTEMPT_NO_OWNER;
	}
	const std::string hello = "{\"neo\":1,\"token\":" + json_escape(p_endpoint.token) + ",\"mcp\":true,\"legacy\":" + (p_legacy ? "true" : "false") + "}\n";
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
	return ATTEMPT_OK;
}

static bool ensure_connected(Bridge &p_bridge, std::string &r_error) {
	p_bridge.lock.lock();
	const bool already = p_bridge.connected;
	p_bridge.lock.unlock();
	if (already) {
		return true;
	}

	const int64_t deadline = now_ms() + 120000;
	Connection connection;
	Endpoint endpoint = read_endpoint(p_bridge.root);
	Attempt attempt = endpoint.valid ? open_mcp(endpoint, p_bridge.legacy, connection, deadline) : ATTEMPT_NO_OWNER;

	if (attempt == ATTEMPT_NO_OWNER) {
		if (p_bridge.no_start) {
			r_error = "No engine process owns this project and --no-start was given.";
			return false;
		}
		const std::string engine = find_engine();
		if (engine.empty() || !file_exists(engine)) {
			r_error = "No engine process owns this project and no editor binary was found to start one. Set NEO_ENGINE to the neogodot editor binary.";
			return false;
		}
		Child child;
		if (!spawn_owner(engine, p_bridge.root, child, r_error)) {
			return false;
		}
		int64_t child_gone_at = 0;
		while (attempt == ATTEMPT_NO_OWNER) {
			sleep_ms(50);
			endpoint = read_endpoint(p_bridge.root);
			if (endpoint.valid) {
				attempt = open_mcp(endpoint, p_bridge.legacy, connection, deadline);
			}
			if (attempt == ATTEMPT_NO_OWNER && child.poll()) {
				if (child_gone_at == 0) {
					child_gone_at = now_ms();
				} else if (now_ms() - child_gone_at > 15000) {
					r_error = "The engine process ended with code " + std::to_string(child.exit_code) + " and no other owner answered. End of .godot/neo/owner.log:\n" + log_tail(p_bridge.root);
					return false;
				}
			}
			if (attempt == ATTEMPT_NO_OWNER && now_ms() >= deadline) {
				attempt = ATTEMPT_TIMEOUT;
			}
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
	Bridge bridge;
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

		std::string error;
		if (!ensure_connected(bridge, error)) {
			if (is_request) {
				bridge.lock.lock();
				write_client(error_line(id, error));
				bridge.lock.unlock();
			}
			continue;
		}

		bridge.lock.lock();
		bool sent = bridge.connected;
		if (sent) {
			if (is_request) {
				bridge.outstanding.push_back(id);
			}
			sent = send_all(bridge.connection, line + "\n");
			if (!sent && is_request) {
				bridge.outstanding.pop_back();
			}
		}
		if (!sent && is_request) {
			write_client(error_line(id, "The engine process that owns this project went away. Send the request again."));
		}
		bridge.lock.unlock();
	}
	// The client closed its end. The owner stays up for other clients.
	return EXIT_OK;
}

static int run(const std::vector<std::string> &p_args) {
	std::string project;
	int64_t timeout_ms = -1;
	bool no_start = false;
	std::vector<std::string> words;

	for (size_t i = 0; i < p_args.size(); i++) {
		const std::string &arg = p_args[i];
		if (arg == "--help" || arg == "-h") {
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
	std::string since;
	for (size_t i = 1; i < words.size(); i++) {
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
			return emit_error(EXIT_USAGE, "Unknown option " + word + ". Run \"neo --help\".");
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

	if (command == "sync" || command == "check") {
		method = command;
		long_running = true;
		if (full) {
			add_param("full", "true");
		}
		if (warnings) {
			add_param("warnings", "true");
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
			return emit_error(EXIT_USAGE, "Usage: neo refs <path>");
		}
		method = "refs";
		long_running = true;
		add_param("path", json_escape(to_res_path(positional[0], root)));
	} else if (command == "mv" || command == "cp") {
		if (positional.size() < 2 || (command == "cp" && positional.size() != 2)) {
			return emit_error(EXIT_USAGE, command == "mv" ? "Usage: neo mv [--dry-run] <from> [from ...] <to>" : "Usage: neo cp [--dry-run] <from> <to>");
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
			return emit_error(EXIT_USAGE, "Usage: neo rm [--force] [--permanent] [--dry-run] <path> [path ...]");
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
			return emit_error(EXIT_USAGE, "Usage: neo rename [--dry-run] <class|property|signal|method|autoload|action|group> <from> <to>\n       neo rename [--dry-run] node <scene> <node-path> <new-name>");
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
	} else if (command == "serve") {
		method = "status";
		long_running = true;
	} else if (command == "stop") {
		method = "stop";
		may_start = false;
		if (force) {
			add_param("force", "true");
		}
	} else if (command == "read") {
		if (positional.empty()) {
			return emit_error(EXIT_USAGE, "Usage: neo read <path> [property ...]");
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
			return emit_error(EXIT_USAGE, "Usage: neo stat <path>");
		}
		method = "fs.stat";
		add_param("path", json_escape(to_res_path(positional[0], root)));
	} else if (command == "class") {
		if (positional.empty() || positional.size() > 2) {
			return emit_error(EXIT_USAGE, "Usage: neo class <Name> [member] [--inherited] [--brief]");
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
			return emit_error(EXIT_USAGE, "Usage: neo call <method> [json-params]");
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
		return emit_error(EXIT_USAGE, "Unknown command \"" + command + "\". Run \"neo --help\".");
	}
	params += "}";

	const std::string request_line = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":" + json_escape(method) + ",\"params\":" + params + "}";

	if (timeout_ms <= 0) {
		timeout_ms = long_running ? LONG_TIMEOUT_MS : SHORT_TIMEOUT_MS;
	}
	// The owner enforces the timeout of a sync itself; allow its answer to arrive.
	const int64_t deadline = now_ms() + timeout_ms + (long_running ? 5000 : 0);

	std::string response;
	Attempt attempt = ATTEMPT_NO_OWNER;
	Endpoint endpoint = read_endpoint(root);
	if (endpoint.valid) {
		attempt = request(endpoint, request_line, deadline, response);
	}

	if (attempt == ATTEMPT_NO_OWNER) {
		if (!may_start) {
			if (command == "stop") {
				printf("{\"stopping\":false,\"running\":false}\n");
				return EXIT_OK;
			}
			printf("{\"running\":false,\"project\":%s}\n", json_escape(root).c_str());
			return EXIT_UNAVAILABLE;
		}

		const std::string engine = find_engine();
		if (engine.empty() || !file_exists(engine)) {
			return emit_error(EXIT_UNAVAILABLE, "No owner is running and no editor binary was found to start one. Set NEO_ENGINE to the neogodot editor binary.");
		}
		Child child;
		std::string spawn_error;
		if (!spawn_owner(engine, root, child, spawn_error)) {
			return emit_error(EXIT_UNAVAILABLE, spawn_error);
		}

		// Wait for an owner to answer: the one just started, or another that won
		// the project lock a moment earlier.
		int64_t child_gone_at = 0;
		while (true) {
			sleep_ms(50);
			endpoint = read_endpoint(root);
			if (endpoint.valid) {
				attempt = request(endpoint, request_line, deadline, response);
				if (attempt != ATTEMPT_NO_OWNER) {
					break;
				}
			}
			if (child.poll()) {
				if (child_gone_at == 0) {
					child_gone_at = now_ms();
				} else if (now_ms() - child_gone_at > 15000) {
					return emit_error(EXIT_UNAVAILABLE, "The owner process ended with code " + std::to_string(child.exit_code) + " and no other owner answered. End of .godot/neo/owner.log:\n" + log_tail(root));
				}
			}
			if (now_ms() >= deadline) {
				attempt = ATTEMPT_TIMEOUT;
				break;
			}
		}
	}

	if (attempt == ATTEMPT_TIMEOUT) {
		return emit_error(EXIT_TIMEOUT, "The owner did not answer within " + std::to_string(timeout_ms) + " ms. A headless owner does not answer while it imports. Try again, or pass a larger --timeout-ms.");
	}
	if (attempt == ATTEMPT_LOST) {
		return emit_error(EXIT_UNAVAILABLE, "The owner closed the connection before answering. It may have been stopped or replaced by an editor window. Run the command again.");
	}

	std::string raw;
	int exit_code = EXIT_OK;
	const bool has_exit = find_member(response, "exit", raw);
	if (has_exit) {
		exit_code = atoi(raw.c_str());
	}
	if (find_member(response, "result", raw)) {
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
