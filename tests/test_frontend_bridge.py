#!/usr/bin/env python3
"""
tests/test_frontend_bridge.py

End-to-end verification suite for the PANOPTICON-RV64 HTTP + SSE bridge
(frontend/server.py) and live bare-metal RISC-V SMP Silicon Overseer daemon
(kernel/monitor.c) running inside qemu-system-riscv64 (--smp 4).
"""

import json
import os
import socket
import subprocess
import sys
import threading
import time
import urllib.request

PROJECT_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST = "127.0.0.1"
TARGET_SMP = 4

STARTUP_TIMEOUT_SEC = 30.0
TELEM_TIMEOUT_SEC = 15.0
DIRECTIVE_TIMEOUT_SEC = 25.0


class BridgeVerificationError(RuntimeError):
    """Raised when any HTTP, SSE, or bare-metal hardware assertion fails."""


def log_pass(msg: str) -> None:
    print(f"[PASS] {msg}", flush=True)


def log_fail(msg: str) -> None:
    print(f"[FAIL] {msg}", file=sys.stderr, flush=True)


def find_ephemeral_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((HOST, 0))
        return int(sock.getsockname()[1])


def http_get(base_url: str, path: str, timeout: float = 5.0) -> tuple[int, bytes, str]:
    url = f"{base_url}{path}"
    req = urllib.request.Request(url, method="GET")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            status = int(resp.status)
            ctype = resp.headers.get("Content-Type", "")
            body = resp.read()
            return status, body, ctype
    except Exception as exc:
        code = getattr(exc, "code", None)
        if code is not None:
            raise BridgeVerificationError(f"GET {path} returned HTTP {code}") from exc
        raise BridgeVerificationError(f"GET {path} failed: {exc}") from exc


