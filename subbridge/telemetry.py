"""Anonymous usage statistics, strictly opt-in (asked once on first start, off by default, Settings -> General).

What is sent (and only when the user said yes): a random ID made when it is turned on (new each time it is turned
on again), app version, operating system, GPU vendor, which modes were used, how long the session was, the reading
speed, the Game View's measured card-to-screen latency and where the translated lines came from (game memory,
offline model, online service ...), as counts. Never: pictures, audio, subtitle text, translations, names, keys,
IP-based location (the server stores no IP addresses).

Summaries are kept in memory and sent at most every 6 hours and when the app closes. Network errors are ignored.
"""
from __future__ import annotations

import json
import logging
import platform
import threading
import time
import urllib.request
import uuid

from .branding import VERSION

log = logging.getLogger("subbridge.telemetry")

ENDPOINT = "https://rolandhrvth.hu/subbridge/t"
SEND_EVERY = 6 * 3600
_MAX_SAMPLES = 4000


class _Stats:
    def __init__(self):
        self.lock = threading.Lock()
        self.settings = None
        self._reset()
        self._last_send = time.monotonic()

    def _reset(self):
        self.t0 = time.monotonic()
        self.lines: dict[str, int] = {}
        self.latency: list[float] = []
        self.ocr_ms: list[float] = []
        self.fps: list[float] = []
        self.modes: set[str] = set()
        self.extra: dict[str, str] = {}

    # ------------------------------------------------------------------ collecting (cheap, always safe to call)
    def enabled(self) -> bool:
        return bool(self.settings is not None and self.settings.telemetry and self.settings.telemetry_id)

    def line(self, source: str):
        """A translated line and where its translation came from ("tm", "own", "argos", "deepl", "vit" ...)."""
        if self.enabled():
            with self.lock:
                self.lines[source] = self.lines.get(source, 0) + 1

    def reading(self, fps: float, ocr_ms: float):
        if self.enabled():
            with self.lock:
                if len(self.fps) < _MAX_SAMPLES:
                    self.fps.append(round(fps, 1))
                    self.ocr_ms.append(round(ocr_ms, 1))

    def latency_ms(self, avg: float):
        if self.enabled() and 0 < avg < 2000:
            with self.lock:
                if len(self.latency) < _MAX_SAMPLES:
                    self.latency.append(round(avg, 1))

    def mode(self, name: str):
        if self.enabled():
            with self.lock:
                self.modes.add(name)

    def info(self, key: str, value: str):
        """Coarse facts like the GPU vendor ("amd", "nvidia", "intel", "apple")."""
        if self.enabled():
            with self.lock:
                self.extra[key] = str(value)[:40]

    # ------------------------------------------------------------------ sending
    @staticmethod
    def _summary(v: list[float]) -> dict | None:
        if not v:
            return None
        s = sorted(v)
        pick = lambda q: s[min(len(s) - 1, int(q * len(s)))]  # noqa: E731
        return {"n": len(s), "avg": round(sum(s) / len(s), 1), "p50": pick(0.5), "p95": pick(0.95)}

    def payload(self) -> dict:
        with self.lock:
            return {
                "v": 1, "id": self.settings.telemetry_id if self.settings else "",
                "app": VERSION, "os": platform.system().lower(), "os_ver": platform.release()[:20],
                "arch": platform.machine().lower(), "minutes": round((time.monotonic() - self.t0) / 60, 1),
                "lang": getattr(self.settings, "language", ""), "modes": sorted(self.modes),
                "lines": dict(self.lines), "latency_ms": self._summary(self.latency),
                "ocr_ms": self._summary(self.ocr_ms), "read_fps": self._summary(self.fps), **self.extra,
            }

    def send(self, wait: bool = False):
        if not self.enabled():
            return
        body = json.dumps(self.payload()).encode()
        with self.lock:
            self._reset()
        self._last_send = time.monotonic()

        def post():
            try:
                req = urllib.request.Request(ENDPOINT, body, {"Content-Type": "application/json",
                                                              "User-Agent": f"SubBridge/{VERSION}"})
                urllib.request.urlopen(req, timeout=8).close()
            except Exception as e:  # noqa: BLE001 – statistics never disturb the app
                log.debug("statistics not sent: %s", e)
        t = threading.Thread(target=post, daemon=True, name="telemetry")
        t.start()
        if wait:
            t.join(8)

    def tick(self):
        """Called now and then (e.g. from a 10-minute GUI timer): sends when SEND_EVERY has passed."""
        if self.enabled() and time.monotonic() - self._last_send > SEND_EVERY:
            self.send()


stats = _Stats()


def attach(settings):
    stats.settings = settings


def set_enabled(settings, on: bool):
    """Turning it on makes a fresh random ID; turning it off forgets it (and drops what was collected)."""
    settings.telemetry_asked = True
    if on and not settings.telemetry:
        settings.telemetry_id = uuid.uuid4().hex
    if not on:
        settings.telemetry_id = ""
        with stats.lock:
            stats._reset()
    settings.telemetry = on
