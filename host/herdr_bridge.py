#!/usr/bin/env python3
"""Event-driven bridge: hc events --json -> ARCS-Mini3 Herdr 2x2 TPS pet LCD via ADB TCP 5037."""

from __future__ import annotations

import argparse
from collections import Counter
from datetime import datetime
import json
import math
import os
import queue
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from typing import NamedTuple
import wave

DEFAULT_SERIAL = "6d7b101a1630c7a5"
DEFAULT_ADB_HOST = "127.0.0.1"
DEFAULT_ADB_PORT = 5037
MAX_SLOTS = 4
MAX_NAME_LEN = 10
DEFAULT_SKIN = "gemini"
RECONNECT_DELAY_S = 2.0
TPS_POLL_INTERVAL_S = 2.0
TPS_HYSTERESIS_X10 = 30  # >= 3.0 tok/s change
ELAPSED_TOLERANCE_S = 3.0
SYSMON_POLL_INTERVAL_S = 2.0
SYSMON_CPU_HYSTERESIS = 2  # >= 2% change
SYSMON_MEM_HYSTERESIS = 1  # >= 1% change
AGY_FG_REFRESH_COOLDOWN_S = 30.0

STATE_PRIORITY = {
    "blocked": 0,
    "working": 1,
    "done": 2,
    "idle": 3,
}

STATE_MAP = {
    "working": "working",
    "running": "working",
    "busy": "working",
    "blocked": "blocked",
    "waiting": "blocked",
    "input": "blocked",
    "needs_input": "blocked",
    "permission": "blocked",
    "error": "blocked",
    "done": "done",
    "completed": "done",
    "idle": "idle",
}

RELEVANT_EVENTS = {"status", "created", "restarted", "finished", "lost", "removed", "labels"}

_SANITIZE_RE = re.compile(r"[^A-Za-z0-9._:/-]+")
_DASH_RE = re.compile(r"-+")
_TPS_RE = re.compile(r"(\d+(?:\.\d+)?)\s*(?:tok/s|tokens/s|t/s)", re.IGNORECASE)
_UUID_RE = re.compile(r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}", re.IGNORECASE)
# Strictly match MODEL names only — never match agent harness names (codex/agy/antigravity/omp/openai).
_SKIN_PATTERNS = [
    ("deepseek", re.compile(r"deepseek", re.IGNORECASE)),
    ("glm", re.compile(r"\bglm\b|glm[-_0-9]|chatglm|zhipu", re.IGNORECASE)),
    ("gpt", re.compile(r"\bgpt\b|gpt[-_0-9]|\bo[134]\b", re.IGNORECASE)),
    ("gemini", re.compile(r"gemini|neon|helium|carbon|hydrogen", re.IGNORECASE)),
    ("claude", re.compile(r"claude|sonnet|opus|haiku", re.IGNORECASE)),
    ("qwen", re.compile(r"\bqwen\b|qwen[-_0-9]|\bqwq\b|qwq[-_0-9]", re.IGNORECASE)),
    ("kimi", re.compile(r"\bkimi\b|kimi[-_0-9]|moonshot", re.IGNORECASE)),
    ("minimax", re.compile(r"minimax|\babab[-_0-9]", re.IGNORECASE)),
    ("grok", re.compile(r"\bgrok\b|grok[-_0-9]", re.IGNORECASE)),
    ("doubao", re.compile(r"doubao", re.IGNORECASE)),
    ("mistral", re.compile(r"mistral|mixtral|codestral|devstral|pixtral", re.IGNORECASE)),
    ("llama", re.compile(r"\bllama\b|llama[-_0-9]", re.IGNORECASE)),
]
MAGPIE_USAGE_PATH = os.path.expanduser("~/.config/magpie/usage.jsonl")
MAGPIE_INIT_TAIL_BYTES = 65536
MAGPIE_AGENT_MAX_AGE_S = 120.0

AGY_BRAIN_DIR = os.path.expanduser("~/.gemini/antigravity-cli/brain")
AGY_TAIL_BYTES = 65536
AGY_MAX_AGE_S = 120.0
AGY_PID_CACHE_TTL_S = 10.0
_AGY_FD_LOCK_RE = re.compile(
    r"antigravity-cli/presence/([0-9a-f-]{36})\.lock",
    re.IGNORECASE,
)
_AGY_FD_DB_RE = re.compile(
    r"antigravity-cli/conversations/([0-9a-f-]{36})\.db",
    re.IGNORECASE,
)
_CONV_ARG_RE = re.compile(
    r"--conversation(?:=|\s+)([0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12})",
    re.IGNORECASE,
)
_SESSION_LOCK_RE = re.compile(
    r"(?:\.codex/thread-writer-locks/|\.omp/run/session-owners/|antigravity-cli/presence/)([0-9a-f-]{36})\.lock",
    re.IGNORECASE,
)
_SESSION_FILE_RE = re.compile(
    r"(?:\.codex/sessions/.*-|\.omp/agent/sessions/.*_|antigravity-cli/conversations/)([0-9a-f-]{36})\.(?:jsonl|db)",
    re.IGNORECASE,
)
_FRAC_SEC_RE = re.compile(r"\.(\d+)")


class Slot(NamedTuple):
    state: str
    name: str
    skin: str
    tps_x10: int
    addr: str
    working_since: float | None

    @property
    def elapsed_s(self) -> int:
        if self.state != "working" or self.working_since is None:
            return 0
        return max(0, int(time.monotonic() - self.working_since))


EMPTY_SLOT = Slot("empty", "-", DEFAULT_SKIN, 0, "", None)


def _parse_magpie_ts(raw: object) -> float | None:
    if not isinstance(raw, str) or not raw:
        return None
    s = raw.replace("Z", "+00:00")
    s = _FRAC_SEC_RE.sub(lambda m: "." + m.group(1)[:6].ljust(6, "0"), s, count=1)
    try:
        return datetime.fromisoformat(s).timestamp()
    except ValueError:
        return None