def http_post_json(
    base_url: str, path: str, payload: dict, timeout: float = 5.0
) -> tuple[int, dict]:
    url = f"{base_url}{path}"
    raw_req = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(
        url,
        data=raw_req,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            status = int(resp.status)
            raw_resp = resp.read().decode("utf-8", errors="replace")
    except Exception as exc:
        code = getattr(exc, "code", None)
        detail = ""
        read_fn = getattr(exc, "read", None)
        if callable(read_fn):
            try:
                detail = read_fn().decode("utf-8", errors="replace").strip()
            except Exception:
                detail = ""
        if code is not None:
            suffix = f" ({detail})" if detail else ""
            raise BridgeVerificationError(
                f"POST {path} {payload!r} returned HTTP {code}{suffix}"
            ) from exc
        raise BridgeVerificationError(
            f"POST {path} {payload!r} failed: {exc}"
        ) from exc

    try:
        parsed = json.loads(raw_resp)
    except json.JSONDecodeError as exc:
        raise BridgeVerificationError(
            f"POST {path} returned invalid JSON: {raw_resp!r}"
        ) from exc

    if not isinstance(parsed, dict):
        raise BridgeVerificationError(
            f"POST {path} expected JSON object, got {type(parsed).__name__}"
        )
    return status, parsed


def wait_for_server_ready(
    base_url: str, proc: subprocess.Popen, timeout: float = STARTUP_TIMEOUT_SEC
) -> None:
    deadline = time.monotonic() + timeout
    last_err = "not yet reachable"
    while time.monotonic() < deadline:
        rc = proc.poll()
        if rc is not None:
            raise BridgeVerificationError(
                f"frontend/server.py exited prematurely during startup (rc={rc})"
            )
        try:
            status, _, _ = http_get(base_url, "/api/state", timeout=1.5)
            if status == 200:
                return
            last_err = f"HTTP {status}"
        except Exception as exc:
            last_err = str(exc)
        time.sleep(0.15)
    raise BridgeVerificationError(
        f"Timed out after {timeout:.1f}s waiting for bridge HTTP readiness ({last_err})"
    )


class SSECollector:
    """Background reader thread for /api/events SSE stream."""

    def __init__(self, url: str) -> None:
        self.url = url
        self.cond = threading.Condition()
        self.stop_event = threading.Event()
        self.connected_event = threading.Event()
        self.content_type = ""
        self.http_status = 0
        self.error: str | None = None
        self.frames: dict[str, list] = {
            "telem": [],
            "tasks": [],
            "hw_event": [],
            "console": [],
            "init": [],
            "status": [],
        }
        self._thread = threading.Thread(target=self._reader_loop, daemon=True)

    def start(self, connect_timeout: float = 8.0) -> None:
        self._thread.start()
        if not self.connected_event.wait(timeout=connect_timeout):
            raise BridgeVerificationError(
                f"Timed out connecting to SSE stream {self.url}"
            )
        if self.error is not None:
            raise BridgeVerificationError(
                f"SSE stream connection error: {self.error}"
            )
        if self.http_status != 200 or "text/event-stream" not in self.content_type:
            raise BridgeVerificationError(
                f"Unexpected SSE response: status={self.http_status}, "
                f"Content-Type={self.content_type!r}"
            )

    def stop(self) -> None:
        self.stop_event.set()
        with self.cond:
            self.cond.notify_all()

    def join(self, timeout: float = 2.0) -> None:
        self._thread.join(timeout=timeout)

    def frame_count(self, channel: str) -> int:
        with self.cond:
            return len(self.frames.get(channel, []))

    def channel_counts(self) -> dict[str, int]:
        with self.cond:
            return {k: len(v) for k, v in self.frames.items()}

    def wait_for_frame(
        self,
        channel: str,
        predicate: object,
        start_index: int = 0,
        timeout: float = 15.0,
        description: str = "SSE frame",
    ) -> object:
        if not callable(predicate):
            raise TypeError("predicate must be callable")
        deadline = time.monotonic() + timeout
        scan_idx = start_index
        with self.cond:
            while True:
                items = self.frames.get(channel, [])
                while scan_idx < len(items):
                    candidate = items[scan_idx]
                    scan_idx += 1
                    if predicate(candidate):
                        return candidate

                if self.error is not None and not self.stop_event.is_set():
                    raise BridgeVerificationError(
                        f"SSE stream dropped while waiting for {description}: {self.error}"
                    )

                remaining = deadline - time.monotonic()
                if remaining <= 0.0:
                    seen = items[start_index:]
                    raise BridgeVerificationError(
                        f"Timed out after {timeout:.1f}s waiting for {description} "
                        f"on channel '{channel}' (received {len(seen)} new frames: "
                        f"{seen[-3:]!r})"
                    )
                self.cond.wait(timeout=min(remaining, 0.25))

    def _record_frame(self, event_name: str, data_lines: list[str]) -> None:
        if not data_lines:
            return
        raw_json = "\n".join(data_lines)
        try:
            payload = json.loads(raw_json)
        except json.JSONDecodeError:
            return

        with self.cond:
            bucket = self.frames.setdefault(event_name, [])
            bucket.append(payload)
            self.cond.notify_all()

    def _reader_loop(self) -> None:
        req = urllib.request.Request(
            self.url,
            headers={"Accept": "text/event-stream", "Cache-Control": "no-cache"},
            method="GET",
        )
        try:
            with urllib.request.urlopen(req, timeout=25.0) as resp:
                self.http_status = int(resp.status)
                self.content_type = resp.headers.get("Content-Type", "")
                self.connected_event.set()

                event_name = "message"
                data_lines: list[str] = []

                while not self.stop_event.is_set():
                    raw = resp.readline()
                    if not raw:
                        if not self.stop_event.is_set():
                            with self.cond:
                                self.error = "unexpected EOF on /api/events"
                                self.cond.notify_all()
                        break

                    line = raw.decode("utf-8", errors="replace").rstrip("\r\n")
                    if line.startswith(":"):
                        continue
                    if line == "":
                        if data_lines:
                            self._record_frame(event_name, data_lines)
                        event_name = "message"
                        data_lines = []
                    elif line.startswith("event:"):
                        event_name = line[6:].strip()
                    elif line.startswith("data:"):
                        data_lines.append(line[5:].lstrip())
        except Exception as exc:
            if not self.stop_event.is_set():
                with self.cond:
                    self.error = str(exc)
                    self.cond.notify_all()
            self.connected_event.set()


def dispatch_cmd(base_url: str, cmd: str) -> None:
    status, resp = http_post_json(base_url, "/api/cmd", {"cmd": cmd}, timeout=5.0)
    if status != 200 or not resp.get("ok"):
        raise BridgeVerificationError(
            f"POST /api/cmd for {cmd!r} failed: HTTP {status}, body={resp!r}"
        )


def verify_endpoints(base_url: str) -> None:
    for route in ("/", "/styles.css", "/app.js"):
        status, body, ctype = http_get(base_url, route, timeout=5.0)
        if status != 200:
            raise BridgeVerificationError(
                f"Expected HTTP 200 for {route}, got {status}"
            )
        if len(body) == 0:
            raise BridgeVerificationError(f"GET {route} returned empty body")
        log_pass(
            f"GET {route} -> HTTP 200 OK ({len(body)} bytes, Content-Type: {ctype})"
        )

    status, body, ctype = http_get(base_url, "/api/state", timeout=5.0)
    if status != 200:
        raise BridgeVerificationError(
            f"Expected HTTP 200 for /api/state, got {status}"
        )
    try:
        snapshot = json.loads(body.decode("utf-8"))
    except json.JSONDecodeError as exc:
        raise BridgeVerificationError("/api/state did not return valid JSON") from exc

    required_keys = {"status", "telem", "tasks", "events", "console"}
    if not isinstance(snapshot, dict) or not required_keys.issubset(snapshot.keys()):
        raise BridgeVerificationError(
            f"/api/state missing expected keys {required_keys}: got {list(snapshot) if isinstance(snapshot, dict) else type(snapshot).__name__}"
        )
    st = snapshot.get("status", {})
    if not isinstance(st, dict) or not st.get("qemu_running") or st.get("smp") != TARGET_SMP:
        raise BridgeVerificationError(
            f"/api/state reports invalid QEMU status: {st!r}"
        )
    log_pass(
        f"GET /api/state -> HTTP 200 OK (qemu_running=True, smp={st.get('smp')}, "
        f"pid={st.get('pid')}, Content-Type: {ctype})"
    )


def is_valid_live_telem(frame: object) -> bool:
    if not isinstance(frame, dict):
        return False
    online_harts = frame.get("online_harts")
    pmm = frame.get("pmm")
    harts = frame.get("harts")
    satp = frame.get("satp")
    return (
        online_harts == TARGET_SMP
        and isinstance(pmm, dict)
        and isinstance(pmm.get("total"), int)
        and pmm["total"] > 0
        and isinstance(harts, list)
        and len(harts) == TARGET_SMP
        and isinstance(satp, str)
        and satp.startswith("0x8")
    )


def verify_directives(base_url: str, sse: SSECollector) -> None:
    # 1. "tasks" -> verifies @TASKS non-empty array containing "ovsr_daemon"
    tasks_cursor = sse.frame_count("tasks")
    dispatch_cmd(base_url, "tasks")
    tasks_frame = sse.wait_for_frame(
        "tasks",
        lambda t: (
            isinstance(t, list)
            and len(t) > 0
            and any(isinstance(entry, dict) and entry.get("name") == "ovsr_daemon" for entry in t)
        ),
        start_index=tasks_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@TASKS array containing 'ovsr_daemon'",
    )
    assert isinstance(tasks_frame, list)
    task_names = [e.get("name") for e in tasks_frame if isinstance(e, dict)]
    log_pass(
        f"POST /api/cmd 'tasks' -> @TASKS verified ({len(tasks_frame)} tasks: {task_names})"
    )

    # 2. "steal" -> verifies @EVENT type == "steal" and steals_delta > 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "steal")
    ev_steal = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "steal",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='steal'",
    )
    assert isinstance(ev_steal, dict)
    steals_delta = int(ev_steal.get("steals_delta", 0))
    if steals_delta <= 0:
        raise BridgeVerificationError(
            f"@EVENT 'steal' expected steals_delta > 0, got {ev_steal!r}"
        )
    log_pass(
        f"POST /api/cmd 'steal' -> @EVENT type='steal', steals_delta={steals_delta}, "
        f"workers={ev_steal.get('workers')}, sw_delta={ev_steal.get('sw_delta')}"
    )

    # 3. "lockwar" -> verifies @EVENT type == "lockwar", ticket_cyc > 0, mcs_cyc > 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "lockwar")
    ev_lockwar = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "lockwar",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='lockwar'",
    )
    assert isinstance(ev_lockwar, dict)
    ticket_cyc = int(ev_lockwar.get("ticket_cyc", 0))
    mcs_cyc = int(ev_lockwar.get("mcs_cyc", 0))
    if ticket_cyc <= 0 or mcs_cyc <= 0:
        raise BridgeVerificationError(
            f"@EVENT 'lockwar' expected ticket_cyc > 0 and mcs_cyc > 0, got {ev_lockwar!r}"
        )
    log_pass(
        f"POST /api/cmd 'lockwar' -> @EVENT type='lockwar', "
        f"ticket_cyc={ticket_cyc}, mcs_cyc={mcs_cyc}, ops={ev_lockwar.get('ops')}"
    )

    # 4. "rcu" -> verifies @EVENT type == "rcu", gp_end > gp_start, reads > 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "rcu")
    ev_rcu = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "rcu",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='rcu'",
    )
    assert isinstance(ev_rcu, dict)
    gp_start = int(ev_rcu.get("gp_start", 0))
    gp_end = int(ev_rcu.get("gp_end", 0))
    rcu_reads = int(ev_rcu.get("reads", 0))
    if not (gp_end > gp_start and rcu_reads > 0):
        raise BridgeVerificationError(
            f"@EVENT 'rcu' expected gp_end > gp_start and reads > 0, got {ev_rcu!r}"
        )
    log_pass(
        f"POST /api/cmd 'rcu' -> @EVENT type='rcu', "
        f"gp={gp_start}->{gp_end}, reads={rcu_reads}"
    )

    # 5. "tlb" -> verifies @EVENT type == "tlb", shootdowns_delta > 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "tlb")
    ev_tlb = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "tlb",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='tlb'",
    )
    assert isinstance(ev_tlb, dict)
    shootdowns_delta = int(ev_tlb.get("shootdowns_delta", 0))
    if shootdowns_delta <= 0:
        raise BridgeVerificationError(
            f"@EVENT 'tlb' expected shootdowns_delta > 0, got {ev_tlb!r}"
        )
    log_pass(
        f"POST /api/cmd 'tlb' -> @EVENT type='tlb', "
        f"shootdowns_delta={shootdowns_delta}, total_shootdowns={ev_tlb.get('total_shootdowns')}"
    )

    # 6. "cow" -> verifies @EVENT type == "cow", cow_delta > 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "cow")
    ev_cow = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "cow",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='cow'",
    )
    assert isinstance(ev_cow, dict)
    cow_delta = int(ev_cow.get("cow_delta", 0))
    if cow_delta <= 0:
        raise BridgeVerificationError(
            f"@EVENT 'cow' expected cow_delta > 0, got {ev_cow!r}"
        )
    log_pass(
        f"POST /api/cmd 'cow' -> @EVENT type='cow', "
        f"cow_delta={cow_delta}, clones={ev_cow.get('clones')}"
    )

    # 7. "matmul" -> verifies @EVENT type == "matmul", verified == 1
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "matmul")
    ev_matmul = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "matmul",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='matmul'",
    )
    assert isinstance(ev_matmul, dict)
    if ev_matmul.get("verified") != 1:
        raise BridgeVerificationError(
            f"@EVENT 'matmul' expected verified == 1, got {ev_matmul!r}"
        )
    log_pass(
        f"POST /api/cmd 'matmul' -> @EVENT type='matmul', verified=1, "
        f"dim={ev_matmul.get('dim')}, seq_cyc={ev_matmul.get('seq_cyc')}, "
        f"par_cyc={ev_matmul.get('par_cyc')}"
    )

    # 8. "buddy" -> verifies @EVENT type == "buddy", leaked == 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "buddy")
    ev_buddy = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "buddy",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='buddy'",
    )
    assert isinstance(ev_buddy, dict)
    if "leaked" not in ev_buddy or ev_buddy.get("leaked") != 0:
        raise BridgeVerificationError(
            f"@EVENT 'buddy' expected leaked == 0, got {ev_buddy!r}"
        )
    log_pass(
        f"POST /api/cmd 'buddy' -> @EVENT type='buddy', leaked=0, "
        f"alloc_pages={ev_buddy.get('alloc_pages')}, hits_delta={ev_buddy.get('hits_delta')}"
    )

    # 9. "disk" -> verifies @EVENT type == "disk", verified == 1, len(hex) > 0
    ev_cursor = sse.frame_count("hw_event")
    dispatch_cmd(base_url, "disk")
    ev_disk = sse.wait_for_frame(
        "hw_event",
        lambda e: isinstance(e, dict) and e.get("type") == "disk",
        start_index=ev_cursor,
        timeout=DIRECTIVE_TIMEOUT_SEC,
        description="@EVENT type='disk'",
    )
    assert isinstance(ev_disk, dict)
    disk_hex = ev_disk.get("hex")
    if ev_disk.get("verified") != 1 or not isinstance(disk_hex, str) or len(disk_hex) == 0:
        raise BridgeVerificationError(
            f"@EVENT 'disk' expected verified == 1 and non-empty hex, got {ev_disk!r}"
        )
    log_pass(
        f"POST /api/cmd 'disk' -> @EVENT type='disk', verified=1, "
        f"sector={ev_disk.get('sector')}, hex_len={len(disk_hex)}"
    )


