/**************************************************************************/
/*  neo_server.cpp                                                        */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "neo_server.h"

#include "core/io/json.h"

// A request line larger than this is a broken or hostile client.
static const int MAX_LINE_BYTES = 16 * 1024 * 1024;

Error NeoServer::listen(const String &p_token) {
	token = p_token;
	server.instantiate();
	// Port 0: the OS picks a free port, so any number of owners (one per project)
	// can run on one machine. Loopback only.
	return server->listen(0, IPAddress("127.0.0.1"));
}

int NeoServer::get_port() const {
	return server.is_valid() ? server->get_local_port() : 0;
}

void NeoServer::stop() {
	for (KeyValue<uint64_t, Client> &E : clients) {
		E.value.peer->disconnect_from_host();
	}
	clients.clear();
	if (server.is_valid()) {
		server->stop();
		server.unref();
	}
}

void NeoServer::_send(uint64_t p_client, const Dictionary &p_message) {
	Client *client = clients.getptr(p_client);
	if (!client) {
		return; // The client went away while its request was pending.
	}
	const CharString line = (JSON::stringify(p_message, "", false) + "\n").utf8();
	client->peer->put_data((const uint8_t *)line.get_data(), line.length());
}

void NeoServer::reply(uint64_t p_client, const Variant &p_id, const Variant &p_result, int p_exit_code) {
	Dictionary message;
	message["jsonrpc"] = "2.0";
	message["id"] = p_id;
	message["exit"] = p_exit_code;
	message["result"] = p_result;
	_send(p_client, message);
}

void NeoServer::reply_error(uint64_t p_client, const Variant &p_id, int p_code, const String &p_message, int p_exit_code) {
	Dictionary error;
	error["code"] = p_code;
	error["message"] = p_message;

	Dictionary message;
	message["jsonrpc"] = "2.0";
	message["id"] = p_id;
	message["exit"] = p_exit_code;
	message["error"] = error;
	_send(p_client, message);
}

void NeoServer::_handle_line(uint64_t p_client, const String &p_line, Vector<Request> &r_requests) {
	Client *client = clients.getptr(p_client);
	if (!client) {
		return;
	}

	JSON json;
	if (json.parse(p_line) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		reply_error(p_client, Variant(), -32700, "Parse error: each line must be one JSON object.", EXIT_USAGE);
		return;
	}
	const Dictionary message = json.get_data();

	if (message.has("neo")) {
		Dictionary hello;
		hello["neo"] = 1;
		hello["ok"] = String(message.get("token", "")) == token;
		client->authed = hello["ok"];
		if (!client->authed) {
			hello["error"] = "Bad token. Read it again from .godot/neo/endpoint.json.";
		}
		_send(p_client, hello);
		return;
	}

	if (!client->authed) {
		reply_error(p_client, message.get("id", Variant()), RPC_REFUSED, "Send the hello line with the token first.", EXIT_UNAVAILABLE);
		return;
	}

	Request request;
	request.client = p_client;
	request.id = message.get("id", Variant());
	request.method = message.get("method", "");
	const Variant params = message.get("params", Dictionary());
	if (params.get_type() == Variant::DICTIONARY) {
		request.params = params;
	}
	r_requests.push_back(request);
}

void NeoServer::poll(Vector<Request> &r_requests) {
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

		while (true) {
			const int available = client.peer->get_available_bytes();
			if (available <= 0) {
				break;
			}
			const int old_size = client.inbuf.size();
			if (old_size + available > MAX_LINE_BYTES) {
				closed.push_back(E.key);
				break;
			}
			client.inbuf.resize(old_size + available);
			int received = 0;
			if (client.peer->get_partial_data(client.inbuf.ptrw() + old_size, available, received) != OK) {
				closed.push_back(E.key);
				break;
			}
			client.inbuf.resize(old_size + received);
			if (received == 0) {
				break;
			}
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
				_handle_line(E.key, line, r_requests);
			}
		}
		if (start > 0) {
			client.inbuf = client.inbuf.slice(start);
		}
	}

	for (const uint64_t id : closed) {
		clients.erase(id);
	}
}
