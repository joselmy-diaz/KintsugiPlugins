# http.serve contra clientes de verdad y contra otros mal hechos (serve.pz).
# uso: serve.py <kintsugictl> <carpeta con los .pz>
import atexit, json, os, re, signal, socket, struct, subprocess, sys, threading, time

CTL, DIR = sys.argv[1], sys.argv[2]
SLOW = "--slow" in sys.argv    # también los plazos de 10 y 30 s
failed = 0

def check(name, ok, detail=""):
    global failed
    if not ok: failed += 1
    print(("ok   " if ok else "FAIL ") + name + ("" if ok else "  " + repr(detail)[:600]), flush=True)

class Program:
    def __init__(self, name="serve.pz", *args):
        self.lines = []
        self.p = subprocess.Popen([CTL, os.path.join(DIR, name), *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        atexit.register(lambda: self.p.poll() is None and self.p.kill())   # si la prueba acaba antes
        self.port = None
        threading.Thread(target=self.read, daemon=True).start()
        until = time.time() + 20
        while self.port is None and self.p.poll() is None and time.time() < until: time.sleep(0.01)
    def read(self):
        for line in self.p.stdout:
            line = line.decode(errors="replace").rstrip()
            self.lines.append(line)
            m = re.match(r"PORT (\d+) 127.0.0.1", line)
            if m: self.port = int(m.group(1))
    def said(self, text, seconds=3):
        until = time.time() + seconds
        while time.time() < until:
            if any(text in l for l in self.lines): return True
            time.sleep(0.02)
        return False
    def end(self, seconds=8):
        begin = time.time()
        try: code = self.p.wait(seconds)
        except subprocess.TimeoutExpired:
            self.p.kill(); return ("stuck", seconds)
        time.sleep(0.05)
        return (code, time.time() - begin)
    def cpu(self):
        f = open("/proc/%d/stat" % self.p.pid).read().rsplit(")", 1)[1].split()
        return (int(f[11]) + int(f[12])) / os.sysconf("SC_CLK_TCK")
    def switches(self):
        n = 0
        for t in os.listdir("/proc/%d/task" % self.p.pid):
            for l in open("/proc/%d/task/%s/status" % (self.p.pid, t)):
                if "ctxt_switches" in l: n += int(l.split()[1])
        return n

def connect(p, timeout=15):
    s = socket.create_connection(("127.0.0.1", p.port), timeout)
    return s

def answer(s):
    data = b""
    try:
        while True:
            part = s.recv(65536)
            if not part: break
            data += part
    except (ConnectionResetError, socket.timeout) as e: data += b"" if data else ("<%s>" % type(e).__name__).encode()
    s.close()
    return data

def raw(p, data):
    s = connect(p)
    s.sendall(data)
    return answer(s)

def get(p, path, method="GET", headers=(), body=None):
    lines = ["%s %s HTTP/1.1" % (method, path), "Host: x"] + list(headers)
    if body is not None: lines.append("Content-Length: %d" % len(body))
    data = raw(p, ("\r\n".join(lines) + "\r\n\r\n").encode() + (body or b""))
    head, _, rest = data.partition(b"\r\n\r\n")
    head = head.decode("latin1").split("\r\n")
    status = int(head[0].split()[1]) if head[0].startswith("HTTP/1.1 ") else 0
    return status, [tuple(h.split(": ", 1)) for h in head[1:]], rest

def one(headers, name): return next((v for k, v in headers if k.lower() == name.lower()), None)

FILES = os.path.join(DIR, "files")
os.makedirs(FILES + "/.hidden"); os.makedirs(FILES + "/sub")
PNG = b"\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0" + bytes(range(256)) * 9000
def put(name, data):
    with open(os.path.join(FILES, name), "wb") as f: f.write(data)
put("a.png", PNG); put("page.html", b"<p>"); put("zero.txt", b""); put(".env", b"SECRET"); put(".hidden/x.txt", b"SECRET"); put("sub/ok.JS", b"1;")
with open(DIR + "/secret.txt", "w") as f: f.write("SECRET")
os.symlink("../secret.txt", FILES + "/link.txt"); os.symlink("..", FILES + "/up"); os.symlink(".env", FILES + "/env.txt")
os.symlink("a.png", FILES + "/inside.png"); os.symlink("a.png", FILES + "/.link.png")
os.mkfifo(FILES + "/pipe")
os.mkdir(DIR + "/files2")
with open(DIR + "/files2/x.txt", "w") as f: f.write("SECRET")

p = Program()
check("starts and says its port", p.port, p.lines)
if not p.port: sys.exit(1)

# --- Peticiones y respuestas
s, h, b = get(p, "/hello")
check("respond", (s, b, one(h, "content-type"), one(h, "connection"), one(h, "content-length")) == (200, "¡hola!".encode(), "text/plain; charset=utf-8", "close", "7"), (s, h, b))
s, h, b = get(p, "/echo%3F%20%C3%B1/..?a=%20&b=1?", headers=["X-One: 1", "x-one:  2 ", "Cookie: k=v; j=w"])
check("a path that is not /echo", s == 404, s)
s, h, b = get(p, "/%65cho?a=%20&b=1?", headers=["X-One: 1", "x-one:  2 ", "Cookie: k=v; j=w"])
r = json.loads(b)
check("the request", (r["method"], r["path"], r["query"], r["address"], r["length"], r["headers"]) ==
      ("GET", "/echo", "a=%20&b=1?", "127.0.0.1", None, {"host": "x", "x-one": "1, 2", "cookie": "k=v; j=w"}) and r["id"] > 0, r)
s, h, b = get(p, "/echo", "POST", body=b"abc")
check("length without reading the body", json.loads(b)["length"] == 3 and json.loads(b)["method"] == "POST", b)
s, h, b = get(p, "/hello", "HEAD")
check("HEAD: the headers without the body", (s, one(h, "content-length"), b) == (200, "7", b""), (s, h, b))
s, h, b = get(p, "/cookies")
check("repeated headers", s == 302 and [v for k, v in h if k == "Set-Cookie"] == ["a=1", "b=2"] and one(h, "X-N") == "7" and one(h, "X-No") is None, h)
s, h, b = get(p, "/empty")
check("204 has no body", (s, one(h, "content-length"), b) == (204, None, b""), (s, h, b))
s, h, b = get(p, "/again")
check("only one answer", b == b"one" and p.said("AGAIN true false"), (b, p.lines[-3:]))
s, h, b = get(p, "/split?a%0D%0AX-Evil:%201")
check("a line break in a header is refused", s == 500 and one(h, "X-Evil") is None and p.said("SPLIT true"), (s, h))
s, h, b = get(p, "/own")
check("Content-Length is not of the script", s == 500 and p.said("OWN true"), (s, h))
for path in ("/fails", "/fails-later", "/silent"):
    s, h, b = get(p, path)
    check("500 at " + path, s == 500 and b"purpose" not in b, (s, b))
check("the errors are said", p.said("on purpose, later"), p.lines[-5:])
s, h, b = get(p, "/serve")
check("one server at a time", s == 200 and p.said("NESTED true"), s)
s, h, b = get(p, "/big")
check("a large answer", len(b) == 8 << 20, len(b))

# Respuestas abiertas
c = connect(p); c.sendall(b"GET /open HTTP/1.1\r\nHost: x\r\n\r\n"); begin = time.time(); got = b""
while b"one," not in got and time.time() - begin < 5: got += c.recv(4096)
check("the first part does not wait for the rest", b" 201 " in got and b"text/event-stream" in got and b"Content-Length" not in got and b"two" not in got, got)
got += answer(c)
check("an open answer", got.endswith(b"\r\n\r\none,two"), got)
check("opened once and closed once", p.said("OPEN true false false true") and p.said("CLOSE true true false false"), p.lines[-3:])
check("HEAD of an open answer", get(p, "/open-end", "HEAD")[::2] == (200, b""))
check("it closes when the handler ends", len(get(p, "/open-end")[2]) == 8 << 20)
check("and when it fails", get(p, "/open-fails")[2] == b"some")
c = connect(p); c.sendall(b"GET /open-left HTTP/1.1\r\nHost: x\r\n\r\n"); c.recv(4096); c.close()
check("send says that the client left", p.said("LEFT true", 8), p.lines[-3:])
c = connect(p); c.sendall(b"GET /open-full HTTP/1.1\r\nHost: x\r\n\r\n")
check("a client that does not read", p.said("FULL true ", 8) and [x for x in p.lines if x.startswith("FULL")][0].endswith("false"), p.lines[-3:]); c.close()
check("open and send: badly written", get(p, "/open-bad")[0] == 200 and p.said("BAD true true true false false"), p.lines[-3:])

# --- Cuerpos
s, h, b = get(p, "/body", "POST", body=PNG)
check("a body with zero bytes", s == 200 and b == PNG, (s, len(b)))
check("an empty body", get(p, "/body", "POST", body=b"")[::2] == (200, b""))
check("411 without Content-Length", get(p, "/body", "POST")[0] == 411)
check("null means answered", p.said("NOBODY false"), p.lines[-3:])
s, h, b = get(p, "/length", "POST", body=b"x" * 5000000)
check("a body of max_body", (s, b) == (200, b"5000000"), (s, b))
s, h, b = get(p, "/length", "POST", body=b"x" * 5000001)
check("413 over max_body", s == 413, (s, b))
s, h, b = get(p, "/length", "POST", ["Content-Length: 999999999999999999"])
check("413 for a huge length", s == 413, s)
check("a body is read once", get(p, "/twice", "POST", body=b"x")[0] == 200 and p.said("TWICE true"))
c = connect(p); c.sendall(b"POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 6\r\n\r\nab"); time.sleep(0.1); c.sendall(b"cd"); time.sleep(0.1); c.sendall(b"ef")
check("a body in pieces", answer(c).endswith(b"\r\n\r\nabcdef"))
c = connect(p); c.sendall(b"POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 6\r\nExpect: 100-continue\r\n\r\n")
got = c.recv(100); c.sendall(b"abcdef")
check("100-continue", got == b"HTTP/1.1 100 Continue\r\n\r\n" and answer(c).endswith(b"abcdef"), got)
c = connect(p); c.sendall(b"POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 6\r\n\r\nab"); c.shutdown(socket.SHUT_WR)
check("400 if the body is cut", b" 400 " in answer(c))
check("400 with more body than it said", b" 400 " in raw(p, b"POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\n\r\nxGET / HTTP/1.1\r\n\r\n"))
c = connect(p); begin = time.time(); c.sendall(b"POST /early HTTP/1.1\r\nHost: x\r\nContent-Length: 600\r\n\r\nab")
check("answering without waiting for the body", b" 403 " in answer(c) and time.time() - begin < 3, time.time() - begin)

# --- Cabeceras mal hechas y contrabando
BAD = {
    "two Content-Length": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\nx",
    "Content-Length: +1": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: +1\r\n\r\nx",
    "Content-Length: 1, 1": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 1, 1\r\n\r\nx",
    "Content-Length: -1": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: -1\r\n\r\n",
    "Content-Length: 0x1": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 0x1\r\n\r\nx",
    "Content-Length empty": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length:\r\n\r\n",
    "Content-Length too long": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 18446744073709551617\r\n\r\nx",
    "Transfer-Encoding": "POST /echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
    "Transfer-Encoding and length": "POST /echo HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\ntransfer-ENCODING: identity\r\n\r\n0\r\n\r\n",
    "space before the colon": "GET /echo HTTP/1.1\r\nHost: x\r\nContent-Length : 1\r\n\r\nx",
    "a folded line": "GET /echo HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n b\r\n\r\n",
    "a lone line feed": "GET /echo HTTP/1.1\r\nHost: x\r\nX-A: 1\nX-B: 2\r\n\r\n",
    "a lone return": "GET /echo HTTP/1.1\r\nHost: x\r\nX-A: 1\rX-B: 2\r\n\r\n",
    "a zero byte": "GET /echo HTTP/1.1\r\nHost: x\r\nX-A: 1\0\r\n\r\n",
    "a line without colon": "GET /echo HTTP/1.1\r\nHost x\r\n\r\n",
    "no version": "GET /echo\r\nHost: x\r\n\r\n",
    "HTTP/2.0": "GET /echo HTTP/2.0\r\nHost: x\r\n\r\n",
    "an absolute target": "GET http://x/echo HTTP/1.1\r\nHost: x\r\n\r\n",
    "two spaces": "GET  /echo HTTP/1.1\r\nHost: x\r\n\r\n",
    "a badly written %": "GET /echo%zz HTTP/1.1\r\nHost: x\r\n\r\n",
    "a % at the end": "GET /echo% HTTP/1.1\r\nHost: x\r\n\r\n",
    "%00": "GET /a.png%00.txt HTTP/1.1\r\nHost: x\r\n\r\n",
    "bytes over 127 in the target": "GET /\xf1 HTTP/1.1\r\nHost: x\r\n\r\n",
    "not HTTP": "\x16\x03\x01\r\n\r\n",
    "only the end": "\r\n\r\n",
}
for name in ("Host", "Origin", "Cookie", "Authorization", "Content-Type"):
    BAD["two " + name] = "GET /echo HTTP/1.1\r\n%s: a\r\n%s: a\r\n\r\n" % (name, name.lower())
for name, text in BAD.items():
    a = raw(p, text.encode("latin1"))
    check("400: " + name, a.startswith(b"HTTP/1.1 400 ") and a.count(b"HTTP/1.1") == 1, a)
a = raw(p, b"GET /hello HTTP/1.1\r\nHost: x\r\nX: " + b"y" * 20000 + b"\r\n\r\n")
check("431 over max_head", b" 431 " in a, a[:80])
check("the headers byte by byte", (lambda c: ([c.sendall(bytes([x])) for x in b"GET /hello HTTP/1.0\r\nHost: x\r\n\r\n"], answer(c))[1])(connect(p)).startswith(b"HTTP/1.1 200"))

# --- Archivos
s, h, b = get(p, "/a.png")
tag = one(h, "etag")
check("a PNG as it is", (s, one(h, "content-type"), b) == (200, "image/png", PNG) and tag, (s, h, len(b)))
s, h, b = get(p, "/a.png", "HEAD")
check("HEAD of a file", (s, one(h, "content-length"), one(h, "etag"), b) == (200, str(len(PNG)), tag, b""), (s, h, len(b)))
for value in (tag, 'W/' + tag, '"x", ' + tag, "*"):
    s, h, b = get(p, "/a.png", headers=["If-None-Match: " + value])
    check("304 with " + value[:12], (s, b, one(h, "etag"), one(h, "content-length")) == (304, b"", tag, None), (s, h, len(b)))
check("200 with another version", get(p, "/a.png", headers=['If-None-Match: "x"'])[0] == 200)
s, h, b = get(p, "/custom", headers=["If-None-Match: " + tag])
check("status and headers of a file", (s, one(h, "content-type"), one(h, "cache-control"), b) == (404, "text/x", "no-store", PNG) and len([1 for k, _ in h if k.lower() == "content-type"]) == 1, (s, h))
check("an empty file", get(p, "/zero.txt")[::2] == (200, b""))
check("the type by its extension", one(get(p, "/sub/ok.JS")[1], "content-type") == "text/javascript; charset=utf-8")
check("a link that stays inside", get(p, "/inside.png")[2] == PNG)
for path in ("/../secret.txt", "/%2e%2e/secret.txt", "/%2e%2e%2fsecret.txt", "/sub/../../secret.txt", "/up/secret.txt", "/link.txt", "/env.txt",
             "/.env", "/%2eenv", "/.hidden/x.txt", "/sub/../.env", "/.link.png", "/./a.png", "/../files2/x.txt", "2/x.txt", "/nothing", "/sub", "/", "//", "/pipe", "/zero.txt/", "/" + "a/" * 3000):
    if not path.startswith("/"): path = "/../files" + path
    s, h, b = get(p, path)
    check("404: " + path[:40], s == 404 and b == b"missing", (s, b[:40]))
check("a pipe does not stop the server", get(p, "/fifo")[2] == b"false")
check("send_file outside root is false", get(p, "/out")[2] == b"false")
check("without root, any file", get(p, "/free")[2] == b"SECRET")

# --- Las cabeceras de siempre (http.serve({headers}))
CSP = "frame-ancestors 'none'"
def usual(name, status, h):
    csp = [v for k, v in h if k.lower() == "content-security-policy"]
    check("the usual headers: " + name, csp == [CSP] and one(h, "x-content-type-options") == "nosniff" and [v for k, v in h if k == "X-Many"] == ["1", "2"], (status, h))
def parsed(data):
    head = data.partition(b"\r\n\r\n")[0].decode("latin1").split("\r\n")
    return int(head[0].split()[1]), [tuple(x.split(": ", 1)) for x in head[1:]]
for path, status in (("/hello", 200), ("/a.png", 200), ("/nothing", 404), ("/fails", 500), ("/empty", 204), ("/%zz", 400)):
    s, h, b = get(p, path); usual("%s %d" % (path, status), s, h); check("  its status", s == status, s)
s, h, b = get(p, "/a.png", headers=["If-None-Match: " + tag]); usual("304", s, h)
s, h, b = get(p, "/body", "POST"); usual("411", s, h); check("  not to be stored", one(h, "cache-control") == "no-store", h)
s, h, b = get(p, "/body", "POST", body=b"x" * 5000001); usual("413", s, h)
s, h = parsed(raw(p, b"GET / HTTP/1.1\r\nX: " + b"y" * 20000 + b"\r\n\r\n")); usual("431", s, h)
for path in ("/mine", "/mine-file"):
    s, h, b = get(p, path)
    check("the ones of an answer win: " + path, [v for k, v in h if k.lower() == "content-security-policy"] == ["sandbox"] and one(h, "x-content-type-options") == "nosniff", h)
check("also over a repeated one", [v for k, v in get(p, "/mine")[1] if k.lower() == "x-many"] == ["3"])

# --- A la vez
def together(paths):
    out = [None] * len(paths); at = [0] * len(paths)
    def ask(i):
        try: out[i] = get(p, paths[i])
        except Exception as e: out[i] = (0, [], repr(e))
        at[i] = time.time() - begin
    begin = time.time()
    ts = [threading.Thread(target=ask, args=(i,)) for i in range(len(paths))]
    for t in ts: t.start()
    for t in ts: t.join()
    return out, at
out, at = together(["/wait"] + ["/hello"] * 20)
check("await in a handler does not delay the others", out[0][2] == b"waited" and at[0] >= 1 and max(at[1:]) < 0.8 and all(o[0] == 200 for o in out), at)
out, at = together(["/wait"] * 200)
check("200 at once that wait", all(o[0] == 200 and o[2] == b"waited" for o in out) and max(at) < 6, (max(at), [o for o in out if o[0] != 200][:3]))
out, at = together(["/hello", "/a.png", "/short", "/nothing"] * 50)
check("200 at once of all kinds", [o[0] for o in out] == [200, 200, 200, 404] * 50 and all(o[2] == PNG for o in out[1::4]), max(at))
out, at = together(["/hello"] * 700)
check("more than the 512 connections it takes", all(o[0] == 200 for o in out), [o for o in out if o[0] != 200][:3])

out, at = together(["/fetch"] * 60)
check("a handler that asks its own server", all(o[2] == "¡hola!".encode() for o in out), max(at))

# --- Clientes que molestan
idle = [connect(p) for _ in range(50)]
half = [connect(p) for _ in range(50)]
for c in half: c.sendall(b"GET /hel")
begin = time.time()
check("clients that say nothing do not stop the others", get(p, "/hello")[0] == 200 and time.time() - begin < 1)
for c in idle + half: c.close()
for i in range(30):    # cerrar de golpe (RST) en medio de una respuesta grande
    c = connect(p); c.sendall(b"GET /%s HTTP/1.1\r\nHost: x\r\n\r\n" % (b"big" if i % 2 else b"a.png")); c.recv(10)
    c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); c.close()
c = connect(p); c.sendall(b"GET /gone HTTP/1.1\r\nHost: x\r\n\r\n"); time.sleep(0.1)
c.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0)); c.close()
check("respond is false if the client left", p.said("GONE false"), p.lines[-3:])
c = connect(p); c.sendall(b"GET /short HTTP/1.1\r\nHost: x\r\n\r\n"); c.shutdown(socket.SHUT_WR)
check("a client that closed its half reads the answer", answer(c).endswith(b"short"))
check("and it goes on", get(p, "/hello")[0] == 200)

