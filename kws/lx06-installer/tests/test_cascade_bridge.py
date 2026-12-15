#!/usr/bin/env python3
"""Core host E2E & Web88 extension-schema validation for cascade_watch.sh."""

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

    def test_01_pack_schema_and_size_guard(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            sh_path = td_path / "cascade_watch.sh"

            subprocess.run(
                ["python3", str(PACKER), "--template", str(TPL),
                 "--binary", str(self.bin_path), "--output", str(sh_path)],
                check=True,
            )
            subprocess.run(["sh", "-n", str(sh_path)], check=True)

            sh_txt = sh_path.read_text(encoding="utf-8")
            expected_sha = hashlib.sha256(self.bin_path.read_bytes()).hexdigest()
            self.assertIn(f"CLIENT_SHA='{expected_sha}'", sh_txt)
            self.assertIn("export CS_IDLE_SECONDS='120'", sh_txt)

            m = re.search(r"# LX06-EXTENSION-BEGIN\n# ([^\n]+)\n# LX06-EXTENSION-END", sh_txt)
            self.assertIsNotNone(m)
            ext = json.loads(m.group(1))
            fields = {f["name"]: f for f in ext["fields"]}
            self.assertIn("CS_AX5_BUILTIN_TOOLS", fields)
            self.assertEqual((fields["CS_IDLE_SECONDS"]["default"], fields["CS_IDLE_SECONDS"]["min"], fields["CS_IDLE_SECONDS"]["max"]), ("120", 0, 3600))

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
                    "values": {"CS_AX5_HOST": "192.168.31.1", "CS_IDLE_SECONDS": "120", "MODEL_GREETING": "我在呢，请说。"},
                }, ensure_ascii=False).encode("utf-8")
                self.assertEqual(lib.check_event(f.fileno(), sample_ev), 1)

            extract_out = td_path / "extracted-bin"
            extract_script = (
                'set -e\nfn=$(sed -n "/^extract_embedded_gzip()/,/^}/p" "$0")\n'
                'eval "$fn"\nextract_embedded_gzip client | gzip -dc > "$1"\n'
            )
            subprocess.run(["sh", "-c", extract_script, str(sh_path), str(extract_out)], check=True)
            self.assertEqual(hashlib.sha256(extract_out.read_bytes()).hexdigest(), expected_sha)

            strict_res = subprocess.run(
                ["python3", str(PACKER), "--template", str(TPL), "--binary", str(self.bin_path),
                 "--output", str(td_path / "small.sh"), "--max-bytes", "1024", "--strict-size"],
                capture_output=True, text=True,
            )
            self.assertNotEqual(strict_res.returncode, 0)

    def test_02_loopback_e2e_audio_barge_in_rpc_and_dialog_log(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)

            played_pcm = td_path / "played.pcm"
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text(f'#!/bin/sh\ncat >> "{played_pcm}"\n', encoding="utf-8")
            os.chmod(mock_aplay, 0o755)

            mijia_sh = td_path / "mijia_mcp.sh"
            music_sh = td_path / "online_music_mcp.sh"
            mijia_sh.write_text(
                '#!/bin/sh\n'
                'printf \'{"code":0,"cmd":"%s","utterance":"%s","tok":"%s"}\\n\' "$4" "$5" "${CS_AX5_TOKEN:-}"\n',
                encoding="utf-8",
            )
            music_sh.write_text(
                '#!/bin/sh\n'
                'printf \'{"code":0,"action":"%s","query":"%s","mcp_session":"%s"}\\n\' "$2" "$3" "${LX06_MCP_SESSION:-0}"\n',
                encoding="utf-8",
            )
            os.chmod(mijia_sh, 0o755)
            os.chmod(music_sh, 0o755)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(4)

            def accept_check(accepted: int):
                c, _ = srv.accept()
                recv_frame(c)
                send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, accepted, b"\x00\x00\x00", 13, -1, -1, b""))
                c.close()

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1",
                "CS_AX5_PORT": str(port),
                "CS_AX5_TOKEN": "tok123",
                "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay),
                "CS_MIJIA_SCRIPT": str(mijia_sh),
                "CS_MUSIC_SCRIPT": str(music_sh),
                "CS_IDLE_SECONDS": "60",
            })

            t = threading.Thread(target=accept_check, args=(1,))
            t.start()
            self.assertEqual(subprocess.run([str(self.bin_path), "--check"], env=env, timeout=5).returncode, 0)
            t.join(timeout=5)
            self.assertEqual(subprocess.run([str(self.bin_path), "--check"], env=dict(env, CS_AX5_HOST="bad-ip"), timeout=5).returncode, 3)
            t2 = threading.Thread(target=accept_check, args=(0,))
            t2.start()
            self.assertEqual(subprocess.run([str(self.bin_path), "--check"], env=env, timeout=5).returncode, 2)
            t2.join(timeout=5)

            proc = subprocess.Popen([str(self.bin_path)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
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
            send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1, b"\x00\x00\x00", 13, -1, -1, b""))

            pcm1 = b"\x11\x22" * 512
            send_frame(c, 0x26, "我说\t打开客厅灯".encode("utf-8"))
            send_frame(c, 0x11, pcm1, gen=1, seq=1, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=2)
            send_frame(c, 0x32, b'{"target":"list_tools"}', seq=100)
            send_frame(c, 0x32, json.dumps({"target": "mijia", "command": "打开客厅灯"}, ensure_ascii=False).encode("utf-8"), seq=101)
            send_frame(c, 0x32, b'{"target":"music","action":"play","query":"\\u7a3b\\u9999"}', seq=102)

            events = {"audio_up": 0, "barge_in": 0, "rpc": {}, "chunk_acks": {}, "drain_acks": {}}

            def pump_until(pred, timeout=5.0):
                dl = time.time() + timeout
                while time.time() < dl and not pred():
                    ft_, _, gen_, seq_, _, pl_ = recv_frame(c)
                    if ft_ == 0x10:
                        events["audio_up"] += 1
                    elif ft_ == 0x34:
                        events["barge_in"] += 1
                    elif ft_ == 0x33:
                        events["rpc"][seq_] = json.loads(pl_.decode("utf-8"))
                    elif ft_ == 0x14:
                        res_, _, freed_ = struct.unpack(CHUNK_ACK_FMT, pl_)
                        events["chunk_acks"][(gen_, seq_)] = (res_, freed_)
                    elif ft_ == 0x15:
                        events["drain_acks"][(gen_, seq_)] = pl_[0]

            pump_until(lambda: events["audio_up"] >= 1 and (1, 1) in events["chunk_acks"] and (1, 2) in events["drain_acks"] and {100, 101, 102}.issubset(events["rpc"]))
            self.assertEqual(events["chunk_acks"][(1, 1)], (0, len(pcm1)))
            self.assertEqual(events["drain_acks"][(1, 2)], 1)
            self.assertEqual(events["rpc"][100]["idle_seconds"], 60)
            self.assertEqual(events["rpc"][100]["builtin_tools_policy"], "auto")
            self.assertEqual((events["rpc"][101]["cmd"], events["rpc"][101]["tok"]), ("打开客厅灯", ""))
            self.assertEqual((events["rpc"][102]["query"], events["rpc"][102]["mcp_session"]), ("稻香", "1"))

            # Barge-in cancels late gen=1 and lets gen=2 play cleanly
            proc.send_signal(signal.SIGUSR2)
            pump_until(lambda: events["barge_in"] >= 1)
            pcm2 = b"\x55\x66" * 256
            send_frame(c, 0x11, b"\x33\x44" * 64, gen=1, seq=3, flags=0x01)
            send_frame(c, 0x11, pcm2, gen=2, seq=4, flags=0x01)
            send_frame(c, 0x13, b"", gen=2, seq=5)
            pump_until(lambda: (1, 3) in events["chunk_acks"] and (2, 4) in events["chunk_acks"] and (2, 5) in events["drain_acks"])
            self.assertEqual(events["chunk_acks"][(1, 3)][0], 1)
            self.assertEqual(events["chunk_acks"][(2, 4)], (0, len(pcm2)))
            self.assertEqual(played_pcm.read_bytes(), pcm1 + pcm2)

            send_frame(c, 0x16)
            stop_feed.set()
            stdout_b, _ = proc.communicate(timeout=5)
            self.assertEqual(proc.returncode, 0)
            self.assertIn("[我说] 打开客厅灯", stdout_b.decode("utf-8"))
            c.close()
            srv.close()
            ft_th.join(timeout=2)

    def test_03_web_action_verify_before_save(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            packed = td_path / "cascade_watch.sh"
            subprocess.run(["python3", str(PACKER), "--template", str(TPL), "--binary", str(self.bin_path), "--output", str(packed)], check=True)

            base_dir = td_path / "base"
            base_dir.mkdir()
            store_file = td_path / "settings.json"
            store_file.write_text(json.dumps({
                "CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": "5100", "CS_AX5_TOKEN": "goodtok",
                "CS_IDLE_SECONDS": "120", "CS_MAX_SECONDS": "900", "CS_ALSA_DEVICE": "notify",
            }), encoding="utf-8")

            mock_model_tool = td_path / "mock-model-tool"
            mock_model_tool.write_text(
                '#!/usr/bin/env python3\nimport json, sys\n'
                'v = json.loads(sys.stdin.read()).get(sys.argv[2], "")\n'
                'print(json.dumps(v, ensure_ascii=False) if isinstance(v, (dict, list)) else v)\n',
                encoding="utf-8",
            )
            os.chmod(mock_model_tool, 0o755)

            mock_settings = td_path / "mock-settings"
            mock_settings.write_text(
                f'#!/usr/bin/env python3\nimport json, os, sys\nSTORE = {str(store_file)!r}\n'
                'cmd = sys.argv[1]; cur = json.loads(open(STORE, encoding="utf-8").read())\n'
                'if cmd == "show":\n'
                '  print(json.dumps({"values": {k: v for k, v in cur.items() if k != "CS_AX5_TOKEN"}}, ensure_ascii=False))\n'
                'elif cmd == "save":\n'
                '  for k, v in json.loads(sys.stdin.read()).get("values", {}).items():\n'
                '    if not (k == "CS_AX5_TOKEN" and v == ""): cur[k] = v\n'
                '  open(STORE, "w", encoding="utf-8").write(json.dumps(cur, ensure_ascii=False))\n'
                '  print(json.dumps({"message": "ok", "values": {k: v for k, v in cur.items() if k != "CS_AX5_TOKEN"}}, ensure_ascii=False))\n'
                'elif cmd == "run":\n'
                '  env = os.environ.copy()\n'
                '  for k, v in cur.items(): env[k] = str(v)\n'
                '  os.execvpe(sys.argv[3], sys.argv[3:], env)\n',
                encoding="utf-8",
            )
            os.chmod(mock_settings, 0o755)

            apps_dir = td_path / "apps"
            apps_dir.mkdir()
            (apps_dir / "mijia_mcp.sh").write_text("#!/bin/sh\n# LX06-HOME-MCP: 1\n", encoding="utf-8")
            (apps_dir / "other.sh").write_text("#!/bin/sh\necho hi\n", encoding="utf-8")

            test_sh = td_path / "cascade_watch_test.sh"
            txt = (packed.read_text(encoding="utf-8")
                   .replace("BASE=/data/lx06/cascade", f"BASE={base_dir}")
                   .replace("APPS_DIR=/data/lx06/apps", f"APPS_DIR={apps_dir}")
                   .replace("SETTINGS=/usr/lib/lx06/script-settings", f"SETTINGS={mock_settings}")
                   .replace("/usr/bin/lx06-model-tool", str(mock_model_tool)))
            test_sh.write_text(txt, encoding="utf-8")

            def run_action(action: str, values: dict):
                return subprocess.run(
                    ["sh", str(test_sh), "--web-action", action],
                    input=json.dumps({"action": action, "values": values}, ensure_ascii=False),
                    capture_output=True, text=True, timeout=5,
                )

            load_ev = json.loads(run_action("load", {}).stdout)
            self.assertEqual([x["value"] for x in load_ev["options"]["CS_MCP_CATALOG"]], ["mijia_mcp.sh"])

            target_bin = base_dir / "cascade-bridge"
            target_bin.write_bytes(self.bin_path.read_bytes())
            os.chmod(target_bin, 0o700)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(4)

            def serve_two():
                for _ in range(2):
                    c, _ = srv.accept()
                    _, _, _, _, _, pl = recv_frame(c)
                    tok_s = struct.unpack(HELLO_FMT, pl)[-1].split(b"\x00", 1)[0].decode()
                    send_frame(c, 0x02, struct.pack(HELLO_ACK_FMT, 1 if tok_s == "goodtok" else 0, b"\x00\x00\x00", 13, -1, -1, b""))
                    c.close()

            th = threading.Thread(target=serve_two)
            th.start()
            res_bad = run_action("verify", {"CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": str(port), "CS_AX5_TOKEN": "wrong"})
            self.assertEqual(res_bad.returncode, 1)
            self.assertEqual(json.loads(store_file.read_text(encoding="utf-8"))["CS_AX5_PORT"], "5100")

            res_ok = run_action("verify", {"CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": str(port), "CS_AX5_TOKEN": "", "CS_IDLE_SECONDS": "180"})
            self.assertEqual(res_ok.returncode, 0)
            saved = json.loads(store_file.read_text(encoding="utf-8"))
            self.assertEqual((saved["CS_AX5_TOKEN"], saved["CS_AX5_PORT"], saved["CS_IDLE_SECONDS"]), ("goodtok", str(port), "180"))
            th.join(timeout=5)
            srv.close()

    def test_04_local_greeting_and_ax5_wake_cue_dedup(self):
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            fifo = str(td_path / "mic.fifo")
            os.mkfifo(fifo)
            played_pcm = td_path / "played.pcm"
            mock_aplay = td_path / "mock_aplay.sh"
            mock_aplay.write_text(f'#!/bin/sh\ncat >> "{played_pcm}"\n', encoding="utf-8")
            os.chmod(mock_aplay, 0o755)

            gdir = td_path / "greetings"
            sdir = gdir / "cascade_watch.sh"
            sdir.mkdir(parents=True)
            os.chmod(gdir, 0o700)
            os.chmod(sdir, 0o700)
            greeting_pcm = b"\x21\x43" * 800
            tb = "我在呢，请说。".encode("utf-8")
            wav_hdr = struct.pack("<4sI4s4sIHHIIHH4sI", b"RIFF", len(greeting_pcm) + 36, b"WAVE", b"fmt ", 16, 1, 1, 16000, 32000, 2, 16, b"data", len(greeting_pcm))
            cf = sdir / "greeting.cache"
            cf.write_bytes(tb + b"\x00" * (241 - len(tb)) + wav_hdr + greeting_pcm)
            os.chmod(cf, 0o600)

            srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.listen(2)

            env = os.environ.copy()
            env.update({
                "CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": str(port), "CS_MIC_FIFO": fifo,
                "CS_APLAY_BIN": str(mock_aplay), "CS_GREETING_DIR": str(gdir),
                "LX06_SCRIPT_ID": "cascade_watch.sh", "MODEL_GREETING": "我在呢，请说。",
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

            dup_pcm = b"\x99\x88" * 512
            real_pcm = b"\x55\x66" * 512
            send_frame(c, 0x20, b"\x01")
            send_frame(c, 0x11, dup_pcm, gen=1, seq=1, flags=0x01)
            time.sleep(0.15)
            send_frame(c, 0x20, b"\x02")
            send_frame(c, 0x20, b"\x03")
            send_frame(c, 0x11, real_pcm, gen=1, seq=2, flags=0x01)
            send_frame(c, 0x13, b"", gen=1, seq=3)

            got_drain = False
            dl = time.time() + 5.0
            while time.time() < dl and not got_drain:
                ft, _, gen, seq, _, _ = recv_frame(c)
                if ft == 0x15 and (gen, seq) == (1, 3):
                    got_drain = True

            self.assertTrue(got_drain)
            send_frame(c, 0x16)
            stop_feed.set()
            self.assertEqual(proc.wait(timeout=5), 0)
            self.assertEqual(played_pcm.read_bytes(), greeting_pcm + real_pcm)
            c.close()
            srv.close()
            ft_th.join(timeout=2)

    def test_05_idle_timeout_and_busy_keepalive(self):
        """CS_IDLE_SECONDS=1 keeps session alive while server is busy (THINK), then exits cleanly after 1s of LISTEN idle."""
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
                "CS_AX5_HOST": "127.0.0.1", "CS_AX5_PORT": str(port),
                "CS_MIC_FIFO": fifo, "CS_PLAYBACK": "0", "CS_IDLE_SECONDS": "1",
            })
            proc = subprocess.Popen([str(self.bin_path)], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            stop_feed = threading.Event()

            def feed_fifo():
                try:
                    with open(fifo, "wb") as f:
                        while not stop_feed.is_set():
                            f.write(b"\x00\x00" * 1440)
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

            # Verify list_tools reports idle_seconds=1
            send_frame(c, 0x32, b'{"target":"list_tools"}', seq=1)
            cat_resp = None
            dl = time.time() + 3.0
            while time.time() < dl and cat_resp is None:
                ft, _, _, seq, _, pl = recv_frame(c)
                if ft == 0x33 and seq == 1:
                    cat_resp = json.loads(pl.decode("utf-8"))
            self.assertEqual(cat_resp["idle_seconds"], 1)

            # Busy (THINK) for 1.3s > 1s idle limit must NOT disconnect
            send_frame(c, 0x20, b"\x02")
            time.sleep(1.3)
            self.assertIsNone(proc.poll(), "Client must stay alive while server is busy")

            # Return to LISTEN -> must exit cleanly ~1s later
            t_listen = time.monotonic()
            send_frame(c, 0x20, b"\x01")
            stdout_b, _ = proc.communicate(timeout=5)
            dt = time.monotonic() - t_listen
            stop_feed.set()

            self.assertEqual(proc.returncode, 0)
            self.assertGreaterEqual(dt, 0.9)
            self.assertLess(dt, 2.5)
            self.assertIn("长时间未说话，自动退出流式级联对话", stdout_b.decode("utf-8"))
            c.close()
            srv.close()
            ft_th.join(timeout=2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
