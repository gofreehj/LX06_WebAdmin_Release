#!/usr/bin/env python3
"""Host E2E & Web88 extension-schema validation for cascade_watch.sh."""

import ctypes
import hashlib
import json
import os
import re
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "runtime" / "cascade-bridge" / "cascade_bridge_client.c"
TPL = ROOT / "runtime" / "cascade-bridge" / "cascade_watch.sh.tpl"
PACKER = ROOT / "scripts" / "pack_cascade_watch.py"

HDR_FMT = "<2sBBIIII"
HELLO_FMT = "<HHIIIii64s"
HELLO_ACK_FMT = "<B3siii64s"
CHUNK_ACK_FMT = "<B3sI"


def read_exact(conn: socket.socket, n: int) -> bytes:
    buf = b""
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            raise EOFError("socket closed")
        buf += chunk
    return buf


def recv_frame(conn: socket.socket):
    hdr = read_exact(conn, 20)
    magic, ftype, flags, gen, seq, trig, plen = struct.unpack(HDR_FMT, hdr)
    assert magic == b"\xa5\x5a", f"bad magic {magic!r}"
    pl = read_exact(conn, plen) if plen else b""
    return ftype, flags, gen, seq, trig, pl


def send_frame(conn: socket.socket, ftype: int, pl: bytes = b"", gen: int = 0, seq: int = 0,
               trig: int = 0, flags: int = 0) -> None:
    hdr = struct.pack(HDR_FMT, b"\xa5\x5a", ftype, flags, gen, seq, trig, len(pl))
    conn.sendall(hdr + pl)


class CascadeBridgeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._td = tempfile.TemporaryDirectory()
        cls.td_path = Path(cls._td.name)
        cls.bin_path = cls.td_path / "cascade-bridge-host"
        subprocess.run(
            ["gcc", "-O2", "-Wall", "-Wextra", "-Werror", "-std=gnu99",
             "-o", str(cls.bin_path), str(SRC), "-lpthread"],
            check=True,
        )

    @classmethod
    def tearDownClass(cls):
        cls._td.cleanup()

    def test_pack_schema_self_extract_and_size_guard(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            sh_path = td_path / "cascade_watch.sh"

            # Pack cascade_watch.sh and verify shell syntax + real C app-extension.h parser
            subprocess.run(
                ["python3", str(PACKER), "--template", str(TPL),
                 "--binary", str(self.bin_path), "--output", str(sh_path)],
                check=True,
            )
            subprocess.run(["sh", "-n", str(sh_path)], check=True)

            sh_txt = sh_path.read_text(encoding="utf-8")
            expected_sha = hashlib.sha256(self.bin_path.read_bytes()).hexdigest()
            self.assertIn(f"CLIENT_SHA='{expected_sha}'", sh_txt)

            m = re.search(r"# LX06-EXTENSION-BEGIN\n# ([^\n]+)\n# LX06-EXTENSION-END", sh_txt)
            self.assertIsNotNone(m)
            ext = json.loads(m.group(1))
            self.assertEqual(ext["version"], 1)
            field_names = {f["name"] for f in ext["fields"]}
            self.assertIn("CS_AX5_BUILTIN_TOOLS", field_names)
            self.assertIn("ulimit -f unlimited", sh_txt)
            self.assertIn("/data/lx06/greetings/", sh_txt)

            # Validate directly with Web88's C app-extension.h ext_read() + ext_greeting_field() + ext_public_schema()
            (td_path / "ext_check.c").write_text(
                '#define _GNU_SOURCE\n#include "app-extension.h"\n'
                'int check_fd(int fd) { struct ext_schema a; return ext_read(fd, &a); }\n'
                'int check_greeting(int fd) { struct ext_schema a; if (ext_read(fd, &a) != 1) return -2; return ext_greeting_field(&a); }\n'
                'int check_event(int fd, const char *line) { struct ext_schema a; if (ext_read(fd, &a) != 1) return -2; return ext_public_schema(line, &a); }\n',
                encoding="utf-8",
            )
            subprocess.run(
                ["gcc", "-shared", "-fPIC", "-O2", f"-I{ROOT / 'hooks' / 'webd'}",
                 str(td_path / "ext_check.c"), "-o", str(td_path / "ext_check.so")],
                check=True,
            )
            lib = ctypes.CDLL(str(td_path / "ext_check.so"))
            lib.check_fd.argtypes = [ctypes.c_int]
            lib.check_greeting.argtypes = [ctypes.c_int]
            lib.check_event.argtypes = [ctypes.c_int, ctypes.c_char_p]
            with open(sh_path, "rb") as f:
                self.assertEqual(lib.check_fd(f.fileno()), 1)
                f.seek(0)
                self.assertGreaterEqual(lib.check_greeting(f.fileno()), 0)
                f.seek(0)
                sample_ev = json.dumps({
                    "step": "configure",
                    "message": "ok",
                    "options": {"CS_MCP_CATALOG": [{"value": "mijia_mcp.sh", "label": "mijia_mcp.sh"}]},
                    "values": {"CS_AX5_HOST": "192.168.31.1", "MODEL_GREETING": "我在呢，请说。"},
                }, ensure_ascii=False).encode("utf-8")
                self.assertEqual(lib.check_event(f.fileno(), sample_ev), 1)

            # Exercise the actual extract_embedded_gzip() from packed cascade_watch.sh
            extract_out = td_path / "extracted-bin"
            extract_script = (
                'set -e\n'
                'fn=$(sed -n "/^extract_embedded_gzip()/,/^}/p" "$0")\n'
                '[ -n "$fn" ]\n'
                'eval "$fn"\n'
                'extract_embedded_gzip client | gzip -dc > "$1"\n'
            )
            subprocess.run(["sh", "-c", extract_script, str(sh_path), str(extract_out)], check=True)
            actual_sha = hashlib.sha256(extract_out.read_bytes()).hexdigest()
            self.assertEqual(actual_sha, expected_sha)

            # Verify --strict-size rejects oversized bundles
            strict_res = subprocess.run(
                ["python3", str(PACKER), "--template", str(TPL),
                 "--binary", str(self.bin_path), "--output", str(td_path / "small.sh"),
                 "--max-bytes", "1024", "--strict-size"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(strict_res.returncode, 0)
            self.assertIn("WARNING:", strict_res.stderr)

    def test_loopback_e2e_audio_interrupt_drain_and_rpc(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)

            played_pcm = td_path / "played.pcm"
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text(
                f'#!/bin/sh\ncat >> "{played_pcm}"\n',
                encoding="utf-8",
            )
            os.chmod(mock_aplay, 0o755)

            mijia_sh = td_path / "mijia_mcp.sh"
            music_sh = td_path / "online_music_mcp.sh"
            # Verify $4 (value) AND $5 (utterance) are passed to mijia_mcp.sh,
            # and CS_AX5_TOKEN / LX06_DIALOG_FD are NOT leaked.
            mijia_sh.write_text(
                '#!/bin/sh\n'
                'printf \'{"code":0,"status":"accepted","cmd":"%s","utterance":"%s","argc":%d,"tok":"%s","dlg":"%s"}\\n\' '
                '"$4" "$5" "$#" "${CS_AX5_TOKEN:-}" "${LX06_DIALOG_FD:-}"\n',
                encoding="utf-8",
            )
            # Verify LX06_MCP_SESSION=1, LX06_MCP_MUSIC_FINAL=1, no secret/FD leaks, and >4KB output
            music_sh.write_text(
                '#!/bin/sh\n'
                'leaked=""\n'
                'for f in /proc/$$/fd/*; do\n'
                '  n=${f##*/}\n'
                '  [ "$n" -le 2 ] 2>/dev/null && continue\n'
                '  t=$(readlink "$f" 2>/dev/null || true)\n'
                '  case "$t" in socket:*|*mic.fifo*) leaked="$leaked$n($t)," ;; esac\n'
                'done\n'
                'printf \'{"code":0,"action":"%s","query":"%s","mcp_session":"%s","mcp_final":"%s","tok":"%s","leaked":"%s"}\\n\' '
                '"$2" "$3" "${LX06_MCP_SESSION:-0}" "${LX06_MCP_MUSIC_FINAL:-0}" "${CS_AX5_TOKEN:-}" "$leaked"\n'
                'if [ "$2" = "bigout" ]; then\n'
                '  i=0; while [ "$i" -lt 200 ]; do printf "0123456789abcdef0123456789abcdef\\n"; i=$((i+1)); done\n'
                'fi\n',
                encoding="utf-8",
            )
            os.chmod(mijia_sh, 0o755)
            os.chmod(music_sh, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(4)

            check_res = {}

            def accept_check():
                c, _ = srv.accept()
                ft, fl, _, _, _, pl = recv_frame(c)
                _, up_ch, _, _, _, _, _, tok = struct.unpack(HELLO_FMT, pl)
                check_res.update(ft=ft, fl=fl, up_ch=up_ch, tok=tok.split(b"\x00", 1)[0].decode())
                ack = struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b"")
                send_frame(c, 0x02, ack)
                c.close()

            t = threading.Thread(target=accept_check)
            t.start()
            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_AX5_TOKEN": "tok123",
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay),
                "CS_MIJIA_SCRIPT": str(mijia_sh),
                "CS_MUSIC_SCRIPT": str(music_sh),
            })
            rc = subprocess.run([str(self.bin_path), "--check"], env=env, timeout=5).returncode
            t.join(timeout=5)
            self.assertEqual(rc, 0)
            self.assertEqual(check_res, {"ft": 0x01, "fl": 0, "up_ch": 1, "tok": "tok123"})

            # Verify --check exit code 3 on invalid IPv4 host
            bad_host_env = env.copy()
            bad_host_env["CS_AX5_HOST"] = "not-an-ip"
            self.assertEqual(
                subprocess.run([str(self.bin_path), "--check"], env=bad_host_env, timeout=5).returncode,
                3,
            )

            # Verify --check exit code 2 on rejected handshake
            def reject_check():
                c, _ = srv.accept()
                recv_frame(c)
                send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 0, b"\x00\x00\x00", 13, -1, -1, b""))
                c.close()

            t_rej = threading.Thread(target=reject_check)
            t_rej.start()
            self.assertEqual(
                subprocess.run([str(self.bin_path), "--check"], env=env, timeout=5).returncode,
                2,
            )
            t_rej.join(timeout=5)

            light_srv, light_cli = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
            env["LX06_DIALOG_FD"] = str(light_cli.fileno())
            env["LX06_DIALOG_CHANNEL"] = os.readlink(f"/proc/self/fd/{light_cli.fileno()}")

            events = {
                "audio_up": 0,
                "barge_in": 0,
                "rpc": {},
                "chunk_acks": {},
                "drain_acks": {},
                "vol_acks": {},
                "repeat_acks": {},
            }
            proc = subprocess.Popen([str(self.bin_path)], env=env, pass_fds=(light_cli.fileno(),))

            stop_feed = threading.Event()

            def feed_fifo():
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(b"\x01\x00" * 1440)
                            f.flush()
                            time.sleep(0.03)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            c, _ = srv.accept()
            c.settimeout(5.0)
            ft, fl, _, _, _, _ = recv_frame(c)
            self.assertEqual(ft, 0x01)
            self.assertNotEqual(fl & 0x04, 0)
            ack = struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b"")
            send_frame(c, 0x02, ack)

            # 1) LED + Downlink audio gen=1 + drain + unsupported control NACK checks
            send_frame(c, 0x20, b"\x02")
            send_frame(c, 0x20, b"\x03")
            send_frame(c, 0x22, b"\x00\x00\x00\x00", seq=51)  # FT_VOLUME_CMD
            send_frame(c, 0x23, b"", seq=52)                  # FT_SAY_REPEAT
            pcm1 = b"\x11\x22" * 512
            send_frame(c, 0x11, pcm1, gen=1, seq=1, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=2)

            # 2) RPC: overlong key + JSON key collision trap + mijia $5 utterance + music LX06_MCP_SESSION + surrogate pair + >4KB output
            overlong_key = "x" * 80
            tricky_mijia = (
                f'{{"{overlong_key}":"ignore","note":"\\"target\\":\\"music\\"","target":"mijia","command":"打开客厅灯"}}'
            ).encode("utf-8")
            send_frame(c, 0x32, tricky_mijia, seq=101)
            send_frame(
                c, 0x32,
                b'{"target":"music","action":"play","query":"\\u7a3b\\u9999\\uD83C\\uDFB5"}',
                seq=102,
            )
            send_frame(
                c, 0x32,
                json.dumps({"target": "music", "action": "bigout", "query": "test"}).encode("utf-8"),
                seq=103,
            )
            # Overlong Chinese string (>255 UTF-8 bytes) must truncate on valid UTF-8 boundary
            send_frame(
                c, 0x32,
                json.dumps({"target": "mijia", "command": "打开客厅灯" * 30}, ensure_ascii=False).encode("utf-8"),
                seq=104,
            )

            def pump_until(pred, timeout=5.0):
                dl = time.time() + timeout
                while time.time() < dl and not pred():
                    ft_, fl_, gen_, seq_, trig_, pl_ = recv_frame(c)
                    if ft_ == 0x10:
                        events["audio_up"] += 1
                        self.assertEqual(len(pl_), 16 + 2880)
                    elif ft_ == 0x34:
                        events["barge_in"] += 1
                    elif ft_ == 0x33:
                        # Every RPC response must be valid standalone JSON (no trailing garbage)
                        events["rpc"][seq_] = json.loads(pl_.decode("utf-8"))
                    elif ft_ == 0x14:
                        res_, _, freed_ = struct.unpack(CHUNK_ACK_FMT, pl_)
                        events["chunk_acks"][(gen_, seq_)] = (res_, freed_)
                    elif ft_ == 0x15:
                        events["drain_acks"][(gen_, seq_)] = pl_[0]
                    elif ft_ == 0x24:
                        events["vol_acks"][seq_] = struct.unpack("<Bi", pl_)
                    elif ft_ == 0x25:
                        events["repeat_acks"][seq_] = pl_[0]

            pump_until(lambda: (
                events["audio_up"] >= 1
                and (1, 1) in events["chunk_acks"]
                and (1, 2) in events["drain_acks"]
                and 51 in events["vol_acks"]
                and 52 in events["repeat_acks"]
                and 101 in events["rpc"]
                and 102 in events["rpc"]
                and 103 in events["rpc"]
                and 104 in events["rpc"]
            ))

            self.assertEqual(events["chunk_acks"][(1, 1)], (0, len(pcm1)))
            self.assertEqual(events["drain_acks"][(1, 2)], 1)
            self.assertEqual(events["vol_acks"][51], (0, -1))
            self.assertEqual(events["repeat_acks"][52], 0)
            self.assertEqual(played_pcm.read_bytes(), pcm1)

            self.assertEqual(events["rpc"][101]["cmd"], "打开客厅灯")
            self.assertEqual(events["rpc"][101]["utterance"], "打开客厅灯")
            self.assertEqual(events["rpc"][101]["argc"], 5)
            self.assertEqual(events["rpc"][101]["tok"], "")
            self.assertEqual(events["rpc"][101]["dlg"], "")
            self.assertEqual(events["rpc"][102]["query"], "稻香🎵")
            self.assertEqual(events["rpc"][102]["mcp_session"], "1")
            self.assertEqual(events["rpc"][102]["mcp_final"], "1")
            self.assertEqual(events["rpc"][102]["tok"], "")
            self.assertEqual(events["rpc"][102]["leaked"], "")
            self.assertEqual(events["rpc"][103]["action"], "bigout")
            # UTF-8 boundary check: strict decode succeeded above and length <= 255 bytes
            self.assertLessEqual(len(events["rpc"][104]["cmd"].encode("utf-8")), 255)
            self.assertTrue(events["rpc"][104]["cmd"].startswith("打开客厅灯"))

            # 3) Double SIGUSR2 barge-in must NOT break next server generation (gen=2)
            proc.send_signal(signal.SIGUSR2)
            time.sleep(0.05)
            proc.send_signal(signal.SIGUSR2)
            pump_until(lambda: events["barge_in"] >= 1)

            # Late gen=1 chunk must be canceled (result=1), while gen=2 must play (result=0)
            send_frame(c, 0x11, b"\x33\x44" * 64, gen=1, seq=3, flags=0x01)
            pcm2 = b"\x55\x66" * 256
            send_frame(c, 0x11, pcm2, gen=2, seq=4, flags=0x01)
            send_frame(c, 0x13, b"", gen=2, seq=5)
            pump_until(lambda: (
                (1, 3) in events["chunk_acks"]
                and (2, 4) in events["chunk_acks"]
                and (2, 5) in events["drain_acks"]
            ))
            self.assertEqual(events["chunk_acks"][(1, 3)][0], 1)
            self.assertEqual(events["chunk_acks"][(2, 4)], (0, len(pcm2)))
            self.assertEqual(events["drain_acks"][(2, 5)], 1)
            self.assertEqual(played_pcm.read_bytes(), pcm1 + pcm2)

            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=5), 0)
            c.close()
            srv.close()
            ft_th.join(timeout=2)

            light_srv.setblocking(False)
            lights = []
            while True:
                try:
                    lights.append(light_srv.recv(1)[0])
                except BlockingIOError:
                    break
            for expected_light in (2, 3, 4, 5, 0):
                self.assertIn(expected_light, lights)
            light_srv.close()
            light_cli.close()

    def test_blocked_aplay_interrupt_is_nonblocking(self):
        """Regression test: stalled aplay pipe must not deadlock FT_AUDIO_INTERRUPT or shutdown."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)

            stalled_aplay = td_path / "stalled_aplay.sh"
            # Never reads stdin so pipe fills completely and blocks write()
            stalled_aplay.write_text("#!/bin/sh\nsleep 30\n", encoding="utf-8")
            os.chmod(stalled_aplay, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(stalled_aplay),
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            stop_feed = threading.Event()

            def feed_fifo():
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(b"\x00\x00" * 1440)
                            f.flush()
                            time.sleep(0.05)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            c, _ = srv.accept()
            c.settimeout(3.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            # Send 128 KiB chunk (>64 KiB Linux pipe buffer) so play_thread_fn blocks on write
            big_chunk = b"\xAA" * (128 * 1024)
            send_frame(c, 0x11, big_chunk, gen=1, seq=10, flags=0x01)
            send_frame(c, 0x11, b"\xBB" * 1024, gen=1, seq=11, flags=0x01)
            time.sleep(0.15)

            t0 = time.monotonic()
            send_frame(c, 0x12, b"", gen=2)
            acks = {}
            while time.monotonic() - t0 < 2.0 and (10 not in acks or 11 not in acks):
                ft, _, gen, seq, _, pl = recv_frame(c)
                if ft == 0x14:
                    res, _, _ = struct.unpack(CHUNK_ACK_FMT, pl)
                    acks[seq] = res

            elapsed = time.monotonic() - t0
            self.assertLess(elapsed, 1.5)
            self.assertEqual(acks.get(10), 1)
            self.assertEqual(acks.get(11), 1)

            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=3), 0)
            c.close()
            srv.close()
            ft_th.join(timeout=2)

    def test_malformed_frames_disconnect_cleanly(self):
        """Regression test: bad magic or oversized payload must exit immediately without spinning."""
        for bad_bytes in (
            b"\xDE\xAD" + b"\x00" * 18,
            struct.pack(HDR_FMT, b"\xa5\x5a", 0x11, 0, 1, 1, 0, 512 * 1024),
        ):
            with tempfile.TemporaryDirectory() as td:
                fifo = str(Path(td) / "mic.fifo")
                os.mkfifo(fifo)
                srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                srv.bind(("127.0.0.1", 0))
                port = srv.getsockname()[1]
                srv.listen(2)

                env = os.environ.copy()
                env.update({
                    "CS_AX5_HOST": "127.0.0.1",
                    "CS_AX5_PORT": str(port),
                    "CS_MIC_FIFO": fifo,
                })
                proc = subprocess.Popen([str(self.bin_path)], env=env)
                c, _ = srv.accept()
                recv_frame(c)
                send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

                t0 = time.monotonic()
                c.sendall(bad_bytes)
                rc = proc.wait(timeout=3)
                self.assertEqual(rc, 0)
                self.assertLess(time.monotonic() - t0, 1.5)
                c.close()
                srv.close()

    def test_stop_aborts_blocked_rpc_process_group(self):
        """Regression test: g_stop / FT_SESSION_END must terminate blocked RPC child process group promptly."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)
            pid_marker = td_path / "rpc_child.pid"
            slow_mijia = td_path / "slow_mijia.sh"
            slow_mijia.write_text(
                f'#!/bin/sh\necho "$$" > "{pid_marker}"\nsleep 30\n',
                encoding="utf-8",
            )
            os.chmod(slow_mijia, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_MIJIA_SCRIPT": str(slow_mijia),
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            c, _ = srv.accept()
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            send_frame(c, 0x32, json.dumps({"target": "mijia", "command": "打开灯"}).encode("utf-8"), seq=201)
            dl = time.time() + 3.0
            while time.time() < dl and not pid_marker.exists():
                time.sleep(0.02)
            self.assertTrue(pid_marker.exists(), "slow mijia RPC did not start")
            child_pid = int(pid_marker.read_text(encoding="utf-8").strip())

            t0 = time.monotonic()
            send_frame(c, 0x16)  # FT_SESSION_END
            self.assertEqual(proc.wait(timeout=3), 0)
            self.assertLess(time.monotonic() - t0, 1.5)

            # Verify child process in detached RPC process group is already terminated
            time.sleep(0.05)
            with self.assertRaises(ProcessLookupError):
                os.kill(child_pid, 0)

            c.close()
            srv.close()

    def test_pipelined_cross_gen_drain_ordering(self):
        """Regression test: pipelined gen=1 chunk+drain followed by gen=2 chunk+drain must stay strictly ordered."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)

            played_pcm = td_path / "played.pcm"
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text(f'#!/bin/sh\ncat >> "{played_pcm}"\n', encoding="utf-8")
            os.chmod(mock_aplay, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay),
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            stop_feed = threading.Event()

            def feed_fifo():
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(b"\x00\x00" * 1440)
                            f.flush()
                            time.sleep(0.05)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            c, _ = srv.accept()
            c.settimeout(5.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            pcm1 = b"\x11\x22" * 512
            pcm2 = b"\x33\x44" * 512
            # Pipeline both generations back-to-back before draining
            send_frame(c, 0x11, pcm1, gen=1, seq=1, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=2)
            send_frame(c, 0x11, pcm2, gen=2, seq=3, flags=0x01)
            send_frame(c, 0x13, b"", gen=2, seq=4)

            order = []
            chunk_acks = {}
            drain_acks = {}
            dl = time.time() + 5.0
            while time.time() < dl and len(drain_acks) < 2:
                ft, _, gen, seq, _, pl = recv_frame(c)
                if ft == 0x14:
                    res, _, freed = struct.unpack(CHUNK_ACK_FMT, pl)
                    chunk_acks[(gen, seq)] = (res, freed)
                    order.append(("chunk", gen, seq))
                elif ft == 0x15:
                    drain_acks[(gen, seq)] = pl[0]
                    order.append(("drain", gen, seq))

            self.assertEqual(chunk_acks.get((1, 1)), (0, len(pcm1)))
            self.assertEqual(drain_acks.get((1, 2)), 1)
            self.assertEqual(chunk_acks.get((2, 3)), (0, len(pcm2)))
            self.assertEqual(drain_acks.get((2, 4)), 1)
            self.assertEqual(
                order,
                [("chunk", 1, 1), ("drain", 1, 2), ("chunk", 2, 3), ("drain", 2, 4)],
            )
            self.assertEqual(played_pcm.read_bytes(), pcm1 + pcm2)

            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=3), 0)
            c.close()
            srv.close()
            ft_th.join(timeout=2)

    def test_mic_fifo_eof_stops_session(self):
        """Regression test: mic FIFO EOF must stop cascade-bridge cleanly instead of hanging deaf."""
        with tempfile.TemporaryDirectory() as td:
            fifo = str(Path(td) / "mic.fifo")
            os.mkfifo(fifo)
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)

            def feed_once_and_close():
                with open(fifo, "wb") as f:
                    f.write(b"\x01\x00" * 1440)
                    f.flush()

            c, _ = srv.accept()
            c.settimeout(3.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            t0 = time.monotonic()
            ft_th = threading.Thread(target=feed_once_and_close)
            ft_th.start()
            ft_th.join(timeout=2)
            rc = proc.wait(timeout=3)
            self.assertEqual(rc, 0)
            self.assertLess(time.monotonic() - t0, 1.5)
            c.close()
            srv.close()

    def test_web_action_verify_before_save(self):
        """Regression test: --web-action verify must probe before saving and preserve saved config on failure."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            packed = td_path / "cascade_watch.sh"
            subprocess.run(
                ["python3", str(PACKER), "--template", str(TPL),
                 "--binary", str(self.bin_path), "--output", str(packed)],
                check=True,
            )

            base_dir = td_path / "base"
            base_dir.mkdir()
            store_file = td_path / "settings.json"
            store_file.write_text(
                json.dumps({
                    "CS_AX5_HOST": "127.0.0.1",
                    "CS_AX5_PORT": "5100",
                    "CS_AX5_TOKEN": "goodtok",
                    "official_wake": "打开级联",
                    "CS_MAX_SECONDS": "900",
                    "CS_ALSA_DEVICE": "notify",
                }),
                encoding="utf-8",
            )

            mock_model_tool = td_path / "mock-model-tool"
            mock_model_tool.write_text(
                '#!/usr/bin/env python3\n'
                'import json, sys\n'
                'data = json.loads(sys.stdin.read())\n'
                'key = sys.argv[2]\n'
                'val = data.get(key, "")\n'
                'if isinstance(val, (dict, list)):\n'
                '    print(json.dumps(val, ensure_ascii=False))\n'
                'else:\n'
                '    print(val)\n',
                encoding="utf-8",
            )
            os.chmod(mock_model_tool, 0o755)

            mock_settings = td_path / "mock-settings"
            mock_settings.write_text(
                '#!/usr/bin/env python3\n'
                f'import json, os, sys\n'
                f'STORE = {str(store_file)!r}\n'
                'cmd = sys.argv[1]\n'
                'cur = json.loads(open(STORE, encoding="utf-8").read())\n'
                'if cmd == "show":\n'
                '    pub = {k: v for k, v in cur.items() if k != "CS_AX5_TOKEN"}\n'
                '    print(json.dumps({"values": pub}, ensure_ascii=False))\n'
                'elif cmd == "save":\n'
                '    req = json.loads(sys.stdin.read())\n'
                '    for k, v in req.get("values", {}).items():\n'
                '        if k == "CS_AX5_TOKEN" and v == "":\n'
                '            continue\n'
                '        cur[k] = v\n'
                '    open(STORE, "w", encoding="utf-8").write(json.dumps(cur, ensure_ascii=False))\n'
                '    pub = {k: v for k, v in cur.items() if k != "CS_AX5_TOKEN"}\n'
                '    print(json.dumps({"message": "ok", "values": pub}, ensure_ascii=False))\n'
                'elif cmd == "run":\n'
                '    env = os.environ.copy()\n'
                '    for k in ("CS_AX5_HOST", "CS_AX5_PORT", "CS_AX5_TOKEN", "CS_MAX_SECONDS", "CS_ALSA_DEVICE"):\n'
                '        if k in cur:\n'
                '            env[k] = str(cur[k])\n'
                '    os.execvpe(sys.argv[3], sys.argv[3:], env)\n'
                'else:\n'
                '    sys.exit(2)\n',
                encoding="utf-8",
            )
            os.chmod(mock_settings, 0o755)

            # Rewrite hardcoded device paths inside temp test copy only
            apps_dir = td_path / "apps"
            apps_dir.mkdir()
            (apps_dir / "mijia_mcp.sh").write_text("#!/bin/sh\n# LX06-HOME-MCP: 1\n", encoding="utf-8")
            (apps_dir / "kids_story_mcp.sh").write_text("#!/bin/sh\n# LX06-MCP-TOOL: self.story.playback\n", encoding="utf-8")
            (apps_dir / "other.sh").write_text("#!/bin/sh\necho hi\n", encoding="utf-8")
            os.symlink(apps_dir / "mijia_mcp.sh", apps_dir / "sym_mcp.sh")

            test_sh = td_path / "cascade_watch_test.sh"
            txt = packed.read_text(encoding="utf-8")
            txt = txt.replace("BASE=/data/lx06/cascade", f"BASE={base_dir}")
            txt = txt.replace("APPS_DIR=/data/lx06/apps", f"APPS_DIR={apps_dir}")
            txt = txt.replace("SETTINGS=/usr/lib/lx06/script-settings", f"SETTINGS={mock_settings}")
            txt = txt.replace("/usr/bin/lx06-model-tool", str(mock_model_tool))
            test_sh.write_text(txt, encoding="utf-8")

            def run_action(action: str, values: dict):
                payload = json.dumps({"action": action, "values": values}, ensure_ascii=False)
                return subprocess.run(
                    ["sh", str(test_sh), "--web-action", action],
                    input=payload,
                    capture_output=True,
                    text=True,
                    timeout=5,
                )

            # 0) --web-action load returns dynamic CS_MCP_CATALOG (only valid regular MCP scripts) and step
            res = run_action("load", {})
            self.assertEqual(res.returncode, 0)
            load_ev = json.loads(res.stdout)
            self.assertEqual(load_ev["step"], "configure")
            cat_vals = sorted(item["value"] for item in load_ev["options"]["CS_MCP_CATALOG"])
            self.assertEqual(cat_vals, ["kids_story_mcp.sh", "mijia_mcp.sh"])

            # 1) Missing client binary must fail verify cleanly without saving
            res = run_action("verify", {"CS_AX5_HOST": "10.0.0.9", "CS_AX5_PORT": "5100", "CS_AX5_TOKEN": "bad"})
            self.assertEqual(res.returncode, 1)
            self.assertIn("尚未解包", json.loads(res.stdout)["message"])
            self.assertEqual(json.loads(store_file.read_text(encoding="utf-8"))["CS_AX5_HOST"], "127.0.0.1")

            # Install host binary into temp BASE
            target_bin = base_dir / "cascade-bridge"
            target_bin.write_bytes(self.bin_path.read_bytes())
            os.chmod(target_bin, 0o700)

            # 2) Invalid IPv4 host must fail verify (exit 1) and NOT overwrite saved settings
            res = run_action("verify", {"CS_AX5_HOST": "bad-ip", "CS_AX5_PORT": "5100", "CS_AX5_TOKEN": ""})
            self.assertEqual(res.returncode, 1)
            self.assertIn("地址格式无效", json.loads(res.stdout)["message"])
            self.assertEqual(json.loads(store_file.read_text(encoding="utf-8"))["CS_AX5_HOST"], "127.0.0.1")

            # 3) Spin up mock AX5 server that requires token == "goodtok"
            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(4)
            seen_tokens = []

            def serve_two():
                for _ in range(2):
                    c, _ = srv.accept()
                    _, _, _, _, _, pl = recv_frame(c)
                    _, _, _, _, _, _, _, tok = struct.unpack(HELLO_FMT, pl)
                    tok_s = tok.split(b"\x00", 1)[0].decode()
                    seen_tokens.append(tok_s)
                    accepted = 1 if tok_s == "goodtok" else 0
                    send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, accepted, b"\x00\x00\x00", 13, -1, -1, b""))
                    c.close()

            th = threading.Thread(target=serve_two)
            th.start()

            # 3a) Wrong token fails without overwriting saved token or port
            res = run_action("verify", {"CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": str(port), "CS_AX5_TOKEN": "wrongtok"})
            self.assertEqual(res.returncode, 1)
            self.assertIn("拒绝了连接握手", json.loads(res.stdout)["message"])
            saved = json.loads(store_file.read_text(encoding="utf-8"))
            self.assertEqual(saved["CS_AX5_TOKEN"], "goodtok")
            self.assertEqual(saved["CS_AX5_PORT"], "5100")

            # 3b) Blank token inherits saved "goodtok", succeeds, and commits new port
            res = run_action("verify", {"CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": str(port), "CS_AX5_TOKEN": ""})
            self.assertEqual(res.returncode, 0)
            self.assertIn("验证成功", json.loads(res.stdout)["message"])
            saved = json.loads(store_file.read_text(encoding="utf-8"))
            self.assertEqual(saved["CS_AX5_TOKEN"], "goodtok")
            self.assertEqual(saved["CS_AX5_PORT"], str(port))

            th.join(timeout=5)
            srv.close()
            self.assertEqual(seen_tokens, ["wrongtok", "goodtok"])

    def _write_greeting_cache(self, greeting_dir: Path, script_id: str, text: str,
                              pcm: bytes, rate: int = 16000, channels: int = 1):
        sdir = greeting_dir / script_id
        sdir.mkdir(parents=True, exist_ok=True)
        os.chmod(greeting_dir, 0o700)
        os.chmod(sdir, 0o700)
        text_bytes = text.encode("utf-8")
        assert len(text_bytes) < 241
        header_txt = text_bytes + b"\x00" * (241 - len(text_bytes))
        byte_rate = rate * channels * 2
        block_align = channels * 2
        wav_hdr = struct.pack(
            "<4sI4s4sIHHIIHH4sI",
            b"RIFF", len(pcm) + 36, b"WAVE",
            b"fmt ", 16, 1, channels, rate, byte_rate, block_align, 16,
            b"data", len(pcm),
        )
        cache_file = sdir / "greeting.cache"
        cache_file.write_bytes(header_txt + wav_hdr + pcm)
        os.chmod(cache_file, 0o600)

    def test_local_greeting_cache_and_ax5_wake_cue_dedup(self):
        """Local greeting.cache plays immediately, mutes mic uplink during greeting, and suppresses duplicate AX5 wake cue."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)

            played_log = td_path / "aplay_args.log"
            played_pcm = td_path / "played.pcm"
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text(
                f'#!/bin/sh\necho "$*" >> "{played_log}"\ncat >> "{played_pcm}"\n',
                encoding="utf-8",
            )
            os.chmod(mock_aplay, 0o755)

            gdir = td_path / "greetings"
            gdir.mkdir()
            greeting_pcm = b"\x21\x43" * 800  # 50ms @ 16kHz mono
            self._write_greeting_cache(gdir, "cascade_watch.sh", "我在呢，请说。", greeting_pcm, rate=16000, channels=1)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay),
                "CS_GREETING_DIR": str(gdir),
                "LX06_SCRIPT_ID": "cascade_watch.sh",
                "MODEL_GREETING": "我在呢，请说。",
                "CS_PLAYBACK_TAIL_MUTE_MS": "50",
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            stop_feed = threading.Event()

            def feed_fifo():
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(b"\x10\x00" * 1440)
                            f.flush()
                            time.sleep(0.03)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            c, _ = srv.accept()
            c.settimeout(5.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            # AX5 sends duplicate pre-think wake cue ("在呢"): must be ACKed with result=0 and NOT played
            dup_wake_pcm = b"\x99\x88" * 512
            send_frame(c, 0x20, b"\x01")  # LED_OP_LISTEN
            send_frame(c, 0x11, dup_wake_pcm, gen=1, seq=1, flags=0x01)

            # Then AX5 enters THINK -> SPEAK -> real TTS reply: MUST play
            real_tts_pcm = b"\x55\x66" * 512
            time.sleep(0.15)
            send_frame(c, 0x20, b"\x02")  # LED_OP_THINK clears wake-cue suppression
            send_frame(c, 0x20, b"\x03")  # LED_OP_SPEAK
            send_frame(c, 0x11, real_tts_pcm, gen=1, seq=2, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=3)

            chunk_acks = {}
            drain_acks = {}
            dl = time.time() + 5.0
            while time.time() < dl and ((1, 1) not in chunk_acks or (1, 2) not in chunk_acks or (1, 3) not in drain_acks):
                ft, _, gen, seq, _, pl = recv_frame(c)
                if ft == 0x14:
                    res, _, freed = struct.unpack(CHUNK_ACK_FMT, pl)
                    chunk_acks[(gen, seq)] = (res, freed)
                elif ft == 0x15:
                    drain_acks[(gen, seq)] = pl[0]

            self.assertEqual(chunk_acks[(1, 1)], (0, len(dup_wake_pcm)))
            self.assertEqual(chunk_acks[(1, 2)], (0, len(real_tts_pcm)))
            self.assertEqual(drain_acks[(1, 3)], 1)

            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=5), 0)
            c.close()
            srv.close()
            ft_th.join(timeout=2)

            # Played PCM must be local greeting + real TTS ONLY (duplicate AX5 wake cue suppressed)
            self.assertEqual(played_pcm.read_bytes(), greeting_pcm + real_tts_pcm)
            aplay_invocations = played_log.read_text(encoding="utf-8").splitlines()
            self.assertTrue(any("-r 16000 -c 1" in line for line in aplay_invocations))
            self.assertTrue(any("-r 24000 -c 1" in line for line in aplay_invocations))

    def test_dynamic_mcp_registry_volume_and_say_repeat(self):
        """Dynamic CS_MCP_SCRIPTS registry supports catalog, mijia, volume, music, story/news MCP, FT_VOLUME_CMD, and FT_SAY_REPEAT."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)
            apps_dir = td_path / "apps"
            apps_dir.mkdir()

            (apps_dir / "mijia_mcp.sh").write_text(
                '#!/bin/sh\n'
                '# LX06-HOME-MCP: 1\n'
                '# LX06-MCP-XIAOAI-REPLY: silent\n'
                'if [ "$1" = "--home-mcp-volume" ]; then\n'
                '  printf \'{"code":0,"op":"%s","val":"%s","volume":65,"xr":"%s"}\\n\' "$2" "$3" "${LX06_MCP_XIAOAI_REPLY:-u}"\n'
                'else\n'
                '  printf \'{"code":0,"act":"%s","dev":"%s","val":"%s","utt":"%s","sess":"%s","xr":"%s"}\\n\' '
                '"$2" "$3" "$4" "$5" "${LX06_MCP_SESSION:-0}" "${LX06_MCP_XIAOAI_REPLY:-u}"\n'
                'fi\n',
                encoding="utf-8",
            )
            (apps_dir / "online_music_mcp.sh").write_text(
                '#!/bin/sh\n'
                '# LX06-MUSIC-MCP: 1\n'
                '# LX06-MUSIC-MCP-SKIP-TITLE: 1\n'
                '# LX06-MCP-XIAOAI-REPLY: silent\n'
                'printf \'{"code":0,"act":"%s","q":"%s","skip":"%s","xr":"%s"}\\n\' '
                '"$2" "$3" "${LX06_MCP_SKIP_TITLE:-u}" "${LX06_MCP_XIAOAI_REPLY:-u}"\n',
                encoding="utf-8",
            )
            (apps_dir / "kids_story_mcp.sh").write_text(
                '#!/bin/sh\n'
                '# LX06-MCP-TOOL: self.story.playback\n'
                '# LX06-MCP-DESCRIPTION: 播放儿童故事\n'
                '# LX06-MCP-CHANNEL-WORDS: 讲故事\n'
                '# LX06-MCP-XIAOAI-REPLY: native\n'
                'if [ "$1" = "--mcp-match" ]; then\n'
                '  case "$2" in *故事*) echo match; exit 0;; *) exit 1;; esac\n'
                'fi\n'
                'printf \'{"code":0,"end_dialog":1,"arg":%s,"sess":"%s","final":"%s","xr":"%s"}\\n\' '
                '"$2" "${LX06_MCP_SESSION:-0}" "${LX06_MCP_MUSIC_FINAL:-0}" "${LX06_MCP_XIAOAI_REPLY:-u}"\n',
                encoding="utf-8",
            )
            (apps_dir / "news_mcp.sh").write_text(
                '#!/bin/sh\n'
                '# LX06-MCP-TOOL: self.news.search\n'
                '# LX06-MCP-DESCRIPTION: 查新闻和天气\n'
                'printf \'{"code":0,"tool":"%s","q":"%s"}\\n\' "$2" "$3"\n',
                encoding="utf-8",
            )
            (apps_dir / "disabled_mcp.sh").write_text(
                '#!/bin/sh\n'
                '# LX06-MCP-TOOL: self.secret.disabled\n'
                'printf \'{"code":0,"message":"should not run"}\\n\'\n',
                encoding="utf-8",
            )
            ubus_log = td_path / "ubus.log"
            mock_ubus = td_path / "mock_ubus.sh"
            mock_ubus.write_text(
                f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{ubus_log}"\nexit 0\n',
                encoding="utf-8",
            )
            os.chmod(mock_ubus, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            mcp_cfg = json.dumps([
                {"id": "row_1", "fields": {"script": "mijia_mcp.sh"}},
                {"id": "row_2", "fields": {"script": "online_music_mcp.sh"}},
                {"id": "row_3", "fields": {"script": "kids_story_mcp.sh"}},
                {"id": "row_4", "fields": {"script": "news_mcp.sh"}},
            ])
            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_APPS_DIR": str(apps_dir),
                "CS_MCP_SCRIPTS": mcp_cfg,
                "CS_AX5_BUILTIN_TOOLS": "ax5",
                "CS_UBUS_BIN": str(mock_ubus),
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            c, _ = srv.accept()
            c.settimeout(5.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            rpcs = {}
            vol_acks = {}
            rep_acks = {}

            def drain_until(pred, timeout=5.0):
                dl = time.time() + timeout
                while time.time() < dl and not pred():
                    ft, _, _, seq, _, pl = recv_frame(c)
                    if ft == 0x33:
                        rpcs[seq] = json.loads(pl.decode("utf-8"))
                    elif ft == 0x24:
                        vol_acks[seq] = struct.unpack("<Bi", pl)
                    elif ft == 0x25:
                        rep_acks[seq] = pl[0]

            try:
                # Batch 1 (within MAX_CONCURRENT_RPC=4)
                send_frame(c, 0x32, json.dumps({"target": "catalog"}).encode(), seq=301)
                send_frame(c, 0x32, json.dumps({
                    "target": "mijia", "action": "on", "device": "客厅灯", "value": "", "utterance": "打开客厅灯"
                }, ensure_ascii=False).encode(), seq=302)
                send_frame(c, 0x32, json.dumps({"target": "volume", "operation": "set", "value": "60"}).encode(), seq=303)
                drain_until(lambda: all(k in rpcs for k in (301, 302, 303)))

                # Batch 2
                send_frame(c, 0x32, json.dumps({
                    "target": "mcp", "tool": "self.story.playback", "query": "三只小猪",
                    "utterance": "讲个三只小猪的故事", "check_match": True
                }, ensure_ascii=False).encode(), seq=304)
                send_frame(c, 0x32, json.dumps({
                    "target": "mcp", "tool": "self.story.playback",
                    "utterance": "今天天气怎么样", "check_match": True
                }, ensure_ascii=False).encode(), seq=305)
                send_frame(c, 0x32, json.dumps({
                    "target": "mcp", "tool": "self_news_search", "utterance": "今天有什么新闻"
                }, ensure_ascii=False).encode(), seq=306)
                drain_until(lambda: all(k in rpcs for k in (304, 305, 306)))

                # Batch 3
                send_frame(c, 0x32, json.dumps({
                    "target": "mcp", "tool": "self.secret.disabled", "query": "x"
                }).encode(), seq=307)
                send_frame(c, 0x32, json.dumps({
                    "target": "music", "action": "next", "query": ""
                }).encode(), seq=310)
                send_frame(c, 0x22, struct.pack("<b", 1), seq=308)  # FT_VOLUME_CMD(+1)
                send_frame(c, 0x23, "你好播报".encode("utf-8"), seq=309)  # FT_SAY_REPEAT
                drain_until(lambda: 307 in rpcs and 310 in rpcs and 308 in vol_acks and 309 in rep_acks)

                self.assertEqual(rpcs[301]["code"], 0)
                self.assertEqual(rpcs[301]["builtin_tools_policy"], "ax5")
                tool_scripts = [t["script"] for t in rpcs[301]["tools"]]
                self.assertEqual(tool_scripts, ["mijia_mcp.sh", "online_music_mcp.sh", "kids_story_mcp.sh", "news_mcp.sh"])

                self.assertEqual(rpcs[302], {"code": 0, "act": "on", "dev": "客厅灯", "val": "", "utt": "打开客厅灯", "sess": "1", "xr": "0"})
                self.assertEqual(rpcs[303], {"code": 0, "op": "set", "val": "60", "volume": 65, "xr": "0"})
                self.assertEqual(rpcs[304]["code"], 0)
                self.assertEqual(rpcs[304]["end_dialog"], 1)
                self.assertEqual(rpcs[304]["arg"], {"query": "三只小猪"})
                self.assertEqual(rpcs[304]["sess"], "1")
                self.assertEqual(rpcs[304]["final"], "1")
                self.assertEqual(rpcs[304]["xr"], "1")
                self.assertEqual(rpcs[305]["code"], 1)
                self.assertEqual(rpcs[305]["status"], "unmatched")
                self.assertEqual(rpcs[306], {"code": 0, "tool": "self.news.search", "q": "今天有什么新闻"})
                self.assertEqual(rpcs[307]["code"], 1)
                self.assertEqual(rpcs[310], {"code": 0, "act": "next", "q": "", "skip": "1", "xr": "0"})
                self.assertEqual(vol_acks[308], (1, 65))
                self.assertEqual(rep_acks[309], 1)
                self.assertIn("你好播报", ubus_log.read_text(encoding="utf-8"))
            finally:
                try:
                    send_frame(c, 0x16)
                except OSError:
                    pass
                self.assertEqual(proc.wait(timeout=5), 0)
                c.close()
                srv.close()

    def test_input_gain_and_playback_disable(self):
        """CS_INPUT_GAIN_DB scales uplink PCM with saturation, and CS_PLAYBACK=0 ACKs downlink silently."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)
            played_pcm = td_path / "played.pcm"
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text(f'#!/bin/sh\ncat >> "{played_pcm}"\n', encoding="utf-8")
            os.chmod(mock_aplay, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay),
                "CS_INPUT_GAIN_DB": "6.0",
                "CS_PLAYBACK": "0",
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            stop_feed = threading.Event()

            def feed_fifo():
                frame = struct.pack("<hh", 1000, 25000) * 720
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(frame)
                            f.flush()
                            time.sleep(0.03)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            c, _ = srv.accept()
            c.settimeout(5.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            pcm_down = b"\x77\x88" * 256
            send_frame(c, 0x11, pcm_down, gen=1, seq=1, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=2)

            got_up = None
            got_ack = None
            got_drain = None
            dl = time.time() + 5.0
            while time.time() < dl and (got_up is None or got_ack is None or got_drain is None):
                ft, _, gen, seq, _, pl = recv_frame(c)
                if ft == 0x10 and got_up is None:
                    got_up = struct.unpack("<hh", pl[16:20])
                elif ft == 0x14 and (gen, seq) == (1, 1):
                    res_, _, freed_ = struct.unpack(CHUNK_ACK_FMT, pl)
                    got_ack = (res_, freed_)
                elif ft == 0x15 and (gen, seq) == (1, 2):
                    got_drain = pl[0]

            # +6 dB ≈ 1.995x: 1000 -> ~1995, 25000 -> saturated at 32767
            self.assertIsNotNone(got_up)
            self.assertGreaterEqual(got_up[0], 1985)
            self.assertLessEqual(got_up[0], 2005)
            self.assertEqual(got_up[1], 32767)
            self.assertEqual(got_ack, (0, len(pcm_down)))
            self.assertEqual(got_drain, 1)
            self.assertFalse(played_pcm.exists())

            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=5), 0)
            c.close()
            srv.close()
            ft_th.join(timeout=2)

    def test_tail_mute_zeroes_uplink_and_connect_retry_on_refused(self):
        """connect_ax5 retries transient ECONNREFUSED, and CS_PLAYBACK_TAIL_MUTE_MS zeroes post-drain uplink PCM."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text('#!/bin/sh\ncat > /dev/null\n', encoding="utf-8")
            os.chmod(mock_aplay, 0o755)

            probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
            probe.close()

            srv_holder = {}
            srv_ready = threading.Event()

            def delayed_listen():
                time.sleep(0.35)
                s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                s.bind(("127.0.0.1", port))
                s.listen(2)
                srv_holder["srv"] = s
                srv_ready.set()

            lt = threading.Thread(target=delayed_listen)
            lt.start()

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay),
                "CS_PLAYBACK_TAIL_MUTE_MS": "500",
                "CS_CONNECT_TIMEOUT_MS": "3000",
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env)
            stop_feed = threading.Event()

            def feed_fifo():
                frame = struct.pack("<h", 1234) * 1440
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(frame)
                            f.flush()
                            time.sleep(0.04)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            self.assertTrue(srv_ready.wait(timeout=3.0))
            srv = srv_holder["srv"]
            srv.settimeout(5.0)
            c, _ = srv.accept()
            c.settimeout(5.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            send_frame(c, 0x11, b"\x11\x22" * 256, gen=1, seq=1, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=2)

            drain_seen = False
            muted_after_drain = False
            unmuted_after_tail = False
            dl = time.time() + 5.0
            while time.time() < dl and not unmuted_after_tail:
                ft, flags, gen, seq, _, pl = recv_frame(c)
                if ft == 0x15 and (gen, seq) == (1, 2):
                    self.assertEqual(pl[0], 1)
                    drain_seen = True
                elif ft == 0x10 and drain_seen:
                    pcm = pl[16:]
                    if not muted_after_drain and pcm == b"\x00" * len(pcm) and (flags & 0x02):
                        muted_after_drain = True
                    elif muted_after_drain and pcm != b"\x00" * len(pcm) and not (flags & 0x02):
                        unmuted_after_tail = True

            self.assertTrue(drain_seen)
            self.assertTrue(muted_after_drain)
            self.assertTrue(unmuted_after_tail)

            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=5), 0)
            c.close()
            srv.close()
            lt.join(timeout=2)
            ft_th.join(timeout=2)

    def test_dialog_log_frame_and_web88_format(self):
        """FT_DIALOG_LOG (0x26) prints Web88 semantic tags ([我说]/[回复]/[工具]/[信息]) to stdout."""
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo,
                "CS_PLAYBACK": "0",
                "MODEL_GREETING": "",
            })
            proc = subprocess.Popen(
                [str(self.bin_path)],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            stop_feed = threading.Event()

            def feed_fifo():
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(b"\x01\x00" * 1440)
                            f.flush()
                            time.sleep(0.05)
                except BrokenPipeError:
                    pass

            ft_th = threading.Thread(target=feed_fifo)
            ft_th.start()

            c, _ = srv.accept()
            c.settimeout(5.0)
            recv_frame(c)
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))
            send_frame(c, 0x26, "我说\t今天天气怎么样".encode("utf-8"))
            send_frame(c, 0x26, "工具\t正在调用 AX5 工具：天气查询".encode("utf-8"))
            send_frame(c, 0x26, "回复\t今天晴朗，气温二十度。".encode("utf-8"))
            send_frame(c, 0x26, "信息\t长时间未说话，自动退出流式级联对话".encode("utf-8"))
            time.sleep(0.15)
            send_frame(c, 0x16)
            stop_feed.set()

            out_b, err_b = proc.communicate(timeout=5)
            self.assertEqual(proc.returncode, 0, err_b.decode())
            out = out_b.decode("utf-8")
            self.assertIn("[成功] 已连接 AX5 流式级联，可以开始说话", out)
            self.assertIn("[我说] 今天天气怎么样", out)
            self.assertIn("[工具] 正在调用 AX5 工具：天气查询", out)
            self.assertIn("[回复] 今天晴朗，气温二十度。", out)
            self.assertIn("[信息] 长时间未说话，自动退出流式级联对话", out)
            c.close()
            srv.close()
            ft_th.join(timeout=2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