class MagpieUsageTailer:
    """Incrementally tails ~/.config/magpie/usage.jsonl for real TPS and routed model name."""

    def __init__(self, path: str = MAGPIE_USAGE_PATH) -> None:
        self.path = path
        self._inode: int | None = None
        self._offset = 0
        self.by_session: dict[str, tuple[str, int, float]] = {}
        self.by_agent: dict[str, tuple[str, int, float]] = {}
        self._pid_cache: dict[int, tuple[str, float]] = {}
        self._fg_refresh_ts: dict[str, float] = {}
        self.poll(initial=True)

    def _refresh_foreground(self, term: dict) -> bool:
        addr = str(term.get("address") or "")
        if not addr:
            return False
        now = time.monotonic()
        last = self._fg_refresh_ts.get(addr, 0.0)
        if last > 0.0 and (now - last) < AGY_FG_REFRESH_COOLDOWN_S:
            return False
        self._fg_refresh_ts[addr] = now
        detail = _fetch_hc_terminal(addr)
        if detail and isinstance(detail.get("foreground"), dict):
            term["foreground"] = detail["foreground"]
            return True
        return False

    def _resolve_pid_session(self, term: dict, allow_refresh: bool = True) -> str:
        fg = term.get("foreground")
        pid = fg.get("pid") if isinstance(fg, dict) else None
        if not isinstance(pid, int) or pid <= 0:
            if allow_refresh and self._refresh_foreground(term):
                return self._resolve_pid_session(term, allow_refresh=False)
            return ""

        now = time.monotonic()
        cached = self._pid_cache.get(pid)
        if cached is not None and (now - cached[1]) < AGY_PID_CACHE_TTL_S:
            return cached[0]

        sid = ""
        file_sid = ""
        fd_dir = f"/proc/{pid}/fd"
        try:
            entries = os.listdir(fd_dir)
        except OSError:
            self._pid_cache.pop(pid, None)
            if allow_refresh and self._refresh_foreground(term):
                return self._resolve_pid_session(term, allow_refresh=False)
            return ""

        for entry in entries:
            try:
                target = os.readlink(f"{fd_dir}/{entry}")
            except OSError:
                continue
            m_lock = _SESSION_LOCK_RE.search(target)
            if m_lock:
                sid = m_lock.group(1).lower()
                break
            if not file_sid:
                m_file = _SESSION_FILE_RE.search(target)
                if m_file:
                    file_sid = m_file.group(1).lower()

        if not sid:
            sid = file_sid

        if sid:
            self._pid_cache[pid] = (sid, now)
        else:
            self._pid_cache.pop(pid, None)
        return sid

    @staticmethod
    def _norm_agent(raw: object) -> str:
        if not isinstance(raw, str):
            return ""
        s = raw.strip().lower()
        if s in ("agy", "antigravity"):
            return "antigravity"
        return s

    def _ingest_line(self, line: str, fallback_ts: float) -> None:
        line = line.strip()
        if not line:
            return
        try:
            rec = json.loads(line)
        except json.JSONDecodeError:
            return
        if not isinstance(rec, dict) or rec.get("status") != 200:
            return
        out_tok = rec.get("out") or 0
        if not isinstance(out_tok, (int, float)) or out_tok <= 0:
            return

        total_ms = rec.get("ms") or 0
        ttft_ms = rec.get("ttft_ms") or 0
        flow_ms = rec.get("flow_ms") or 0
        reasoning_tok = rec.get("reasoning") or 0
        first_text_ms = rec.get("first_text_ms") or 0

        if not isinstance(total_ms, (int, float)):
            total_ms = 0
        if not isinstance(ttft_ms, (int, float)):
            ttft_ms = 0
        if not isinstance(flow_ms, (int, float)):
            flow_ms = 0
        if not isinstance(reasoning_tok, (int, float)):
            reasoning_tok = 0
        if not isinstance(first_text_ms, (int, float)):
            first_text_ms = 0

        # For reasoning models, `out` includes hidden reasoning tokens while `flow_ms`
        # only covers visible text streaming after `first_text_ms`.
        has_reasoning = (reasoning_tok > 0) or (ttft_ms > 0 and first_text_ms > ttft_ms + 1000)
        if has_reasoning:
            if total_ms > ttft_ms > 0:
                dur_ms = total_ms - ttft_ms
            else:
                dur_ms = total_ms
        elif flow_ms > 0:
            dur_ms = flow_ms
        elif total_ms > ttft_ms > 0:
            dur_ms = total_ms - ttft_ms
        else:
            dur_ms = total_ms

        if dur_ms <= 0:
            return

        tps_x10 = int(round(float(out_tok) * 10000.0 / float(dur_ms)))
        tps_x10 = max(0, min(60000, tps_x10))
        model_text = f"{rec.get('req') or ''} {rec.get('model') or ''}".strip()
        skin = _match_skin_text(model_text) or ""
        parsed_ts = _parse_magpie_ts(rec.get("t"))
        ts = parsed_ts if parsed_ts is not None else fallback_ts

        for key in ("session", "native_session"):
            sid = rec.get(key)
            if isinstance(sid, str) and sid:
                self.by_session[sid.lower()] = (skin, tps_x10, ts)

        agent = self._norm_agent(rec.get("agent"))
        if agent:
            self.by_agent[agent] = (skin, tps_x10, ts)

    def poll(self, initial: bool = False) -> None:
        try:
            st = os.stat(self.path)
        except OSError:
            return
        if self._inode != st.st_ino or st.st_size < self._offset:
            self._inode = st.st_ino
            self._offset = max(0, st.st_size - MAGPIE_INIT_TAIL_BYTES) if initial else 0
            discard_first_partial = initial and self._offset > 0
        else:
            discard_first_partial = False

        if st.st_size <= self._offset:
            return

        now = time.time()
        try:
            with open(self.path, "r", encoding="utf-8", errors="replace") as f:
                f.seek(self._offset)
                if discard_first_partial:
                    f.readline()
                while True:
                    pos = f.tell()
                    line = f.readline()
                    if not line:
                        break
                    if not line.endswith("\n"):
                        f.seek(pos)
                        break
                    self._ingest_line(line, now)
                self._offset = f.tell()
        except OSError:
            return

    def lookup(self, term: dict, screen_tail: str, is_working: bool) -> tuple[str, int]:
        now = time.time()

        # 1) Exact match via /proc/<pid>/fd session UUID (codex/omp/agy)
        pid_sid = self._resolve_pid_session(term)
        if pid_sid:
            hit = self.by_session.get(pid_sid)
            if hit:
                age = now - hit[2]
                tps = hit[1] if (is_working and age <= MAGPIE_AGENT_MAX_AGE_S) else 0
                return hit[0], tps
            # Do NOT fall back to by_agent when we know this terminal's exact session UUID,
            # to avoid borrowing TPS/model from a concurrent sibling session.
            return "", 0

        # 2) Match by session UUID from argv or screen footer
        haystacks: list[str] = []
        fg = term.get("foreground")
        if isinstance(fg, dict) and isinstance(fg.get("argv"), list):
            haystacks.append(" ".join(str(x) for x in fg["argv"]))
        if isinstance(term.get("argv"), list):
            haystacks.append(" ".join(str(x) for x in term["argv"]))
        if screen_tail:
            haystacks.append(screen_tail)

        for text in haystacks:
            for sid in _UUID_RE.findall(text):
                hit = self.by_session.get(sid.lower())
                if hit:
                    age = now - hit[2]
                    tps = hit[1] if (is_working and age <= MAGPIE_AGENT_MAX_AGE_S) else 0
                    return hit[0], tps

        # 3) Fallback to recent entry for the same agent name (only when no session UUID is known)
        agent = self._norm_agent(_extract_agent(term))
        if agent:
            hit = self.by_agent.get(agent)
            if hit:
                age = now - hit[2]
                tps = hit[1] if (is_working and age <= MAGPIE_AGENT_MAX_AGE_S) else 0
                return hit[0], tps

        return "", 0


def _is_agy_term(term: dict) -> bool:
    agent = _extract_agent(term).strip().lower()
    if agent in ("agy", "antigravity"):
        return True
    fg = term.get("foreground")
    if isinstance(fg, dict):
        name = str(fg.get("name") or "").strip().lower()
        if name in ("agy", "antigravity"):
            return True
        argv = fg.get("argv")
        if isinstance(argv, list) and argv:
            if os.path.basename(str(argv[0])).lower() in ("agy", "antigravity"):
                return True
    return False


