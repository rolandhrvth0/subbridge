"""SubBridge usage statistics receiver (for the VPS, behind nginx at /subbridge/t).

Stores each accepted summary as one JSON line in a file per month. Keeps no IP address, no headers: only the
fields listed in FIELDS, size-limited and type-checked. `python3 sb_stats_server.py --report` prints a summary.
Standard library only. Run: python3 sb_stats_server.py --port 3290 --dir /var/lib/sb-stats
"""
import argparse
import json
import time
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

FIELDS = {"v": int, "id": str, "app": str, "os": str, "os_ver": str, "arch": str, "minutes": (int, float),
          "lang": str, "modes": list, "lines": dict, "latency_ms": (dict, type(None)), "ocr_ms": (dict, type(None)),
          "read_fps": (dict, type(None)), "gpu": str}
MAX_BODY = 4096


def clean(d):
    if not isinstance(d, dict) or not isinstance(d.get("id"), str) or not 8 <= len(d["id"]) <= 64:
        return None
    out = {k: d[k] for k, t in FIELDS.items() if k in d and isinstance(d[k], t)}
    out = {k: (v[:40] if isinstance(v, str) else v) for k, v in out.items()}
    out["lines"] = {str(k)[:20]: int(v) for k, v in list(out.get("lines", {}).items())[:20]
                    if isinstance(v, int) and 0 <= v < 10**7}
    out["modes"] = [str(m)[:30] for m in out.get("modes", [])[:10]]
    out["t"] = int(time.time()) // 3600 * 3600          # hour only
    return out


class H(BaseHTTPRequestHandler):
    dir: Path

    def log_message(self, *a):
        pass

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        if self.path.rstrip("/") not in ("", "/t", "/subbridge/t") or not 0 < n <= MAX_BODY:
            self.send_response(400); self.end_headers(); return
        try:
            rec = clean(json.loads(self.rfile.read(n)))
        except ValueError:
            rec = None
        if rec:
            with open(self.dir / time.strftime("stats-%Y-%m.jsonl"), "a", encoding="utf-8") as f:
                f.write(json.dumps(rec, separators=(",", ":")) + "\n")
        self.send_response(204 if rec else 400)
        self.end_headers()


def report(d: Path):
    recs = [json.loads(l) for f in sorted(d.glob("stats-*.jsonl")) for l in open(f, encoding="utf-8")]
    users = {r["id"] for r in recs}
    lat = sorted(r["latency_ms"]["avg"] for r in recs if r.get("latency_ms"))
    lines = Counter()
    for r in recs:
        lines.update(r.get("lines", {}))
    print(f"summaries {len(recs)}  users {len(users)}")
    print("os", Counter(r.get("os") for r in recs).most_common(), " app", Counter(r.get("app") for r in recs).most_common(5))
    print("gpu", Counter(r.get("gpu") for r in recs).most_common(), " modes", Counter(m for r in recs for m in r.get("modes", [])).most_common())
    if lat:
        print(f"Game View latency ms: median {lat[len(lat)//2]}  p90 {lat[int(len(lat)*0.9)]}")
    tot = sum(lines.values()) or 1
    print("translation sources", {k: f"{100*v/tot:.0f}%" for k, v in lines.most_common()})


if __name__ == "__main__":
    a = argparse.ArgumentParser()
    a.add_argument("--port", type=int, default=3290)
    a.add_argument("--dir", default="/var/lib/sb-stats")
    a.add_argument("--report", action="store_true")
    o = a.parse_args()
    d = Path(o.dir); d.mkdir(parents=True, exist_ok=True)
    if o.report:
        report(d)
    else:
        H.dir = d
        ThreadingHTTPServer(("127.0.0.1", o.port), H).serve_forever()