if SLOW:
    c = connect(p, 20); c.sendall(b"GET /hello HTTP/1.1\r\n"); begin = time.time(); a = answer(c); took = time.time() - begin
    check("408 after 10 s of headers", b" 408 " in a and 9.5 < took < 12, (a, took)); usual("408", *parsed(a))
    c = connect(p, 20); begin = time.time(); a = answer(c); took = time.time() - begin
    check("a client that asked for nothing is closed after 10 s", a == b"" and 9.5 < took < 12, (a, took))
    c = connect(p, 40); c.sendall(b"POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 1000\r\n\r\n"); begin = time.time()
    def drip():
        try:
            for _ in range(60): c.sendall(b"x"); time.sleep(0.9)
        except OSError: pass
    threading.Thread(target=drip, daemon=True).start(); a = c.recv(1000); took = time.time() - begin
    check("400 after 30 s of body", b" 400 " in a and 29 < took < 33, (a, took))

# --- En reposo (TSan tiene un hilo suyo que despierta 10 veces por segundo)
time.sleep(1.5)
cpu, sw = p.cpu(), p.switches(); time.sleep(2)
check("it sleeps when nothing happens", p.cpu() - cpu <= 0.02 and p.switches() - sw < 40, (p.cpu() - cpu, p.switches() - sw))

