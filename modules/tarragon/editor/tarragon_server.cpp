/**************************************************************************/
/*  tarragon_server.cpp                                                   */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_server.h"

#include "core/io/json.h"
#include "core/os/os.h"

// A request line larger than this is a broken or hostile client.
static const int MAX_LINE_BYTES = 16 * 1024 * 1024;
// A client that stops reading is dropped once this much output waits for it.
static const int MAX_PENDING_OUTPUT_BYTES = 256 * 1024 * 1024;
// Past this long without a poll() the main thread counts as busy, and "status"
// is answered from the socket thread.
static const uint64_t MAIN_BUSY_MSEC = 1500;
static const uint64_t IO_INTERVAL_USEC = 2000;

// Model Context Protocol revisions. The first is the stateless one, served to
// requests that carry their version in _meta. The others are served to a
// connection that opens with "initialize".
static const char *MCP_MODERN = "2026-07-28";
static const char *MCP_LEGACY[] = { "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05" };
static const char *META_VERSION = "io.modelcontextprotocol/protocolVersion";
static const char *META_CLIENT_CAPABILITIES = "io.modelcontextprotocol/clientCapabilities";
static const char *META_SERVER_INFO = "io.modelcontextprotocol/serverInfo";
// The tool list is the same for every client and fixed for the life of the
// process, so a client may keep it this long.
static const int64_t MCP_LIST_TTL_MSEC = 300000;

static Dictionary _as_dictionary(const Variant &p_value) {
	return p_value.get_type() == Variant::DICTIONARY ? Dictionary(p_value) : Dictionary();
}

// The JSON parser reads every number as a float. A request id has to go back
// exactly as it came, so 1 must not turn into 1.0.
static Variant _normalize_id(const Variant &p_id) {
	if (p_id.get_type() == Variant::FLOAT) {
		const double value = p_id;
		if (value == double(int64_t(value))) {
			return int64_t(value);
		}
	}
	return p_id;
}

String TarragonServer::_key(const Variant &p_id) {
	return JSON::stringify(_normalize_id(p_id), "", false);
}

/* Setup */

void TarragonServer::add_tool(const Tool &p_tool) {
	MutexLock lock(mutex);
	tools.push_back(p_tool);
}

void TarragonServer::set_page(const Page &p_page) {
	MutexLock lock(mutex);
	page = p_page;
}

void TarragonServer::set_identity(const String &p_name, const String &p_version, const String &p_instructions) {
	MutexLock lock(mutex);
	server_info = Dictionary();
	server_info["name"] = p_name;
	server_info["version"] = p_version;
	instructions = p_instructions;
}

void TarragonServer::set_static_status(const Dictionary &p_status) {
	MutexLock lock(mutex);
	static_status = p_status;
}

Error TarragonServer::listen(const String &p_token) {
	MutexLock lock(mutex);
	token = p_token;
	server.instantiate();
	// Port 0: the OS picks a free port, so any number of owners (one per project)
	// can run on one machine. Loopback only.
	const Error err = server->listen(0, IPAddress("127.0.0.1"));
	if (err != OK) {
		server.unref();
		return err;
	}
	last_main_poll_msec = OS::get_singleton()->get_ticks_msec();
	exit_thread.clear();
	thread.start(_thread_func, this);
	return OK;
}

int TarragonServer::get_port() const {
	MutexLock lock(mutex);
	return server.is_valid() ? server->get_local_port() : 0;
}

int TarragonServer::get_client_count() const {
	MutexLock lock(mutex);
	return clients.size();
}

void TarragonServer::stop() {
	if (thread.is_started()) {
		exit_thread.set();
		thread.wait_to_finish();
	}

	MutexLock lock(mutex);
	// Give answers already written a moment to leave.
	const uint64_t deadline = OS::get_singleton()->get_ticks_msec() + 300;
	bool waiting = true;
	while (waiting && OS::get_singleton()->get_ticks_msec() < deadline) {
		waiting = false;
		for (KeyValue<uint64_t, Client> &E : clients) {
			E.value.peer->poll();
			_flush(E.value);
			waiting = waiting || !E.value.outbuf.is_empty();
		}
		if (waiting) {
			OS::get_singleton()->delay_usec(1000);
		}
	}
	for (KeyValue<uint64_t, Client> &E : clients) {
		E.value.peer->disconnect_from_host();
	}
	clients.clear();
	queue.clear();
	if (server.is_valid()) {
		server->stop();
		server.unref();
	}
}

