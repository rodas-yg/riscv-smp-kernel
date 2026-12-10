#!/usr/bin/env python3
"""
PANOPTICON-RV64 // Bare-Metal QEMU Serial Bridge & SSE Telemetry Server

Spawns and supervises `qemu-system-riscv64` running `build/kernel.elf` across
4 or 8 preemptive RV64GC harts, bridges bidirectional NS16550A UART0 (0x10000000)
traffic over HTTP + Server-Sent Events (SSE), and serves the interactive
Dystopian Silicon Overseer frontend.
"""

import argparse
import json
import mimetypes
import os
import queue
import signal
import subprocess
import sys
import threading
import time
from collections import deque
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

FRONTEND_DIR = os.path.dirname(os.path.abspath(__file__))
PROJECT_ROOT = os.path.dirname(FRONTEND_DIR)


class QemuOverseerBridge:
    def __init__(self, initial_smp: int = 4) -> None:
        self.smp = initial_smp if initial_smp in (2, 4, 6, 8) else 4
        self.proc: subprocess.Popen | None = None
        self.proc_lock = threading.Lock()
        self.state_lock = threading.Lock()

        self.boot_time = 0.0
        self.stream_armed = False
        self.latest_arch: dict | None = None
        self.latest_telem: dict | None = None
        self.latest_tasks: list = []
        self.telem_history: deque = deque(maxlen=120)
        self.recent_events: deque = deque(maxlen=60)
        self.console_lines: deque = deque(maxlen=400)
        self.subscribers: set[queue.Queue] = set()
        self.sub_lock = threading.Lock()
        self.shutting_down = False

    # ------------------------------------------------------------------
    # Pub/Sub SSE Broadcasting
    # ------------------------------------------------------------------
    def subscribe(self) -> queue.Queue:
        q: queue.Queue = queue.Queue(maxsize=256)
        with self.sub_lock:
            self.subscribers.add(q)
        return q

    def unsubscribe(self, q: queue.Queue) -> None:
        with self.sub_lock:
            self.subscribers.discard(q)

    def broadcast(self, event_type: str, payload: object) -> None:
        msg = f"event: {event_type}\ndata: {json.dumps(payload, separators=(',', ':'))}\n\n"
        dead = []
        with self.sub_lock:
            for q in self.subscribers:
                try:
                    q.put_nowait(msg)
                except queue.Full:
                    try:
                        q.get_nowait()
                        q.put_nowait(msg)
                    except Exception:
                        dead.append(q)
            for q in dead:
                self.subscribers.discard(q)

    def _log_bridge(self, text: str) -> None:
        stamp = time.strftime("%H:%M:%S")
        entry = {"ts": stamp, "line": f"[bridge] {text}", "source": "bridge"}
        with self.state_lock:
            self.console_lines.append(entry)
        self.broadcast("console", entry)

    # ------------------------------------------------------------------
    # Build & QEMU Lifecycle Management
    # ------------------------------------------------------------------
    def ensure_built(self, smp: int) -> tuple[bool, str]:
        self._log_bridge(f"Compiling bare-metal RV64GC kernel image (SMP={smp})...")
        fs_img = os.path.join(PROJECT_ROOT, "build", "fs.img")
        os.makedirs(os.path.join(PROJECT_ROOT, "build"), exist_ok=True)
        if not os.path.exists(fs_img):
            with open(fs_img, "wb") as f:
                f.write(b"\x00" * (4 * 1024 * 1024))

        res = subprocess.run(
            ["make", "all", f"SMP={smp}"],
            cwd=PROJECT_ROOT,
            capture_output=True,
            text=True,
            timeout=60,
        )
        if res.returncode != 0:
            err = (res.stderr or res.stdout or "build failed").strip()
            self._log_bridge(f"BUILD FAILED: {err}")
            return False, err
        self._log_bridge(f"build/kernel.elf linked cleanly for {smp} RISC-V harts.")
        return True, "ok"

    def start_qemu(self, smp: int | None = None) -> tuple[bool, str]:
        with self.proc_lock:
            self._stop_qemu_locked()
            if smp is not None and 1 <= smp <= 8:
                self.smp = smp

            ok, msg = self.ensure_built(self.smp)
            if not ok:
                return False, msg

            kernel_elf = os.path.join(PROJECT_ROOT, "build", "kernel.elf")
            fs_img = os.path.join(PROJECT_ROOT, "build", "fs.img")

            cmd = [
                "qemu-system-riscv64",
                "-machine", "virt",
                "-accel", "tcg,thread=multi",
                "-bios", "none",
                "-smp", str(self.smp),
                "-m", "128M",
                "-nographic",
                "-global", "virtio-mmio.force-legacy=false",
                "-drive", f"file={fs_img},if=none,format=raw,id=x0",
                "-device", "virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0",
                "-kernel", kernel_elf,
            ]

            with self.state_lock:
                self.latest_arch = None
                self.latest_telem = None
                self.latest_tasks = []
                self.telem_history = deque(maxlen=120)
                self.stream_armed = False

            try:
                self.proc = subprocess.Popen(
                    cmd,
                    cwd=PROJECT_ROOT,
                    stdin=subprocess.PIPE,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    text=True,
                    encoding="utf-8",
                    errors="replace",
                    bufsize=1,
                )
            except FileNotFoundError:
                err = "qemu-system-riscv64 not found on PATH"
                self._log_bridge(err)
                return False, err

            self.boot_time = time.time()
            proc_ref = self.proc

            reader = threading.Thread(
                target=self._uart_reader_loop,
                args=(proc_ref,),
                daemon=True,
            )
            reader.start()

            self.broadcast("status", self.get_status_summary())
            return True, "started"

    def _stop_qemu_locked(self) -> None:
        if self.proc is not None:
            p = self.proc
            self.proc = None
            if p.poll() is None:
                try:
                    p.terminate()
                    p.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait(timeout=2.0)
                except Exception:
                    pass

    def stop(self) -> None:
        self.shutting_down = True
        with self.proc_lock:
            self._stop_qemu_locked()

    def send_command(self, cmd: str) -> tuple[bool, str]:
        clean = cmd.strip()
        if not clean:
            return False, "empty command"

        with self.proc_lock:
            if self.proc is None or self.proc.poll() is not None or self.proc.stdin is None:
                return False, "QEMU instance is not running"
            try:
                self.proc.stdin.write(clean + "\n")
                self.proc.stdin.flush()
            except Exception as exc:
                return False, str(exc)

        if clean not in ("telem", "tasks", "status", "arch"):
            stamp = time.strftime("%H:%M:%S")
            entry = {"ts": stamp, "line": f"overseer> {clean}", "source": "tx"}
            with self.state_lock:
                self.console_lines.append(entry)
            self.broadcast("console", entry)
        return True, "sent"

    # ------------------------------------------------------------------
    # Real-Time NS16550A UART0 Line Parser
    # ------------------------------------------------------------------
    def _uart_reader_loop(self, proc: subprocess.Popen) -> None:
        assert proc.stdout is not None
        try:
            for raw_line in proc.stdout:
                line = raw_line.rstrip("\r\n")
                if not line:
                    continue

                if line.startswith("@ARCH "):
                    body = line[6:].strip()
                    try:
                        arch = json.loads(body)
                        with self.state_lock:
                            self.latest_arch = arch
                        self.broadcast("arch", arch)
                    except json.JSONDecodeError:
                        pass
                    continue

                if line.startswith("@TELEM "):
                    body = line[7:].strip()
                    try:
                        telem = json.loads(body)
                        telem["host_ts"] = time.time()
                        with self.state_lock:
                            self.latest_telem = telem
                            self.telem_history.append(telem)
                        self.broadcast("telem", telem)
                    except json.JSONDecodeError:
                        pass
                    continue

                if line.startswith("@TASKS "):
                    body = line[7:].strip()
                    try:
                        tasks = json.loads(body)
                        with self.state_lock:
                            self.latest_tasks = tasks
                        self.broadcast("tasks", tasks)
                    except json.JSONDecodeError:
                        pass
                    continue

                if line.startswith("@EVENT "):
                    body = line[7:].strip()
                    try:
                        ev = json.loads(body)
                        ev["ts"] = time.strftime("%H:%M:%S")
                        with self.state_lock:
                            self.recent_events.append(ev)
                        self.broadcast("hw_event", ev)
                    except json.JSONDecodeError:
                        pass
                    continue

                stamp = time.strftime("%H:%M:%S")
                entry = {"ts": stamp, "line": line, "source": "uart"}
                should_arm = False
                with self.state_lock:
                    self.console_lines.append(entry)
                    if not self.stream_armed and "Silicon Overseer online" in line:
                        self.stream_armed = True
                        should_arm = True

                self.broadcast("console", entry)

                if should_arm:
                    threading.Thread(
                        target=lambda: (time.sleep(0.08), self.send_command("stream on")),
                        daemon=True,
                    ).start()
        except Exception:
            pass
        finally:
            if not self.shutting_down:
                self.broadcast("status", self.get_status_summary())

    def get_status_summary(self) -> dict:
        running = self.proc is not None and self.proc.poll() is None
        return {
            "qemu_running": running,
            "pid": self.proc.pid if running and self.proc else None,
            "smp": self.smp,
            "uptime_sec": round(time.time() - self.boot_time, 1) if running else 0.0,
        }

    def get_full_snapshot(self) -> dict:
        with self.state_lock:
            return {
                "status": self.get_status_summary(),
                "arch": self.latest_arch,
                "telem": self.latest_telem,
                "tasks": self.latest_tasks,
                "events": list(self.recent_events),
                "console": list(self.console_lines)[-120:],
                "history": list(self.telem_history)[-60:],
            }

    def get_history_snapshot(self) -> dict:
        with self.state_lock:
            return {
                "history": list(self.telem_history),
                "arch": self.latest_arch,
            }


