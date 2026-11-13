#!/usr/bin/env python3
"""Deploy the sketch to the board over Wi-Fi.

  tools/ota_deploy.py --board <board address>          # or SAUNA_BOARD=<address>
  tools/ota_deploy.py --pack-only                      # compile + pack, touch nothing

Steps: compile -> pack the .bin as an Arduino .ota image -> check the sauna is in
standby -> serve the image from this machine -> POST /ota -> wait for the board to
come back reporting the new build id. Prints one JSON line; exit 0 = the new build is
running. The board fetches the image from the address this request comes from, so run
it on a machine the board can reach.

The first flash of a sketch that has /ota must still go over USB, and the board's
Wi-Fi module needs firmware 0.3.0 or newer.

Image format (same as Arduino's lzss.py + bin2ota.py): length, CRC-32, board magic,
version/flags, then the LZSS-compressed .bin.
"""
import argparse, http.server, json, os, re, secrets, subprocess, sys, threading, time, zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SKETCH = os.path.join(ROOT, "sauna_ha_bridge")
BUILD = os.path.join(ROOT, "build")
FQBN = "arduino:renesas_uno:unor4wifi"
MAGIC = 0x23411002                      # UNO R4 WiFi (USB VID/PID)

# ---- LZSS, bit-compatible with Arduino's lzss.c (Okumura; EI=11, EJ=4, P=1) ----
EI, EJ = 11, 4
N, F = 1 << EI, (1 << EJ) + 1

def lzss_encode(data: bytes) -> bytes:
    win = N - F                          # the window the reference encoder searches
    buf = b" " * win + data              # it starts pre-filled with spaces
    end = len(buf)
    out, acc, nbits = bytearray(), 0, 0
    def put(value, width):
        nonlocal acc, nbits
        acc = (acc << width) | value; nbits += width
        while nbits >= 8:
            nbits -= 8; out.append((acc >> nbits) & 0xFF)
        acc &= (1 << nbits) - 1
    pairs = {}                           # 2-byte prefix -> positions, oldest first
    def index(pos):
        if pos + 1 < end: pairs.setdefault(buf[pos:pos + 2], []).append(pos)
    for pos in range(win): index(pos)
    r = win
    while r < end:
        f1 = min(F, end - r); x, y = 0, 1
        if f1 >= 2:
            lo = r - win
            for i in reversed(pairs.get(buf[r:r + 2], ())):   # nearest first, like the reference
                if i < lo: break
                j = 2
                while j < f1 and buf[i + j] == buf[r + j]: j += 1
                if j > y:
                    x, y = i, j
                    if y == f1: break
        if y <= 1:
            y = 1; put(0x100 | buf[r], 9)                     # flag 1 + literal
        else:
            put(((x & (N - 1)) << EJ) | (y - 2), 1 + EI + EJ)  # flag 0 + offset + length
        for pos in range(r, r + y): index(pos)
        r += y
    if nbits: out.append((acc << (8 - nbits)) & 0xFF)
    return bytes(out)

def pack_ota(bin_data: bytes) -> bytes:
    body = MAGIC.to_bytes(4, "little") + bytes([0, 0, 0, 0, 0, 0, 0, 0x40]) + lzss_encode(bin_data)
    return len(body).to_bytes(4, "little") + (zlib.crc32(body) & 0xFFFFFFFF).to_bytes(4, "little") + body

# ---- board ----
def web_password():
    with open(os.path.join(SKETCH, "arduino_secrets.h")) as fh:
        m = re.search(r'SECRET_WEB_PASS\s+"([^"]*)"', fh.read())
    if not m: sys.exit("SECRET_WEB_PASS not found in arduino_secrets.h")
    return m.group(1)