TarragonServer::~TarragonServer() {
	stop();
}

/* Sending */

void TarragonServer::_flush(Client &p_client) {
	while (!p_client.outbuf.is_empty()) {
		int sent = 0;
		if (p_client.peer->put_partial_data(p_client.outbuf.ptr(), p_client.outbuf.size(), sent) != OK || sent <= 0) {
			return;
		}
		p_client.outbuf = p_client.outbuf.slice(sent);
	}
}

void TarragonServer::_send(uint64_t p_client, const Dictionary &p_message) {
	Client *client = clients.getptr(p_client);
	if (!client) {
		return; // The client went away while its request was pending.
	}
	String text = JSON::stringify(p_message, "", false);
	// The writer leaves control characters as they are, and the colour codes of a
	// log would make the line invalid.
	for (int c = 1; c < 0x20; c++) {
		if (text.contains_char(char32_t(c))) {
			text = text.replace(String::chr(c), "\\u" + String::num_int64(c, 16).lpad(4, "0"));
		}
	}
	if (client->http) {
		_send_http(*client, "200 OK", "application/json", text.utf8());
		return;
	}
	const CharString line = (text + "\n").utf8();
	const int old_size = client->outbuf.size();
	client->outbuf.resize(old_size + line.length());
	memcpy(client->outbuf.ptrw() + old_size, line.get_data(), line.length());
	_flush(*client);
}

Dictionary TarragonServer::_modern(Dictionary p_result) const {
	Dictionary meta;
	meta[META_SERVER_INFO] = server_info;
	p_result["resultType"] = "complete";
	p_result["_meta"] = meta;
	return p_result;
}

// Clients on the network count from 1.
static const uint64_t LOCAL_CLIENT = 0;

void TarragonServer::call_local(const String &p_method, const Dictionary &p_params, const Callable &p_then) {
	MutexLock lock(mutex);
	Request request;
	request.client = LOCAL_CLIENT;
	request.id = next_local_call;
	request.method = p_method;
	request.params = p_params;
	local_calls[next_local_call++] = p_then;
	queue.push_back(request);
}

void TarragonServer::_answer_local(const Variant &p_id, const Variant &p_result) {
	const int64_t id = p_id;
	if (const Callable *then = local_calls.getptr(id)) {
		then->call_deferred(p_result); // The mutex is held here.
		local_calls.erase(id);
	}
}

void TarragonServer::_reply(uint64_t p_client, const Variant &p_id, const Variant &p_result, int p_exit_code) {
	if (p_client == LOCAL_CLIENT) {
		_answer_local(p_id, p_result);
		return;
	}
	Client *client = clients.getptr(p_client);
	if (!client) {
		return;
	}
	const String key = _key(p_id);
	Variant result = p_result;

	if (const bool *modern = client->tool_calls.getptr(key)) {
		const bool is_modern = *modern;
		client->tool_calls.erase(key);
		if (client->cancelled.erase(key)) {
			return; // The client withdrew the call and expects nothing more for it.
		}
		// MCP's result form. The text block repeats the structured value, which is
		// what a client reads when it does not look at structured content.
		Dictionary text;
		text["type"] = "text";
		text["text"] = JSON::stringify(p_result, "", false);
		Array content;
		content.push_back(text);

		Dictionary tool_result;
		tool_result["content"] = content;
		if (p_result.get_type() == Variant::DICTIONARY) {
			tool_result["structuredContent"] = p_result;
		}
		// A report that the project has errors is a result, so isError stays false.
		tool_result["isError"] = false;
		result = is_modern ? _modern(tool_result) : tool_result;
	}

	Dictionary message;
	message["jsonrpc"] = "2.0";
	message["id"] = _normalize_id(p_id);
	if (!client->mcp) {
		message["exit"] = p_exit_code;
	}
	message["result"] = result;
	_send(p_client, message);
}

