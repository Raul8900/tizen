"""End-to-end tests against the native cache driver and an isolated local origin."""
import concurrent.futures
import contextlib
import http.client
import http.server
import os
import re
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse

MB = 1 << 20
URL = "http://addon.test/source?token=SECRET"
FILE = "http://edge.torbox.app/media"
SIZE = 90_000_000_000
PATTERN = bytes((i * 13 + 1) % 251 for i in range(65521))


def payload(start, n, version=1):
    at = (start + version * 107) % len(PATTERN)
    return (PATTERN * ((at + n) // len(PATTERN) + 1))[at:at+n]


class Origin(http.server.ThreadingHTTPServer):
    daemon_threads = True
    request_queue_size = 40

    def __init__(self):
        super().__init__(("127.0.0.1", 0), Handler)
        self.reset()
        self.thread = threading.Thread(target=self.serve_forever, daemon=True)
        self.thread.start()

    def reset(self):
        self.data = None
        self.size = SIZE
        self.version = 1
        self.link = 1
        self.log = []
        self.control = "private, max-age=180"
        self.later_control = None
        self.etag = True
        self.mode = ""
        self.delay = 0
        self.speed = 0.001
        self.cut = False
        self.stale = False
        self.gate = None
        self.bytes = 0

    def finish(self):
        self.shutdown()
        self.server_close()
        self.thread.join()


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def handle(self):
        try:
            super().handle()
        except ConnectionError:
            pass  # the producer cancels the open connection on a seek

    def log_message(self, *args):
        pass

    def send_empty(self, code, location=None):
        self.send_response(code)
        if location:
            self.send_header("Location", location)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def do_GET(self):
        try:
            self.serve()
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError, TimeoutError):
            pass

    def serve(self):
        s = self.server
        path = urllib.parse.urlsplit(self.path).path
        m = re.fullmatch(r"bytes=(\d+)-(\d+)", self.headers.get("Range", ""))
        if not m:
            return self.send_empty(400)
        a, b = map(int, m.groups())
        s.log.append((path, a, b, dict(self.headers), s.version))
        if path == "/source":
            if s.stale:
                s.stale = False
                return self.send_empty(302, f"{FILE}/expired?token=SECRET")
            return self.send_empty(302, f"{FILE}/{s.link}?token=SECRET")
        if path.startswith("/media/") and path != f"/media/{s.link}":
            return self.send_empty(403)
        if s.gate is not None:
            s.gate.wait(10)
        if s.delay:
            time.sleep(s.delay)
        if s.mode == "expired":
            return self.send_empty(403)
        if s.mode == "busy":
            return self.send_empty(503)
        if s.mode == "bookmark-failure" and a == 2 * MB:
            return self.send_empty(503)
        if s.mode == "ignore":
            return self.send_empty(200)
        if a >= s.size or s.mode == "invalid":
            return self.send_empty(416)
        b = min(b, s.size - 1)
        version, data, speed = s.version, s.data, s.speed
        self.send_response(206)
        first = a + (1 if s.mode == "shift" else 0)
        self.send_header("Content-Range", f"bytes {first}-{b}/{s.size}")
        self.send_header("Content-Length", str(b - a + 1))
        self.send_header("Content-Type", "text/html" if s.mode == "html" else "video/mp4" if s.mode == "mp4" else "video/x-matroska")
        if s.etag:
            self.send_header("ETag", f'"fixture-{version}"')
        control = s.later_control if a > 0 and s.later_control is not None else s.control
        if control:
            self.send_header("Cache-Control", control)
        if s.mode == "gzip":
            self.send_header("Content-Encoding", "gzip")
        self.end_headers()
        while a <= b:
            n = min(b - a + 1, 64 * 1024)
            block = data[a:a+n] if data is not None else payload(a, n, version)
            self.wfile.write(block)
            s.bytes += len(block)
            a += n
            if s.cut and n == 65536 and a < b:
                s.cut = False
                self.close_connection = True
                break
            if speed:
                time.sleep(speed)


def wait_for(check, timeout=15):
    end = time.monotonic() + timeout
    while True:
        answer = check()
        if answer:
            return answer
        if time.monotonic() > end:
            raise AssertionError(f"condition timed out: {check}")
        time.sleep(0.05)


class Driver:
    def __init__(self, server, root):
        self.root = root
        self.p = self.spawn(server.server_port, root)
        assert self.get() == "ready"

    def spawn(self, port, root):
        return subprocess.Popen([sys.argv[1], root, "127.0.0.1", str(port)],
                                text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def forward(self, urls):
        return urls

    def get(self):
        line = self.p.stdout.readline().strip()
        assert line, f"driver stopped, code {self.p.poll()}"
        return line

    def cmd(self, command):
        self.p.stdin.write(command + "\n")
        self.p.stdin.flush()
        return self.get()

    def open(self, url=URL, ep="episode1", resume=0, opts="hdr"):
        urls = self.cmd(f"open {url} {ep} {resume} {opts}")
        assert urls.startswith("http://127.0.0.1:"), urls
        self.play, self.read = self.forward(urls.split())
        return self.play, self.read

    def stats(self):
        return dict(zip(["active", "ready", "hit", "waiting", "error", "size", "cached", "ahead", "cap", "n"],
                        map(int, self.cmd("stats").split())))

    def wait(self, key, at_least=1, timeout=15):
        def check():
            row = self.stats()
            if key != "error":
                assert not row["error"], row
            return row if row[key] >= at_least else None
        return wait_for(check, timeout)

    def clear(self):
        assert self.cmd("clear") == "ok"
        assert wait_for(lambda: int(self.cmd("result"))) == 1

    def quit(self):
        if self.p.poll() is None:
            assert self.cmd("quit") == "closed"
            assert not self.p.wait(timeout=20)
        self.p.stdout.close()
        self.p.stdin.close()


def read(url, interval=None, code=206, method="GET"):
    u = urllib.parse.urlsplit(url)
    conn = http.client.HTTPConnection(u.hostname, u.port, timeout=35)
    try:
        hdrs = {} if interval is None else {"Range": f"bytes={interval}"}
        conn.request(method, u.path, headers=hdrs)
        response = conn.getresponse()
        assert response.status == code, (interval, response.status, code)
        return response.read(), response
    finally:
        conn.close()


def check_read(url, pos, count, version=1):
    data, reply = read(url, f"{pos}-{pos+count-1}")
    assert reply.getheader("Content-Range") == f"bytes {pos}-{pos+count-1}/{SIZE}"
    assert data == payload(pos, count, version), (pos, count, len(data))
    return data


@contextlib.contextmanager
def session(origin, root):
    d = Driver(origin, root)
    try:
        yield d
    finally:
        if origin.gate:
            origin.gate.set()
        d.quit()


def basic(o, root):
    o.reset()
    pos = 80_000_123_456
    with session(o, root) as d:
        d.clear()
        d.cmd(f"space {8 << 30}")  # deterministic advertised capacity on a small test volume
        for opts in ("p2p", "resp"):
            assert d.cmd(f"open {URL} a 0 {opts}") == "bypass"
        for url in ("file:///clip.mkv", "http://127.0.0.1:8080/video", URL+".m3u8", URL+".mpd"):
            assert d.cmd(f"open {url} a 0 hdr") == "bypass"
        play, side = d.open()
        data, head = read(play, code=200, method="HEAD")
        assert not data and int(head.getheader("Content-Length")) == SIZE
        assert head.getheader("Accept-Ranges") == "bytes"
        assert head.getheader("Content-Type") == "video/x-matroska"
        check_read(play, 0, 5*MB)
        print("passed HEAD and progressive startup", d.stats(), flush=True)
        assert read(side, "-1024")[0] == payload(SIZE-1024, 1024)
        assert read(play, f"{SIZE}-", code=416)[1].getheader("Content-Range") == f"bytes */{SIZE}"
        read(play, "0-5,8-9", code=416)
        read(play + "bad", "0-1", code=404)
        read(play, "0-1", code=405, method="POST")
        d.cmd(f"mark 4200 {pos}")
        with concurrent.futures.ThreadPoolExecutor(5) as pool:
            jobs = [pool.submit(check_read, side, 60_000_000_000 + i * 2*MB, 64000) for i in range(4)]
            jobs.append(pool.submit(check_read, play, pos, 3*MB))
            for j in jobs:
                j.result()
        d.wait("ahead", 6*MB)
        assert d.stats()["size"] == SIZE
        assert 900*MB < d.stats()["cap"] <= 1024*MB
        assert all(h["User-Agent"] == "Fixture" and h["Referer"] == "test-ref" for _,_,_,h,_ in o.log)
        assert any(h.get("If-Range") == '"fixture-1"' for _,_,_,h,_ in o.log)
        assert sum(1 for path,*_ in o.log if path == "/source") == 1
        print("passed 90 GB seek, headers, independent probes and read-ahead", d.stats(), flush=True)
        d.cmd("bg 1")
        time.sleep(.4)
        before = len(o.log)
        check_read(play, pos + 64, 4096)
        time.sleep(.25)
        assert len(o.log) == before
        d.cmd("bg 0")
        d.cmd("close")
    # Same exact source, new process. The entire cached area must be
    # readable while an artificial network barrier delays revalidation.
    o.log = []
    o.gate = threading.Event()
    with session(o, root) as d:
        play, side = d.open(resume=4200)
        t = time.monotonic()
        check_read(play, 0, 4096)
        check_read(play, pos, 2*MB)
        assert time.monotonic() - t < 8 and d.stats()["hit"]
        assert len(o.log) <= 2
        print("passed warm restart before network validation completed", flush=True)
        o.gate.set()
        # An exact hit now publishes its disk ranges immediately. Wait for
        # the first post-validation request before expiring the active CDN.
        wait_for(lambda: any(a > 0 and h.get("If-Range") for _, a, _, h, _ in o.log))
        o.link = 2
        extra = pos + 1250 * MB
        check_read(play, extra, 512*1024)
        assert any("/media/2" == path for path,*_ in o.log)
        print("passed forced CDN expiry and renewal", flush=True)
        d.clear()


def failures(o, root):
    o.reset()
    with session(o, root) as d:
        d.clear()
        d.cmd("limit 0")
        assert d.cmd(f"open {URL} ep 0 -") == "bypass"
        d.cmd("limit 512")
        # No app update or loss of watch state is needed for storage failure.
        d.cmd(f"space {80*MB}")
        d.open()
        assert d.wait("error")["error"] == 1
        d.cmd("space -1")
        for mode in ("ignore","invalid","shift","gzip","html","expired","busy","no-store"):
            o.mode = mode
            o.control = "no-store" if mode == "no-store" else "private"
            d.open()
            stats = d.wait("error")
            assert not stats["cached"], (mode,stats)
            if mode == "expired":
                assert stats["error"] == 2
        print("passed Off, low space, 200/416/403/503, invalid range, encoding, HTML and no-store", flush=True)
        o.reset()
        o.cut = True
        d.open()
        check_read(d.play, 0, 4*MB)
        assert d.wait("cached")["cap"] <= 512*MB
        o.version = 2
        # Subsequent GETs are validated before they are handed to the TV.
        try:
            data, _ = read(d.play, "5000000000-5000020000", code=503)
            assert not data
        except (OSError,http.client.HTTPException):
            pass
        assert d.wait("error")["error"] == 3
        print("passed truncated transfer recovery and mid-session version mismatch", flush=True)
        d.clear()
        d.cmd(f"space {8 << 30}")
        for mb in (512,1024,2048,4096):
            d.cmd(f"limit {mb}")
            d.open(ep=str(mb))
            stats = d.wait("cached")
            assert int(.97*mb)*MB <= stats["cap"] < mb*MB, (mb, stats)
            assert not stats["hit"]
        d.cmd("space 0")
        d.wait("error")
        d.cmd("space -1")
        d.clear()
        print("passed all five settings and pressure during a fill", flush=True)


def identity(o, root):
    o.reset()
    o.size = 7 * MB + 5951
    o.speed = 0
    o.control = "private, no-cache"
    with session(o, root) as d:
        d.clear()
        def load(expected, url=URL, ep="ep", opts="hdr"):
            play, _ = d.open(url, ep, 10, opts)
            stats = d.wait("cached", o.size)
            assert stats["hit"] == int(expected), (ep,stats,expected)
            data, _ = read(play, "1234567-1334566")
            assert data == payload(1234567, 100000, o.version)
            d.cmd("close")
        load(False)
        load(True)
        # A new signed URL must validate, even within the same profile.
        load(True, URL + "&new=1")
        o.version = 2
        load(False)
        load(True)
        o.size -= 17
        load(False)
        load(False, ep="ep2")
        load(False, opts="-")
        load(False, opts="mp4")
        for scope in ("b main https://config.test/config/SECRET",
                      "a kid https://config.test/config/SECRET",
                      "a main https://config.test/config/SECRET",
                      "a main https://config.test/config/CHANGED"):
            d.cmd("scope " + scope)
            load(False)
            load(True)
        d.clear()
        o.etag = False
        load(False)
        load(True)
        load(False, URL + "&new=2")
        o.version += 1
        load(False, URL + "&new=2")
        load(True, URL + "&new=2")
        d.clear()
        # A non-provider file with no validator is progressive only.
        load(False, "http://ordinary.test/file")
        load(False, "http://ordinary.test/file")
        o.etag = True
        load(False)
        o.gate = threading.Event()
        d.open(URL, "ep", 10)
        time.sleep(.25)
        assert not d.stats()["ready"]  # no-cache always revalidates
        o.gate.set()
        assert d.wait("cached")["hit"]
        d.clear()
        print("passed private identity, refreshed URLs, profile/config changes, no-ETag, no-cache and clear", flush=True)


def races(o, root):
    o.reset()
    with session(o, root) as d:
        d.clear()
        # A redirect can go stale between the addon reply and the CDN GET.
        o.stale = True
        old, _ = d.open()
        check_read(old, 0, 3 * MB)
        assert sum(path == "/source" for path, *_ in o.log) == 2
        d.cmd("mark 42 1048576")
        # Immediately re-open while the previous producer still has work.
        d.cmd("close")
        newer, side = d.open(resume=42)
        assert d.wait("cached")["hit"]
        check_read(newer, MB, MB)
        try:
            read(old, "0-1")
        except (OSError, http.client.HTTPException):
            pass
        else:
            raise AssertionError("retired listener accepted a read")
        # Parallel bounded player reads must complete when the leader moves.
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            jobs = [pool.submit(check_read, newer if i % 2 else side, 5_000_000_000 + i * 30000000, MB)
                    for i in range(8)]
            for job in jobs:
                job.result()
        d.clear()
        print("passed expired initial redirect, immediate reopen, retired routes and overlapping ranges", flush=True)

        # Validate each cold denial, then check the same URL again with the network gated.
        o.reset()
        o.speed = 0
        o.size = 5 * MB
        for reason in ("expired", "no-store", "changed"):
            d.clear()
            o.mode = ""
            o.control = "private, max-age=180"
            d.open()
            d.wait("cached", o.size)
            d.cmd("close")
            if reason == "expired":
                o.mode = reason
            elif reason == "no-store":
                o.control = "private, " + "x" * 2000 + ", no-store"
            else:
                o.version += 1
            d.open(resume=45 if reason == "changed" else 0)
            assert d.wait("error")["error"] == (2 if reason == "expired" else 3)
            d.cmd("close")
            o.mode = ""
            o.control = "private, max-age=180"
            o.gate = threading.Event()
            d.open(resume=45)
            time.sleep(.25)
            assert not d.stats()["ready"], (reason, d.stats())
            o.gate.set()
            assert d.wait("cached", o.size)["hit"] == int(reason == "expired")
            d.cmd("close")
        d.clear()
        print("passed denial, changed representation and long no-store invalidation", flush=True)

        o.reset()
        o.etag = False
        d.open()
        check_read(d.play, 0, 2 * MB)
        o.link += 1
        o.version += 1
        # Without an ETag an expired CDN target requires a clean restart.
        try:
            data, _ = read(d.play, "5100000000-5100020000", code=503)
            assert not data
        except (OSError, http.client.HTTPException):
            pass
        assert d.wait("error")["error"] == 2
        d.open(resume=42)
        assert not d.wait("cached")["hit"]
        check_read(d.play, 0, MB, o.version)
        d.clear()
        print("passed no-ETag expiry without joining different byte streams", flush=True)

        o.reset()
        o.etag = False
        o.speed = 0
        o.size = 5 * MB
        o.data = payload(0, o.size)
        o.later_control = "private, no-cache"
        d.open()
        d.wait("cached", o.size)
        d.cmd(f"mark 53 {2*MB}")
        d.cmd("close")
        o.gate = threading.Event()
        d.open(resume=53)
        time.sleep(.25)
        assert not d.stats()["ready"]
        o.gate.set()
        assert d.wait("cached", o.size)["hit"]
        assert any(a == 2*MB and b == 2*MB + 65535 for _, a, b, *_ in o.log)
        d.cmd("close")
        o.later_control = None
        o.mode = "bookmark-failure"
        d.open(resume=53)
        assert d.wait("error")["error"] == 1
        d.cmd("close")
        o.mode = ""
        o.gate = threading.Event()
        o.data = o.data[:2*MB] + payload(2*MB, MB, 2) + o.data[3*MB:]
        d.open(resume=53)
        time.sleep(.25)
        assert not d.stats()["ready"]  # the failed middle probe did not grant freshness
        o.gate.set()
        assert d.wait("error")["error"] == 3
        d.open(resume=53)
        assert not d.wait("cached", o.size)["hit"]
        assert read(d.play, f"{2*MB}-{3*MB-1}")[0] == o.data[2*MB:3*MB]
        d.clear()
        print("passed same head, tail and length with changed bytes at the bookmark", flush=True)
        o.reset()
        o.size = 5 * MB
        o.speed = 0
        o.control = "private, max-age=1"
        d.open()
        d.wait("cached", o.size)
        d.cmd("close")
        time.sleep(1.1)
        o.gate = threading.Event()
        d.open(resume=53)
        time.sleep(.25)
        assert not d.stats()["ready"]
        o.gate.set()
        assert d.wait("cached", o.size)["hit"]
        d.clear()
        print("passed explicit one-second origin freshness limit", flush=True)


def rolling(o, root):
    o.reset()
    o.speed = 0
    with session(o, root) as d:
        d.clear()
        # Simulate a nearly full TV. The cache must leave the reserve alone.
        d.cmd(f"partition {258*MB}")
        play, _ = d.open()
        row = d.wait("cached", 40 * MB)
        assert 48 * MB <= row["cap"] <= 64 * MB, row
        time.sleep(.6)
        start = len(o.log)
        before = o.bytes
        for i in range(1, 25):
            d.cmd(f"mark {i} {i*65536}")
            time.sleep(.035)
        assert len(o.log) - start <= 1, (start, len(o.log))
        assert o.bytes - before <= 2 * MB
        for offset in range(16, 129, 16):
            pos = offset * MB
            d.cmd(f"mark {offset+20} {pos}")
            check_read(play, pos, MB)
            # No range request until the window slides. Wait for the new end.
            wait_for(lambda: o.bytes >= pos + 40 * MB)
            row = d.wait("ahead", 38 * MB)
            assert row["cached"] <= row["cap"] <= 64 * MB, row
        time.sleep(.5)
        before = o.bytes
        time.sleep(.8)
        assert o.bytes == before
        assert o.bytes <= 176 * MB, (o.bytes, d.stats())
        d.cmd("close")
        play, _ = d.open(resume=148)
        assert d.wait("cached")["hit"]
        check_read(play, 0, 64000)
        check_read(play, 128 * MB, MB)
        d.clear()
        print("passed bounded rolling fill, idle traffic, free space reserve and retained playhead", flush=True)

        # The clock may remain on the old scene while the hardware player
        # seeks several times. A full pool must still retain the latest read.
        o.reset()
        o.speed = 0
        d.cmd(f"partition {226*MB}")
        play, _ = d.open()
        d.wait("cached", 20 * MB)
        d.cmd("mark 1 4096")
        for target in (7_000_000_000, 8_000_000_000, 9_000_000_000):
            begin = o.bytes
            check_read(play, target, MB)
            wait_for(lambda: o.bytes - begin >= 8 * MB)
        time.sleep(.5)
        before = o.bytes
        time.sleep(.8)
        assert o.bytes == before
        assert len([a for _, a, *_ in o.log if a >= 7_000_000_000]) == 3, o.log
        d.cmd("bg 1")
        check_read(play, 9_000_000_000 + 3 * MB, 256 * 1024)
        d.cmd("bg 0")
        d.clear()
        print("passed distant jumps while the play clock was stationary", flush=True)


def run():
    o = Origin()
    try:
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root:
            basic(o, root)
            failures(o, root)
            identity(o, root)
            races(o, root)
            rolling(o, root)
    finally:
        o.finish()


if __name__ == "__main__":
    run()