class Board:
    """Talks to the board through curl: on macOS, Local Network privacy can block a
    scripting runtime from reaching LAN devices while the system curl is allowed."""
    def __init__(self, host, password):
        self.base = "http://" + host; self.user = "x:" + password
    def call(self, path, body=None, timeout=6):
        cmd = ["curl", "-sS", "-m", str(timeout), "-K", "-", "-w", "\n%{http_code}", self.base + path]
        if body is not None: cmd += ["-X", "POST", "-H", "X-Sauna: 1", "--data", body]
        r = subprocess.run(cmd, input='user = "%s"\n' % self.user.replace('\\', '\\\\').replace('"', '\\"'),
                           capture_output=True, text=True)        # login via stdin, not argv
        if r.returncode: raise OSError(r.stderr.strip() or "curl exit %d" % r.returncode)
        text, _, code = r.stdout.rpartition("\n")
        if code != "200": raise BoardError(int(code))
        return text
    def status(self):
        return json.loads(self.call("/status"))

class BoardError(Exception):
    def __init__(self, code): super().__init__("HTTP %d" % code); self.code = code

def done(ok, **fields):
    print(json.dumps({"ok": ok, **fields})); sys.exit(0 if ok else 1)

def main():
    ap = argparse.ArgumentParser(description="Deploy the sketch to the board over Wi-Fi")
    ap.add_argument("--board", default=os.environ.get("SAUNA_BOARD"), help="board address (or SAUNA_BOARD)")
    ap.add_argument("--port", type=int, default=8266, help="port this machine serves the image on")
    ap.add_argument("--pack-only", action="store_true", help="compile and pack, do not contact the board")
    ap.add_argument("--timeout", type=int, default=240, help="seconds to wait for the new build")
    a = ap.parse_args()

    c = subprocess.run(["arduino-cli", "compile", "--fqbn", FQBN, "--output-dir", BUILD, SKETCH], capture_output=True, text=True)
    if c.returncode: sys.stderr.write(c.stdout + c.stderr); done(False, step="compile", error="compile failed")
    with open(os.path.join(BUILD, "sauna_ha_bridge.ino.bin"), "rb") as fh: bin_data = fh.read()
    m = re.search(rb"sauna-build [ -~]+", bin_data)
    if not m: done(False, step="pack", error="no build id in the image")
    build_id = m.group(0).decode()
    image = pack_ota(bin_data)
    with open(os.path.join(BUILD, "sauna_ha_bridge.ota"), "wb") as fh: fh.write(image)
    if a.pack_only: done(True, step="pack", build=build_id, bin_bytes=len(bin_data), ota_bytes=len(image))
    if not a.board: sys.exit("give --board <address> or set SAUNA_BOARD")

    board = Board(a.board, web_password())
    try: st = board.status()
    except Exception as e: done(False, step="status", error="board not reachable: %s" % e)
    if "build" not in st: done(False, step="status", error="the running sketch has no /ota yet; flash this build over USB once")
    if st["build"] == build_id: done(True, step="status", build=build_id, note="already running this build")
    if st.get("run"): done(False, step="status", error="sauna is on; updates run in standby only")

    name = secrets.token_hex(8) + ".ota"; fetched = threading.Event()
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            if self.path != "/" + name: self.send_error(404); return
            self.send_response(200); self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(image))); self.end_headers()
            self.wfile.write(image); fetched.set()
        def log_message(self, *args): pass
    srv = http.server.ThreadingHTTPServer(("0.0.0.0", a.port), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    try:
        try: board.call("/ota", "port=%d&file=%s" % (a.port, name))
        except BoardError as e: done(False, step="trigger", error="board refused: HTTP %d" % e.code)
        t0 = time.time(); last = None
        while time.time() - t0 < a.timeout:
            time.sleep(3)
            try: last = board.status()
            except Exception: continue                # downloading, flashing or restarting
            if last.get("build") == build_id:
                done(True, step="verify", build=build_id, previous=st["build"], seconds=round(time.time() - t0),
                     fetched=fetched.is_set(), alive=last.get("alive"), mqtt=last.get("mqtt"))
            if str(last.get("ota", "")).startswith("failed"):
                done(False, step="flash", error=last["ota"], code=last.get("otaerr"), fetched=fetched.is_set(), build=last.get("build"))
        done(False, step="verify", error="timed out waiting for the new build", fetched=fetched.is_set(),
             last=(last or {}).get("build"), ota=(last or {}).get("ota"))
    finally:
        srv.shutdown()

if __name__ == "__main__":
    main()