void TarragonServer::_reply_error(uint64_t p_client, const Variant &p_id, int p_code, const String &p_message, int p_exit_code, const Variant &p_data) {
	if (p_client == LOCAL_CLIENT) {
		Dictionary refusal;
		refusal["ok"] = false;
		refusal["message"] = p_message;
		_answer_local(p_id, refusal);
		return;
	}
	Client *client = clients.getptr(p_client);
	if (!client) {
		return;
	}
	const String key = _key(p_id);

	Dictionary message;
	message["jsonrpc"] = "2.0";
	message["id"] = _normalize_id(p_id);

	if (const bool *modern = client->tool_calls.getptr(key)) {
		const bool is_modern = *modern;
		client->tool_calls.erase(key);
		if (client->cancelled.erase(key)) {
			return;
		}
		if (p_code == RPC_RESTARTING) {
			// For "tarragon mcp", which sends the request again. The client never sees it.
			Dictionary restarting;
			restarting["code"] = p_code;
			restarting["message"] = p_message;
			message["error"] = restarting;
			_send(p_client, message);
			return;
		}
		// MCP reports a tool's failure inside a normal result, where the model
		// can read it and correct the call.
		Dictionary text;
		text["type"] = "text";
		text["text"] = p_message;
		Array content;
		content.push_back(text);

		Dictionary tool_result;
		tool_result["content"] = content;
		tool_result["isError"] = true;
		message["result"] = is_modern ? _modern(tool_result) : tool_result;
		_send(p_client, message);
		return;
	}

	Dictionary error;
	error["code"] = p_code;
	error["message"] = p_message;
	if (p_data.get_type() != Variant::NIL) {
		error["data"] = p_data;
	}
	if (!client->mcp) {
		message["exit"] = p_exit_code;
	}
	message["error"] = error;
	_send(p_client, message);
}

void TarragonServer::set_recovery_notice(const Dictionary &p_notice) {
	MutexLock lock(mutex);
	recovery_notice = p_notice;
}

void TarragonServer::reply(uint64_t p_client, const Variant &p_id, const Variant &p_result, int p_exit_code) {
	MutexLock lock(mutex);
	if (!recovery_notice.is_empty() && p_result.get_type() == Variant::DICTIONARY) {
		Dictionary result = Dictionary(p_result).duplicate();
		result["recovery"] = recovery_notice;
		_reply(p_client, p_id, result, p_exit_code);
		return;
	}
	_reply(p_client, p_id, p_result, p_exit_code);
}

void TarragonServer::reply_plain(uint64_t p_client, const Variant &p_id, const Variant &p_result) {
	MutexLock lock(mutex);
	_reply(p_client, p_id, p_result, EXIT_OK);
}

void TarragonServer::reply_error(uint64_t p_client, const Variant &p_id, int p_code, const String &p_message, int p_exit_code) {
	MutexLock lock(mutex);
	if (!recovery_notice.is_empty() && p_code != RPC_RESTARTING) {
		const String notice = vformat("%s (The engine is in recovery mode: %s)", p_message, recovery_notice.get("reason", ""));
		_reply_error(p_client, p_id, p_code, notice, p_exit_code);
		return;
	}
	_reply_error(p_client, p_id, p_code, p_message, p_exit_code);
}

/* Receiving */

Dictionary TarragonServer::_busy_status() const {
	Dictionary status = static_status.duplicate();
	status["ready"] = false;
	status["busy"] = true;
	status["busy_ms"] = int64_t(OS::get_singleton()->get_ticks_msec() - last_main_poll_msec);
	if (!recovery_notice.is_empty()) {
		status["recovery"] = recovery_notice;
	}
	status["note"] = "The owner's main thread is busy, most likely importing. Requests wait until it is done.";
	return status;
}

Dictionary TarragonServer::_tool_to_dict(const Tool &p_tool) const {
	Dictionary annotations;
	annotations["readOnlyHint"] = p_tool.read_only;
	annotations["destructiveHint"] = false;
	annotations["idempotentHint"] = p_tool.idempotent;
	annotations["openWorldHint"] = false;

	Dictionary tool;
	tool["name"] = p_tool.name;
	tool["title"] = p_tool.title;
	tool["description"] = p_tool.description;
	tool["inputSchema"] = p_tool.input_schema;
	tool["annotations"] = annotations;
	if (!p_tool.meta.is_empty()) {
		tool["_meta"] = p_tool.meta;
	}
	return tool;
}