def main() -> int:
    port = find_ephemeral_port()
    base_url = f"http://{HOST}:{port}"

    server_logs: list[str] = []
    server_logs_lock = threading.Lock()
    server_proc: subprocess.Popen | None = None
    log_thread: threading.Thread | None = None
    sse: SSECollector | None = None

    try:
        cmd = [
            "python3",
            "frontend/server.py",
            "--host",
            HOST,
            "--port",
            str(port),
            "--smp",
            str(TARGET_SMP),
        ]
        server_proc = subprocess.Popen(
            cmd,
            cwd=PROJECT_ROOT,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            bufsize=1,
            start_new_session=True,
        )

        def _drain_server_stdout(proc: subprocess.Popen) -> None:
            if proc.stdout is None:
                return
            try:
                for raw in proc.stdout:
                    with server_logs_lock:
                        server_logs.append(raw.rstrip("\r\n"))
                        if len(server_logs) > 200:
                            del server_logs[: len(server_logs) - 200]
            except Exception:
                pass

        log_thread = threading.Thread(
            target=_drain_server_stdout, args=(server_proc,), daemon=True
        )
        log_thread.start()

        wait_for_server_ready(base_url, server_proc, timeout=STARTUP_TIMEOUT_SEC)
        log_pass(
            f"Bridge subprocess online at {base_url} (pid={server_proc.pid}, smp={TARGET_SMP})"
        )

        # Verify HTTP 200 OK for /, /styles.css, /app.js, and /api/state
        verify_endpoints(base_url)

        # Connect to /api/events SSE stream in background reader thread
        sse = SSECollector(f"{base_url}/api/events")
        sse.start(connect_timeout=8.0)
        log_pass(
            f"SSE /api/events stream connected (HTTP {sse.http_status}, "
            f"Content-Type: {sse.content_type})"
        )

        # Wait up to 15s for live bare-metal QEMU @TELEM frames
        telem = sse.wait_for_frame(
            "telem",
            is_valid_live_telem,
            start_index=0,
            timeout=TELEM_TIMEOUT_SEC,
            description=(
                "live @TELEM (online_harts==4, pmm.total>0, len(harts)==4, satp^='0x8')"
            ),
        )
        assert isinstance(telem, dict)
        log_pass(
            f"Live QEMU @TELEM verified: online_harts={telem['online_harts']}, "
            f"pmm.total={telem['pmm']['total']}, len(harts)={len(telem['harts'])}, "
            f"satp={telem['satp']}"
        )

        # Dispatch and verify all 9 interactive kernel directives
        verify_directives(base_url, sse)

        # Confirm all 4 required SSE channels collected live frames
        counts = sse.channel_counts()
        for required_channel in ("telem", "tasks", "hw_event", "console"):
            if counts.get(required_channel, 0) <= 0:
                raise BridgeVerificationError(
                    f"SSE channel '{required_channel}' collected 0 frames: {counts}"
                )
        log_pass(
            f"SSE multi-channel telemetry verified: telem={counts['telem']}, "
            f"tasks={counts['tasks']}, hw_event={counts['hw_event']}, "
            f"console={counts['console']}"
        )

        print(
            "\n[PASS] PANOPTICON-RV64 E2E Bridge & Bare-Metal Silicon Overseer "
            "verification passed (all checks green).",
            flush=True,
        )
        return 0

    except Exception as exc:
        log_fail(str(exc))
        with server_logs_lock:
            tail = list(server_logs[-30:])
        if tail:
            print("--- frontend/server.py recent output ---", file=sys.stderr)
            for line in tail:
                print(f"  {line}", file=sys.stderr)
        return 1

    finally:
        if sse is not None:
            sse.stop()

        if server_proc is not None:
            pgid = server_proc.pid
            if server_proc.poll() is None:
                try:
                    server_proc.terminate()
                    server_proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    try:
                        server_proc.kill()
                        server_proc.wait(timeout=2.0)
                    except Exception:
                        pass
                except Exception:
                    pass
            try:
                os.killpg(pgid, 9)
            except (ProcessLookupError, PermissionError, OSError):
                pass

        if sse is not None:
            sse.join(timeout=2.0)
        if log_thread is not None:
            log_thread.join(timeout=2.0)


if __name__ == "__main__":
    sys.exit(main())
