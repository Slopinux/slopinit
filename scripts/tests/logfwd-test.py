#!/usr/bin/env python3
"""Host regression test for the partial-record drop count and identity header."""

import os
import shutil
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BUILD = Path(os.environ.get("BUILD", ROOT / "build"))
if not BUILD.is_absolute():
    BUILD = ROOT / BUILD
BIN = BUILD / "bin" / "logfwd-test"
REPORTS = BUILD / "reports"
LOG = BUILD / "logs" / "logfwd-test.log"
WORK = Path("build/logfwd-test")
failures = 0
checks = 0


def check(name, condition, detail=""):
    global failures, checks
    checks += 1
    if condition:
        print(f"logfwd-test: PASS: {name}")
    else:
        failures += 1
        print(f"logfwd-test: FAIL: {name}{': ' + detail if detail else ''}",
              file=sys.stderr)


def parse_records(data):
    records = []
    position = 0
    while position < len(data):
        newline = data.find(b"\n", position)
        if newline < 0:
            raise ValueError("record header without newline")
        header = data[position:newline].decode()
        fields = header.split(" ")
        if len(fields) < 6 or fields[0] != "RECORD":
            raise ValueError(f"bad record header: {header!r}")
        length = int(fields[5])
        start = newline + 1
        payload = data[start:start + length]
        if len(payload) != length:
            raise ValueError("truncated record payload")
        records.append((fields, payload))
        position = start + length
    return records