Dictionary TarragonServer::_capabilities() const {
	Dictionary capabilities;
	capabilities["tools"] = Dictionary();
	if (!page.uri.is_empty()) {
		capabilities["resources"] = Dictionary();
	}
	return capabilities;
}

/* Browsers */

void TarragonServer::_send_http(Client &p_client, const String &p_status, const String &p_type, const CharString &p_body) {
	// The page has everything in itself and talks to this server alone.
	const CharString head = vformat("HTTP/1.1 %s\r\n"
									"Content-Type: %s; charset=utf-8\r\n"
									"Content-Length: %d\r\n"
									"Connection: close\r\n"
									"Cache-Control: no-store\r\n"
									"X-Content-Type-Options: nosniff\r\n"
									"Referrer-Policy: no-referrer\r\n"
									"Content-Security-Policy: default-src 'none'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src data:; media-src data:; connect-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'\r\n"
									"\r\n",
			p_status, p_type, p_body.length())
									.utf8();
	const int old_size = p_client.outbuf.size();
	p_client.outbuf.resize(old_size + head.length() + p_body.length());
	memcpy(p_client.outbuf.ptrw() + old_size, head.get_data(), head.length());
	memcpy(p_client.outbuf.ptrw() + old_size + head.length(), p_body.get_data(), p_body.length());
	p_client.http_done = true;
	_flush(p_client);
}

void TarragonServer::_handle_http(uint64_t p_client, Client &p_state) {
	if (p_state.http_done || p_state.authed) {
		return; // Answered, or waiting for the main thread.
	}
	const int size = p_state.inbuf.size();
	int body = -1;
	for (int i = 0; i + 3 < size; i++) {
		if (p_state.inbuf[i] == '\r' && p_state.inbuf[i + 1] == '\n' && p_state.inbuf[i + 2] == '\r' && p_state.inbuf[i + 3] == '\n') {
			body = i + 4;
			break;
		}
	}
	if (body < 0) {
		if (size > 64 * 1024) {
			_send_http(p_state, "431 Request Header Fields Too Large", "text/plain", CharString());
		}
		return;
	}
	const Vector<String> lines = String::utf8((const char *)p_state.inbuf.ptr(), body).split("\r\n", false);
	HashMap<String, String> headers;
	for (int i = 1; i < lines.size(); i++) {
		const int colon = lines[i].find_char(':');
		if (colon > 0) {
			headers[lines[i].left(colon).strip_edges().to_lower()] = lines[i].substr(colon + 1).strip_edges();
		}
	}
	const Vector<String> first = lines.is_empty() ? Vector<String>() : lines[0].split(" ");
	const String method = first.size() > 1 ? first[0] : String();
	const String path = first.size() > 1 ? first[1].get_slicec('?', 0) : String();

	// A page of another site can make a browser send requests here. It cannot make
	// it leave out where they come from. The host is checked as well, since a name
	// of theirs can be made to lead to this machine.
	const String host = headers.has("host") ? headers["host"] : String();
	const String port = itos(server->get_local_port());
	const bool own_host = host == "127.0.0.1:" + port || host == "localhost:" + port;
	const bool own_origin = !headers.has("origin") || headers["origin"] == "http://" + host;
	if (!own_host || !own_origin) {
		_send_http(p_state, "403 Forbidden", "text/plain", CharString());
		return;
	}
	if (method == "GET" && path == "/" && !page.text.is_empty()) {
		_send_http(p_state, "200 OK", "text/html", page.text.utf8());
		return;
	}
	if (method != "POST" || path != "/rpc") {
		_send_http(p_state, "404 Not Found", "text/plain", CharString());
		return;
	}
	if (!headers.has("x-tarragon-token") || headers["x-tarragon-token"] != token || !headers.has("content-type") || !headers["content-type"].begins_with("application/json")) {
		_send_http(p_state, "401 Unauthorized", "application/json", String("{\"error\":{\"message\":\"This page belongs to an engine process that is gone. Run tarragon ui again.\"}}").utf8());
		return;
	}
	const int64_t length = headers.has("content-length") ? headers["content-length"].to_int() : -1;
	if (length < 0 || length > MAX_LINE_BYTES) {
		_send_http(p_state, "411 Length Required", "text/plain", CharString());
		return;
	}
	if (size - body < length) {
		return; // More is on its way.
	}
	JSON json;
	if (json.parse(String::utf8((const char *)p_state.inbuf.ptr() + body, length)) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		_send_http(p_state, "400 Bad Request", "text/plain", CharString());
		return;
	}
	const Dictionary message = json.get_data();
	if (!message.has("id") || (String(message.get("method", "")) != "tools/call" && String(message.get("method", "")) != "tools/list")) {
		_send_http(p_state, "400 Bad Request", "text/plain", CharString());
		return;
	}
	p_state.authed = true;
	p_state.mcp = true;
	p_state.mcp_legacy = true; // Answers in the plain form.
	_handle_mcp(p_client, p_state, message, true);
}

