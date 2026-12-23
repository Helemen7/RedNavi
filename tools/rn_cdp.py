#!/usr/bin/python3
"""Minimal Chrome DevTools Protocol client (standard library only) for the desktop benchmarks.
Usage: rn_cdp.py PORT JSON_COMMAND...   each command is {"method":..., "params":{...}}; prints the result of each.
A command {"sleep": seconds} waits. Connects to the first page target."""
import base64, json, os, socket, struct, sys, time, urllib.request

def connect(port):
    tabs = [t for t in json.load(urllib.request.urlopen(f"http://127.0.0.1:{port}/json/list")) if t["type"] == "page"]
    url = tabs[0]["webSocketDebuggerUrl"]
    path = url.split(str(port), 1)[1]
    s = socket.create_connection(("127.0.0.1", port))
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
    buf = b""
    while b"\r\n\r\n" not in buf: buf += s.recv(1)
    return s

def send(s, obj):
    data = json.dumps(obj).encode(); mask = os.urandom(4)
    n = len(data)
    hdr = bytes([0x81]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n) if n < 65536 else bytes([0x80 | 127]) + struct.pack(">Q", n))
    s.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

def recvn(s, n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise EOFError
        b += c
    return b

def recv(s):
    msg = b""
    while True:
        b1, b2 = recvn(s, 2); n = b2 & 0x7f
        if n == 126: n = struct.unpack(">H", recvn(s, 2))[0]
        elif n == 127: n = struct.unpack(">Q", recvn(s, 8))[0]
        msg += recvn(s, n)
        if b1 & 0x80: return json.loads(msg)

def main():
    port = int(sys.argv[1]); s = connect(port); i = 0
    for c in sys.argv[2:]:
        c = json.loads(c)
        if "sleep" in c: time.sleep(c["sleep"]); continue
        i += 1; c["id"] = i; send(s, c)
        while True:
            r = recv(s)
            if r.get("id") == i: print(json.dumps(r.get("result", r.get("error")))[:int(__import__("os").environ.get("RN_CDP_MAX","4000"))]); break
if __name__ == "__main__": main()
