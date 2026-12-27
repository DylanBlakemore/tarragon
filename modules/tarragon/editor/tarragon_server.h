/**************************************************************************/
/*  tarragon_server.h                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/stream_peer_tcp.h"
#include "core/io/tcp_server.h"
#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/callable.h"
#include "core/variant/dictionary.h"

// JSON-RPC 2.0 over loopback TCP, one JSON object per line. Two dialects share
// the port, chosen by the hello line that opens every connection:
//
//   {"tarragon":1,"token":"..."}              the tarragon client. Each response carries an
//                                        extra "exit" member, the process exit
//                                        code the client should use.
//   {"tarragon":1,"token":"...","mcp":true}   Model Context Protocol, as relayed from
//                                        an MCP client's stdio by "tarragon mcp".
//
// A connection that opens with an HTTP request is a browser. It gets the page at
// "/", and can call the MCP tools at "/rpc" with the token in a header.
//
// MCP is served in the 2026-07-28 revision (stateless, server/discover) and, for
// a connection that opens with "initialize", in the revisions before it.
//
// Sockets are served on a thread of their own. Protocol requests that need no
// engine state (hello, discover, initialize, tools/list, ping) are answered
// there, so a client gets them at once even while the main thread imports.
// Everything else is queued for the main thread to collect with poll().
class TarragonServer {
public:
	struct Request {
		uint64_t client = 0;
		Variant id;
		String method;
		Dictionary params;
		bool mcp = false; // It came as an MCP tools/call.
	};

	// An owner method offered to MCP clients as a tool.
	struct Tool {
		String name;
		String title;
		String description;
		Dictionary input_schema;
		String method; // The owner method that tools/call maps to.
		bool read_only = false; // Changes nothing on disk or in the owner.
		bool idempotent = true;
		Dictionary meta; // "_meta": which page shows the result, or that only the page may call it.
	};

	// The page MCP clients can show, and that a browser gets at "/".
	struct Page {
		String uri;
		String name;
		String description;
		String text;
		Dictionary meta;
	};

	enum ExitCode {
		EXIT_OK = 0,
		EXIT_PROJECT_ERRORS = 1,
		EXIT_USAGE = 2,
		EXIT_UNAVAILABLE = 3,
		EXIT_TIMEOUT = 4,
		// An owner started in recovery mode found that a normal start is due.
		EXIT_START_NORMALLY = 75,
	};

	enum RpcError {
		RPC_PARSE_ERROR = -32700,
		RPC_METHOD_NOT_FOUND = -32601,
		RPC_INVALID_PARAMS = -32602,
		// Application errors, outside the range JSON-RPC reserves.
		RPC_TIMEOUT = -32001,
		RPC_REFUSED = -32002,
		RPC_NOT_FOUND = -32003,
		// The request was not started. The client sends it to the next owner.
		RPC_RESTARTING = -32004,
		// Defined by MCP 2026-07-28.
		RPC_UNSUPPORTED_PROTOCOL_VERSION = -32022,
	};

private:
	struct Client {
		Ref<StreamPeerTCP> peer;
		Vector<uint8_t> inbuf;
		Vector<uint8_t> outbuf;
		bool authed = false;
		bool mcp = false;
		bool mcp_legacy = false; // Opened with "initialize": a pre-2026-07-28 client.
		// tools/call requests the main thread has yet to answer, by request key.
		// The value says whether the answer takes the 2026-07-28 form.
		HashMap<String, bool> tool_calls;
		HashSet<String> cancelled;
		// A browser: one request, one answer, then the connection closes.
		bool http = false;
		bool http_done = false;
	};

	mutable Mutex mutex;
	Thread thread;
	SafeFlag exit_thread;

	Ref<TCPServer> server;
	String token;
	HashMap<uint64_t, Client> clients;
	uint64_t next_client_id = 1;
	Vector<Request> queue;
	HashMap<int64_t, Callable> local_calls;
	int64_t next_local_call = 1;

	Vector<Tool> tools;
	Page page;
	Dictionary server_info;
	String instructions;
	Dictionary static_status;
	Dictionary recovery_notice;
	uint64_t last_main_poll_msec = 0;

	static void _thread_func(void *p_self);
	void _poll_io();
	void _flush(Client &p_client);

	static String _key(const Variant &p_id);
	void _send(uint64_t p_client, const Dictionary &p_message);
	void _reply(uint64_t p_client, const Variant &p_id, const Variant &p_result, int p_exit_code);
	void _reply_error(uint64_t p_client, const Variant &p_id, int p_code, const String &p_message, int p_exit_code, const Variant &p_data = Variant());
	void _handle_line(uint64_t p_client, const String &p_line);
	void _handle_http(uint64_t p_client, Client &p_state);
	void _send_http(Client &p_client, const String &p_status, const String &p_type, const CharString &p_body);
	Dictionary _capabilities() const;
	void _answer_local(const Variant &p_id, const Variant &p_result);
	void _handle_mcp(uint64_t p_client, Client &p_state, const Dictionary &p_message, bool p_has_id);
	Dictionary _modern(Dictionary p_result) const;
	Dictionary _tool_to_dict(const Tool &p_tool) const;
	Dictionary _busy_status() const;

public:
	// Set before listen(). The tool list is fixed for the life of the process.
	void add_tool(const Tool &p_tool);
	void set_page(const Page &p_page);
	void set_identity(const String &p_name, const String &p_version, const String &p_instructions);
	// What "status" answers while the main thread is too busy to answer itself.
	void set_static_status(const Dictionary &p_status);
	// In recovery mode: what every answer carries as "recovery".
	void set_recovery_notice(const Dictionary &p_notice);

	Error listen(const String &p_token);
	int get_port() const;
	int get_client_count() const;
	void stop();

	// A request from inside this process, for the editor's own screens. The answer
	// goes to p_then as a Dictionary. A refusal has "ok": false and "message".
	void call_local(const String &p_method, const Dictionary &p_params, const Callable &p_then);

	// Main thread: collects the requests that need it.
	void poll(Vector<Request> &r_requests);

	// Main thread. The answer to a tools/call is put in MCP's result form here.
	void reply(uint64_t p_client, const Variant &p_id, const Variant &p_result, int p_exit_code = EXIT_OK);
	// The same without anything added, for the game processes that poll.
	void reply_plain(uint64_t p_client, const Variant &p_id, const Variant &p_result);
	void reply_error(uint64_t p_client, const Variant &p_id, int p_code, const String &p_message, int p_exit_code);

	~TarragonServer();
};