def _parse_iso_ts(raw: object) -> float | None:
    if not isinstance(raw, str) or not raw:
        return None
    try:
        return datetime.fromisoformat(raw.replace("Z", "+00:00")).timestamp()
    except ValueError:
        return None


class SystemStatsReader:
    """Zero-subprocess host CPU/memory reader backed by /proc/stat and /proc/meminfo."""

    def __init__(self) -> None:
        self._prev_total = 0
        self._prev_idle = 0
        snap = self._read_cpu_times()
        if snap is not None:
            self._prev_total, self._prev_idle = snap

    @staticmethod
    def _read_cpu_times() -> tuple[int, int] | None:
        try:
            with open("/proc/stat", "r", encoding="ascii") as f:
                line = f.readline()
        except OSError:
            return None
        parts = line.split()
        if len(parts) < 5 or parts[0] != "cpu":
            return None
        try:
            vals = [int(x) for x in parts[1:]]
        except ValueError:
            return None
        total = sum(vals)
        idle = vals[3] + (vals[4] if len(vals) > 4 else 0)
        return total, idle

    @staticmethod
    def _read_mem_pct() -> int | None:
        total_kb = 0
        avail_kb = -1
        free_kb = 0
        buffers_kb = 0
        cached_kb = 0
        try:
            with open("/proc/meminfo", "r", encoding="ascii") as f:
                for line in f:
                    if line.startswith("MemTotal:"):
                        total_kb = int(line.split()[1])
                    elif line.startswith("MemAvailable:"):
                        avail_kb = int(line.split()[1])
                    elif line.startswith("MemFree:"):
                        free_kb = int(line.split()[1])
                    elif line.startswith("Buffers:"):
                        buffers_kb = int(line.split()[1])
                    elif line.startswith("Cached:"):
                        cached_kb = int(line.split()[1])
        except (OSError, ValueError, IndexError):
            return None
        if total_kb <= 0:
            return None
        if avail_kb < 0:
            avail_kb = free_kb + buffers_kb + cached_kb
        used_kb = max(0, total_kb - max(0, avail_kb))
        pct = int(round(used_kb * 100.0 / total_kb))
        return max(0, min(100, pct))

    def sample(self) -> tuple[int, int] | None:
        snap = self._read_cpu_times()
        mem_pct = self._read_mem_pct()
        if snap is None or mem_pct is None:
            return None
        total, idle = snap
        dt = total - self._prev_total
        di = idle - self._prev_idle
        self._prev_total = total
        self._prev_idle = idle
        if dt <= 0:
            cpu_pct = 0
        else:
            cpu_pct = int(round((dt - di) * 100.0 / dt))
            cpu_pct = max(0, min(100, cpu_pct))
        return cpu_pct, mem_pct

    def sample_once(self) -> tuple[int, int] | None:
        time.sleep(0.15)
        return self.sample()


class AgyLocalTranscriptReader:
    """Reads local agy transcript.jsonl for live model name and estimated TPS."""

    def __init__(self, brain_dir: str = AGY_BRAIN_DIR) -> None:
        self.brain_dir = brain_dir
        self._pid_cache: dict[int, tuple[str, float]] = {}
        self._fg_refresh_ts: dict[str, float] = {}
        # conv_id -> (st_ino, mtime_ns, size, skin, tps_x10, resp_ts)
        self._file_cache: dict[str, tuple[int, int, int, str, int, float]] = {}

    def _refresh_foreground(self, term: dict) -> bool:
        addr = str(term.get("address") or "")
        if not addr:
            return False
        now = time.monotonic()
        last = self._fg_refresh_ts.get(addr, 0.0)
        if last > 0.0 and (now - last) < AGY_FG_REFRESH_COOLDOWN_S:
            return False
        self._fg_refresh_ts[addr] = now
        detail = _fetch_hc_terminal(addr)
        if detail and isinstance(detail.get("foreground"), dict):
            term["foreground"] = detail["foreground"]
            return True
        return False

    def _resolve_conv_id(self, term: dict, allow_refresh: bool = True) -> str:
        argvs: list[list] = []
        fg = term.get("foreground")
        if isinstance(fg, dict) and isinstance(fg.get("argv"), list):
            argvs.append(fg["argv"])
        if isinstance(term.get("argv"), list):
            argvs.append(term["argv"])

        for argv in argvs:
            i = 0
            while i < len(argv):
                tok = str(argv[i])
                if tok == "--conversation" and i + 1 < len(argv):
                    m = _UUID_RE.fullmatch(str(argv[i + 1]).strip())
                    if m:
                        return m.group(0).lower()
                    i += 2
                    continue
                if tok.startswith("--conversation="):
                    val = tok.split("=", 1)[1].strip()
                    m = _UUID_RE.fullmatch(val)
                    if m:
                        return m.group(0).lower()
                i += 1
            joined = " ".join(str(x) for x in argv)
            m = _CONV_ARG_RE.search(joined)
            if m:
                return m.group(1).lower()

        if not _is_agy_term(term):
            return ""
        pid = fg.get("pid") if isinstance(fg, dict) else None
        if not isinstance(pid, int) or pid <= 0:
            if allow_refresh and self._refresh_foreground(term):
                return self._resolve_conv_id(term, allow_refresh=False)
            return ""

        now = time.monotonic()
        cached = self._pid_cache.get(pid)
        if cached is not None and (now - cached[1]) < AGY_PID_CACHE_TTL_S:
            return cached[0]

        conv_id = ""
        db_candidates: set[str] = set()
        fd_dir = f"/proc/{pid}/fd"
        try:
            entries = os.listdir(fd_dir)
        except OSError:
            self._pid_cache.pop(pid, None)
            if allow_refresh and self._refresh_foreground(term):
                return self._resolve_conv_id(term, allow_refresh=False)
            return ""
        for entry in entries:
            try:
                target = os.readlink(f"{fd_dir}/{entry}")
            except OSError:
                continue
            m_lock = _AGY_FD_LOCK_RE.search(target)
            if m_lock:
                conv_id = m_lock.group(1).lower()
                break
            m_db = _AGY_FD_DB_RE.search(target)
            if m_db:
                db_candidates.add(m_db.group(1).lower())

        if not conv_id and db_candidates:
            best_mtime = -1
            for cid in db_candidates:
                tpath = os.path.join(self.brain_dir, cid, ".system_generated", "logs", "transcript.jsonl")
                try:
                    mt = os.stat(tpath).st_mtime_ns
                except OSError:
                    continue
                if mt > best_mtime:
                    best_mtime = mt
                    conv_id = cid
            if not conv_id:
                conv_id = next(iter(sorted(db_candidates)))

        if conv_id:
            self._pid_cache[pid] = (conv_id, now)
        else:
            self._pid_cache.pop(pid, None)
        return conv_id

    def _read_transcript(self, conv_id: str) -> tuple[str, int, float]:
        path = os.path.join(self.brain_dir, conv_id, ".system_generated", "logs", "transcript.jsonl")
        try:
            st = os.stat(path)
        except OSError:
            self._file_cache.pop(conv_id, None)
            return "", 0, 0.0

        cached = self._file_cache.get(conv_id)
        if (
            cached is not None
            and cached[0] == st.st_ino
            and cached[1] == st.st_mtime_ns
            and cached[2] == st.st_size
        ):
            return cached[3], cached[4], cached[5]

        seek_pos = max(0, st.st_size - AGY_TAIL_BYTES)
        try:
            with open(path, "r", encoding="utf-8", errors="replace") as f:
                f.seek(seek_pos)
                if seek_pos > 0:
                    f.readline()
                lines = f.readlines()
        except OSError:
            return "", 0, 0.0

        records: list[dict] = []
        for raw in lines:
            raw = raw.strip()
            if not raw:
                continue
            try:
                rec = json.loads(raw)
            except json.JSONDecodeError:
                continue
            if isinstance(rec, dict):
                records.append(rec)

        skin = ""
        tps_x10 = 0
        resp_ts = 0.0
        for idx in range(len(records) - 1, -1, -1):
            rec = records[idx]
            if rec.get("type") != "PLANNER_RESPONSE":
                continue
            out_tok = rec.get("output_tokens")
            if not isinstance(out_tok, (int, float)) or out_tok <= 0:
                continue
            parsed_ts = _parse_iso_ts(rec.get("created_at"))
            if parsed_ts is None:
                continue
            resp_ts = parsed_ts
            model_raw = rec.get("model")
            skin = _match_skin_text(model_raw) if isinstance(model_raw, str) else ""
            skin = skin or ""

            next_ts: float | None = None
            ended_by_user = False
            for nxt in records[idx + 1 :]:
                nxt_type = nxt.get("type")
                if nxt_type == "USER_INPUT":
                    ended_by_user = True
                    break
                if nxt_type in ("GENERIC", "CHECKPOINT", "SYSTEM_MESSAGE", "PLANNER_RESPONSE"):
                    ts = _parse_iso_ts(nxt.get("created_at"))
                    if ts is not None:
                        next_ts = ts
                        break
            if ended_by_user:
                tps_x10 = 0
            else:
                dt_s = (next_ts - resp_ts) if next_ts is not None else (st.st_mtime - resp_ts)
                dt_s = max(0.5, min(120.0, dt_s))
                tps_x10 = max(0, min(60000, int(round(float(out_tok) * 10.0 / dt_s))))
            break

        self._file_cache[conv_id] = (st.st_ino, st.st_mtime_ns, st.st_size, skin, tps_x10, resp_ts)
        return skin, tps_x10, resp_ts

    def lookup(self, term: dict, is_working: bool) -> tuple[str, int]:
        conv_id = self._resolve_conv_id(term)
        if not conv_id:
            return "", 0
        skin, tps_x10, resp_ts = self._read_transcript(conv_id)
        if not is_working or resp_ts <= 0.0 or (time.time() - resp_ts) > AGY_MAX_AGE_S:
            return skin, 0
        return skin, tps_x10


