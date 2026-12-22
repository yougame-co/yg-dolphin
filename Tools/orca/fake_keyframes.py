#!/usr/bin/env python3
# Copyright 2026 YouGame
# SPDX-License-Identifier: GPL-2.0-or-later
#
# A stand-in for YouGame's keyframe endpoint (ORCA.md, "Keyframe store"), for the OrcaKeyframe
# tests: python3 Tools/orca/fake_keyframes.py <port>, then
# ORCA_TEST_KEYFRAME_SERVER=http://127.0.0.1:<port> ./Binaries/Tests/tests --gtest_filter='OrcaKeyframe*'
#
#   PUT    /api/orca/keyframes/<room>/<id>   Authorization: Ticket good; X-Orca-Frame, X-Orca-Hash;
#                                            409 {"code": "exists"} for an id already there
#   GET    /api/orca/keyframes/<room>/<id>   404 {"code": "gone"} when absent
#   DELETE /api/orca/keyframes/<room>/<id>
# Ticket "guest" gets 403 {"code": "signed_out"}, "edge" a 403 page with no code (the edge's), any
# other 401 {"code": "ticket"}. Room "flaky" answers 503 to every other request.
import json
import socket
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

store = {}
flaky = {"n": 0}
traces = {}


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, status, body=b"", content_type="application/json"):
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def parts(self):
        p = self.path.strip("/").split("/")
        return p

    def check(self):
        p = self.parts()
        if self.command != "DELETE" and p[3].startswith("trace-"):
            traces.setdefault(p[3], []).append(self.command)
        auth = self.headers.get("Authorization")
        if auth == "Ticket busy":
            self.reply(503, b'{"code":"unavailable"}')
            return False
        if auth == "Ticket lost":
            self.send_response(401)
            self.send_header("Content-Length", "50")
            self.end_headers()
            self.wfile.write(b'{"code":"ticket"}')  # Truncated response, even if JSON parses.
            return False
        if auth == "Ticket bare":
            self.reply(401, b"<html>Unauthorized</html>", "text/html")
            return False
        if len(p) >= 5 and p[3] == "flaky":
            flaky["n"] += 1
            if flaky["n"] % 2 == 1:
                self.reply(503, b'{"error":"busy"}')
                return False
        if self.headers.get("Authorization") == "Ticket guest":
            self.reply(403, b'{"error":"Sign in to share a game.","code":"signed_out"}')
            return False
        if self.headers.get("Authorization") == "Ticket edge":
            self.reply(403, b"<html>Access denied</html>", "text/html")
            return False
        if auth == "Ticket once" and (self.command == "DELETE" or "body" not in traces.get(p[3], [])):
            return True
        if auth in ("Ticket put-stale", "Ticket slow-stale", "Ticket reject-expect"):
            if self.command == "GET":
                return True
            if auth == "Ticket slow-stale":
                # Wait past curl's default one second. Any early body byte fails the trace.
                self.connection.settimeout(1.25)
                try:
                    if self.rfile.peek(1):
                        traces[p[3]].append("early-body")
                except socket.timeout:
                    pass
            if auth == "Ticket reject-expect":
                self.reply(417)
                return False
        if auth not in ("Ticket good", "Ticket renewed"):
            self.reply(401, b'{"error":"Bad or expired ticket","code":"ticket"}')
            return False
        return True

    def body(self):
        n = int(self.headers.get("Content-Length", "0"))
        return self.rfile.read(n)

    def do_PUT(self):
        p = self.parts()
        expect = self.headers.get("Expect", "").lower() == "100-continue"
        # Drain eager replay uploads before replying so Windows won't reset the socket.
        data = None if expect else self.body()
        if not expect and p[4].startswith("state-") and p[3].startswith("trace-"):
            traces.setdefault(p[3], []).append("early-body")
        if not self.check():
            return
        if p[4].startswith("state-"):
            if not expect:
                return self.reply(417)
            if p[3] == "refuse-size":
                return self.reply(413, b'{"code":"too_large"}')
            if p[3] == "refuse-id":
                return self.reply(404, b'{"code":"bad_id"}')
            if p[3] == "refuse-auth":
                return self.reply(401, b'{}')
        if expect:
            self.wfile.write(b"HTTP/1.1 100 Continue\r\n\r\n")
            data = self.body()
        if p[3].startswith("trace-"):
            traces[p[3]].append("body")
        frame, digest = self.headers.get("X-Orca-Frame"), self.headers.get("X-Orca-Hash", "")
        if not frame or len(digest) != 16 or not p[4].endswith("-" + digest[:8]):
            return self.reply(400, b'{"error":"bad keyframe headers","code":"bad_request"}')
        if (p[3], p[4]) in store:
            return self.reply(409, b'{"error":"That keyframe is already stored","code":"exists"}')
        store[(p[3], p[4])] = data
        self.reply(200, json.dumps({"id": p[4], "size": len(data)}).encode())

    def do_GET(self):
        if self.path.startswith("/trace/"):
            return self.reply(200, " ".join(traces.pop(self.parts()[1], [])).encode(), "text/plain")
        if not self.check():
            return
        p = self.parts()
        if p[3] == "legacy" and p[4].startswith("state-"):
            # Only GET refuses, so an accidental PUT would succeed and fail the test.
            return self.reply(404, b'{"code":"bad_id"}')
        data = store.get((p[3], p[4]))
        if data is None:
            return self.reply(404, b'{"error":"That keyframe is gone","code":"gone"}')
        self.reply(200, data, "application/octet-stream")

    def do_DELETE(self):
        if not self.check():
            return
        p = self.parts()
        existed = store.pop((p[3], p[4]), None) is not None
        self.reply(200 if existed else 404, b"{}")


ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler).serve_forever()
