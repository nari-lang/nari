#!/usr/bin/env python3
"""Graceful shutdown under interruption, with and without pending I/O."""

import argparse
import os
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def shell_status(returncode):
    return returncode if returncode >= 0 else 128 - returncode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--interpreter", required=True)
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    interpreter = str(Path(args.interpreter).resolve())
    max_wait_ticks = int(os.environ.get("MAX_WAIT_TICKS", "250" if os.name == "nt" else "100"))
    popen_kwargs = {}
    if os.name == "nt":
        popen_kwargs["creationflags"] = subprocess.CREATE_NEW_PROCESS_GROUP | subprocess.CREATE_NEW_CONSOLE

    partners = []

    def fail_with_log(message, log_path):
        print(f"[fail] {message}", file=sys.stderr)
        try:
            print(Path(log_path).read_text(encoding="utf-8", errors="replace"), file=sys.stderr)
        except OSError:
            pass
        raise SystemExit(1)

    def deliver_interrupt(proc):
        if os.name != "nt":
            proc.send_signal(signal.SIGINT)
            return
        # Detach/attach must not happen in this process, do it in a throwaway proc
        # yes this is extremely jank
        code = (
            "import ctypes; from ctypes import wintypes;"
            "k = ctypes.WinDLL('kernel32', use_last_error=True);"
            "k.AttachConsole.argtypes = [wintypes.DWORD]; k.AttachConsole.restype = wintypes.BOOL;"
            "k.GenerateConsoleCtrlEvent.argtypes = [wintypes.DWORD, wintypes.DWORD];"
            "k.GenerateConsoleCtrlEvent.restype = wintypes.BOOL;"
            "k.FreeConsole();"
            f"attached = k.AttachConsole({proc.pid});"
            f"ok = bool(attached and k.GenerateConsoleCtrlEvent(0, {proc.pid}));"
            "import sys; sys.exit(0 if ok else 1)"
        )
        result = subprocess.run([sys.executable, "-c", code], timeout=15)
        if result.returncode != 0:
            raise OSError("GenerateConsoleCtrlEvent failed")

    def run_shutdown_test(name, cmd, env_extra=None, send_interrupt=True, expected_status=0, expected_output=None, log_path=None):
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        # Close the log handle before reading it back
        with open(log_path, "wb") as log_handle:
            proc = subprocess.Popen(
                cmd, cwd=root, env=env, stdout=log_handle, stderr=subprocess.STDOUT, **popen_kwargs,
            )
            try:
                if send_interrupt:
                    time.sleep(0.2)
                    try:
                        deliver_interrupt(proc)
                    except OSError:
                        proc.kill()
                        proc.wait()
                        print(f"[skip] {name}: cannot deliver interrupt on this platform")
                        return
                ticks = 0
                while proc.poll() is None:
                    if ticks >= max_wait_ticks:
                        proc.kill()
                        proc.wait()
                        fail_with_log(f"{name} did not shut down", log_path)
                    time.sleep(0.02)
                    ticks += 1
                    if send_interrupt and ticks % 25 == 0:
                        try:
                            deliver_interrupt(proc)
                        except OSError:
                            pass
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.wait()
        status = shell_status(proc.returncode)
        if status != expected_status:
            fail_with_log(f"{name} exited with status {status}", log_path)
        if expected_output is not None:
            output = Path(log_path).read_text(encoding="utf-8", errors="replace")
            if expected_output not in output:
                fail_with_log(f"{name} did not print '{expected_output}'", log_path)
        print(f"[pass] {name}")

    def start_partner(fifo, mode, hold_seconds):
        code = f"import sys, time; f = open(sys.argv[1], '{mode}'); time.sleep({hold_seconds})"
        partner = subprocess.Popen([sys.executable, "-c", code, str(fifo)])
        partners.append(partner)
        return partner

    def stop_partner(partner):
        if partner.poll() is None:
            partner.terminate()
            try:
                partner.wait(timeout=5)
            except subprocess.TimeoutExpired:
                partner.kill()
                partner.wait()
        partners.remove(partner)

    with tempfile.TemporaryDirectory(prefix="nari-interrupt-") as temporary:
        tmp = Path(temporary)
        log_path = tmp / "output.log"

        def run(name, script, **kwargs):
            env_extra = kwargs.pop("env_extra", None)
            run_shutdown_test(name, [interpreter, str(root / script)], env_extra=env_extra, log_path=str(log_path), **kwargs)

        run("bytecode VM", "tests/interrupt/tight_loop.nari", env_extra={"NARI_DISABLE_JIT": "1"})
        run("trace JIT", "tests/interrupt/trace_jit_loop.nari")
        run("method JIT", "tests/interrupt/method_jit_loop.nari")
        run("pending timeout", "tests/interrupt/pending_timeout.nari")

        if hasattr(os, "mkfifo"):
            fifo = tmp / "pending.pipe"
            os.mkfifo(fifo)
            queued = Path(str(fifo) + ".queued")

            def fifo_case(name, operation, **kwargs):
                run(name, "tests/interrupt/pending_file.nari",
                    env_extra={"NARI_TEST_FIFO": str(fifo), "NARI_TEST_FILE_OP": operation}, **kwargs)
                assert not queued.exists(), f"{name}: queued file should not exist"

            for operation in ("read", "write", "append", "queued"):
                fifo_case(f"pending file {operation}", operation)

            fifo_case("normal exit with pending files", "normal", send_interrupt=False,
                      expected_output="pending files scheduled")
            fifo_case("process.exit with pending files", "exit", send_interrupt=False,
                      expected_output="exit with pending files")

            partner = start_partner(fifo, "w", 10)
            fifo_case("connected FIFO read", "read")
            stop_partner(partner)

            partner = start_partner(fifo, "r", 10)
            fifo_case("full FIFO write", "write")
            stop_partner(partner)

            partner = start_partner(fifo, "r", 0.5)
            fifo_case("closed FIFO peer", "broken", send_interrupt=False,
                      expected_output="closed FIFO write returned Err")
            stop_partner(partner)
        else:
            print("[skip] FIFO shutdown cases (no mkfifo on this platform)")

        if os.environ.get("SKIP_NETWORK_TESTS") != "1":
            run("idle TCP server", "tests/interrupt/idle_server.nari", expected_output="idle server scheduled")
            run("pending TCP read", "tests/interrupt/pending_tcp_read.nari")
            run("pending TCP accept await", "tests/interrupt/pending_accept_await.nari")
            run("pending HTTP response", "tests/interrupt/pending_http.nari")
            run("exit with pending HTTP", "tests/interrupt/pending_http_exit.nari",
                send_interrupt=False, expected_output="exit with pending HTTP")
            run("server callbacks and panic cleanup", "tests/interrupt/server_callbacks_gc.nari",
                send_interrupt=False, expected_status=8,
                expected_output="server handler and GC checks passed")

    for partner in partners:
        if partner.poll() is None:
            partner.kill()
    return 0


if __name__ == "__main__":
    sys.exit(main())