def _adb_env() -> dict[str, str]:
    env = os.environ.copy()
    env["ADB_LIBUSB"] = "0"
    return env


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("unexpected EOF from ADB server")
        buf.extend(chunk)
    return bytes(buf)


def _adb_send(sock: socket.socket, payload: str) -> None:
    data = payload.encode("utf-8")
    sock.sendall(f"{len(data):04x}".encode("ascii") + data)
    status = _recv_exact(sock, 4)
    if status == b"OKAY":
        return
    if status == b"FAIL":
        ln = int(_recv_exact(sock, 4).decode("ascii"), 16)
        err = _recv_exact(sock, ln).decode("utf-8", errors="replace")
        raise RuntimeError(f"ADB server error for {payload!r}: {err}")
    raise RuntimeError(f"unexpected ADB server status {status!r} for {payload!r}")


def _adb_read_framed(sock: socket.socket) -> str:
    ln = int(_recv_exact(sock, 4).decode("ascii"), 16)
    if ln == 0:
        return ""
    return _recv_exact(sock, ln).decode("utf-8", errors="replace")


def _parse_device_list(text: str, target: str) -> str | None:
    online: list[str] = []
    for line in text.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            online.append(parts[0])
    if target == "auto":
        for serial in online:
            if not serial.startswith("BOOT-"):
                return serial
        return None
    return target if target in online else None


class AdbClient:
    """Direct loopback TCP client for the local ADB server (port 5037)."""

    def __init__(self, host: str = DEFAULT_ADB_HOST, port: int = DEFAULT_ADB_PORT) -> None:
        self.host = host
        self.port = port
        self._start_lock = threading.Lock()

    def _connect(self, timeout: float | None = 5.0) -> socket.socket:
        try:
            return socket.create_connection((self.host, self.port), timeout=timeout)
        except OSError:
            self._ensure_server_started()
            return socket.create_connection((self.host, self.port), timeout=timeout)

    def _ensure_server_started(self) -> None:
        if self.host not in ("127.0.0.1", "localhost"):
            return
        with self._start_lock:
            try:
                s = socket.create_connection((self.host, self.port), timeout=1.0)
                s.close()
                return
            except OSError:
                pass
            subprocess.run(
                ["adb", "start-server"],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=10,
                env=_adb_env(),
                check=False,
            )

    def find_online_serial(self, target: str) -> str | None:
        with self._connect(timeout=5.0) as sock:
            _adb_send(sock, "host:devices")
            body = _adb_read_framed(sock)
            return _parse_device_list(body, target)

    def shell(self, serial: str, cmd: str, timeout: float = 5.0) -> str:
        with self._connect(timeout=timeout) as sock:
            sock.settimeout(timeout)
            _adb_send(sock, f"host:transport:{serial}")
            _adb_send(sock, f"shell:{cmd}")
            chunks: list[bytes] = []
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                chunks.append(chunk)
            return b"".join(chunks).decode("utf-8", errors="replace")

    def open_track_devices(self) -> socket.socket:
        sock = self._connect(timeout=5.0)
        sock.settimeout(None)
        _adb_send(sock, "host:track-devices")
        return sock


def _map_status(raw_status: object) -> str | None:
    if raw_status is None:
        return None
    if isinstance(raw_status, dict):
        raw_status = raw_status.get("state")
    if not isinstance(raw_status, str):
        return None
    word = raw_status.strip().lower()
    if not word:
        return None
    return STATE_MAP.get(word, "idle")


def _extract_where(term: dict) -> str:
    where = term.get("where")
    if isinstance(where, str) and where.strip():
        return where
    labels = term.get("labels")
    if isinstance(labels, dict):
        lw = labels.get("where")
        if isinstance(lw, str) and lw.strip():
            return lw
    return ""


def _extract_agent(term: dict) -> str:
    agent = term.get("agent")
    if isinstance(agent, str) and agent.strip():
        return agent
    st = term.get("status")
    if isinstance(st, dict):
        app = st.get("app")
        if isinstance(app, str) and app.strip():
            return app
    fg = term.get("foreground")
    if isinstance(fg, dict):
        name = fg.get("name")
        if isinstance(name, str) and name.strip():
            return name
    return ""