void TarragonServer::_handle_mcp(uint64_t p_client, Client &p_state, const Dictionary &p_message, bool p_has_id) {
	const String method = p_message.get("method", "");
	const Variant id = _normalize_id(p_message.get("id", Variant()));
	const Dictionary params = _as_dictionary(p_message.get("params", Dictionary()));

	if (!p_has_id) {
		// A notification. Nothing is ever sent in answer to one.
		if (method == "notifications/cancelled") {
			const String key = _key(params.get("requestId", Variant()));
			if (p_state.tool_calls.has(key)) {
				p_state.cancelled.insert(key);
			}
		}
		return;
	}
	if (method.is_empty()) {
		return; // A response. This server sends no requests, so it expects none.
	}

	if (method == "initialize") {
		// A client of an earlier revision. The rest of this connection follows
		// that revision's rules.
		p_state.mcp_legacy = true;
		const String requested = params.get("protocolVersion", "");
		String version = MCP_LEGACY[0];
		for (const char *known : MCP_LEGACY) {
			if (requested == known) {
				version = requested;
			}
		}
		Dictionary result;
		result["protocolVersion"] = version;
		result["capabilities"] = _capabilities();
		result["serverInfo"] = server_info;
		result["instructions"] = instructions;
		_reply(p_client, id, result, EXIT_OK);
		return;
	}

	const bool modern = !p_state.mcp_legacy;
	if (modern) {
		const Dictionary meta = _as_dictionary(params.get("_meta", Dictionary()));
		if (!meta.has(META_VERSION) || !meta.has(META_CLIENT_CAPABILITIES)) {
			_reply_error(p_client, id, RPC_INVALID_PARAMS, vformat("Every request needs params._meta[\"%s\"] and params._meta[\"%s\"]. A client of an earlier revision opens with \"initialize\".", META_VERSION, META_CLIENT_CAPABILITIES), EXIT_USAGE);
			return;
		}
		const String requested = meta[META_VERSION];
		if (requested != MCP_MODERN) {
			Array supported;
			supported.push_back(MCP_MODERN);
			for (const char *known : MCP_LEGACY) {
				supported.push_back(known);
			}
			Dictionary data;
			data["supported"] = supported;
			data["requested"] = requested;
			_reply_error(p_client, id, RPC_UNSUPPORTED_PROTOCOL_VERSION, "Unsupported protocol version", EXIT_USAGE, data);
			return;
		}
	}

	if (method == "server/discover" && modern) {
		Array supported;
		supported.push_back(MCP_MODERN);
		for (const char *known : MCP_LEGACY) {
			supported.push_back(known);
		}
		Dictionary result;
		result["supportedVersions"] = supported;
		result["capabilities"] = _capabilities();
		result["instructions"] = instructions;
		result["ttlMs"] = MCP_LIST_TTL_MSEC;
		result["cacheScope"] = "public";
		_reply(p_client, id, _modern(result), EXIT_OK);
	} else if (method == "ping" && !modern) {
		_reply(p_client, id, Dictionary(), EXIT_OK);
	} else if (method == "tools/list") {
		Array list;
		for (const Tool &tool : tools) {
			list.push_back(_tool_to_dict(tool));
		}
		Dictionary result;
		result["tools"] = list;
		if (modern) {
			result["ttlMs"] = MCP_LIST_TTL_MSEC;
			result["cacheScope"] = "public";
			result = _modern(result);
		}
		_reply(p_client, id, result, EXIT_OK);
	} else if (!page.uri.is_empty() && (method == "resources/list" || method == "resources/templates/list" || method == "resources/read")) {
		Dictionary item;
		item["uri"] = page.uri;
		item["mimeType"] = "text/html;profile=mcp-app";
		Dictionary result;
		if (method == "resources/read") {
			const String uri = params.get("uri", "");
			if (uri != page.uri) {
				_reply_error(p_client, id, RPC_INVALID_PARAMS, vformat("Resource not found: %s", uri), EXIT_USAGE);
				return;
			}
			item["text"] = page.text;
			item["_meta"] = page.meta;
			Array contents;
			contents.push_back(item);
			result["contents"] = contents;
		} else {
			Array list;
			if (method == "resources/list") {
				item["name"] = page.name;
				item["description"] = page.description;
				list.push_back(item);
			}
			result[method == "resources/list" ? "resources" : "resourceTemplates"] = list;
		}
		if (modern) {
			result["ttlMs"] = MCP_LIST_TTL_MSEC;
			result["cacheScope"] = "public";
			result = _modern(result);
		}
		_reply(p_client, id, result, EXIT_OK);
	} else if (method == "tools/call") {
		const String name = params.get("name", "");
		const Tool *found = nullptr;
		for (const Tool &tool : tools) {
			if (tool.name == name) {
				found = &tool;
			}
		}
		if (!found) {
			_reply_error(p_client, id, RPC_INVALID_PARAMS, vformat("Unknown tool: %s", name), EXIT_USAGE);
			return;
		}
		const Variant arguments = params.get("arguments", Dictionary());
		if (arguments.get_type() != Variant::DICTIONARY && arguments.get_type() != Variant::NIL) {
			_reply_error(p_client, id, RPC_INVALID_PARAMS, "Invalid params for tools/call: 'arguments' must be an object", EXIT_USAGE);
			return;
		}

		p_state.tool_calls[_key(id)] = modern;
		if (found->method == "status" && OS::get_singleton()->get_ticks_msec() - last_main_poll_msec > MAIN_BUSY_MSEC) {
			_reply(p_client, id, _busy_status(), EXIT_OK);
			return;
		}
		Request request;
		request.client = p_client;
		request.id = id;
		request.method = found->method;
		request.params = _as_dictionary(arguments);
		request.mcp = true;
		queue.push_back(request);
	} else {
		_reply_error(p_client, id, RPC_METHOD_NOT_FOUND, vformat("Method not found: %s", method), EXIT_USAGE);
	}
}

