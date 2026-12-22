#!/usr/bin/env python3
"""slow_http.py - serves one file over HTTP (with Range requests, like Webex's MP4 links), slowly and
with faults, to test how the player streams.

  slow_http.py FILE [--rate B/S] [--dip FAST_S,SLOW_S,FACTOR] [--hang-at BYTES] [--hang-for S]

--rate      bytes per second for each connection (0: as fast as possible)
--dip       the rate alternates: FAST_S seconds at --rate, then SLOW_S seconds at --rate * FACTOR
--hang-at   once, after this many bytes in all, the connection stops sending without closing (a
            dead TCP connection); a new connection (a seek, a reconnect) is served normally
--hang-for  how long the hung connection stays open before it is closed (default: an hour)
--close-at  once, after this many bytes in all, the server closes the connection early
--latency   seconds each request waits before its answer (a distant server: connection, TLS, first byte)
--refuse-at after this many bytes in all, the connection closes and every new request gets 403
            Forbidden (an expired link)

Prints the port it listens on (on 127.0.0.1), then serves until killed.
"""
import argparse
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ap = argparse.ArgumentParser()
ap.add_argument("file")
ap.add_argument("--rate", type=float, default=0)
ap.add_argument("--dip", default="")
ap.add_argument("--hang-at", type=int, default=-1)
ap.add_argument("--hang-for", type=float, default=3600)
ap.add_argument("--close-at", type=int, default=-1)
ap.add_argument("--refuse-at", type=int, default=-1)
ap.add_argument("--latency", type=float, default=0)
ap.add_argument("--port", type=int, default=0)
args = ap.parse_args()

SIZE = os.path.getsize(args.file)
START = time.monotonic()
lock = threading.Lock()
sent_total = 0
hung = closed = refused = False
requests = 0


def rate_now():
    if not args.dip or args.rate <= 0:
        return args.rate
    fast, slow, factor = (float(x) for x in args.dip.split(","))
    phase = (time.monotonic() - START) % (fast + slow)
    return args.rate if phase < fast else args.rate * factor


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def range(self):
        r = self.headers.get("Range", "")
        if not r.startswith("bytes="):
            return 0, SIZE - 1, False
        a, _, b = r[6:].partition("-")
        start = int(a) if a else 0
        end = int(b) if b else SIZE - 1
        return start, min(end, SIZE - 1), True

    def head(self):
        global requests
        with lock:
            requests += 1
        if args.latency > 0:
            time.sleep(args.latency)
        if refused:
            self.send_response(403)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return None
        start, end, partial = self.range()
        if start >= SIZE:
            self.send_response(416)
            self.send_header("Content-Range", f"bytes */{SIZE}")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return None
        self.send_response(206 if partial else 200)
        self.send_header("Content-Type", "video/mp4")
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("Content-Length", str(end - start + 1))
        if partial:
            self.send_header("Content-Range", f"bytes {start}-{end}/{SIZE}")
        self.end_headers()
        return start, end

    def do_HEAD(self):
        self.head()

    def do_GET(self):
        global sent_total, hung, closed, refused
        span = self.head()
        if not span:
            return
        start, end = span
        chunk = 4096
        try:
            with open(args.file, "rb") as f:
                f.seek(start)
                left = end - start + 1
                while left > 0:
                    data = f.read(min(chunk, left))
                    if not data:
                        break
                    with lock:
                        hang = args.hang_at >= 0 and not hung and sent_total + len(data) > args.hang_at
                        if hang:
                            hung = True
                        close = args.close_at >= 0 and not closed and sent_total + len(data) > args.close_at
                        if close:
                            closed = True
                        refuse = args.refuse_at >= 0 and sent_total + len(data) > args.refuse_at
                        if refuse:
                            refused = True
                    if close or refuse:   # the connection ends here, short of what it announced
                        self.close_connection = True
                        return
                    if hang:   # stop sending, keep the connection open
                        time.sleep(args.hang_for)
                        return
                    self.wfile.write(data)
                    with lock:
                        sent_total += len(data)
                    left -= len(data)
                    r = rate_now()
                    if r > 0:
                        time.sleep(len(data) / r)
        except (BrokenPipeError, ConnectionResetError):
            pass


server = ThreadingHTTPServer(("127.0.0.1", args.port), Handler)
server.daemon_threads = True
print(server.server_address[1], flush=True)
try:
    server.serve_forever()
except KeyboardInterrupt:
    pass
