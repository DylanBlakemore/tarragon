#!/usr/bin/env python
"""Shows the Tarragon page the way an MCP client does, to look at it without one.

    python modules/tarragon/tests/page_host.py <project folder> [--port 8765] [--arguments JSON]

It joins the project through "tarragon mcp", reads the page as an MCP resource and puts
it in a sandboxed frame of a small page of its own, which plays the client's part
of MCP Apps: ui/initialize, the tool's arguments, and tools/call passed on. The
frame gets the content policy a client applies, so anything the page loads from
elsewhere fails here as well.
"""

import argparse
import json
import os
import sys
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine  # noqa: E402
from mcp_test import Client  # noqa: E402

POLICY = "default-src 'none'; script-src 'self' 'unsafe-inline'; style-src 'self' 'unsafe-inline'; img-src 'self' data:; media-src 'self' data:; connect-src 'none'"

HOST = """<!DOCTYPE html>
<html><head><meta charset="utf-8"><title>A client</title>
<style>body { font: 14px sans-serif; margin: 12px; } iframe { width: 100%; border: 1px solid #999; border-radius: 8px; display: block; }</style></head>
<body><p id="log">Waiting for the page...</p><iframe id="page" sandbox="allow-scripts" height="300"></iframe>
<script>
const frame = document.getElementById("page");
const said = [];
window.said = said;
const note = (text) => { said.push(text); document.getElementById("log").textContent = said.slice(-3).join(" | "); };
const send = (message) => frame.contentWindow.postMessage(Object.assign({ jsonrpc: "2.0" }, message), "*");
const context = { theme: "dark", displayMode: "inline", availableDisplayModes: ["inline", "fullscreen"], styles: { variables: { "--color-background-primary": "#262624", "--color-text-primary": "#f5f4ed" } } };
window.addEventListener("message", async (event) => {
	if (event.source !== frame.contentWindow) return;
	const { id, method, params } = event.data;
	if (method === "ui/initialize") {
		note("initialize " + params.protocolVersion);
		send({ id, result: { protocolVersion: "2026-01-26", hostInfo: { name: "page_host", version: "1" }, hostCapabilities: { serverTools: {}, updateModelContext: { text: {} } }, hostContext: context } });
	} else if (method === "ui/notifications/initialized") {
		note("initialized");
		send({ method: "ui/notifications/tool-input", params: { arguments: ARGUMENTS } });
	} else if (method === "tools/call") {
		const answer = await (await fetch("/call", { method: "POST", body: JSON.stringify(params) })).json();
		if (TEXT_ONLY && answer.result) delete answer.result.structuredContent;
		send(Object.assign({ id }, answer.error ? { error: answer.error } : { result: answer.result }));
	} else if (method === "ui/notifications/size-changed") {
		frame.height = params.height;
	} else if (method === "ui/request-display-mode") {
		note("display mode " + params.mode);
		send({ id, result: { mode: params.mode } });
	} else if (method === "ui/update-model-context") {
		note("the model hears: " + params.content[0].text);
		send({ id, result: {} });
	} else if (id !== undefined) {
		send({ id, error: { code: -32601, message: "Method not found" } });
	}
});
fetch("/page").then((answer) => answer.text()).then((text) => { frame.srcdoc = text; });
</script></body></html>
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("project")
    parser.add_argument("--port", type=int, default=8765)
    parser.add_argument("--arguments", default="{}", help="what the model called tarragon_ui with")
    parser.add_argument("--text-only", action="store_true", help="drop structuredContent, as some clients do")
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    args = parser.parse_args()
    client = Client(args.tarragon, args.engine, os.path.abspath(args.project), modern=True)
    lock = threading.Lock()
    page = client.request("resources/read", {"uri": "ui://tarragon/page.html"})["result"]["contents"][0]["text"]
    host = HOST.replace("ARGUMENTS", json.dumps(json.loads(args.arguments))).replace("TEXT_ONLY", "true" if args.text_only else "false")

    class Handler(BaseHTTPRequestHandler):
        def answer(self, body, kind):
            data = body.encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            if self.path == "/page":
                self.answer(page.replace("<head>", '<head><meta http-equiv="Content-Security-Policy" content="%s">' % POLICY, 1), "text/plain; charset=utf-8")
            else:
                self.answer(host, "text/html; charset=utf-8")

        def do_POST(self):
            call = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            with lock:
                request = client.start("tools/call", call)
            self.answer(json.dumps(client.wait(request)), "application/json")

        def log_message(self, *_):
            pass

    print("http://127.0.0.1:%d/" % args.port, flush=True)
    try:
        ThreadingHTTPServer(("127.0.0.1", args.port), Handler).serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        client.close()


if __name__ == "__main__":
    main()
