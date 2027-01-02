#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Sprint 135: playos-session host integration test.

Spawns the real `playos-session` binary against a temporary session root and
drives it with fake compositor/shell clients over the PLOS control and
compositor sockets; the game is a shell script that records its environment.
Covers QueryStatus (session:true), ShellReady, LaunchGame/Ack, SetExpectedGame
-> GameSurfaceReady -> GameStarted, GameExited, launch env, ClearExpectedGame,
typed unsupported replies and Shutdown.
"""

import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

MAGIC = 0x504C4F53
GAME_ID = "com.test.fake"
TIMEOUT = 10.0


def encode(obj):
    body = json.dumps(obj).encode()
    return struct.pack("<II", MAGIC, len(body)) + body


def recv_msg(sock, timeout=5.0):
    sock.settimeout(timeout)
    data = sock.recv(65536)
    if len(data) < 8:
        raise RuntimeError(f"short frame: {data!r}")
    magic, length = struct.unpack("<II", data[:8])
    if magic != MAGIC or length > len(data) - 8:
        raise RuntimeError(f"bad frame header: magic={magic:#x} len={length}")
    return json.loads(data[8:8 + length].decode())


def connect(path, retries=100):
    deadline = time.time() + TIMEOUT
    while time.time() < deadline:
        try:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            s.connect(path)
            return s
        except OSError:
            s.close()
            time.sleep(0.05)
    raise RuntimeError(f"could not connect to {path}")


def request(path, msg):
    s = connect(path)
    try:
        s.sendall(encode(msg))
        return recv_msg(s)
    finally:
        s.close()


def wait_file(path, timeout=TIMEOUT):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            return True
        time.sleep(0.05)
    return False


def main():
    if len(sys.argv) < 2:
        print("usage: test_session.py <playos-session-binary>", file=sys.stderr)
        return 2
    binary = sys.argv[1]
    root = tempfile.mkdtemp(prefix="s135-session-test-")
    runtime = os.path.join(root, "run")
    data = os.path.join(root, "data")
    log_path = os.path.join(root, "session.log")
    env_out = os.path.join(root, "game-env.txt")

    # Fake game payload (device /data/games/<id> layout).
    game_dir = os.path.join(data, "games", GAME_ID)
    os.makedirs(os.path.join(game_dir, "bin"))
    with open(os.path.join(game_dir, "manifest.json"), "w", encoding="utf-8") as f:
        json.dump({
            "id": GAME_ID, "name": "Fake Game", "version": "1.0.0",
            "executable": "bin/game", "api_version": 1, "graphics": "none",
            "architecture": "x86_64",
        }, f)
    game_exe = os.path.join(game_dir, "bin", "game")
    with open(game_exe, "w", encoding="utf-8") as f:
        f.write("#!/bin/sh\nenv | sort > \"$PLAYOS_TEST_ENV_OUT\"\n"
                "sleep 0.3\nexit 0\n")
    os.chmod(game_exe, 0o755)

    log = open(log_path, "w", encoding="utf-8")
    env = dict(os.environ)
    env["PLAYOS_TEST_ENV_OUT"] = env_out
    env["PLAYOS_SESSION_ROOT"] = root
    env["PLAYOS_RUNTIME_DIR"] = runtime
    env["PLAYOS_DATA_DIR"] = data
    proc = subprocess.Popen(
        [binary, "--session-root", root, "--runtime-dir", runtime,
         "--data-dir", data, "--no-overlay"],
        env=env, stdout=log, stderr=subprocess.STDOUT)
    failures = []

    def check(cond, what):
        if not cond:
            failures.append(what)

    ctl = os.path.join(runtime, "control.sock")
    cmp_sock = os.path.join(runtime, "compositor.sock")
    try:
        check(wait_file(ctl), "control.sock created")
        check(wait_file(cmp_sock), "compositor.sock created")

        # 1. compositor attaches
        comp = connect(cmp_sock)

        # 2. QueryStatus
        st = request(ctl, {"v": 1, "type": "QueryStatus"})
        check(st.get("type") == "StatusReport", "QueryStatus replies StatusReport")
        check(st.get("session") is True, "StatusReport has session:true")
        check(st.get("device_model") == "PlayOS Session",
              "StatusReport device_model PlayOS Session")
        check(st.get("os") == "session", "StatusReport os session")

        # 3. typed unsupported reply
        err = request(ctl, {"v": 1, "type": "NetworkStatus"})
        check(err.get("type") == "Error", "NetworkStatus replies Error")
        check(err.get("error") == "unsupported", "NetworkStatus error unsupported")

        # 4. shell listener
        shell = connect(ctl)
        shell.sendall(encode({"v": 1, "type": "ShellReady"}))

        # 5. LaunchGame
        s = connect(ctl)
        s.sendall(encode({"v": 1, "type": "LaunchGame", "game_id": GAME_ID,
                          "manifest_path": ""}))
        ack = recv_msg(s)
        s.close()
        check(ack.get("type") == "LaunchGameAck",
              f"LaunchGame replies LaunchGameAck (got {ack.get('type')})")
        check(ack.get("game_id") == GAME_ID, "LaunchGameAck game_id")
        token = ack.get("launch_token")
        check(isinstance(token, str) and len(token) > 0,
              "LaunchGameAck launch_token")

        # 6. compositor gets SetExpectedGame, then reports surface ready
        exp = recv_msg(comp)
        check(exp.get("type") == "SetExpectedGame",
              f"compositor got SetExpectedGame (got {exp.get('type')})")
        check(exp.get("game_id") == GAME_ID, "SetExpectedGame game_id")
        check(exp.get("launch_token") == token, "SetExpectedGame launch_token")
        comp.sendall(encode({"v": 1, "type": "GameSurfaceReady",
                             "game_id": GAME_ID}))

        # 7. shell gets GameStarted then GameExited
        started = recv_msg(shell)
        check(started.get("type") == "GameStarted",
              f"shell got GameStarted (got {started.get('type')})")
        check(started.get("game_id") == GAME_ID, "GameStarted game_id")
        exited = recv_msg(shell)
        check(exited.get("type") == "GameExited",
              f"shell got GameExited (got {exited.get('type')})")
        check(exited.get("exit_code") == 0, "GameExited exit_code 0")

        # 8. compositor gets ClearExpectedGame on exit
        cleared = recv_msg(comp)
        check(cleared.get("type") == "ClearExpectedGame",
              f"compositor got ClearExpectedGame (got {cleared.get('type')})")

        # 9. launch env contract
        with open(env_out, "r", encoding="utf-8") as f:
            genv = dict(line.split("=", 1) for line in f.read().splitlines()
                        if "=" in line)
        check(genv.get("PLAYOS_SESSION") == "1", "game env PLAYOS_SESSION=1")
        check(genv.get("PLAYOS_DATA_DIR") == data, "game env PLAYOS_DATA_DIR")
        check(genv.get("PLAYOS_RUNTIME_DIR") == runtime,
              "game env PLAYOS_RUNTIME_DIR")
        check(genv.get("WAYLAND_DISPLAY") == "playos-0",
              "game env WAYLAND_DISPLAY=playos-0")
        check(genv.get("PLAYOS_PROFILE_ID") not in (None, ""),
              "game env PLAYOS_PROFILE_ID")
        check((genv.get("PLAYOS_SAVE_PATH") or "").startswith(
            os.path.join(data, "profiles")), "game env PLAYOS_SAVE_PATH")
        check(genv.get("PLAYOS_LIFECYCLE_FD") not in (None, ""),
              "game env PLAYOS_LIFECYCLE_FD")
        check("PLAYOS_ACCOUNT_FD" not in genv, "no PLAYOS_ACCOUNT_FD in session")

        # 10. profiles reply from the session registry
        prof = request(ctl, {"v": 1, "type": "ListProfiles"})
        check(prof.get("type") == "ProfilesReport",
              f"ListProfiles replies ProfilesReport (got {prof.get('type')})")

        # 11. SetPerfProfile is a typed refusal
        perf = request(ctl, {"v": 1, "type": "SetPerfProfile",
                             "profile": "performance"})
        check(perf.get("type") == "SetPerfProfile" and
              perf.get("accepted") is False, "SetPerfProfile refused")

        # 12. Shutdown stops the session
        shut = request(ctl, {"v": 1, "type": "Shutdown"})
        check(shut.get("type") == "Shutdown", "Shutdown ack")
        comp.close()
        shell.close()
        try:
            rc = proc.wait(timeout=6)
        except subprocess.TimeoutExpired:
            proc.kill()
            rc = proc.wait(timeout=2)
            failures.append("session did not stop after Shutdown")
        check(rc == 0, f"session exit code 0 (got {rc})")
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=2)
        log.close()
        for sock in (locals().get("comp"),):
            if sock is not None:
                try:
                    sock.close()
                except OSError:
                    pass

    if failures:
        print(f"test_session: {len(failures)} failure(s):", file=sys.stderr)
        for f in failures:
            print(f"  FAIL: {f}", file=sys.stderr)
        try:
            with open(log_path, encoding="utf-8", errors="replace") as lf:
                sys.stderr.write(lf.read())
        except OSError:
            pass
        return 1
    print("test_session: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