void TarragonServer::_handle_line(uint64_t p_client, const String &p_line) {
	Client *client = clients.getptr(p_client);
	if (!client) {
		return;
	}

	JSON json;
	if (json.parse(p_line) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		_reply_error(p_client, Variant(), RPC_PARSE_ERROR, "Parse error: each line must be one JSON object.", EXIT_USAGE);
		return;
	}
	const Dictionary message = json.get_data();

	if (message.has("tarragon")) {
		Dictionary hello;
		hello["tarragon"] = 1;
		hello["ok"] = String(message.get("token", "")) == token;
		hello["client"] = p_client; // Names this client's commands in .godot/tarragon/ops-<pid>.log.
		client->authed = hello["ok"];
		client->mcp = bool(message.get("mcp", false));
		// Set when "tarragon mcp" reconnects on behalf of a client that has already
		// done the "initialize" handshake with an earlier owner.
		client->mcp_legacy = bool(message.get("legacy", false));
		if (!client->authed) {
			hello["error"] = "Bad token. Read it again from .godot/tarragon/endpoint.json.";
		}
		_send(p_client, hello);
		return;
	}

	const bool has_id = message.has("id") && message["id"].get_type() != Variant::NIL;
	if (!client->authed) {
		if (has_id) {
			_reply_error(p_client, message["id"], RPC_REFUSED, "Send the hello line with the token first.", EXIT_UNAVAILABLE);
		}
		return;
	}

	if (client->mcp) {
		_handle_mcp(p_client, *client, message, has_id);
		return;
	}

	Request request;
	request.client = p_client;
	request.id = _normalize_id(message.get("id", Variant()));
	request.method = message.get("method", "");
	request.params = _as_dictionary(message.get("params", Dictionary()));

	if (request.method == "status" && OS::get_singleton()->get_ticks_msec() - last_main_poll_msec > MAIN_BUSY_MSEC) {
		_reply(p_client, request.id, _busy_status(), EXIT_OK);
		return;
	}
	queue.push_back(request);
}

