"""VI Translator mode: VI Translator's open-source core (AGPL-3.0-only) inside SubBridge.

The reading, the reviewed translations, the timing and the look are VI Translator's own (its core runs in
the vit-bridge helper in vit-bridge/, AGPL-3.0, built against vi-translator-client-core); SubBridge only supplies
the picture, its own translator for lines VI Translator has no translation for (Hungarian has no free
offline model there), and the window the overlay page is shown in.

  SubBridge frames --(/dev/shm/sb-vit.frame)--> vit-bridge --(JSON lines)--> events
  vit-bridge --(POST /translate, LibreTranslate format)--> SubBridge translator (TM, DeepL, offline)
  vit-bridge TV page (transparent) --> VitOverlay window over the Game View picture
"""
from __future__ import annotations

import json
import logging
import mmap
import os
import shutil
import struct
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import numpy as np

log = logging.getLogger("subbridge.vit")

DATA = Path(os.environ.get("XDG_DATA_HOME", str(Path.home() / ".local" / "share"))) / "subbridge" / "vit"
FRAMES = "/dev/shm/sb-vit.frame"
VIEW_PORT = 8793
LIBRE_PORT = 8794
FEED_FPS = 30


def binary() -> Path | None:
    """vit-bridge: SB_VIT_BIN, the packaged copy (resources/vit), a source checkout's packaging/vit or
    vit-bridge/target/release, else one installed into the data folder. A packaged data file may lose its +x bit:
    then it is copied into the data folder once."""
    from .paths import resource_dir
    env = os.environ.get("SB_VIT_BIN")
    root = Path(__file__).resolve().parents[1]
    for c in ([Path(env)] if env else []) + [resource_dir() / "vit" / "vit-bridge",
                                              root / "packaging" / "vit" / "vit-bridge",
                                              root / "vit-bridge" / "target" / "release" / "vit-bridge",
                                              DATA / "vit-bridge"]:
        if not c.is_file():
            continue
        if os.access(c, os.X_OK):
            return c
        dst = DATA / "vit-bridge"
        try:
            DATA.mkdir(parents=True, exist_ok=True)
            if not dst.is_file() or dst.stat().st_size != c.stat().st_size:
                shutil.copy2(c, dst)
            dst.chmod(0o755)
            return dst
        except OSError:
            continue
    return None


_RUNS: dict = {}


def _env() -> dict:
    """The bridge uses the system Tesseract 5 / Leptonica. A packaged app points LD_LIBRARY_PATH at its own
    (older, build-system) libraries: give the bridge the user's original library path instead."""
    env = dict(os.environ)
    if getattr(__import__("sys"), "frozen", False):
        orig = env.pop("LD_LIBRARY_PATH_ORIG", None)
        if orig:
            env["LD_LIBRARY_PATH"] = orig
        else:
            env.pop("LD_LIBRARY_PATH", None)
    return env


def _runs(path) -> bool:
    """The bridge links the system Tesseract 5 / Leptonica: on a system without them (or with an older C library)
    the loader refuses it. Try it once (it exits at once on a bad --check-pack) and remember the answer, so the
    app quietly uses its own engine there instead of a broken VI mode."""
    key = str(path)
    if key not in _RUNS:
        try:
            r = subprocess.run([key, "--check-pack", os.devnull, "gta6", "hu", "0"], capture_output=True,
                               timeout=10, env=_env())
            err = (r.stderr or b"").decode("utf-8", "replace")
            _RUNS[key] = r.returncode != 127 and "error while loading shared libraries" not in err \
                and "GLIBC_" not in err
        except Exception:  # noqa: BLE001
            _RUNS[key] = False
        if not _RUNS[key]:
            log.warning("VI Translator core cannot run on this system; using SubBridge's own engine")
    return _RUNS[key]


def available() -> bool:
    if os.environ.get("SB_VIT", "1") == "0":
        return False
    b = binary()
    return b is not None and _runs(b)


class FrameFeed:
    """64-byte header (magic 'SBV1', active slot u32, seq u64, w u32, h u32) + two RGBA slots."""

    def __init__(self, path=FRAMES, max_w=3840, max_h=2160):
        self.slot_len = max_w * max_h * 4
        size = 64 + 2 * self.slot_len
        fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o600)
        os.ftruncate(fd, size)
        self.mm = mmap.mmap(fd, size)
        os.close(fd)
        self.seq, self.active = 0, 0
        self.mm[0:4] = b"SBV1"

    def write_rgb(self, rgb: np.ndarray) -> bool:
        h, w = rgb.shape[:2]
        n = w * h * 4
        if n > self.slot_len:
            return False
        slot = 1 - self.active
        start = 64 + slot * self.slot_len
        dst = np.frombuffer(self.mm, np.uint8, n, start).reshape(h, w, 4)
        try:
            # SIMD conversion straight into the shared slot: ~0.8 ms at 1440p instead of ~20 ms with numpy
            import cv2
            cv2.cvtColor(np.ascontiguousarray(rgb), cv2.COLOR_RGB2RGBA, dst=dst)
        except Exception:  # noqa: BLE001
            dst[..., :3] = rgb
            dst[..., 3] = 255
        self.seq += 1
        self.mm[16:24] = struct.pack("<II", w, h)
        self.mm[8:16] = struct.pack("<Q", self.seq)
        self.mm[4:8] = struct.pack("<I", slot)
        self.active = slot
        return True

    def close(self):
        try:
            self.mm.close()
        except Exception:  # noqa: BLE001
            pass