# --- Terminar con peticiones a medias
def busy(p):
    cs = []
    for text in (b"GET /forever HTTP/1.1\r\nHost: x\r\n\r\n", b"POST /body HTTP/1.1\r\nHost: x\r\nContent-Length: 9\r\n\r\nab", b"GET /he", b"", b"GET /big HTTP/1.1\r\nHost: x\r\n\r\n"):
        c = connect(p); c.sendall(text); cs.append(c)
    time.sleep(0.4)
    return cs
cs = busy(p)
a = get(p, "/stop")
code, took = p.end()
check("http.stop: the answer arrives and serve returns", a[2] == b"bye" and code == 1 and "RETURNED true" in p.lines and took < 5, (a, code, took, p.lines[-4:]))
a = answer(cs[0])
check("what was waiting gets a 503", b" 503 " in a, a); usual("503", *parsed(a))
check("no sanitizer complaints", not any("Sanitizer" in l or "runtime error" in l for l in p.lines), [l for l in p.lines if "anitizer" in l])
for number in (signal.SIGINT, signal.SIGTERM, signal.SIGHUP):
    q = Program()
    cs = busy(q)
    q.p.send_signal(number)
    code, took = q.end()
    check("%s: serve returns and the program goes on" % signal.Signals(number).name, code == 0 and "RETURNED true" in q.lines and took < 5, (code, took, q.lines[-4:]))
    check("  without complaints", not any("Sanitizer" in l for l in q.lines), q.lines[-30:])