void TarragonServer::_poll_io() {
	if (server.is_null()) {
		return;
	}

	while (server->is_connection_available()) {
		Client client;
		client.peer = server->take_connection();
		if (client.peer.is_null()) {
			break;
		}
		client.peer->set_no_delay(true);
		clients.insert(next_client_id++, client);
	}

	Vector<uint64_t> closed;
	for (KeyValue<uint64_t, Client> &E : clients) {
		Client &client = E.value;
		client.peer->poll();
		if (client.peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) {
			closed.push_back(E.key);
			continue;
		}

		_flush(client);
		if (client.outbuf.size() > MAX_PENDING_OUTPUT_BYTES) {
			closed.push_back(E.key);
			continue;
		}

		bool broken = false;
		while (true) {
			const int available = client.peer->get_available_bytes();
			if (available <= 0) {
				break;
			}
			const int old_size = client.inbuf.size();
			if (old_size + available > MAX_LINE_BYTES) {
				broken = true;
				break;
			}
			client.inbuf.resize(old_size + available);
			int received = 0;
			if (client.peer->get_partial_data(client.inbuf.ptrw() + old_size, available, received) != OK) {
				broken = true;
				break;
			}
			client.inbuf.resize(old_size + received);
			if (received == 0) {
				break;
			}
		}
		if (broken) {
			closed.push_back(E.key);
			continue;
		}

		if (client.http && client.http_done) {
			if (client.outbuf.is_empty()) {
				client.peer->disconnect_from_host();
				closed.push_back(E.key);
			}
			continue;
		}
		if (!client.authed && !client.http && client.inbuf.size() >= 5) {
			const String start = String::utf8((const char *)client.inbuf.ptr(), 5);
			client.http = start.begins_with("GET /") || start == "POST " || start == "HEAD " || start == "OPTIO" || start.begins_with("PUT /");
		}
		if (client.http) {
			_handle_http(E.key, client);
			continue;
		}

		// Split off every complete line.
		int start = 0;
		for (int i = 0; i < client.inbuf.size(); i++) {
			if (client.inbuf[i] != '\n') {
				continue;
			}
			const String line = String::utf8((const char *)client.inbuf.ptr() + start, i - start).strip_edges();
			start = i + 1;
			if (!line.is_empty()) {
				_handle_line(E.key, line);
			}
		}
		if (start > 0) {
			client.inbuf = client.inbuf.slice(start);
		}
	}

	for (const uint64_t id : closed) {
		clients.erase(id);
	}

	// A status request can be queued a moment before the main thread starts a
	// long import. Answer it from here once the main thread counts as busy.
	if (!queue.is_empty() && OS::get_singleton()->get_ticks_msec() - last_main_poll_msec > MAIN_BUSY_MSEC) {
		for (int i = queue.size() - 1; i >= 0; i--) {
			if (queue[i].method == "status") {
				const Request request = queue[i];
				queue.remove_at(i);
				_reply(request.client, request.id, _busy_status(), EXIT_OK);
			}
		}
	}
}

void TarragonServer::_thread_func(void *p_self) {
	TarragonServer *self = static_cast<TarragonServer *>(p_self);
	while (!self->exit_thread.is_set()) {
		{
			MutexLock lock(self->mutex);
			self->_poll_io();
		}
		OS::get_singleton()->delay_usec(IO_INTERVAL_USEC);
	}
}

void TarragonServer::poll(Vector<Request> &r_requests) {
	MutexLock lock(mutex);
	last_main_poll_msec = OS::get_singleton()->get_ticks_msec();
	r_requests.append_array(queue);
	queue.clear();
}