def _split_where(where: str) -> tuple[str, str]:
    if not where.strip():
        return "", ""
    parts = [p.strip() for p in where.split("/", 1)]
    if len(parts) == 2:
        return parts[0], parts[1]
    return parts[0], ""


def _sanitize_name(raw: str, fallback: str = "agent") -> str:
    s = _SANITIZE_RE.sub("-", raw.strip())
    s = _DASH_RE.sub("-", s).strip("-")
    if not s:
        s = _SANITIZE_RE.sub("-", fallback.strip())
        s = _DASH_RE.sub("-", s).strip("-")
    if not s:
        s = "agent"
    return s[:MAX_NAME_LEN]


def _read_screen_tail(addr: str) -> str:
    if not addr:
        return ""
    try:
        proc = subprocess.run(
            ["hc", "read", "--lines", "0", addr],
            capture_output=True,
            text=True,
            timeout=1.5,
            check=False,
        )
    except (subprocess.SubprocessError, OSError):
        return ""
    if proc.returncode != 0 or not proc.stdout:
        return ""
    lines = [ln for ln in proc.stdout.splitlines() if ln.strip()]
    return "\n".join(lines[-8:])


def _match_skin_text(text: str) -> str | None:
    if not text:
        return None
    for skin, pattern in _SKIN_PATTERNS:
        if pattern.search(text):
            return skin
    return None


def _extract_cli_model_arg(term: dict) -> str:
    argvs: list[list] = []
    fg = term.get("foreground")
    if isinstance(fg, dict) and isinstance(fg.get("argv"), list):
        argvs.append(fg["argv"])
    if isinstance(term.get("argv"), list):
        argvs.append(term["argv"])

    found: list[str] = []
    for argv in argvs:
        i = 0
        while i < len(argv):
            tok = str(argv[i])
            if tok in ("--model", "-m") and i + 1 < len(argv):
                found.append(str(argv[i + 1]))
                i += 2
                continue
            if tok.startswith("--model="):
                found.append(tok.split("=", 1)[1])
            i += 1
    return " ".join(found)


def _detect_skin(
    term: dict,
    screen_tail: str,
    agy_skin: str = "",
    magpie_skin: str = "",
) -> str | None:
    # Priority: 1) explicit --model/-m CLI arg, 2) agy transcript model,
    # 3) screen footer model text, 4) Magpie req/model. Unmatched -> None (ignored).
    for text in (_extract_cli_model_arg(term), agy_skin, screen_tail, magpie_skin):
        matched = _match_skin_text(text) if text else None
        if matched:
            return matched
    return None


def _extract_tps_x10(screen_tail: str) -> int:
    if not screen_tail:
        return 0
    matches = _TPS_RE.findall(screen_tail)
    if not matches:
        return 0
    try:
        tps = float(matches[-1])
    except ValueError:
        return 0
    if tps <= 0:
        return 0
    val = int(round(tps * 10.0))
    return max(0, min(60000, val))


def _select_candidates(terminals: list[dict], include_shells: bool) -> list[dict]:
    candidates: list[dict] = []
    for term in terminals:
        if not isinstance(term, dict):
            continue
        if term.get("state") != "live":
            continue
        mapped = _map_status(term.get("status"))
        if mapped is None:
            if not include_shells:
                continue
            mapped = "idle"
        if not include_shells and mapped not in ("working", "blocked"):
            continue
        where = _extract_where(term)
        ws, tab = _split_where(where)
        addr = str(term.get("address") or "")
        agent = _extract_agent(term)
        candidates.append(
            {
                "state": mapped,
                "ws": ws,
                "tab": tab,
                "where": where,
                "addr": addr,
                "agent": agent,
                "term": term,
            }
        )

    candidates.sort(key=lambda c: (STATE_PRIORITY.get(c["state"], 9), c["where"], c["addr"]))
    return candidates


def _build_slots(
    candidates: list[dict],
    meta_cache: dict[str, tuple[str, int, float, bool]],
    working_since: dict[str, float],
    agy_reader: AgyLocalTranscriptReader | None = None,
    magpie: MagpieUsageTailer | None = None,
    refresh_working: bool = False,
) -> tuple[list[Slot], set[str], bool]:
    if magpie is not None:
        magpie.poll()

    now = time.monotonic()

    live_addrs = {c["addr"] for c in candidates if c["addr"]}
    for addr in list(meta_cache.keys()):
        if addr not in live_addrs:
            meta_cache.pop(addr, None)

    # Track all working terminals, including those temporarily outside the four visible slots.
    working_addrs = {c["addr"] for c in candidates if c["state"] == "working"}
    for addr in working_since.keys() - working_addrs:
        del working_since[addr]
    for addr in working_addrs:
        working_since.setdefault(addr, now)

    matched: list[tuple[dict, str, int]] = []
    blocked_addrs: set[str] = set()

    for c in candidates:
        if len(matched) >= MAX_SLOTS and c["state"] != "blocked":
            break

        addr = c["addr"]
        is_working = c["state"] == "working"
        cached = meta_cache.get(addr)
        need_read = (
            cached is None
            or (is_working and not cached[3])
            or (refresh_working and is_working and (now - cached[2]) >= (TPS_POLL_INTERVAL_S - 0.1))
        )
        tail = ""
        if need_read:
            tail = _read_screen_tail(addr)
            agy_skin, agy_tps = agy_reader.lookup(c["term"], is_working) if agy_reader else ("", 0)
            mag_skin, mag_tps = magpie.lookup(c["term"], tail, is_working) if magpie else ("", 0)
            detected = _detect_skin(c["term"], tail, agy_skin=agy_skin, magpie_skin=mag_skin)
            # Retain sticky skin if a transient read missed the model string.
            skin = detected if detected else (cached[0] if cached is not None else "")
            screen_tps = _extract_tps_x10(tail) if is_working else 0
            if not is_working:
                tps_x10 = 0
            elif screen_tps > 0:
                tps_x10 = screen_tps
            elif agy_tps > 0:
                tps_x10 = agy_tps
            else:
                tps_x10 = mag_tps
            meta_cache[addr] = (skin, tps_x10, now, is_working)
        else:
            skin = cached[0]
            if not is_working:
                tps_x10 = 0
                meta_cache[addr] = (skin, 0, cached[2], False)
            else:
                tps_x10 = cached[1]
                updated = False
                if tps_x10 == 0 or not skin:
                    if agy_reader is not None:
                        agy_skin, agy_tps = agy_reader.lookup(c["term"], is_working)
                        if tps_x10 == 0 and agy_tps > 0:
                            tps_x10 = agy_tps
                            updated = True
                        if not skin and agy_skin:
                            skin = agy_skin
                            updated = True
                    if magpie is not None and (tps_x10 == 0 or not skin):
                        mag_skin, mag_tps = magpie.lookup(c["term"], "", is_working)
                        if tps_x10 == 0 and mag_tps > 0:
                            tps_x10 = mag_tps
                            updated = True
                        if not skin and mag_skin:
                            skin = mag_skin
                            updated = True
                if updated:
                    meta_cache[addr] = (skin, tps_x10, cached[2], True)

        # Ignore agents whose model does not match any configured pet GIF or spinning logo.
        if not skin:
            continue

        if c["state"] == "blocked" and addr:
            blocked_addrs.add(addr)
        if len(matched) < MAX_SLOTS:
            matched.append((c, skin, tps_x10))

    ws_counts = Counter(c["ws"] for c, _, _ in matched if c["ws"])
    slots: list[Slot] = []
    for c, skin, tps_x10 in matched:
        ws = c["ws"]
        tab = c["tab"]
        if ws:
            raw_name = f"{ws}:{tab}" if (ws_counts[ws] > 1 and tab) else ws
        elif c["agent"]:
            raw_name = c["agent"]
        else:
            raw_name = c["addr"] or "agent"
        fallback = c["agent"] or c["addr"] or "agent"
        addr = c["addr"]
        name = _sanitize_name(raw_name, fallback)
        slots.append(Slot(c["state"], name, skin, tps_x10, addr, working_since.get(addr)))

    while len(slots) < MAX_SLOTS:
        slots.append(EMPTY_SLOT)

    return slots, blocked_addrs, bool(working_addrs)