q = Program(); a = get(q, "/exit"); code, took = q.end()
check("exit() in a handler", a[2] == b"bye" and code == 3 and "RETURNED true" not in q.lines, (a, code, q.lines))

# --- Las señales vuelven a ser del programa
q = Program("serve_again.pz")
first = q.port; get(q, "/"); q.said("SECOND"); time.sleep(0.2)
check("it can serve again", any("SECOND" in l for l in q.lines), q.lines)
q.said("AFTER"); time.sleep(0.2)
q.p.send_signal(signal.SIGINT)
code, took = q.end()
check("after serve, Ctrl+C ends the program", code == -signal.SIGINT and took < 3, (code, took, q.lines))

# --- Mal escrito
taken = socket.socket(); taken.bind(("127.0.0.1", 0)); taken.listen()
q = subprocess.run([CTL, DIR + "/serve_mistakes.pz", "--", str(taken.getsockname()[1])], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30).stdout.decode()
for want in ('http.serve: unknown option "prt" (there are: host, port, max_head, max_body, headers, on_start)', "http.serve: port must be a number from 0 to 65535",
             "http.serve: give a function that answers", "http.serve: on_start must be a function", "http.respond: give the request",
             "http.token: give how many bytes", "http.html: give a text", "results: 0 null", "http.serve: content-type goes in each answer", 'http.serve: the header "X" is not valid', "http.serve: headers must be an object",
             "Address already in use", "stop: false", 'host: {"error":"300.1.1.1: '):
    check("says " + want[:60], want in q, q)
print("%d failed" % failed)
sys.exit(1 if failed else 0)
