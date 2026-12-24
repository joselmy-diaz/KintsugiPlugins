# Servidor de prueba en 127.0.0.1, en un puerto libre que escribe en argv[1].
import gzip, os, sys, threading, time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass
    def answer(self, status, body=b"", headers=()):
        self.send_response(status)
        for k, v in headers: self.send_header(k, v)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if self.command != "HEAD": self.wfile.write(body)
    def any(self):
        body = self.rfile.read(int(self.headers.get("Content-Length") or 0))
        path = self.path.split("?")[0]
        if path == "/hello": self.answer(200, "¡hola!".encode(), [("X-Test", "one"), ("X-Test", "two"), ("Set-Cookie", "a=1, x"), ("Set-Cookie", "b=2")])
        elif path == "/echo": self.answer(200, (self.command + "|" + self.path + "|" + (self.headers.get("X-Mine") or "") + "|" + (self.headers.get("Content-Type") or "") + "|").encode() + body)
        elif path == "/missing": self.answer(404, b"nothing here")
        elif path == "/go": self.answer(302, b"", [("Location", "/hello"), ("X-First", "yes")])
        elif path == "/loop": self.answer(302, b"", [("Location", "/loop")])
        elif path == "/file": self.answer(302, b"", [("Location", "file:///etc/passwd")])
        elif path == "/gzip": self.answer(200, gzip.compress(b"small " * 100), [("Content-Encoding", "gzip")])
        elif path == "/zeros": self.answer(200, b"a\0b")
        elif path == "/big": self.answer(200, b"x" * 300000)
        elif path == "/empty": self.answer(204)
        elif path == "/slow":
            time.sleep(0.4); self.answer(200, b"slow")
        elif path == "/stuck":
            time.sleep(8); self.close_connection = True
        elif path == "/cut":
            self.send_response(200); self.send_header("Content-Length", "1000"); self.end_headers()
            self.wfile.write(b"half"); self.close_connection = True
    do_GET = do_POST = do_PUT = do_DELETE = do_HEAD = do_PATCH = any

server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
server.daemon_threads = True
with open(sys.argv[1] + ".tmp", "w") as f: f.write(str(server.server_address[1]))
os.rename(sys.argv[1] + ".tmp", sys.argv[1])
server.serve_forever()