def _slot_changed(prev: Slot, cur: Slot) -> bool:
    if prev.addr != cur.addr or prev.state != cur.state or prev.name != cur.name or prev.skin != cur.skin:
        return True
    # At a common instant the elapsed-time difference equals the difference in start times.
    if prev.working_since is not None and cur.working_since is not None:
        if abs(cur.working_since - prev.working_since) > ELAPSED_TOLERANCE_S:
            return True
    prev_tps, cur_tps = prev.tps_x10, cur.tps_x10
    if (prev_tps == 0) != (cur_tps == 0):
        return True
    return abs(prev_tps - cur_tps) >= TPS_HYSTERESIS_X10


def _fetch_hc_terminals() -> list[dict]:
    proc = subprocess.run(
        ["hc", "ls", "--json"],
        capture_output=True,
        text=True,
        timeout=5,
        check=True,
    )
    data = json.loads(proc.stdout)
    terminals = data.get("terminals")
    if not isinstance(terminals, list):
        raise ValueError("hc ls --json missing 'terminals' list")
    return terminals


def _fetch_hc_terminal(addr: str) -> dict | None:
    if not addr:
        return None
    try:
        proc = subprocess.run(
            ["hc", "get", addr, "--json"],
            capture_output=True,
            text=True,
            timeout=1.5,
            check=False,
        )
    except (subprocess.SubprocessError, OSError):
        return None
    if proc.returncode != 0 or not proc.stdout:
        return None
    try:
        data = json.loads(proc.stdout)
    except json.JSONDecodeError:
        return None
    return data if isinstance(data, dict) else None


def _run_adb_shell(adb: AdbClient, serial: str, cmd: str, dry_run: bool) -> bool:
    if dry_run:
        print(f'[dry-run] adb({adb.host}:{adb.port}) -s {serial} shell "{cmd}"', flush=True)
        return True
    try:
        adb.shell(serial, cmd, timeout=5.0)
        return True
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"[bridge] adb error running {cmd!r}: {exc}", file=sys.stderr, flush=True)
        return False