BRIDGE = QemuOverseerBridge(initial_smp=4)


class OverseerHTTPHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt: str, *args: object) -> None:
        # Keep terminal output clean unless errors occur
        return

    def _send_json(self, code: int, payload: object) -> None:
        raw = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Access-Control-Allow-Origin", "*")
        self.end_headers()
        self.wfile.write(raw)

    def _read_json_body(self) -> dict:
        length = int(self.headers.get("Content-Length", "0") or "0")
        if length <= 0 or length > 65536:
            return {}
        raw = self.rfile.read(length)
        try:
            return json.loads(raw.decode("utf-8"))
        except Exception:
            return {}

    def do_OPTIONS(self) -> None:
        self.send_response(HTTPStatus.NO_CONTENT)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()

    def do_GET(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path

        if path == "/api/state":
            self._send_json(HTTPStatus.OK, BRIDGE.get_full_snapshot())
            return

        if path == "/api/history":
            self._send_json(HTTPStatus.OK, BRIDGE.get_history_snapshot())
            return

        if path == "/api/events":
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-cache, no-transform")
            self.send_header("Connection", "keep-alive")
            self.send_header("Access-Control-Allow-Origin", "*")
            self.end_headers()

            sub_q = BRIDGE.subscribe()
            try:
                init_frame = (
                    "event: init\ndata: "
                    + json.dumps(BRIDGE.get_full_snapshot(), separators=(",", ":"))
                    + "\n\n"
                )
                self.wfile.write(init_frame.encode("utf-8"))
                self.wfile.flush()

                while not BRIDGE.shutting_down:
                    try:
                        msg = sub_q.get(timeout=12.0)
                        self.wfile.write(msg.encode("utf-8"))
                        self.wfile.flush()
                    except queue.Empty:
                        self.wfile.write(b": heartbeat\n\n")
                        self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                BRIDGE.unsubscribe(sub_q)
            return

        # Serve static frontend assets from frontend/
        rel = "index.html" if path in ("/", "") else path.lstrip("/")
        safe_path = os.path.normpath(os.path.join(FRONTEND_DIR, rel))
        if not safe_path.startswith(FRONTEND_DIR) or not os.path.isfile(safe_path):
            self._send_json(HTTPStatus.NOT_FOUND, {"error": "not found"})
            return

        ctype, _ = mimetypes.guess_type(safe_path)
        if not ctype:
            ctype = "application/octet-stream"

        with open(safe_path, "rb") as f:
            content = f.read()

        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", f"{ctype}; charset=utf-8" if ctype.startswith("text/") or ctype.endswith("javascript") else ctype)
        self.send_header("Content-Length", str(len(content)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(content)

    def do_POST(self) -> None:
        parsed = urlparse(self.path)
        path = parsed.path
        body = self._read_json_body()

        if path == "/api/cmd":
            cmd = str(body.get("cmd", "")).strip()
            ok, msg = BRIDGE.send_command(cmd)
            code = HTTPStatus.OK if ok else HTTPStatus.BAD_REQUEST
            self._send_json(code, {"ok": ok, "message": msg, "cmd": cmd})
            return

        if path == "/api/reboot":
            req_smp = int(body.get("smp", BRIDGE.smp) or BRIDGE.smp)
            if req_smp not in (2, 4, 6, 8):
                req_smp = 4
            ok, msg = BRIDGE.start_qemu(smp=req_smp)
            code = HTTPStatus.OK if ok else HTTPStatus.INTERNAL_SERVER_ERROR
            self._send_json(code, {"ok": ok, "message": msg, "status": BRIDGE.get_status_summary()})
            return

        self._send_json(HTTPStatus.NOT_FOUND, {"error": "unknown endpoint"})


def main() -> int:
    parser = argparse.ArgumentParser(description="PANOPTICON-RV64 Dystopian Silicon Overseer Server")
    parser.add_argument("--host", default="127.0.0.1", help="Bind address (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8080, help="HTTP port (default: 8080)")
    parser.add_argument("--smp", type=int, default=4, choices=[2, 4, 6, 8], help="Initial RISC-V hart count (default: 4)")
    parser.add_argument("--open", action="store_true", help="Open default browser automatically")
    args = parser.parse_args()

    ok, msg = BRIDGE.start_qemu(smp=args.smp)
    if not ok:
        print(f"[WARN] QEMU did not auto-start ({msg}). Frontend will operate with Silicon Twin fallback until rebooted.", file=sys.stderr)

    httpd = ThreadingHTTPServer((args.host, args.port), OverseerHTTPHandler)

    def _shutdown_handler(signum: int, _frame: object) -> None:
        print(f"\n[PANOPTICON-RV64] Signal {signum} received — shutting down QEMU & bridge...")
        BRIDGE.stop()
        threading.Thread(target=httpd.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, _shutdown_handler)
    signal.signal(signal.SIGTERM, _shutdown_handler)

    url = f"http://{args.host}:{args.port}"
    print("======================================================================")
    print(" PANOPTICON-RV64 // DYSTOPIAN SILICON OVERSEER TERMINAL")
    print(f" Substrate Link : LIVE QEMU-SYSTEM-RISCV64 ({args.smp} RV64GC Harts)")
    print(f" Command Deck   : {url}")
    print("======================================================================")
    sys.stdout.flush()

    if args.open:
        try:
            import webbrowser
            webbrowser.open(url)
        except Exception:
            pass

    try:
        httpd.serve_forever()
    finally:
        BRIDGE.stop()
        httpd.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