class _LibreHandler(BaseHTTPRequestHandler):
    translate = None          # set per server: fn(list[str]) -> list[str]

    def log_message(self, *a):
        pass

    def do_POST(self):
        if self.path.rstrip("/") != "/translate":
            self.send_error(404)
            return
        try:
            body = json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")
            q = body.get("q", [])
            texts = q if isinstance(q, list) else [q]
            out = type(self).translate(texts)
            res = {"translatedText": out if isinstance(q, list) else out[0]}
            data = json.dumps(res, ensure_ascii=False).encode()
            self.send_response(200)
        except Exception as e:  # noqa: BLE001
            log.warning("vit translate failed: %s", e)
            data = json.dumps({"error": str(e)}).encode()
            self.send_response(500)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)


class VitCore:
    """The vit-bridge process, the frame feed and SubBridge's translator endpoint."""

    def __init__(self, translate_fn, on_status=lambda msg: None, on_line=lambda ev: None):
        self.translate_fn = translate_fn
        self.on_status, self.on_line = on_status, on_line
        self.viewer_url: str | None = None
        self.proc: subprocess.Popen | None = None
        self.feed: FrameFeed | None = None
        self._http: ThreadingHTTPServer | None = None
        self._ready = threading.Event()

    # SubBridge's translator for what VI Translator doesn't know (its "libre" service)
    def _translate(self, texts):
        return [self.translate_fn(t) for t in texts]

    def _use_our_translator(self):
        cfg_path = DATA / "config.json"
        try:
            c = json.loads(cfg_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            c = {}
        want = {"engine": "libre", "libre_url": f"http://127.0.0.1:{LIBRE_PORT}", "libre_key": "", "lan_page": False}
        if any(c.get(k) != v for k, v in want.items()):
            c.update(want)
            cfg_path.write_text(json.dumps(c, indent=2, ensure_ascii=False), encoding="utf-8")

    def start(self):
        if self.proc and self.proc.poll() is None:
            return
        handler = type("H", (_LibreHandler,), {"translate": staticmethod(self._translate)})
        self._http = ThreadingHTTPServer(("127.0.0.1", LIBRE_PORT), handler)
        threading.Thread(target=self._http.serve_forever, daemon=True, name="vit-libre").start()
        self._use_our_translator()
        DATA.mkdir(parents=True, exist_ok=True)
        self.feed = FrameFeed()
        from .capture.device import _die_with_parent
        env = _env()
        self.proc = subprocess.Popen([str(binary()), "--data", str(DATA), "--frames", FRAMES, "--port", str(VIEW_PORT)],
                                     env=env,
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=open(DATA / "vit-bridge.log", "a"), text=True, bufsize=1,
                                     preexec_fn=_die_with_parent)
        threading.Thread(target=self._reader, daemon=True, name="vit-reader").start()

    def _reader(self):
        for line in self.proc.stdout:
            try:
                e = json.loads(line)
            except ValueError:
                continue
            ev, p = e.get("event"), e.get("payload")
            if ev == "viewer":
                self.viewer_url = p.get("url")
                self._ready.set()
            elif ev == "status-msg":
                self.on_status(str(p))
            elif ev == "translation":
                self.on_line(p)
        self._ready.set()

    def wait_viewer(self, timeout=10.0) -> str | None:
        self._ready.wait(timeout)
        return self.viewer_url

    def put(self, rgb: np.ndarray):
        if self.feed is not None:
            self.feed.write_rgb(rgb)

    def stop(self):
        if self.proc and self.proc.poll() is None:
            try:
                self.proc.stdin.write("quit\n")
                self.proc.stdin.flush()
                self.proc.wait(timeout=3)
            except Exception:  # noqa: BLE001
                self.proc.kill()
        self.proc = None
        if self._http:
            self._http.shutdown()
            self._http.server_close()
            self._http = None
        if self.feed:
            self.feed.close()
            self.feed = None
        self.viewer_url = None
        self._ready.clear()


def make_overlay(url: str, rect_fn):
    """A click-through, transparent, always-on-top window showing VI Translator's own overlay page, kept on
    the game picture's rectangle (rect_fn() -> (x, y, w, h) on screen, or None to hide)."""
    from PySide6.QtCore import QTimer, Qt, QUrl
    from PySide6.QtGui import QColor
    from PySide6.QtWebEngineCore import QWebEnginePage
    from PySide6.QtWebEngineWidgets import QWebEngineView
    from PySide6.QtWidgets import QWidget, QVBoxLayout

    class VitOverlay(QWidget):
        def __init__(self):
            super().__init__(None, Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint | Qt.Tool
                             | Qt.WindowTransparentForInput | Qt.X11BypassWindowManagerHint)
            self.setAttribute(Qt.WA_TranslucentBackground)
            self.setAttribute(Qt.WA_ShowWithoutActivating)
            self.setAttribute(Qt.WA_TransparentForMouseEvents)
            lay = QVBoxLayout(self)
            lay.setContentsMargins(0, 0, 0, 0)
            self.view = QWebEngineView(self)
            self.view.page().setBackgroundColor(QColor(0, 0, 0, 0))
            self.view.setAttribute(Qt.WA_TranslucentBackground)
            self.view.setAttribute(Qt.WA_TransparentForMouseEvents)
            lay.addWidget(self.view)
            self.view.load(QUrl(url))
            self._rect = None
            self.timer = QTimer(self, interval=250, timeout=self._follow)
            self.timer.start()
            self._follow()

        def _follow(self):
            r = rect_fn()
            if not r:
                if self.isVisible():
                    self.hide()
                return
            r = tuple(int(v) for v in r)
            if r != self._rect:
                self._rect = r
                self.setGeometry(*r)
            if not self.isVisible():
                self.show()
            self.raise_()

        def stop(self):
            self.timer.stop()
            self.close()
            self.deleteLater()

    w = VitOverlay()
    return w


def install_binary(src: str | Path):
    """Copy a freshly built vit-bridge into SubBridge's data folder."""
    DATA.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, DATA / "vit-bridge")