def test_identity(binary):
    identity_dir = WORK / "identity"
    identity_dir.mkdir()
    socket_path = identity_dir / "log.sock"
    if len(str(socket_path)) >= 108:
        check("identity socket path fits", False, str(socket_path))
        return
    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(str(socket_path))
    server.listen(1)
    env = os.environ.copy()
    env["SLOPLOG_SOCKET_DIR"] = str(identity_dir)
    process = subprocess.Popen([str(binary), "identity"], cwd=ROOT, env=env,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    data = b""
    try:
        server.settimeout(5)
        conn, _ = server.accept()
        while True:
            chunk = conn.recv(4096)
            if not chunk:
                break
            data += chunk
        conn.close()
    except Exception as exc:
        check("identity server receives records", False, str(exc))
    finally:
        server.close()
    try:
        out, err = process.communicate(timeout=5)
        check("identity test binary exits 0", process.returncode == 0,
              f"status {process.returncode}, stderr {err.decode(errors='replace')}")
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()
        check("identity test binary exits 0", False, "timeout")
    try:
        records = parse_records(data)
    except ValueError as exc:
        check("identity records are well formed", False, str(exc))
        return
    check("two identity records are received", len(records) == 2, str(records))
    if len(records) != 2:
        return
    fields, payload = records[0]
    check("a non-root record carries uid=<uid> gid=<gid>",
          fields[3] == "unitsvc" and fields[4] == "out" and
          fields[6:] == ["uid=1000", "gid=1002"] and
          payload == b"unit line\n", repr((fields, payload)))
    fields, payload = records[1]
    check("a root record omits the identity fields",
          fields[3] == "slopinit" and fields[4] == "err" and
          fields[6:] == [] and payload == b"unit line\n",
          repr((fields, payload)))


def burst(lines, meet, name):
    """Two bursts of a service, and what `meet` gets from slopinit's code as the logger. Returns the lines of
    the service, whether a note about dropped bytes came, and the milliseconds of each run."""
    directory = WORK / name
    directory.mkdir()
    env = {**os.environ, "SLOPLOG_SOCKET_DIR": str(directory)}
    with socket.socket(socket.AF_UNIX) as server:
        process = subprocess.Popen([BIN, "burst", str(lines)], stdout=subprocess.PIPE, env=env)
        try:
            records = parse_records(meet(server, str(directory / "log.sock")))
            output, _ = process.communicate(timeout=30)
        finally:
            process.kill()
            process.wait()
    check(f"{name}: the service comes to its end", process.returncode == 0)
    text = b"".join(payload for header, payload in records if header[3] == "burst").decode().splitlines()
    note = any(header[3] == "slopinit" and b"bytes dropped" in payload and b"burst=" in payload
               for header, payload in records)
    return text, note, [int(line.split()[1]) for line in output.splitlines() if line.startswith(b"run ")]


def listen(server, path):
    server.bind(path)
    server.listen(1)
    server.settimeout(10)


def test_bursts():
    def slow(server, path):
        listen(server, path)
        data = b""
        with server.accept()[0] as conn:
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
            while chunk := conn.recv(8192):
                data += chunk
                time.sleep(0.002)
        return data

    def crawls(server, path):
        listen(server, path)
        data = b""
        with server.accept()[0] as conn:
            while chunk := conn.recv(2048 if len(data) < 800000 else 65536):
                data += chunk
                if len(data) < 800000:
                    time.sleep(0.015)
        return data

    def hangs(server, path):
        listen(server, path)
        with server.accept()[0] as conn:
            time.sleep(6)
            return b"".join(iter(lambda: conn.recv(65536), b""))

    def comes_late(server, path):
        time.sleep(6)
        listen(server, path)
        with server.accept()[0] as conn:
            return b"".join(iter(lambda: conn.recv(65536), b""))

    whole = [str(number) for number in range(1, 5001)] + ["last-line"]
    text, note, _ = burst(5000, slow, "slow")
    check("a slow logger gets every line of a burst", text == whole * 2 and not note,
          f"{len(text)} lines, note {note}")
    # More than the 200 KB that the socket itself can hold.
    many = 20000
    for name, logger in (("crawls", crawls), ("hangs", hangs), ("comes-late", comes_late)):
        text, note, runs = burst(many, logger, name)
        check(f"{name}: the service waits about two seconds for the logger, and only once",
              len(runs) == 2 and 1500 < runs[0] < 4500 and runs[1] < 1500, str(runs))
        check(f"{name}: the beginning and the end are kept, with a note",
              text[:50] == whole[:50] and text[-50:] == [str(n) for n in range(many - 48, many + 1)] +
              ["last-line"] and len(text) < 2 * many and note,
              f"{len(text)} lines, {text[:3]} to {text[-3:]}, note {note}")


def main():
    global failures
    os.chdir(ROOT)
    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True)
    socket_path = WORK / "log.sock"
    if len(str(socket_path)) >= 108:
        print(f"logfwd-test: FAIL: socket path too long: {socket_path}",
              file=sys.stderr)
        shutil.rmtree(WORK, ignore_errors=True)
        return 1

    server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    server.bind(str(socket_path))
    server.listen(1)
    env = os.environ.copy()
    env["SLOPLOG_SOCKET_DIR"] = str(WORK)
    recovered = subprocess.run([BIN, "recover", WORK], timeout=5,
                               env={**env, "SLOPLOG_SOCKET_DIR": str(WORK / "absent")})
    check("first burst after recovery drains without further drops", recovered.returncode == 0)
    if recovered.returncode == 0:
        server.accept()[0].close()
    # A fast reader used to drain the flood before the fixture saw any loss.
    server.settimeout(5)
    for order in ("flood-first", "quiet-first"):
        child = subprocess.Popen([BIN, order], env=env)
        try:
            with server.accept()[0] as conn:
                conn.settimeout(5)
                records = parse_records(b"".join(iter(lambda: conn.recv(65536), b"")))
            status = child.wait(timeout=5)
            quiet = [p for h, p in records if h[3] == "quiet"]
            check(f"{order}: loss reported and quiet records delivered to fast reader",
                  status == 0 and quiet == [f"quiet {i}\n".encode() for i in range(80)]
                  and any(h[3] == "slopinit" and b"noisy=" in p for h, p in records),
                  f"status {status}, quiet records {len(quiet)}")
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
    process = subprocess.Popen([str(BIN)], cwd=ROOT, env=env,
                               stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE)
    server.settimeout(5)
    try:
        conn, _ = server.accept()
        first = conn.recv(8)
        check("server receives a partial record", len(first) == 8, repr(first))
        # Reset the peer so the next send fails instead of being buffered.
        conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                        struct.pack("ii", 1, 0))
        conn.close()
        # The forwarder reconnects and emits the dropped-bytes note.
        server.settimeout(5)
        note_conn, _ = server.accept()
        note_data = b""
        while True:
            chunk = note_conn.recv(4096)
            if not chunk:
                break
            note_data += chunk
        note_conn.close()
        check("dropped-bytes note names the service", b"bytes dropped" in note_data and
              b"partial=" in note_data, repr(note_data))
    except Exception as exc:
        print(f"logfwd-test: FAIL: server: {exc}", file=sys.stderr)
        failures += 1
    finally:
        server.close()
    try:
        out, err = process.communicate(timeout=5)
    except subprocess.TimeoutExpired:
        process.kill()
        out, err = process.communicate()
        check("test binary exits", False, "timeout")
        out = b""
    check("test binary exits 0", process.returncode == 0,
          f"status {process.returncode}, stderr {err.decode(errors='replace')}")
    dropped = 0
    for line in out.decode(errors="replace").splitlines():
        if line.startswith("dropped="):
            try:
                dropped = int(line.split("=", 1)[1])
            except ValueError:
                dropped = 0
    check("dropped tail is counted", dropped > 0, f"dropped={dropped}")

    offline = subprocess.run([BIN, "offline"], capture_output=True, timeout=10,
                             env={**env, "SLOPLOG_SOCKET_DIR": str(WORK / "absent")})
    check("offline burst bounds reconnects and explicit flush retries",
          offline.returncode == 0, offline.stdout.decode(errors="replace"))
    test_identity(BIN)
    test_bursts()

    REPORTS.mkdir(parents=True, exist_ok=True)
    LOG.parent.mkdir(parents=True, exist_ok=True)
    with LOG.open("a") as stream:
        stream.write(f"binary: {BIN}\n")
        stream.write(f"stdout: {out.decode(errors='replace')}\n")
        stream.write(f"stderr: {err.decode(errors='replace')}\n")
    report = REPORTS / f"logfwd-test-{os.getpid()}.txt"
    report.write_text(
        "test: logfwd partial-record drop and identity header\n"
        f"checks: {checks}\n"
        f"result: {'FAIL' if failures else 'PASS'}\n"
        f"log: {LOG}\n"
    )
    shutil.rmtree(WORK, ignore_errors=True)
    if failures:
        print(f"logfwd-test: FAIL ({failures} of {checks} checks); report: {report}",
              file=sys.stderr)
        return 1
    print(f"logfwd-test: PASS ({checks} checks); report: {report}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"logfwd-test: FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
