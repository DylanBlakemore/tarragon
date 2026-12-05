/**************************************************************************/
/*  neo_server.h                                                          */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/stream_peer_tcp.h"
#include "core/io/tcp_server.h"
#include "core/templates/hash_map.h"
#include "core/variant/dictionary.h"

// JSON-RPC 2.0 over loopback TCP, one JSON object per line.
//
// A connection starts with a hello line carrying the token from the endpoint
// file: {"neo":1,"token":"..."}. Every later line is a request. Each response
// envelope carries an extra "exit" member, the process exit code the client
// should use, so that a client needs no knowledge of individual methods.
class NeoServer {
public:
	struct Request {
		uint64_t client = 0;
		Variant id;
		String method;
		Dictionary params;
	};

	enum ExitCode {
		EXIT_OK = 0,
		EXIT_PROJECT_ERRORS = 1,
		EXIT_USAGE = 2,
		EXIT_UNAVAILABLE = 3,
		EXIT_TIMEOUT = 4,
	};

	// Application error codes, outside the range JSON-RPC reserves.
	enum RpcError {
		RPC_METHOD_NOT_FOUND = -32601,
		RPC_INVALID_PARAMS = -32602,
		RPC_TIMEOUT = -32001,
		RPC_REFUSED = -32002,
		RPC_NOT_FOUND = -32003,
	};

private:
	struct Client {
		Ref<StreamPeerTCP> peer;
		Vector<uint8_t> inbuf;
		bool authed = false;
	};

	Ref<TCPServer> server;
	String token;
	HashMap<uint64_t, Client> clients;
	uint64_t next_client_id = 1;

	void _send(uint64_t p_client, const Dictionary &p_message);
	void _handle_line(uint64_t p_client, const String &p_line, Vector<Request> &r_requests);

public:
	Error listen(const String &p_token);
	int get_port() const;
	int get_client_count() const { return clients.size(); }
	void stop();

	// Accepts connections, reads complete lines and appends the requests found.
	void poll(Vector<Request> &r_requests);

	void reply(uint64_t p_client, const Variant &p_id, const Variant &p_result, int p_exit_code = EXIT_OK);
	void reply_error(uint64_t p_client, const Variant &p_id, int p_code, const String &p_message, int p_exit_code);
};