def _create_chime_wav(path: str, freq_hz: float = 880.0, duration_s: float = 0.18) -> None:
    sample_rate = 16000
    num_frames = int(sample_rate * duration_s)
    amp = 6000.0
    attack = max(1, int(sample_rate * 0.015))
    decay_start = attack

    samples = bytearray()
    for i in range(num_frames):
        if i < attack:
            env = i / attack
        else:
            progress = (i - decay_start) / max(1, num_frames - decay_start)
            env = math.exp(-4.0 * progress)
        val = int(amp * env * math.sin(2.0 * math.pi * freq_hz * (i / sample_rate)))
        val = max(-32768, min(32767, val))
        samples.extend(struct.pack("<h", val))

    with wave.open(path, "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(sample_rate)
        wf.writeframes(bytes(samples))


class ChimePlayer:
    def __init__(self, enabled: bool) -> None:
        self.enabled = enabled
        self._wav_path: str | None = None
        self._proc: subprocess.Popen | None = None
        if enabled:
            fd, path = tempfile.mkstemp(prefix="herdr_chime_", suffix=".wav")
            os.close(fd)
            _create_chime_wav(path)
            self._wav_path = path

    def _reap(self) -> None:
        if self._proc is not None and self._proc.poll() is not None:
            self._proc = None

    def play(self, dry_run: bool) -> None:
        if not self.enabled:
            return
        if dry_run:
            print("[dry-run] aplay -q -D plughw:CARD=Herdr,DEV=0 <chime.wav>", flush=True)
            return
        self._reap()
        if self._proc is not None or not self._wav_path:
            return
        try:
            self._proc = subprocess.Popen(
                ["aplay", "-q", "-D", "plughw:CARD=Herdr,DEV=0", self._wav_path],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
        except OSError as exc:
            print(f"[bridge] chime failed: {exc}", file=sys.stderr, flush=True)

    def close(self) -> None:
        if self._proc is not None and self._proc.poll() is None:
            try:
                self._proc.terminate()
                self._proc.wait(timeout=1.0)
            except (OSError, subprocess.TimeoutExpired):
                try:
                    self._proc.kill()
                    self._proc.wait(timeout=1.0)
                except (OSError, subprocess.TimeoutExpired):
                    pass
        self._proc = None
        if self._wav_path:
            try:
                os.unlink(self._wav_path)
            except OSError:
                pass
            self._wav_path = None


def _sync_slots(
    adb: AdbClient,
    serial: str,
    desired: list[Slot],
    last_pushed: list[Slot] | None,
    dry_run: bool,
) -> list[Slot] | None:
    if last_pushed is not None and not any(
        _slot_changed(last_pushed[i], desired[i]) for i in range(MAX_SLOTS)
    ):
        return last_pushed

    all_empty = all(slot.state == "empty" for slot in desired)
    if all_empty:
        if not _run_adb_shell(adb, serial, "herdr clear", dry_run):
            return None
        return list(desired)

    updated = list(last_pushed) if last_pushed is not None else list(desired)
    for i, slot in enumerate(desired):
        if last_pushed is not None and not _slot_changed(last_pushed[i], slot):
            continue
        cmd = f"herdr set {i} {slot.state} {slot.name} {slot.skin} {slot.tps_x10} {slot.elapsed_s}"
        if not _run_adb_shell(adb, serial, cmd, dry_run):
            return None
        updated[i] = slot

    return updated


def _sync_sysmon(
    adb: AdbClient,
    serial: str,
    cur: tuple[int, int] | None,
    last_pushed: tuple[int, int] | None,
    dry_run: bool,
) -> tuple[int, int] | None:
    if cur is None:
        return last_pushed
    if (
        last_pushed is not None
        and abs(cur[0] - last_pushed[0]) < SYSMON_CPU_HYSTERESIS
        and abs(cur[1] - last_pushed[1]) < SYSMON_MEM_HYSTERESIS
    ):
        return last_pushed
    cmd = f"sysmon {cur[0]} {cur[1]}"
    if not _run_adb_shell(adb, serial, cmd, dry_run):
        return None
    return cur


def _apply_event(terminals: dict[str, dict], params: dict) -> bool:
    """Apply a single hc event notification. Return True if state changed."""
    ev_type = params.get("type")
    addr = params.get("terminal")
    data = params.get("data")
    if not isinstance(addr, str) or not addr:
        return False

    if ev_type == "removed":
        return terminals.pop(addr, None) is not None

    if ev_type in ("finished", "lost"):
        term = terminals.get(addr)
        if term is None:
            return False
        if term.get("state") == "finished":
            return False
        term["state"] = "finished"
        return True

    if ev_type == "status":
        term = terminals.get(addr)
        if term is None:
            term = {"address": addr, "state": "live", "labels": {}}
            terminals[addr] = term
        new_status = data.get("status") if (isinstance(data, dict) and "status" in data) else data
        if term.get("status") == new_status:
            return False
        term["status"] = new_status
        return True

    if ev_type == "labels":
        term = terminals.get(addr)
        if term is None:
            term = {"address": addr, "state": "live", "labels": {}}
            terminals[addr] = term
        if isinstance(data, dict):
            lbls = term.get("labels")
            if not isinstance(lbls, dict):
                lbls = {}
                term["labels"] = lbls
            lbls.update(data.get("labels", data) if isinstance(data.get("labels"), dict) else data)
            if "where" in lbls:
                term["where"] = lbls["where"]
        return True

    if ev_type in ("created", "restarted"):
        if isinstance(data, dict) and ("labels" in data or "where" in data or "agent" in data):
            merged = dict(data)
            merged.setdefault("address", addr)
            merged.setdefault("state", "live")
            terminals[addr] = merged
            return True
        term = terminals.get(addr)
        if term is None:
            try:
                fresh = _fetch_hc_terminals()
                terminals.clear()
                for t in fresh:
                    if isinstance(t, dict) and t.get("address"):
                        terminals[str(t["address"])] = t
                return True
            except (subprocess.SubprocessError, OSError, ValueError, json.JSONDecodeError):
                terminals[addr] = {"address": addr, "state": "live"}
                return True
        term["state"] = "live"
        return True

    return False


class ShutdownHandle:
    """Tracks long-lived resources so SIGINT/SIGTERM wakes blocking loops cleanly."""

    def __init__(self) -> None:
        self.stop_event = threading.Event()
        self._lock = threading.Lock()
        self._hc_proc: subprocess.Popen | None = None
        self._adb_sock: socket.socket | None = None

    def set_hc_proc(self, proc: subprocess.Popen | None) -> None:
        with self._lock:
            self._hc_proc = proc

    def set_adb_sock(self, sock: socket.socket | None) -> None:
        with self._lock:
            self._adb_sock = sock

    def shutdown(self) -> None:
        self.stop_event.set()
        with self._lock:
            proc = self._hc_proc
            sock = self._adb_sock
        if proc is not None and proc.poll() is None:
            try:
                proc.terminate()
            except OSError:
                pass
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass


def _track_devices_loop(
    adb: AdbClient,
    target_serial: str,
    handle: ShutdownHandle,
    out_q: queue.Queue,
) -> None:
    last_reported: object = object()
    last_err: str | None = None

    while not handle.stop_event.is_set():
        sock: socket.socket | None = None
        try:
            sock = adb.open_track_devices()
            handle.set_adb_sock(sock)
            last_err = None
            while not handle.stop_event.is_set():
                body = _adb_read_framed(sock)
                found = _parse_device_list(body, target_serial)
                if found != last_reported:
                    last_reported = found
                    out_q.put(("adb", found))
        except (OSError, RuntimeError, ValueError) as exc:
            if handle.stop_event.is_set():
                break
            err = str(exc)
            if err != last_err:
                print(f"[bridge] ADB track-devices lost: {err}, retrying...", file=sys.stderr, flush=True)
                last_err = err
            if last_reported is not None:
                last_reported = None
                out_q.put(("adb", None))
            handle.stop_event.wait(RECONNECT_DELAY_S)
        finally:
            handle.set_adb_sock(None)
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass


def _hc_events_loop(handle: ShutdownHandle, out_q: queue.Queue) -> None:
    last_err: str | None = None

    while not handle.stop_event.is_set():
        proc: subprocess.Popen | None = None
        try:
            proc = subprocess.Popen(
                ["hc", "events", "--json"],
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
                text=True,
                bufsize=1,
            )
            handle.set_hc_proc(proc)
            assert proc.stdout is not None
            last_err = None
            for raw_line in proc.stdout:
                if handle.stop_event.is_set():
                    break
                line = raw_line.strip()
                if not line:
                    continue
                try:
                    msg = json.loads(line)
                except json.JSONDecodeError:
                    continue
                if not isinstance(msg, dict):
                    continue
                if isinstance(msg.get("terminals"), list):
                    out_q.put(("snapshot", msg["terminals"]))
                    continue
                if msg.get("method") == "event":
                    params = msg.get("params")
                    if not isinstance(params, dict):
                        continue
                    ev_type = params.get("type")
                    if ev_type not in RELEVANT_EVENTS:
                        continue
                    out_q.put(("event", params))
                    continue
                if msg.get("method") == "missed":
                    params = msg.get("params")
                    if isinstance(params, dict) and isinstance(params.get("terminals"), list):
                        out_q.put(("snapshot", params["terminals"]))
                    else:
                        out_q.put(("refresh", None))
        except (OSError, subprocess.SubprocessError) as exc:
            if handle.stop_event.is_set():
                break
            err = str(exc)
            if err != last_err:
                print(f"[bridge] hc events error: {err}, retrying...", file=sys.stderr, flush=True)
                last_err = err
        finally:
            handle.set_hc_proc(None)
            if proc is not None and proc.poll() is None:
                try:
                    proc.terminate()
                    proc.wait(timeout=2)
                except (OSError, subprocess.TimeoutExpired):
                    try:
                        proc.kill()
                    except OSError:
                        pass
        if not handle.stop_event.is_set():
            handle.stop_event.wait(RECONNECT_DELAY_S)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Event-driven bridge syncing herdr-core (hc) status, model skin, and TPS to ARCS-Mini3 Herdr LCD"
    )
    parser.add_argument(
        "--serial",
        default=DEFAULT_SERIAL,
        help=f"ADB device serial (default: {DEFAULT_SERIAL}; use 'auto' for first non-BOOT device)",
    )
    parser.add_argument(
        "--adb-host",
        default=DEFAULT_ADB_HOST,
        help=f"ADB server host (default: {DEFAULT_ADB_HOST})",
    )
    parser.add_argument(
        "--adb-port",
        type=int,
        default=DEFAULT_ADB_PORT,
        help=f"ADB server TCP port (default: {DEFAULT_ADB_PORT})",
    )
    beep_group = parser.add_mutually_exclusive_group()
    beep_group.add_argument(
        "--beep",
        dest="beep",
        action="store_true",
        help="Play a soft chime when an agent enters 'blocked' state (default)",
    )
    beep_group.add_argument(
        "--no-beep",
        dest="beep",
        action="store_false",
        help="Disable chime notification",
    )
    parser.set_defaults(beep=True)
    parser.add_argument(
        "--include-shells",
        action="store_true",
        help="Include live terminals without an agent status",
    )
    parser.add_argument(
        "--once",
        action="store_true",
        help="Perform a single sync pass and exit",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print adb commands instead of executing them",
    )
    return parser.parse_args(argv)


def _run_once(args: argparse.Namespace, adb: AdbClient) -> int:
    if args.dry_run:
        serial = DEFAULT_SERIAL if args.serial == "auto" else args.serial
    else:
        try:
            serial = adb.find_online_serial(args.serial)
        except (OSError, RuntimeError, ValueError) as exc:
            print(f"[bridge] ADB error: {exc}", file=sys.stderr, flush=True)
            return 1
    if not serial:
        print("[bridge] no target ADB device online", file=sys.stderr, flush=True)
        return 1

    try:
        terminals = _fetch_hc_terminals()
        candidates = _select_candidates(terminals, args.include_shells)
        for c in candidates[:MAX_SLOTS]:
            if c["state"] == "working" and not isinstance(c["term"].get("foreground"), dict):
                detail = _fetch_hc_terminal(c["addr"])
                if detail and isinstance(detail.get("foreground"), dict):
                    c["term"]["foreground"] = detail["foreground"]
        meta_cache: dict[str, tuple[str, int, float, bool]] = {}
        agy_reader = AgyLocalTranscriptReader()
        magpie = MagpieUsageTailer()
        desired, _, _ = _build_slots(
            candidates,
            meta_cache,
            working_since={},
            agy_reader=agy_reader,
            magpie=magpie,
            refresh_working=True,
        )
    except (subprocess.SubprocessError, OSError, ValueError, json.JSONDecodeError) as exc:
        print(f"[bridge] hc query failed: {exc}", file=sys.stderr, flush=True)
        return 1

    if not args.dry_run:
        print(f"[bridge] device online: {serial}", file=sys.stderr, flush=True)
    if _sync_slots(adb, serial, desired, None, dry_run=args.dry_run) is None:
        return 1
    stats = SystemStatsReader()
    _sync_sysmon(adb, serial, stats.sample_once(), None, dry_run=args.dry_run)
    return 0


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    adb = AdbClient(host=args.adb_host, port=args.adb_port)

    if args.once:
        return _run_once(args, adb)

    handle = ShutdownHandle()
    out_q: queue.Queue = queue.Queue()

    def _on_signal(signum: int, _frame: object) -> None:
        print(f"[bridge] received signal {signum}, exiting...", file=sys.stderr, flush=True)
        handle.shutdown()
        out_q.put(("stop", None))

    signal.signal(signal.SIGINT, _on_signal)
    signal.signal(signal.SIGTERM, _on_signal)

    chime = ChimePlayer(enabled=args.beep)
    threads: list[threading.Thread] = []

    if args.dry_run:
        current_serial: str | None = DEFAULT_SERIAL if args.serial == "auto" else args.serial
    else:
        current_serial = None
        t_adb = threading.Thread(
            target=_track_devices_loop,
            args=(adb, args.serial, handle, out_q),
            name="adb-track",
            daemon=True,
        )
        t_adb.start()
        threads.append(t_adb)

    t_hc = threading.Thread(
        target=_hc_events_loop,
        args=(handle, out_q),
        name="hc-events",
        daemon=True,
    )
    t_hc.start()
    threads.append(t_hc)

    terminals: dict[str, dict] = {}
    meta_cache: dict[str, tuple[str, int, float, bool]] = {}
    working_since: dict[str, float] = {}
    agy_reader = AgyLocalTranscriptReader()
    magpie = MagpieUsageTailer()
    stats = SystemStatsReader()
    has_snapshot = False
    has_working = False
    last_pushed: list[Slot] | None = None
    last_sysmon: tuple[int, int] | None = None
    last_sysmon_ts = 0.0
    prev_blocked: set[str] | None = None

    try:
        while not handle.stop_event.is_set():
            timeout = SYSMON_POLL_INTERVAL_S if (current_serial is not None or (has_snapshot and has_working)) else None
            try:
                kind, payload = out_q.get(timeout=timeout)
            except queue.Empty:
                kind, payload = "tick", None

            if kind == "stop":
                break

            dirty = False
            refresh_working = False
            force_sysmon = False
            if kind == "adb":
                new_serial: str | None = payload
                if new_serial != current_serial:
                    if new_serial is None and current_serial is not None:
                        print("[bridge] device offline, waiting for reconnect...", file=sys.stderr, flush=True)
                    elif new_serial is not None:
                        print(f"[bridge] device online: {new_serial}", file=sys.stderr, flush=True)
                    current_serial = new_serial
                    last_pushed = None
                    last_sysmon = None
                    dirty = new_serial is not None
                    force_sysmon = new_serial is not None
            elif kind == "snapshot":
                terminals.clear()
                for t in payload:
                    if isinstance(t, dict) and t.get("address"):
                        terminals[str(t["address"])] = t
                has_snapshot = True
                dirty = True
                refresh_working = True
            elif kind == "refresh":
                try:
                    fresh = _fetch_hc_terminals()
                    terminals.clear()
                    for t in fresh:
                        if isinstance(t, dict) and t.get("address"):
                            terminals[str(t["address"])] = t
                    has_snapshot = True
                    dirty = True
                    refresh_working = True
                except (subprocess.SubprocessError, OSError, ValueError, json.JSONDecodeError) as exc:
                    print(f"[bridge] hc refresh after missed event failed: {exc}", file=sys.stderr, flush=True)
            elif kind == "event":
                if _apply_event(terminals, payload):
                    dirty = True
                    refresh_working = True
            elif kind == "tick":
                dirty = True
                refresh_working = True

            if dirty and has_snapshot:
                candidates = _select_candidates(list(terminals.values()), args.include_shells)
                desired, blocked_addrs, has_working = _build_slots(
                    candidates,
                    meta_cache,
                    working_since=working_since,
                    agy_reader=agy_reader,
                    magpie=magpie,
                    refresh_working=refresh_working,
                )
                if prev_blocked is not None and (blocked_addrs - prev_blocked):
                    chime.play(dry_run=args.dry_run)
                prev_blocked = blocked_addrs

                if current_serial is not None:
                    result = _sync_slots(adb, current_serial, desired, last_pushed, dry_run=args.dry_run)
                    if result is None:
                        last_pushed = None
                    else:
                        last_pushed = result

            if current_serial is not None:
                now_mono = time.monotonic()
                if force_sysmon or kind == "tick" or (now_mono - last_sysmon_ts) >= SYSMON_POLL_INTERVAL_S:
                    last_sysmon_ts = now_mono
                    last_sysmon = _sync_sysmon(adb, current_serial, stats.sample(), last_sysmon, dry_run=args.dry_run)
    finally:
        handle.shutdown()
        for t in threads:
            t.join(timeout=2.0)
        chime.close()

    return 0


if __name__ == "__main__":
    sys.exit(main())
