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
        old_stop = getattr(self, "stop_stall", None)
        if old_stop is not None:
            old_stop.set()
        self.data = None
        self.size = SIZE
        self.file_url = FILE
        self.version = 1
        self.link = 1
        self.log = []
        self.control = "private, max-age=180"
        self.later_control = None
        self.etag = True
        self.etag_override = None
        self.modified = None
        self.mode = ""
        self.delay = 0
        self.speed = 0.001
        self.cut = False
        self.stale = False
        self.gate = None
        self.assist = None
        self.sent_assist = threading.Event()
        self.bytes = 0
        self.extra_headers = {}
        self.inflight = 0
        self.max_inflight = 0
        self.inflight_lock = threading.Lock()
        self.fail_at = -1
        self.fail_code = 503
        self.fail_retry_after = None
        self.suffix_mode = ""
        self.tail_hits = 0
        self.tail_stall = 0
        self.tail_mid_stall = 0
        self.tail_cut = False
        self.tail_speed = None
        self.stop_stall = threading.Event()

    def finish(self):
        self.stop_stall.set()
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

    def send_empty(self, code, location=None, extra=None):
        self.send_response(code)
        if location:
            self.send_header("Location", location)
        if extra:
            for k, v in extra.items():
                self.send_header(k, v)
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
        rng = self.headers.get("Range", "")
        m = re.fullmatch(r"bytes=(\d+)-(\d+)", rng)
        ms = None if m else re.fullmatch(r"bytes=-(\d+)", rng)
        if not m and not ms:
            return self.send_empty(400)
        if ms:
            suf = int(ms.group(1))
            s.log.append((path, -suf, -1, dict(self.headers), s.version))
            a = b = -1
        else:
            a, b = map(int, m.groups())
            s.log.append((path, a, b, dict(self.headers), s.version))
        if path == "/source":
            if s.stale:
                s.stale = False
                return self.send_empty(302, f"{s.file_url}/expired?token=SECRET")
            return self.send_empty(302, f"{s.file_url}/{s.link}?token=SECRET")
        if path.startswith("/media/") and path != f"/media/{s.link}":
            return self.send_empty(403)
        if s.gate is not None:
            s.gate.wait(10)
        with s.inflight_lock:
            s.inflight += 1
            if s.inflight > s.max_inflight:
                s.max_inflight = s.inflight
        try:
            if s.delay:
                time.sleep(s.delay)
        finally:
            with s.inflight_lock:
                s.inflight -= 1
        if s.mode == "expired":
            return self.send_empty(403)
        if s.mode == "busy":
            return self.send_empty(503)
        if ms:
            if s.suffix_mode in ("416", "501"):
                return self.send_empty(int(s.suffix_mode))
            if suf <= 0 or s.size <= 0:
                return self.send_empty(416)
            take = min(suf, s.size)
            a, b = s.size - take, s.size - 1
        if s.mode == "bookmark-failure" and a == 2 * MB:
            return self.send_empty(503)
        if s.fail_at >= 0 and s.fail_at <= a < s.fail_at + 16 * MB:
            extra = {"Retry-After": str(s.fail_retry_after)} if s.fail_retry_after is not None else None
            return self.send_empty(s.fail_code, extra=extra)
        if s.mode == "ignore":
            return self.send_empty(200)
        if a >= s.size or s.mode == "invalid":
            return self.send_empty(416)
        b = min(b, s.size - 1)
        version, data, speed = s.version, s.data, s.speed
        is_tail = bool(ms) or (b == s.size - 1 and b - a + 1 <= 2 * MB)
        tail_hit = 0
        if path.startswith("/media/") and is_tail:
            with s.inflight_lock:
                s.tail_hits += 1
                tail_hit = s.tail_hits
            if s.tail_stall and tail_hit == 1:
                s.stop_stall.wait(s.tail_stall)
                self.close_connection = True
                return
            if s.tail_speed is not None:
                speed = s.tail_speed
        sent_assist = None
        if s.assist:
            if a == 65536:
                speed = .015  # hold the first MiB below the solo threshold
            elif b - a + 1 == 4 * MB:
                if s.assist == "paired":
                    s.sent_assist.wait(5)
                time.sleep(.15)
            elif b - a + 1 == 4 * MB - 131072:
                sent_assist = s.sent_assist
                if s.assist == "refused":
                    return self.send_empty(416)
                if s.assist == "changed":
                    version += 1
                if s.assist == "late":
                    time.sleep(1)
        self.send_response(206)
        first = a + (1 if s.mode == "shift" else 0)
        self.send_header("Content-Range", f"bytes {first}-{b}/{s.size}")
        self.send_header("Content-Length", str(b - a + 1))
        self.send_header("Content-Type", "text/html" if s.mode == "html" else "video/mp4" if s.mode == "mp4" else "video/x-matroska")
        if s.etag:
            self.send_header("ETag", s.etag_override if s.etag_override is not None else f'"fixture-{version}"')
        if s.modified:
            self.send_header("Last-Modified", s.modified)
        control = s.later_control if a > 0 and s.later_control is not None else s.control
        if control:
            self.send_header("Cache-Control", control)
        for hk, hv in s.extra_headers.items():
            self.send_header(hk, hv)
        if s.mode == "gzip":
            self.send_header("Content-Encoding", "gzip")
        self.end_headers()
        sent = 0
        mid_stalled = False
        while a <= b:
            n = min(b - a + 1, 64 * 1024)
            block = data[a:a+n] if data is not None else payload(a, n, version)
            self.wfile.write(block)
            self.wfile.flush()
            s.bytes += len(block)
            sent += len(block)
            a += n
            if s.tail_cut and is_tail and tail_hit == 1 and sent >= 128 * 1024 and a <= b:
                s.tail_cut = False
                self.close_connection = True
                break
            if s.tail_mid_stall and is_tail and tail_hit == 1 and not mid_stalled and sent >= 128 * 1024 and a <= b:
                mid_stalled = True
                s.stop_stall.wait(s.tail_mid_stall)
                self.close_connection = True
                break
            if s.cut and n == 65536 and a < b:
                s.cut = False
                self.close_connection = True
                break
            if speed:
                time.sleep(speed)
        if sent_assist is not None:
            sent_assist.set()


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
        return dict(zip(["active", "ready", "hit", "waiting", "error", "size", "cached", "ahead", "cap", "n",
                         "bookmark_ms", "retained_ahead", "rechecking", "ram_only"],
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


def check_read(url, pos, count, version=1, size=SIZE):
    data, reply = read(url, f"{pos}-{pos+count-1}")
    assert reply.getheader("Content-Range") == f"bytes {pos}-{pos+count-1}/{size}"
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
        assert d.stats()["bookmark_ms"] == 4200000 and d.stats()["retained_ahead"] >= 2*MB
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
        # With USB rolling cache active, save an episode with a bookmark, then switch
        # Video Cache to Off (limit 0): USB rolling cache MUST be wiped & disabled,
        # while internal TV resume data MUST stay intact and keep running in RAM-only mode!
        d.cmd("limit 512")
        play, _ = d.open(URL, "ep", 0, "hdr")
        bm1 = 200 * MB
        check_read(play, 0, 128 * 1024)
        check_read(play, bm1, 2 * MB)
        d.cmd(f"mark 120 {bm1}")
        d.cmd("close")
        d.cmd("limit 0")
        play, _ = d.open(URL, "ep", 120, "hdr")
        st0 = d.wait("cap", 1)
        assert st0["ready"] == 1 and st0["ram_only"] == 1 and st0["cap"] == 52 * MB and st0["hit"] == 1, st0
        usb_dir = os.path.join(root, "video-cache-v1")
        assert not os.path.isdir(usb_dir) or not [f for f in os.listdir(usb_dir) if f.startswith("b")], os.listdir(usb_dir)
        check_read(play, bm1, 2 * MB)
        bm2 = 400 * MB
        check_read(play, bm2, 2 * MB)
        d.cmd(f"mark 240 {bm2}")
        d.cmd("close")
        assert not os.path.isdir(usb_dir) or not [f for f in os.listdir(usb_dir) if f.startswith("b")], os.listdir(usb_dir)
        # Reopening while limit == 0 MUST still instant-resume at the new bookmark.
        play, _ = d.open(URL, "ep", 240, "hdr")
        st1 = d.wait("ready")
        assert st1["ram_only"] == 1 and st1["hit"] == 1 and st1["bookmark_ms"] == 240000, st1
        check_read(play, bm2, 2 * MB)
        d.clear()
        # Clear Cache wipes internal resume data too, yet limit == 0 stays active in RAM-only mode.
        play, _ = d.open(URL, "ep", 240, "hdr")
        st2 = d.wait("ready")
        assert st2["ram_only"] == 1 and st2["hit"] == 0, st2
        d.cmd("close")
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


def playback_tap(o, root):
    """Only the current player request may supply embedded subtitles."""
    o.reset()
    with session(o, root) as d, concurrent.futures.ThreadPoolExecutor(1) as pool:
        def tap():
            return list(map(int, d.cmd("tap").split()))  # refs, opened, closed, gate, then (offset, bytes)

        d.clear()
        assert d.cmd("attach") == "0"
        play, side = d.open()
        assert d.cmd("attach") == "1" and d.cmd("attach") == "0"
        d.wait("cached", 2 * MB)
        read(play, code=200, method="HEAD")
        check_read(play, 100, 1)
        check_read(play, 200, 2)
        check_read(play, SIZE - 4096, 4096)
        check_read(side, MB, 65536)
        assert tap() == [1, 0, 0, 0]

        # Pause the old reader after one callback. An overlapping, distant
        # seek must get its own parser and offset even while this one waits.
        target, length = 80_000_123_456, MB + 47
        d.cmd("gate 1")
        try:
            old = pool.submit(check_read, play, 0, MB)
            wait_for(lambda: tap()[3] == 2)
            prefix = tap()[-1]
            assert 0 < prefix < MB
            check_read(play, target, length)
            wait_for(lambda: tap()[2] == 1)
        finally:
            d.cmd("gate 0")
        old.result()
        wait_for(lambda: tap()[2] == 2)
        assert tap() == [1, 2, 2, 0, 0, prefix, target, length]

        # Close while the callback for a backward seek is still executing.
        # The retained reader must outlive that callback and its close.
        d.cmd("gate 1")
        try:
            last = pool.submit(check_read, play, 1000, 4096)
            wait_for(lambda: tap()[3] == 2)
            d.cmd("close")
            assert tap() == [1, 3, 2, 2, 0, prefix, target, length, 1000, 4096]
        finally:
            d.cmd("gate 0")
        last.result()
        wait_for(lambda: tap()[:3] == [0, 3, 3])
        print("passed subtitle tap, 64-bit seek, probe exclusion, retired reader and close", flush=True)


def scheduling(o, root):
    o.reset()
    with session(o, root) as d:
        d.clear()
        o.gate = threading.Event()
        play, side = d.open(FILE)
        wait_for(lambda: o.log)
        # Lookup has finished. Hold the first block before its disk write.
        d.cmd("hold 1")
        try:
            o.gate.set()
            wait_for(lambda: int(d.cmd("held")))
            check_read(play, 0, 5 * MB)
            check_read(side, MB, 65536)
            for sub in ("video-cache-v1", "resume-cache-v1"):
                dpath = os.path.join(root, sub)
                assert not os.path.isdir(dpath) or not [f for f in os.listdir(dpath) if f.startswith("b")], os.listdir(dpath)
        finally:
            d.cmd("hold 0")
        d.wait("cached", 6 * MB)
        d.clear()
        print("passed queued and in-flight reads during a blocked write", flush=True)
        for case in ("paired", "refused", "late", "changed"):
            o.reset()
            o.assist, o.speed = case, 0
            play, _ = d.open(FILE)
            if case == "changed":
                assert d.wait("error")["error"] == 3
            else:
                check_read(play, 0, 11 * MB)
                assert not d.stats()["error"]
            requests = [(a, b, h) for _, a, b, h, _ in o.log if b - a + 1 == 4 * MB - 131072]
            assert requests and all(h.get("If-Range") == '"fixture-1"' for _, _, h in requests)
            if case == "paired":
                lo, hi, _ = requests[0]
                assert any(a == hi + 1 for _, a, *_ in o.log)
                assert sum(a <= lo <= b for _, a, b, *_ in o.log) == 1
            d.clear()
        print("passed adjacent range, refusal, late response and changed validator", flush=True)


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


def watch_and_reopen(o, root):
    """Leave after the 30-day window. Only a fresh check can unlock disk reads."""
    mark = 2 * MB
    for case in ("etag", "untagged", "changed", "expired", "restricted", "short", "required",
                 "cancel", "stricter", "forbidden", "middle", "busy", "repeat"):
        o.reset()
        o.size, o.speed = 12 * MB, 0
        o.control = {"short": "private, max-age=90", "required": "private, no-cache"}.get(case, "private")
        o.etag = case not in ("untagged", "middle")
        if case == "restricted":
            o.later_control = "private, no-cache"
        with session(o, root) as d:
            d.clear()
            play, _ = d.open()
            d.wait("cached", o.size)
            d.cmd(f"mark 50 {mark}")
            d.wait("ahead", 2*MB)
            o.log.clear()
            o.bytes = 0
            d.cmd("bg 1")
            d.cmd("advance 86405")
            d.cmd(f"mark 51 {mark}")
            time.sleep(.08)
            assert not o.log
            if case == "changed":
                o.version = 2
            if case in ("expired", "busy"):
                o.mode = case
            if case == "stricter":
                o.control = "private, no-cache"
            if case == "forbidden":
                o.control = "no-store"
            if case == "middle":
                o.data = payload(0, mark) + payload(mark, MB, 2) + payload(mark+MB, o.size-mark-MB)
            if case == "cancel":
                o.gate = threading.Event()
            d.cmd("bg 0")
            d.cmd(f"mark 52 {mark}")
            if case in ("restricted", "short", "required"):
                time.sleep(.65)
                assert not o.log, case
            else:
                wait_for(lambda: any(path.startswith("/media/") for path, *_ in o.log), 5)
                if case == "cancel":
                    # Even a blocked check cannot block a cached read or a switch.
                    check_read(play, mark, 32768, size=o.size)
                    d.cmd("close")
                    o.gate.set()
                    play, _ = d.open(ep="other")
                    assert not d.wait("cached", o.size)["hit"]
                    d.clear()
                    continue
                if case not in ("expired", "busy", "forbidden"):
                    wait_for(lambda: o.bytes >= 65536 * (1 if o.etag else 3), 5)
                wait_for(lambda: not d.stats()["rechecking"], 5)
                if case in ("etag", "untagged"):
                    starts = [at for path, at, *_ in o.log if path.startswith("/media/")]
                    assert starts == ([0] if case == "etag" else [0, o.size-65536, mark]), starts
                    assert sum(path == "/source" for path, *_ in o.log) == 1
                if case == "repeat":
                    for t in (53, 54, 55):
                        o.log.clear()
                        d.cmd("advance 86405")
                        d.cmd(f"mark {t} {mark}")
                        wait_for(lambda: any(path.startswith("/media/") for path, *_ in o.log), 5)
                        wait_for(lambda: not d.stats()["rechecking"], 5)
                        assert len(o.log) == 2, o.log
                assert not d.stats()["error"]
            d.cmd("close")
            o.mode = ""
            o.data = None
            if case in ("stricter", "forbidden"):
                o.control = "private"
            o.gate = threading.Event()
            o.bytes = 0
            # For changed/denied responses the original window is still
            # open. The failed recheck must already have revoked it.
            if case not in ("changed", "expired", "stricter", "forbidden", "middle"):
                d.cmd("advance 2505660")
            play, _ = d.open(resume=55 if case == "repeat" else 52)
            if case in ("etag", "untagged", "repeat"):
                assert d.wait("ready", timeout=3)["hit"]
                check_read(play, mark, 65536, size=o.size)
                assert o.bytes == 0
            else:
                time.sleep(.2)
                assert not d.stats()["ready"], case
            o.gate.set()
            check_read(play, mark, 65536, o.version, o.size)
            if case in ("middle", "forbidden"):
                assert not d.stats()["hit"], case
            d.clear()
    print("passed long-session TorBox rechecks, stricter policies, revocation, exit and retained bookmarks", flush=True)


def wi014_wi015(o, root):
    """RFC 9111 freshness (Age, must-revalidate, Expires), cold 1-RTT TorBox
    background tail sealing, and parallel Tail || Bookmark verification."""
    # 1. must-revalidate + max-age + Age < max-age allows fast hit; Age >= max-age forces sync.
    o.reset()
    o.size, o.speed = 5 * MB, 0
    o.control = "public, max-age=180, must-revalidate"
    o.extra_headers = {"Age": "50"}
    with session(o, root) as d:
        d.clear()
        d.open()
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {2*MB}")
        d.cmd("close")
        o.gate = threading.Event()
        play, _ = d.open(resume=50)
        assert d.wait("ready", timeout=3)["hit"]
        check_read(play, 2 * MB, 65536, size=o.size)
        o.gate.set()
        d.wait("cached", o.size)
        d.cmd("close")

        # Age >= max-age must force revalidation (no fast hit).
        d.clear()
        o.gate = None
        o.control = "public, max-age=60"
        o.extra_headers = {"Age": "60"}
        d.open()
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {2*MB}")
        d.cmd("close")
        o.gate = threading.Event()
        d.open(resume=50)
        time.sleep(.25)
        assert not d.stats()["ready"]
        o.gate.set()
        assert d.wait("cached", o.size)["hit"]
        d.cmd("close")

        # Expires + Date (no max-age) grants fast hit up to 300s cap.
        d.clear()
        o.gate = None
        o.control = "public"
        o.extra_headers = {
            "Date": "Sun, 06 Nov 2022 08:49:37 GMT",
            "Expires": "Sun, 06 Nov 2022 08:52:37 GMT",
        }
        d.open()
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {2*MB}")
        d.cmd("close")
        o.gate = threading.Event()
        play, _ = d.open(resume=50)
        assert d.wait("ready", timeout=3)["hit"]
        check_read(play, 2 * MB, 65536, size=o.size)
        o.gate.set()
        d.wait("cached", o.size)
        d.cmd("close")

        # 2. Cold TorBox open seals TORBOX validator in background and caches tail;
        # stale TorBox reopen runs Tail || Bookmark concurrently (max_inflight >= 2).
        d.clear()
        o.reset()
        o.etag = False
        o.size, o.speed = 5 * MB, 0
        o.control = "private, no-cache"
        d.open()
        d.wait("cached", o.size)
        d.cmd(f"mark 53 {2*MB}")
        d.cmd("close")

        o.log.clear()
        o.delay = 0.15
        o.max_inflight = 0
        play, _ = d.open(resume=53)
        assert d.wait("cached", o.size)["hit"]
        check_read(play, 2 * MB, 65536, size=o.size)
        media_starts = {a for path, a, *_ in o.log if path.startswith("/media/")}
        assert {0, o.size - 65536, 2 * MB}.issubset(media_starts), media_starts
        assert o.max_inflight >= 2, f"expected parallel Tail||Bookmark, got max_inflight={o.max_inflight}"
        d.clear()

        # 3. WI-012: hint survival in a full pool, non-fatal speculative hint failure,
        # no 1 MiB truncation on first hint, and repeat prefetch to same offset after expiry.
        o.reset()
        o.speed = 0
        d.cmd(f"partition {258*MB}")
        play, _ = d.open()
        d.wait("cached", 40 * MB)
        d.cmd("mark 10 0")
        hint_pos = 40_000_000_000
        o.log.clear()
        assert d.cmd(f"prefetch {hint_pos} 6") == "1"
        wait_for(lambda: any(a == hint_pos for _, a, *_ in o.log), 5)
        # First hinted request must not be truncated to 1 MiB (RATE_SAMPLE).
        first_hint = next((a, b) for _, a, b, *_ in o.log if a == hint_pos)
        assert first_hint[1] - first_hint[0] + 1 >= 8 * MB, first_hint
        wait_for(lambda: sum(b - a + 1 for _, a, b, *_ in o.log if a >= hint_pos) >= 12 * MB, 5)
        time.sleep(0.2)
        before_reads = len([1 for _, a, *_ in o.log if hint_pos <= a < hint_pos + 4 * MB])
        check_read(play, hint_pos, 4 * MB)
        assert len([1 for _, a, *_ in o.log if hint_pos <= a < hint_pos + 4 * MB]) == before_reads

        # Speculative hint hitting 429 with Retry-After: 1 must drop cleanly without
        # failing playback and pause ALL prefetch hints (even other offsets) until cleared.
        bad_hint = 60_000_000_000
        other_hint = 65_000_000_000
        o.fail_at = bad_hint
        o.fail_code = 429
        o.fail_retry_after = "1"
        o.log.clear()
        assert d.cmd(f"prefetch {bad_hint} 2.5") == "1"
        wait_for(lambda: any(a == bad_hint for _, a, *_ in o.log), 5)
        time.sleep(0.15)
        assert not d.stats()["error"], d.stats()
        check_read(play, 0, 65536)
        o.fail_at = -1
        o.fail_retry_after = None
        o.log.clear()
        assert d.cmd(f"prefetch {other_hint} 2.5") == "1"
        time.sleep(0.35)
        assert not any(a == other_hint for _, a, *_ in o.log), "429 Retry-After must pause all offsets"
        time.sleep(0.75)
        assert d.cmd(f"prefetch {other_hint} 4") == "1"
        wait_for(lambda: any(a == other_hint for _, a, *_ in o.log), 5)

        # 503 without Retry-After must pause ALL hints for the 5 s default.
        bad_503 = 62_000_000_000
        after_503 = 67_000_000_000
        o.fail_at = bad_503
        o.fail_code = 503
        o.fail_retry_after = None
        o.log.clear()
        assert d.cmd(f"prefetch {bad_503} 2.5") == "1"
        wait_for(lambda: any(a == bad_503 for _, a, *_ in o.log), 5)
        time.sleep(0.15)
        assert not d.stats()["error"], d.stats()
        o.fail_at = -1
        o.log.clear()
        assert d.cmd(f"prefetch {after_503} 2.5") == "1"
        time.sleep(1.5)
        assert d.cmd(f"prefetch {after_503} 2.5") == "1"
        time.sleep(0.3)
        assert not any(a == after_503 for _, a, *_ in o.log), "503 without Retry-After must hold 5 s backoff"
        time.sleep(3.5)
        assert d.cmd(f"prefetch {after_503} 4") == "1"
        wait_for(lambda: any(a == after_503 for _, a, *_ in o.log), 5)

        # Starved playhead cancelling an active hint must block re-prefetch of that hint for ~1.5 s.
        starve_play = 30_000_000_000
        starve_hint = 75_000_000_000
        o.speed = 0.04
        o.log.clear()
        u = urllib.parse.urlsplit(play)
        conn = http.client.HTTPConnection(u.hostname, u.port, timeout=35)
        seen_return = False
        try:
            conn.request("GET", u.path, headers={"Range": f"bytes={starve_play}-{starve_play + 4 * MB - 1}"})
            resp = conn.getresponse()
            assert resp.status == 206, resp.status
            got = resp.read(65536)
            assert got == payload(starve_play, len(got))
            # Connection is now primary (c->seq == s->seq); fire hint while playhead has < 4 MiB cached.
            assert d.cmd(f"prefetch {starve_hint} 6") == "1"
            wait_for(lambda: any(a == starve_hint for _, a, *_ in o.log), 5)
            # Keep reading so read_at() starves, holds 2 s, cancels the hint, and resumes playhead.
            rem = 4 * MB - len(got)
            pos = starve_play + len(got)
            while rem > 0:
                chunk = resp.read(min(rem, 65536))
                assert chunk, "truncated stream during starved-playhead recovery"
                assert chunk == payload(pos, len(chunk))
                pos += len(chunk)
                rem -= len(chunk)
                if any(starve_play < a < starve_play + 4 * MB for _, a, *_ in o.log):
                    seen_return = True
                    break
        finally:
            conn.close()
        assert seen_return, "playhead did not starve and cancel active hint"
        o.speed = 0
        o.log.clear()
        assert d.cmd(f"prefetch {starve_hint} 4") == "1"
        time.sleep(0.5)
        assert not any(starve_hint <= a < starve_hint + 16 * MB for _, a, *_ in o.log), "starved cancel must block same hint ~1.5 s"
        time.sleep(1.3)
        assert d.cmd(f"prefetch {starve_hint} 4") == "1"
        wait_for(lambda: any(starve_hint <= a < starve_hint + 16 * MB for _, a, *_ in o.log), 5)

        # Repeat scrub to the same offset after hint expiry (and eviction) must prefetch again.
        o.fail_at = -1
        repeat_hint = 70_000_000_000
        o.log.clear()
        assert d.cmd(f"prefetch {repeat_hint} 0.2") == "1"
        wait_for(lambda: any(a == repeat_hint for _, a, *_ in o.log), 5)
        time.sleep(0.35)
        # Move playback across six distant spots and wait for >= 14 MiB at each
        # (with a 62 MiB pool and still clock, read-ahead caps at 16 MiB per spot)
        # so the expired hint blocks are deterministically evicted.
        for spot in range(10_000_000_000, 16_000_000_000, 1_000_000_000):
            base_bytes = o.bytes
            check_read(play, spot, MB)
            wait_for(lambda b=base_bytes: o.bytes >= b + 14 * MB, 5)
        before_rep = sum(1 for _, a, *_ in o.log if a == repeat_hint)
        assert d.cmd(f"prefetch {repeat_hint} 4") == "1"
        wait_for(lambda: sum(1 for _, a, *_ in o.log if a == repeat_hint) > before_rep, 5)
        assert not d.stats()["error"], d.stats()
        d.clear()
    print("passed RFC 9111 freshness, cold TorBox bg-tail, parallel Tail||Bookmark and WI-012 hint tests", flush=True)


def torbox_30day_bg_renewal(o, root):
    """Phase 5: 30-day TorBox instant resume with seamless background link renewal."""
    mark = 2 * MB
    o.reset()
    o.etag = False
    o.size, o.speed = 8 * MB, 0
    o.control = "private"
    o.data = payload(0, o.size)
    with session(o, root) as d:
        d.clear()
        d.cmd("bg_renew 1")
        # 1. Seed a TorBox file and mark a bookmark at 2 MiB.
        d.open()
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {mark}")
        d.cmd("close")

        # 2. Advance 15 days and expire the old download link (simulating 3-hour TorBox link expiry).
        d.cmd(f"advance {15 * 86400}")
        o.mode = "expired"
        play, _ = d.open(resume=50)
        # Saved data must start immediately without waiting for link renewal!
        assert d.wait("ready", timeout=3)["hit"]
        check_read(play, mark, 65536, size=o.size)
        # Wait for vcache to request background renewal.
        wait_for(lambda: d.cmd("renew_state").split()[1] == "1", 5)
        # Wrong filename must be rejected.
        assert d.cmd(f"renew_supply {URL}&new=1 other.mkv") == "0"
        # Same URL must be rejected.
        assert d.cmd(f"renew_supply {URL} feature.mkv") == "0"
        # Re-enable origin for the renewed URL and supply valid replacement.
        o.log.clear()
        o.mode = ""
        assert d.cmd(f"renew_supply {URL}&new=1 feature.mkv") == "1"
        wait_for(lambda: d.cmd("renew_state").split()[1:] == ["0", "1"], 5)
        assert not d.stats()["error"]
        # Confirm head, tail and bookmark were all probed on the renewed URL.
        starts = [at for path, at, *_ in o.log if path.startswith("/media/")]
        assert 0 in starts and (o.size - 65536) in starts and mark in starts, starts
        check_read(play, 4 * MB, 65536, size=o.size)
        d.cmd("close")

        # 3. Next open using the renewed URL must hit fast immediately (request hash persisted!).
        o.gate = threading.Event()
        o.bytes = 0
        play, _ = d.open(URL + "&new=1", resume=50)
        assert d.wait("ready", timeout=3)["hit"]
        check_read(play, mark, 65536, size=o.size)
        assert o.bytes == 0
        o.gate.set()
        d.wait("cached", o.size)
        d.cmd("close")

        # 4. Changed bookmark, tail, head, size, or no-store on renewed URL must reject with VC_CHANGED and delete saved data.
        for bad_case in ("bookmark", "tail", "head", "size", "no-store"):
            d.clear()
            o.size = 8 * MB
            o.control = "private"
            o.data = payload(0, o.size)
            d.open(URL + f"&seed={bad_case}")
            d.wait("cached", o.size)
            d.cmd(f"mark 50 {mark}")
            d.cmd("close")
            o.mode = "expired"
            play, _ = d.open(URL + f"&seed={bad_case}", resume=50)
            assert d.wait("ready", timeout=3)["hit"]
            wait_for(lambda: d.cmd("renew_state").split()[1] == "1", 5)
            o.mode = ""
            if bad_case == "bookmark":
                o.data = payload(0, mark) + payload(mark, MB, 2) + payload(mark + MB, o.size - mark - MB)
            elif bad_case == "tail":
                o.data = payload(0, o.size - MB) + payload(o.size - MB, MB, 2)
            elif bad_case == "head":
                o.data = payload(0, MB, 2) + payload(MB, o.size - MB)
            elif bad_case == "size":
                o.size = 7 * MB
                o.data = payload(0, o.size)
            elif bad_case == "no-store":
                o.control = "no-store"
            assert d.cmd(f"renew_supply {URL}&new={bad_case} feature.mkv") == "1"
            assert d.wait("error")["error"] == 3, bad_case
            d.cmd("close")
            o.control = "private"
            play, _ = d.open(URL + f"&new={bad_case}", resume=50)
            assert not d.wait("cached", o.size)["hit"], bad_case
            d.cmd("close")

        # 5. Renewed URL returning no-cache is accepted for current play, but forces sync check next open.
        d.clear()
        o.size = 8 * MB
        o.control = "private"
        o.data = payload(0, o.size)
        d.open(URL + "&nc=1")
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {mark}")
        d.cmd("close")
        o.mode = "expired"
        play, _ = d.open(URL + "&nc=1", resume=50)
        assert d.wait("ready", timeout=3)["hit"]
        wait_for(lambda: d.cmd("renew_state").split()[1] == "1", 5)
        o.mode = ""
        o.control = "private, no-cache"
        assert d.cmd(f"renew_supply {URL}&nc=2 feature.mkv") == "1"
        wait_for(lambda: d.cmd("renew_state").split()[1:] == ["0", "1"], 5)
        assert not d.stats()["error"]
        d.cmd("close")
        o.gate = threading.Event()
        d.open(URL + "&nc=2", resume=50)
        time.sleep(.25)
        assert not d.stats()["ready"]
        o.gate.set()
        assert d.wait("cached", o.size)["hit"]
        d.cmd("close")

        # 6. Failed renewal clears renewing immediately and signals VC_EXPIRED cleanly; Back during renewal never blocks.
        d.clear()
        o.mode = ""
        o.control = "private"
        d.open(URL + "&retry=1")
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {mark}")
        d.cmd("close")
        o.mode = "expired"
        play, _ = d.open(URL + "&retry=1", resume=50)
        assert d.wait("ready", timeout=3)["hit"]
        wait_for(lambda: d.cmd("renew_state").split()[1] == "1", 5)
        d.cmd("renew_fail")
        assert d.cmd("renew_state").split()[1] == "0"
        assert d.wait("error")["error"] == 2
        d.cmd("close")

        # Back (close) while waiting for renewal wakes cleanly without hanging.
        d.clear()
        o.mode = ""
        d.open(URL + "&back=1")
        d.wait("cached", o.size)
        d.cmd(f"mark 50 {mark}")
        d.cmd("close")
        o.mode = "expired"
        d.open(URL + "&back=1", resume=50)
        assert d.wait("ready", timeout=3)["hit"]
        wait_for(lambda: d.cmd("renew_state").split()[1] == "1", 5)
        t0 = time.monotonic()
        d.cmd("close")
        assert time.monotonic() - t0 < 2.0

        # 7. Mid-playback link expiry (inPrepare == 0) renews seamlessly without failing session.
        d.clear()
        o.mode = ""
        o.speed = .01
        o.size = 40 * MB
        o.data = payload(0, o.size)
        play, _ = d.open(URL + "&mid=1")
        check_read(play, 0, 2 * MB, size=o.size)
        d.cmd(f"mark 50 {mark}")
        wait_for(lambda: d.stats()["cached"] >= 4 * MB, 5)
        o.mode = "expired"
        # Request an uncached region past current cache to trigger mid-watch expiry.
        try:
            with concurrent.futures.ThreadPoolExecutor(1) as pool:
                fut = pool.submit(check_read, play, 36 * MB, 65536, 1, o.size)
                wait_for(lambda: d.cmd("renew_state").split()[1] == "1", 5)
                o.mode = ""
                o.speed = 0
                assert d.cmd(f"renew_supply {URL}&mid=2 feature.mkv") == "1"
                wait_for(lambda: d.cmd("renew_state").split()[1:] == ["0", "1"], 5)
                fut.result(timeout=5)
        finally:
            o.speed = 0
        assert not d.stats()["error"]
        d.cmd("close")
        d.cmd("bg_renew 0")
        d.clear()
    print("passed 30-day TorBox instant resume, background renewal, mismatch purge, mid-watch and fail fallback", flush=True)


def early_tail_tb_cdn(o, root):
    tb_file = "http://test.tb-cdn.io/media"

    def tail_reqs():
        return [r for r in o.log if r[0].startswith("/media/") and (r[1] < 0 or r[2] >= o.size - 2 * MB)]

    def reset_tb(ep):
        o.reset()
        o.file_url = tb_file
        o.speed = 0.002  # keep sequential producer far from EOF of 90 GB file
        return ep

    with session(o, root) as d:
        d.clear()
        d.cmd(f"space {8 << 30}")

        # 1a. Normal open with known addonSize: explicit tail range downloaded once.
        reset_tb("et_norm_exp")
        play, side = d.open(URL + "&et=1", "et_norm_exp", 0, f"hdr,size={SIZE}")
        check_read(play, 0, 128 * 1024)
        check_read(side, SIZE - 2 * MB, 2 * MB)
        reqs = tail_reqs()
        assert len(reqs) == 1 and reqs[0][1] == SIZE - 2 * MB and reqs[0][2] == SIZE - 1, reqs
        d.cmd("close")

        # 1b. Normal open without addonSize: suffix range downloaded once.
        reset_tb("et_norm_suf")
        play, side = d.open(URL + "&et=2", "et_norm_suf")
        check_read(play, 0, 128 * 1024)
        check_read(side, SIZE - 2 * MB, 2 * MB)
        reqs = tail_reqs()
        assert len(reqs) == 1 and reqs[0][1] == -2 * MB and reqs[0][2] == -1, reqs
        d.cmd("close")

        # 1c. Slow-but-receiving early tail (> 1.5 s total, chunks < 1.5 s apart): still downloaded once.
        reset_tb("et_slow_ok")
        o.tail_speed = 0.08  # 32 * 0.08 = ~2.56 s > 1.5 s stall threshold
        play, side = d.open(URL + "&et=3", "et_slow_ok", 0, f"hdr,size={SIZE}")
        check_read(play, 0, 128 * 1024)
        check_read(side, SIZE - 2 * MB, 2 * MB)
        reqs = tail_reqs()
        assert len(reqs) == 1, reqs
        d.cmd("close")

        # 2. Suffix range refused (416 and 501): falls back cleanly to explicit tail range.
        for code in ("416", "501"):
            reset_tb(f"et_suf_{code}")
            o.suffix_mode = code
            play, side = d.open(URL + f"&et={code}", f"et_suf_{code}")
            check_read(play, 0, 128 * 1024)
            check_read(side, SIZE - 2 * MB, 2 * MB)
            reqs = tail_reqs()
            assert len(reqs) >= 2 and reqs[0][1] == -2 * MB, reqs
            assert any(r[1] == SIZE - 2 * MB and r[2] == SIZE - 1 for r in reqs[1:]), reqs
            d.cmd("close")

        # 3. Cut off midway during early tail: reader recovers and serves exact bytes.
        reset_tb("et_cut")
        o.tail_cut = True
        play, side = d.open(URL + "&et=cut", "et_cut", 0, f"hdr,size={SIZE}")
        check_read(play, 0, 128 * 1024)
        check_read(side, SIZE - 2 * MB, 2 * MB)
        assert len(tail_reqs()) >= 2
        d.cmd("close")

        # 4a. Stalled 12 s before first byte: side_read stops waiting around ~1.5 s and fetches itself.
        reset_tb("et_stall_hdr")
        o.tail_stall = 12
        play, side = d.open(URL + "&et=stall", "et_stall_hdr", 0, f"hdr,size={SIZE}")
        d.wait("ready", timeout=5)
        t0 = time.monotonic()
        check_read(side, SIZE - 2 * MB, 2 * MB)
        elapsed = time.monotonic() - t0
        assert elapsed < 4.5, f"stalled early tail blocked side_read for {elapsed:.2f}s"
        assert len(tail_reqs()) >= 2
        d.cmd("close")

        # 4b. Stalled 12 s mid-body after 128 KiB: side_read stops waiting around ~1.5 s after last byte.
        reset_tb("et_stall_mid")
        o.tail_mid_stall = 12
        play, side = d.open(URL + "&et=midstall", "et_stall_mid", 0, f"hdr,size={SIZE}")
        d.wait("ready", timeout=5)
        t0 = time.monotonic()
        check_read(side, SIZE - 2 * MB, 2 * MB)
        elapsed = time.monotonic() - t0
        assert elapsed < 4.5, f"mid-stalled early tail blocked side_read for {elapsed:.2f}s"
        assert len(tail_reqs()) >= 2
        d.cmd("close")

        # 5. Close/clear/shutdown during an active stalled early tail download:
        #    time close + clear + quit BEFORE unblocking the server so G.live
        #    and tail_bg_run must actually abort on stop/shutdown instead of waiting 12 s.
        reset_tb("et_close")
        o.tail_stall = 12
        try:
            play, side = d.open(URL + "&et=close", "et_close", 0, f"hdr,size={SIZE}")
            d.wait("ready", timeout=5)
            wait_for(lambda: len(tail_reqs()) >= 1, 5)
            t0 = time.monotonic()
            d.cmd("close")
            d.clear()
            d.quit()
            close_s = time.monotonic() - t0
            assert close_s < 4.5, f"close/clear/quit blocked for {close_s:.2f}s during early tail"
        finally:
            o.stop_stall.set()
    print("passed tb-cdn.io early tail (explicit, suffix, slow, 416/501, cut, 12s stall, mid-stall, close)", flush=True)


def playback_stutter_fixes(o, root):
    o.reset()
    with session(o, root) as d:
        try:
            d.clear()
            d.cmd("usb 0")
            d.cmd(f"space {8 << 30}")

            # 1. No-USB mode: tiny (< 64 KiB) non-structural side_read probes mid-file must NOT
            #    persist to disk or split the sequential media download into tiny GETs.
            o.size = 24 * MB
            o.speed = 0.015  # slow enough that side reads land well ahead of producer
            play, side = d.open(URL + "&pb=1", "pb_side_nosplit", 0, f"hdr,size={o.size}")
            d.wait("ready", timeout=5)
            assert d.stats()["ram_only"] == 1
            # Issue tiny embedded-subtitle-like reads mid-file while producer is still near 0..4 MiB.
            for off in (12 * MB, 14 * MB, 16 * MB):
                check_read(side, off, 4096, size=o.size)
            o.speed = 0
            # Read straight through 10 MiB..18 MiB and confirm sequential GETs were not split at 12/14/16 MiB.
            check_read(play, 10 * MB, 8 * MB, size=o.size)
            media_reqs = [r for r in o.log if r[0].startswith("/media/") and (r[2] - r[1] + 1) >= 1 * MB and r[2] >= 12 * MB]
            assert len(media_reqs) >= 1, o.log
            assert all(r[1] not in (12 * MB + 4096, 14 * MB + 4096, 16 * MB + 4096) for r in media_reqs), media_reqs
            d.cmd("close")

            # 2. No-USB bookmark pacing + linear non-pacing:
            #    (a) Exact cue-aligned advancing mark holds a greedy primary reader past mark+38 MiB
            #        long enough to keep s->mark buffered in RAM and persist a real bookmark snapshot.
            o.reset()
            o.size = 80 * MB
            o.speed = 0
            play, _ = d.open(URL + "&pb=pace", "pb_ram_bm", 0, f"hdr,size={o.size}")
            d.wait("ready", timeout=5)
            d.cmd(f"mark 10 {10 * MB} 1")
            d.cmd(f"mark 11 {10 * MB} 1")
            # Reading 42 MiB from 10 MiB crosses mark+38 MiB (48 MiB) -> pacing engages!
            with concurrent.futures.ThreadPoolExecutor(1) as pool:
                fut = pool.submit(check_read, play, 10 * MB, 42 * MB, 1, o.size)
                # Wait until producer fills ahead of 10 MiB, refresh advancing clock at 10 MiB,
                # verify reader stays paced past mark+38 MiB, then advance mark to 18 MiB to wake it.
                wait_for(lambda: d.stats()["ahead"] >= 8 * MB, 5)
                d.cmd(f"mark 11.5 {10 * MB} 1")
                t_hold = time.monotonic()
                time.sleep(0.35)
                assert not fut.done(), "expected no-USB loopback pacing to hold past mark+38 MiB"
                st = d.stats()
                assert st["ram_only"] == 1 and st["ahead"] >= 8 * MB, st
                d.cmd(f"mark 12 {18 * MB} 1")
                fut.result(timeout=5)
                assert time.monotonic() - t_hold >= 0.30
            d.cmd("close")
            # Reopen at resume=12: must restore retained bookmark data from internal flash!
            play, _ = d.open(URL + "&pb=pace", "pb_ram_bm", 12, f"hdr,size={o.size}")
            st = d.wait("ready", timeout=5)
            assert st["hit"] and st["retained_ahead"] >= 8 * MB, st
            d.cmd("close")

            #    (b) Non-cue linear mark (exact=0) must NEVER pace the reader (no false VBR stall).
            o.reset()
            o.size = 80 * MB
            o.speed = 0
            play, _ = d.open(URL + "&pb=lin", "pb_ram_lin", 0, f"hdr,size={o.size}")
            d.wait("ready", timeout=5)
            d.cmd(f"mark 10 {10 * MB} 0")
            d.cmd(f"mark 11 {10 * MB} 0")
            t0 = time.monotonic()
            check_read(play, 10 * MB, 42 * MB, size=o.size)
            assert time.monotonic() - t0 < 2.0
            d.cmd("close")

            # 3. Retained cache mismatch (ETag changed on fast=1, resume>0): fails with VC_CHANGED (3),
            #    discards the stale entry, and reopening immediately afterwards succeeds with cache ON.
            o.reset()
            o.size = 4 * MB
            o.speed = 0
            play, _ = d.open(URL + "&pb=2", "pb_etag_flip")
            check_read(play, 0, 128 * 1024, size=o.size)
            d.wait("cached", o.size, timeout=5)
            d.cmd("mark 10 0 1")
            d.cmd("close")

            o.version = 2
            play, _ = d.open(URL + "&pb=2", "pb_etag_flip", resume=10)
            err = d.wait("error", timeout=5)
            assert err["error"] == 3, err
            d.cmd("close")

            # Immediate reopen after discard must succeed with the fresh ETag and cache ON.
            play, _ = d.open(URL + "&pb=2", "pb_etag_flip", resume=10)
            d.wait("ready", timeout=5)
            check_read(play, 0, 128 * 1024, version=2, size=o.size)
            assert not d.stats()["error"]
            d.cmd("close")
            # 4. TorBox content-verified header fallback on fast=1: when ETag changes,
            #    switches STRONG->TORBOX, or Last-Modified changes on the EXACT same bytes,
            #    keep playing seamlessly (0 error, 0 reload); reject if tail bytes differ!
            o.reset()
            o.size = 6 * MB
            o.speed = 0
            o.etag = True
            o.etag_override = '"tb-node-1"'
            play, _ = d.open(URL + "&pb=reval", "pb_tb_reval")
            check_read(play, 0, 128 * 1024, size=o.size)
            d.wait("cached", o.size, timeout=5)
            d.cmd(f"mark 30 {2 * MB} 1")
            d.cmd("close")

            # (a) ETag changes across TorBox CDN nodes, same bytes -> seamless hit, no error!
            o.etag_override = '"tb-node-2"'
            play, _ = d.open(URL + "&pb=reval", "pb_tb_reval", resume=30)
            st = d.wait("ready", timeout=5)
            assert st["hit"], st
            check_read(play, 2 * MB, 256 * 1024, size=o.size)
            time.sleep(0.3)
            assert not d.stats()["error"], d.stats()
            d.cmd("close")

            # (b) STRONG -> TORBOX (ETag disappears, Last-Modified appears), same bytes -> seamless!
            o.etag = False
            o.etag_override = None
            o.modified = "Wed, 31 Dec 2026 07:00:00 GMT"
            play, _ = d.open(URL + "&pb=reval", "pb_tb_reval", resume=30)
            st = d.wait("ready", timeout=5)
            assert st["hit"], st
            check_read(play, 2 * MB, 256 * 1024, size=o.size)
            time.sleep(0.3)
            assert not d.stats()["error"], d.stats()
            d.cmd("close")

            # (c) Last-Modified changes on TORBOX, same bytes -> seamless!
            o.modified = "Wed, 31 Dec 2026 08:00:00 GMT"
            play, _ = d.open(URL + "&pb=reval", "pb_tb_reval", resume=30)
            st = d.wait("ready", timeout=5)
            assert st["hit"], st
            check_read(play, 2 * MB, 256 * 1024, size=o.size)
            time.sleep(0.3)
            assert not d.stats()["error"], d.stats()
            d.cmd("close")

            # (d) Changed ETag + actually mutated tail byte -> MUST reject with VC_CHANGED (3)!
            bad = bytearray(payload(0, o.size, 1))
            bad[-1024] ^= 0xFF
            o.data = bytes(bad)
            o.etag = True
            o.etag_override = '"tb-node-bad"'
            play, _ = d.open(URL + "&pb=reval", "pb_tb_reval", resume=30)
            err = d.wait("error", timeout=5)
            assert err["error"] == 3, err
            d.cmd("close")
            d.clear()
        finally:
            d.cmd("usb 1")
    print("passed no-USB tiny side_read non-split, bookmark pacing/linear guard, and VC_CHANGED discard+fresh-reopen", flush=True)


def run():
    o = Origin()
    try:
        with tempfile.TemporaryDirectory(dir=os.getcwd()) as root:
            basic(o, root)
            failures(o, root)
            identity(o, root)
            races(o, root)
            watch_and_reopen(o, root)
            playback_tap(o, root)
            scheduling(o, root)
            rolling(o, root)
            wi014_wi015(o, root)
            torbox_30day_bg_renewal(o, root)
            early_tail_tb_cdn(o, root)
            playback_stutter_fixes(o, root)
    finally:
        o.finish()


if __name__ == "__main__":
    run()
