#!/usr/bin/env python3
"""Core host E2E & Web88 C schema regression suite for LX06 pure C11 standalone cascade."""

import base64
import ctypes
import gzip
import hashlib
import http.server
import json
import os
import re
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD_DIR = ROOT / "build"
HOST_BIN = BUILD_DIR / "cascade-standalone-host"
TPL_PATH = ROOT / "runtime" / "cascade-standalone" / "cascade_standalone_watch.sh.tpl"
PACK_PY = ROOT / "scripts" / "pack_cascade_watch.py"
APP_EXT_H = ROOT / "hooks" / "webd" / "app-extension.h"


# ---- Minimal RFC 6455 WebSocket helpers (stdlib only) ----
def ws_accept_key(key: str) -> str:
    magic = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
    return base64.b64encode(hashlib.sha1((key + magic).encode()).digest()).decode()


def ws_recv_frame(sock: socket.socket):
    def read_exact(n):
        buf = bytearray()
        while len(buf) < n:
            chunk = sock.recv(n - len(buf))
            if not chunk:
                return None
            buf.extend(chunk)
        return bytes(buf)

    hdr = read_exact(2)
    if not hdr:
        return None, None
    opcode = hdr[0] & 0x0F
    masked = (hdr[1] & 0x80) != 0
    plen = hdr[1] & 0x7F
    if plen == 126:
        plen = struct.unpack("!H", read_exact(2))[0]
    elif plen == 127:
        plen = struct.unpack("!Q", read_exact(8))[0]
    mask = read_exact(4) if masked else b"\x00\x00\x00\x00"
    data = bytearray(read_exact(plen) or b"")
    if masked:
        for i in range(len(data)):
            data[i] ^= mask[i & 3]
    return opcode, bytes(data)


def ws_send_binary(sock: socket.socket, payload: bytes):
    n = len(payload)
    if n < 126:
        hdr = bytes([0x82, n])
    elif n <= 0xFFFF:
        hdr = bytes([0x82, 126]) + struct.pack("!H", n)
    else:
        hdr = bytes([0x82, 127]) + struct.pack("!Q", n)
    sock.sendall(hdr + payload)


# ---- Volcengine protocol frame builders ----
def build_sauc_server_frame(payload_obj: dict, is_last: bool = False, use_gzip: bool = False) -> bytes:
    raw = json.dumps(payload_obj, ensure_ascii=False).encode("utf-8")
    comp = 0x1 if use_gzip else 0x0
    if use_gzip:
        raw = gzip.compress(raw)
    flags = 0x3 if is_last else 0x1
    seq = -1 if is_last else 1
    hdr = bytes([0x11, (0x9 << 4) | flags, (0x1 << 4) | comp, 0x00])
    return hdr + struct.pack("!iI", seq, len(raw)) + raw


def build_volc_tts_frame(event_id: int, sid: bytes, payload: bytes, is_connect: bool = False) -> bytes:
    hdr = bytes([0x11, (0x9 << 4) | 0x4, (0x0 << 4) | 0x0, 0x00])
    out = bytearray(hdr)
    out.extend(struct.pack("!I", event_id))
    if not is_connect:
        out.extend(struct.pack("!I", len(sid)))
        out.extend(sid)
    out.extend(struct.pack("!I", len(payload)))
    out.extend(payload)
    return bytes(out)


def decode_volc_tts_client_frame(data: bytes):
    ev = struct.unpack("!I", data[4:8])[0]
    off = 8
    sid = b""
    if ev not in (1, 2, 50, 51, 52):
        slen = struct.unpack("!I", data[off : off + 4])[0]
        off += 4
        sid = data[off : off + slen]
        off += slen
    plen = struct.unpack("!I", data[off : off + 4])[0]
    off += 4
    return ev, sid, data[off : off + plen]


# ---- Mock Volcengine WS Server (SAUC ASR + Bidi TTS) ----
class MockVolcWsServer:
    def __init__(self, asr_texts, use_gzip=True, slow_tts_frame=False):
        self.asr_texts = list(asr_texts)
        self.use_gzip = use_gzip
        self.slow_tts_frame = slow_tts_frame
        self.asr_calls = 0
        self.asr_audio_bytes = 0
        self.tts_clauses = []
        self.pong_seen = 0
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.sock.listen(16)
        self.sock.settimeout(0.2)
        self.stop_ev = threading.Event()
        self.th = threading.Thread(target=self._serve, daemon=True)
        self.th.start()

    def _serve(self):
        while not self.stop_ev.is_set():
            try:
                conn, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            threading.Thread(target=self._handle_conn, args=(conn,), daemon=True).start()

    def _handle_conn(self, conn: socket.socket):
        conn.settimeout(5.0)
        try:
            req = b""
            while b"\r\n\r\n" not in req:
                chunk = conn.recv(4096)
                if not chunk:
                    return
                req += chunk
            text = req.decode("utf-8", errors="ignore")
            path = text.split("\r\n", 1)[0].split(" ")[1]
            hdrs = {}
            for line in text.split("\r\n")[1:]:
                if ":" in line:
                    k, v = line.split(":", 1)
                    hdrs[k.strip().lower()] = v.strip()
            if hdrs.get("x-api-key") == "bad-key":
                conn.sendall(b"HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n")
                return
            accept = ws_accept_key(hdrs["sec-websocket-key"])
            conn.sendall(
                f"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                f"Connection: Upgrade\r\nSec-WebSocket-Accept: {accept}\r\n\r\n".encode()
            )
            if "/sauc" in path:
                self._handle_sauc(conn)
            elif "/tts" in path:
                self._handle_tts(conn)
        except Exception:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def _handle_sauc(self, conn: socket.socket):
        idx = self.asr_calls
        self.asr_calls += 1
        transcript = self.asr_texts[idx] if idx < len(self.asr_texts) else "退下"
        while True:
            op, data = ws_recv_frame(conn)
            if op is None or op == 0x8:
                break
            if op == 0x2 and len(data) >= 8:
                mtype = (data[1] >> 4) & 0xF
                flags = data[1] & 0xF
                if mtype == 0x2:
                    plen = struct.unpack("!I", data[4:8])[0]
                    self.asr_audio_bytes += plen
                    if flags in (0x2, 0x3):
                        resp = {
                            "result": {
                                "text": transcript,
                                "utterances": [{"text": transcript, "definite": True}],
                            }
                        }
                        ws_send_binary(conn, build_sauc_server_frame(resp, is_last=True, use_gzip=self.use_gzip))
                        break

    def _handle_tts(self, conn: socket.socket):
        sid = b"mock-sid"
        while True:
            op, data = ws_recv_frame(conn)
            if op is None or op == 0x8:
                break
            if op == 0xA:
                self.pong_seen += 1
                continue
            if op != 0x2 or len(data) < 8:
                continue
            ev, fsid, payload = decode_volc_tts_client_frame(data)
            if fsid:
                sid = fsid
            if ev == 1:
                ws_send_binary(conn, build_volc_tts_frame(50, b"", b"{}", is_connect=True))
            elif ev == 100:
                ws_send_binary(conn, build_volc_tts_frame(150, sid, b"{}"))
            elif ev == 200:
                obj = json.loads(payload.decode("utf-8"))
                self.tts_clauses.append(obj.get("req_params", {}).get("text", ""))
                if self.slow_tts_frame:
                    conn.sendall(b"\x89\x04ping")
                    vframe = build_volc_tts_frame(352, sid, b"\x01\x02" * 16384)
                    raw = bytes([0x82, 126]) + struct.pack("!H", len(vframe)) + vframe
                    conn.sendall(raw[:12])
                    time.sleep(0.06)  # >30ms poll timeout to verify mid-frame tolerance
                    for pos in range(12, len(raw), 4096):
                        conn.sendall(raw[pos : pos + 4096])
                        time.sleep(0.01)
                else:
                    ws_send_binary(conn, build_volc_tts_frame(352, sid, b"\x01\x02" * 960))
            elif ev == 102:
                ws_send_binary(conn, build_volc_tts_frame(152, sid, b"{}"))
            elif ev == 2:
                ws_send_binary(conn, build_volc_tts_frame(52, b"", b"{}", is_connect=True))
                break

    def close(self):
        self.stop_ev.set()
        try:
            self.sock.close()
        except OSError:
            pass
        self.th.join(timeout=2)


# ---- Mock OpenAI HTTP Server (LLM SSE + HTTP ASR + HTTP TTS) ----
def make_wav_16k_mono(n_samples: int = 1600) -> bytes:
    pcm = struct.pack("<" + "h" * n_samples, *([1200] * n_samples))
    dsize = len(pcm)
    hdr = b"RIFF" + struct.pack("<I", 36 + dsize) + b"WAVEfmt " + struct.pack(
        "<IHHIIHH", 16, 1, 1, 16000, 32000, 2, 16
    ) + b"data" + struct.pack("<I", dsize)
    return hdr + pcm


class MockOpenAiServer:
    def __init__(self, llm_responder, asr_text="<|zh|><|HAPPY|>播放周杰伦的晴天"):
        self.llm_responder = llm_responder
        self.asr_text = asr_text
        self.llm_requests = []
        self.asr_uploads = []
        self.tts_requests = []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, fmt, *args):
                pass

            def do_POST(self):
                body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                if self.headers.get("Authorization", "") == "Bearer bad-llm-key":
                    self.send_response(401)
                    self.send_header("Content-Length", "2")
                    self.end_headers()
                    self.wfile.write(b"{}")
                    return

                if self.path.endswith("/chat/completions"):
                    req = json.loads(body.decode("utf-8"))
                    outer.llm_requests.append(req)
                    if not req.get("stream", False):
                        resp = json.dumps({"choices": [{"message": {"content": "ok"}}]}).encode()
                        self.send_response(200)
                        self.send_header("Content-Type", "application/json")
                        self.send_header("Content-Length", str(len(resp)))
                        self.end_headers()
                        self.wfile.write(resp)
                        return
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()
                    for ev in outer.llm_responder(req):
                        chunk = (f"data: {ev}\n\n" if ev != "[DONE]" else "data: [DONE]\n\n").encode("utf-8")
                        self.wfile.write(f"{len(chunk):x}\r\n".encode() + chunk + b"\r\n")
                        self.wfile.flush()
                    self.wfile.write(b"0\r\n\r\n")
                    self.wfile.flush()
                elif self.path.endswith("/audio/transcriptions"):
                    outer.asr_uploads.append(body)
                    resp = json.dumps({"text": outer.asr_text}).encode("utf-8")
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(resp)))
                    self.end_headers()
                    self.wfile.write(resp)
                elif self.path.endswith("/audio/speech"):
                    outer.tts_requests.append(json.loads(body.decode("utf-8")))
                    wav = make_wav_16k_mono(1600)
                    self.send_response(200)
                    self.send_header("Content-Type", "audio/wav")
                    self.send_header("Content-Length", str(len(wav)))
                    self.end_headers()
                    self.wfile.write(wav)
                else:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        self.th = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.th.start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


QUIET_50MS = struct.pack("<" + "h" * 800, *([15] * 800))
SPEECH_50MS = struct.pack("<" + "h" * 800, *([4000 if (i % 8) < 4 else -4000 for i in range(800)]))


def feed_segments(fifo_path: Path, segments, close_after: bool = True):
    """Write paced (kind, ms) segments ('quiet'|'speech') to mic FIFO."""
    try:
        with open(fifo_path, "wb", buffering=0) as f:
            for kind, dur_ms in segments:
                chunk = SPEECH_50MS if kind == "speech" else QUIET_50MS
                for _ in range(max(1, dur_ms // 50)):
                    f.write(chunk)
                    time.sleep(0.05)
            if not close_after:
                time.sleep(3.5)
    except BrokenPipeError:
        pass


class TestCascadeStandalone(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert HOST_BIN.exists(), f"Missing host binary: {HOST_BIN}"

    def test_01_web88_schema_and_pack_roundtrip(self):
        """Validate cascade_standalone_watch.sh.tpl via real C app-extension.h ext_read() + gzip roundtrip."""
        with tempfile.TemporaryDirectory() as td:
            tdp = Path(td)
            stripped_bin = tdp / "cascade-standalone-stripped"
            subprocess.check_call(["cp", str(HOST_BIN), str(stripped_bin)])
            subprocess.check_call(["strip", "--strip-all", str(stripped_bin)])
            packed = tdp / "cascade_standalone_watch.sh"
            subprocess.check_call(
                ["python3", str(PACK_PY), "--template", str(TPL_PATH), "--binary", str(stripped_bin),
                 "--output", str(packed), "--strict-size"],
                stdout=subprocess.PIPE,
            )
            subprocess.check_call(["sh", "-n", str(packed)])

            tpl_text = TPL_PATH.read_text(encoding="utf-8")
            self.assertNotIn("CS_AX5_BUILTIN_TOOLS", tpl_text)
            self.assertNotIn("CS_IDLE_TIMEOUT_MS", tpl_text)
            self.assertIn("export CS_IDLE_SECONDS='120'", tpl_text)
            m = re.search(r"# LX06-EXTENSION-BEGIN\n# ([^\n]+)\n# LX06-EXTENSION-END", tpl_text)
            self.assertIsNotNone(m)
            ext = json.loads(m.group(1))
            idle_f = next(f for f in ext["fields"] if f["name"] == "CS_IDLE_SECONDS")
            self.assertEqual((idle_f["default"], idle_f["min"], idle_f["max"]), ("120", 0, 3600))

            harness_c = tdp / "harness.c"
            harness_so = tdp / "harness.so"
            harness_c.write_text(
                f'#include <fcntl.h>\n#include "{APP_EXT_H}"\n'
                f'int check_file(const char *path) {{\n'
                f'  int fd = open(path, O_RDONLY); if (fd < 0) return -99;\n'
                f'  struct ext_schema s; int rc = ext_read(fd, &s); close(fd);\n'
                f'  if (rc != 1) return rc;\n'
                f'  if (!ext_greeting_field(&s)) return -10;\n'
                f'  const char *ev = "{{\\"step\\":\\"configure\\",\\"message\\":\\"ok\\",'
                f'\\"options\\":{{\\"CS_MCP_CATALOG\\":[{{\\"value\\":\\"mijia_mcp.sh\\",\\"label\\":\\"mijia_mcp.sh\\"}}]}},'
                f'\\"values\\":{{\\"CS_ASR_PROVIDER\\":\\"volc_sauc\\",\\"CS_TTS_PROVIDER\\":\\"volc_bidi\\",\\"CS_IDLE_SECONDS\\":\\"120\\",\\"MODEL_GREETING\\":\\"我在呢\\"}}}}";\n'
                f'  if (!ext_public_schema(ev, &s)) return -11;\n'
                f'  return s.nf;\n'
                f'}}\n',
                encoding="utf-8",
            )
            subprocess.check_call(["gcc", "-shared", "-fPIC", "-O2", str(harness_c), "-lm", "-o", str(harness_so)])
            lib = ctypes.CDLL(str(harness_so))
            lib.check_file.argtypes = [ctypes.c_char_p]
            lib.check_file.restype = ctypes.c_int
            nf = lib.check_file(str(packed).encode())
            self.assertGreaterEqual(nf, 20, f"ext_read failed rc={nf}")
            self.assertLessEqual(nf, 28)

            extract_sh = tdp / "extract.sh"
            extract_sh.write_text(
                f'#!/bin/sh\nLC_ALL=C awk \'$0=="# LX06-GZIP-BEGIN client"{{p=1;next}} '
                f'$0=="# LX06-GZIP-END client"&&p{{exit}} p&&NF{{split($0,r,"\\047");print r[2]}}\' "{packed}" | '
                f'while IFS= read -r o; do printf "$o"; done | gzip -dc > "{tdp}/extracted"\n',
                encoding="utf-8",
            )
            extract_sh.chmod(0o755)
            subprocess.check_call(["/bin/sh", str(extract_sh)])
            self.assertEqual(
                hashlib.sha256(stripped_bin.read_bytes()).hexdigest(),
                hashlib.sha256((tdp / "extracted").read_bytes()).hexdigest(),
            )

    def test_02_check_mode_auth_and_connectivity(self):
        ws_srv = MockVolcWsServer([])
        llm_srv = MockOpenAiServer(lambda req: ["[DONE]"])
        try:
            env = os.environ.copy()
            env.update({
                "CS_ASR_PROVIDER": "volc_sauc",
                "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                "CS_ASR_API_KEY": "good-key",
                "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                "CS_LLM_API_KEY": "good-llm-key",
                "CS_LLM_MODEL": "doubao-test",
                "CS_TTS_PROVIDER": "volc_bidi",
                "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                "CS_TTS_API_KEY": "good-key",
            })
            self.assertEqual(subprocess.run([str(HOST_BIN), "--check"], env=env, capture_output=True).returncode, 0)
            bad_llm = dict(env, CS_LLM_API_KEY="bad-llm-key")
            self.assertEqual(subprocess.run([str(HOST_BIN), "--check"], env=bad_llm, capture_output=True).returncode, 2)
            bad_asr = dict(env, CS_ASR_API_KEY="bad-key")
            self.assertEqual(subprocess.run([str(HOST_BIN), "--check"], env=bad_asr, capture_output=True).returncode, 5)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_03_volc_e2e_greeting_and_slow_chunked_tts(self):
        """Volcengine SAUC(gzip) + SSE LLM + slow chunked Bidi TTS(>30ms) + WS Ping + async aplay + greeting.cache."""
        def responder(req):
            return [
                json.dumps({"choices": [{"delta": {"content": "今天是星期一，天津限行尾号是五和零。"}}]}),
                json.dumps({"choices": [{"delta": {"content": "出门记得注意时间。"}}]}),
                "[DONE]",
            ]

        ws_srv = MockVolcWsServer(["今天天津限号几和几"], use_gzip=True, slow_tts_frame=True)
        llm_srv = MockOpenAiServer(responder)
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                fifo = tdp / "mic.fifo"
                os.mkfifo(fifo)
                aplay_log = tdp / "aplay.pcm"
                fake_aplay = tdp / "fake_aplay.sh"
                fake_aplay.write_text(
                    f"#!/bin/sh\npython3 -c \"import sys, time\n"
                    f"with open('{aplay_log}', 'ab') as f:\n"
                    f"  while True:\n"
                    f"    b = sys.stdin.buffer.read(8192)\n"
                    f"    if not b: break\n"
                    f"    f.write(b); time.sleep(0.02)\"\n",
                    encoding="utf-8",
                )
                fake_aplay.chmod(0o755)

                gdir = tdp / "greetings" / "cascade_standalone_watch.sh"
                gdir.mkdir(parents=True)
                greeting = "我在呢，请说。"
                gbytes = greeting.encode("utf-8")
                (gdir / "greeting.cache").write_bytes(gbytes + b"\x00" * (241 - len(gbytes)) + make_wav_16k_mono(400))

                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-llm-key",
                    "CS_LLM_MODEL": "doubao-test",
                    "CS_TTS_PROVIDER": "volc_bidi",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_TTS_API_KEY": "good-key",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(tdp / "apps"),
                    "CS_GREETINGS_DIR": str(tdp / "greetings"),
                    "CS_APLAY_BIN": str(fake_aplay),
                    "MODEL_GREETING": greeting,
                    "CS_PLAYBACK_TAIL_MUTE_MS": "40",
                    "CS_IDLE_SECONDS": "3",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })
                feeder = threading.Thread(
                    target=feed_segments,
                    args=(fifo, [("quiet", 200), ("speech", 350), ("quiet", 500)], True),
                    daemon=True,
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)

                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                out = proc.stdout.decode("utf-8")
                self.assertIn("[我说] 今天天津限号几和几", out)
                self.assertIn("[回复] 今天是星期一，天津限行尾号是五和零。", out)
                self.assertNotIn("语音合成异常", out)
                self.assertGreaterEqual(ws_srv.pong_seen, 1)
                tool_names = [t["function"]["name"] for t in llm_srv.llm_requests[0].get("tools", [])]
                self.assertIn("volume_control", tool_names)
                self.assertNotIn("get_weather", tool_names)
                self.assertNotIn("web_search", tool_names)
                # greeting wav (844B) + slow chunked TTS PCM (32768 * clauses)
                self.assertGreaterEqual(aplay_log.stat().st_size, 32768 * len(ws_srv.tts_clauses))
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_04_openai_http_and_local_mcp_tools(self):
        """OpenAI HTTP ASR/TTS + local MCP tools (mijia rewrite, task match guard, music end_dialog)."""
        call_no = {"n": 0}

        def responder(req):
            call_no["n"] += 1
            if call_no["n"] == 1:
                return [
                    json.dumps({
                        "choices": [{
                            "delta": {
                                "tool_calls": [
                                    {"index": 0, "id": "c1", "type": "function",
                                     "function": {"name": "mijia_control", "arguments": "{\"action\":\"native\",\"device\":\"客厅\",\"value\":\"打开客厅灯\"}"}},
                                    {"index": 1, "id": "c2", "type": "function",
                                     "function": {"name": "self_task_run", "arguments": "{\"query\":\"测试任务\"}"}},
                                    {"index": 2, "id": "c3", "type": "function",
                                     "function": {"name": "music_control", "arguments": "{\"action\":\"play\",\"query\":\"晴天\"}"}},
                                ]
                            }
                        }]
                    }),
                    "[DONE]",
                ]
            tmsgs = [m for m in req["messages"] if m.get("role") == "tool"]
            self.assertEqual(len(tmsgs), 3)
            self.assertIn("智能家居指令已下发执行", tmsgs[0]["content"])
            self.assertIn("未匹配本机 MCP 通道词", tmsgs[1]["content"])
            self.assertIn("极简短的一句话确认即可", tmsgs[2]["content"])
            return [json.dumps({"choices": [{"delta": {"content": "好的，已为你打开灯并播放晴天。"}}]}), "[DONE]"]

        llm_srv = MockOpenAiServer(responder)
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                apps = tdp / "apps"
                apps.mkdir()
                (apps / "mijia_mcp.sh").write_text(
                    "#!/bin/sh\n# LX06-HOME-MCP: 1\nprintf '{\"code\":0,\"message\":\"操作指令已受理\"}\\n'\n",
                    encoding="utf-8",
                )
                (apps / "mcp_task_watch.sh").write_text(
                    "#!/bin/sh\n# LX06-MCP-TOOL: self.task.run\n# 小爱通道唤醒词=开门\n"
                    "if [ \"$1\" = --mcp-match ]; then exit 1; fi\nprintf '{\"code\":0}\\n'\n",
                    encoding="utf-8",
                )
                (apps / "online_music_mcp.sh").write_text(
                    "#!/bin/sh\n# LX06-MUSIC-MCP: 1\n# LX06-MCP-XIAOAI-REPLY: native\n# LX06-MUSIC-MCP-SKIP-TITLE: 1\n"
                    "printf '{\"code\":0,\"message\":\"即将播放《晴天》\",\"end_dialog\":true}\\n'\n",
                    encoding="utf-8",
                )
                for p in apps.iterdir():
                    p.chmod(0o755)

                fifo = tdp / "mic.fifo"
                os.mkfifo(fifo)
                aplay_log = tdp / "aplay.pcm"
                fake_aplay = tdp / "fake_aplay.sh"
                fake_aplay.write_text(f"#!/bin/sh\ncat >> '{aplay_log}'\n", encoding="utf-8")
                fake_aplay.chmod(0o755)

                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "openai_http",
                    "CS_ASR_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_LLM_MODEL": "qwen-test",
                    "CS_TTS_PROVIDER": "openai_http",
                    "CS_TTS_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_TTS_API_KEY": "good-key",
                    "CS_TTS_FORMAT": "wav",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(apps),
                    "CS_MCP_SCRIPTS": json.dumps([
                        {"id": "r1", "fields": {"script": "mijia_mcp.sh"}},
                        {"id": "r2", "fields": {"script": "mcp_task_watch.sh"}},
                        {"id": "r3", "fields": {"script": "online_music_mcp.sh"}},
                    ]),
                    "CS_SETTINGS_BIN": "/nonexistent/settings",
                    "CS_APLAY_BIN": str(fake_aplay),
                    "MODEL_GREETING": "",
                    "CS_IDLE_SECONDS": "5",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })
                feeder = threading.Thread(
                    target=feed_segments,
                    args=(fifo, [("quiet", 150), ("speech", 350), ("quiet", 500)], False),
                    daemon=True,
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)

                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                self.assertEqual(len(llm_srv.asr_uploads), 1)
                self.assertEqual(len(llm_srv.llm_requests), 2)
                self.assertGreaterEqual(aplay_log.stat().st_size, 4500)
                out = proc.stdout.decode("utf-8")
                self.assertIn("[信息] MCP 操作播报完成，结束本次对话", out)
        finally:
            llm_srv.close()

    def test_05_idle_timeout_preroll_and_noise_no_reset(self):
        """Regression: silence > max_utterance_ms never loops or connects ASR; noise never resets idle timer; delayed speech triggers pre-roll."""
        llm_srv = MockOpenAiServer(lambda req: ["[DONE]"])
        try:
            # (a) Pure silence with CS_MAX_UTTERANCE_MS=1000 and CS_IDLE_SECONDS=2 -> 0 ASR calls, exits ~2s
            ws_a = MockVolcWsServer([], use_gzip=False)
            try:
                with tempfile.TemporaryDirectory() as td:
                    fifo = Path(td) / "mic.fifo"
                    os.mkfifo(fifo)
                    env = os.environ.copy()
                    env.update({
                        "CS_ASR_PROVIDER": "volc_sauc",
                        "CS_ASR_URL": f"ws://127.0.0.1:{ws_a.port}/api/v3/sauc/bigmodel_async",
                        "CS_ASR_API_KEY": "good-key",
                        "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                        "CS_LLM_API_KEY": "good-key",
                        "CS_TTS_URL": f"ws://127.0.0.1:{ws_a.port}/api/v3/tts/bidirection",
                        "CS_MIC_FIFO": str(fifo),
                        "CS_APPS_DIR": str(Path(td) / "apps"),
                        "MODEL_GREETING": "",
                        "CS_PLAYBACK": "0",
                        "CS_IDLE_SECONDS": "2",
                        "CS_MAX_UTTERANCE_MS": "1000",
                    })
                    t0 = time.monotonic()
                    feeder = threading.Thread(
                        target=feed_segments, args=(fifo, [("quiet", 3500)], True), daemon=True
                    )
                    feeder.start()
                    proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=10)
                    dt = time.monotonic() - t0
                    feeder.join(timeout=5)
                    self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                    self.assertEqual(ws_a.asr_calls, 0, "Silence must NOT open cloud ASR WS")
                    self.assertGreaterEqual(dt, 1.8)
                    self.assertLess(dt, 3.3)
                    self.assertIn("长时间未说话，自动退出流式级联对话", proc.stdout.decode("utf-8"))
            finally:
                ws_a.close()

            # (b) Noise/filler ('嗯') mid-window must NOT reset idle timer
            ws_b = MockVolcWsServer(["嗯"], use_gzip=False)
            try:
                with tempfile.TemporaryDirectory() as td:
                    fifo = Path(td) / "mic.fifo"
                    os.mkfifo(fifo)
                    env = os.environ.copy()
                    env.update({
                        "CS_ASR_PROVIDER": "volc_sauc",
                        "CS_ASR_URL": f"ws://127.0.0.1:{ws_b.port}/api/v3/sauc/bigmodel_async",
                        "CS_ASR_API_KEY": "good-key",
                        "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                        "CS_LLM_API_KEY": "good-key",
                        "CS_TTS_URL": f"ws://127.0.0.1:{ws_b.port}/api/v3/tts/bidirection",
                        "CS_MIC_FIFO": str(fifo),
                        "CS_APPS_DIR": str(Path(td) / "apps"),
                        "MODEL_GREETING": "",
                        "CS_PLAYBACK": "0",
                        "CS_IDLE_SECONDS": "2",
                        "CS_SHORT_SILENCE_MS": "200",
                        "CS_LONG_SILENCE_MS": "300",
                    })
                    t0 = time.monotonic()
                    feeder = threading.Thread(
                        target=feed_segments,
                        args=(fifo, [("quiet", 400), ("speech", 250), ("quiet", 2500)], True),
                        daemon=True,
                    )
                    feeder.start()
                    proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=10)
                    dt = time.monotonic() - t0
                    feeder.join(timeout=5)
                    self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                    self.assertEqual(ws_b.asr_calls, 1)
                    self.assertLess(dt, 3.0, "Noise must not reset idle timeout")
                    self.assertIn("长时间未说话，自动退出流式级联对话", proc.stdout.decode("utf-8"))
            finally:
                ws_b.close()

            # (c) Delayed speech after silence > max_utterance_ms still captures pre-roll and exits on local exit intent
            ws_c = MockVolcWsServer(["退下吧"], use_gzip=False)
            try:
                with tempfile.TemporaryDirectory() as td:
                    fifo = Path(td) / "mic.fifo"
                    os.mkfifo(fifo)
                    env = os.environ.copy()
                    env.update({
                        "CS_ASR_PROVIDER": "volc_sauc",
                        "CS_ASR_URL": f"ws://127.0.0.1:{ws_c.port}/api/v3/sauc/bigmodel_async",
                        "CS_ASR_API_KEY": "good-key",
                        "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                        "CS_LLM_API_KEY": "good-key",
                        "CS_TTS_URL": f"ws://127.0.0.1:{ws_c.port}/api/v3/tts/bidirection",
                        "CS_MIC_FIFO": str(fifo),
                        "CS_APPS_DIR": str(Path(td) / "apps"),
                        "MODEL_GREETING": "",
                        "CS_PLAYBACK": "0",
                        "CS_IDLE_SECONDS": "5",
                        "CS_MAX_UTTERANCE_MS": "1000",
                        "CS_SHORT_SILENCE_MS": "250",
                        "CS_LONG_SILENCE_MS": "350",
                    })
                    feeder = threading.Thread(
                        target=feed_segments,
                        args=(fifo, [("quiet", 1300), ("speech", 350), ("quiet", 500)], False),
                        daemon=True,
                    )
                    feeder.start()
                    proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=10)
                    feeder.join(timeout=5)
                    self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                    self.assertEqual(ws_c.asr_calls, 1)
                    # Pre-roll (~500ms=16KB) + remaining speech + silence must reach SAUC
                    self.assertGreaterEqual(ws_c.asr_audio_bytes, 16000)
                    self.assertEqual(len(llm_srv.llm_requests), 0)
                    self.assertIn("[信息] 收到结束词，退出流式级联对话", proc.stdout.decode("utf-8"))
            finally:
                ws_c.close()
        finally:
            llm_srv.close()

    def test_06_custom_goodbye_and_single_char_noise_guard(self):
        """Regression: single-char fragment ('太。') is ignored before LLM, and CS_GOODBYE supports custom words (substring match) + Web88 schema."""
        raw_tpl = TPL_PATH.read_text(encoding="utf-8")
        m = re.search(r"# LX06-EXTENSION-BEGIN\n# (\{.*\})\n# LX06-EXTENSION-END", raw_tpl)
        self.assertIsNotNone(m)
        schema = json.loads(m.group(1))
        fields_by_name = {f["name"]: f for f in schema["fields"]}
        self.assertIn("CS_GOODBYE", fields_by_name)
        self.assertEqual(fields_by_name["CS_GOODBYE"].get("format"), "words")

        llm_srv = MockOpenAiServer(lambda req: ["[DONE]"])
        ws_srv = MockVolcWsServer(["太。", "好了，收工吧。"], use_gzip=False)
        try:
            with tempfile.TemporaryDirectory() as td:
                fifo = Path(td) / "mic.fifo"
                os.mkfifo(fifo)
                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(Path(td) / "apps"),
                    "MODEL_GREETING": "",
                    "CS_GOODBYE": "收工，撤退",
                    "CS_PLAYBACK": "0",
                    "CS_IDLE_SECONDS": "10",
                    "CS_SHORT_SILENCE_MS": "220",
                    "CS_LONG_SILENCE_MS": "320",
                })
                feeder = threading.Thread(
                    target=feed_segments,
                    args=(fifo, [
                        ("quiet", 250), ("speech", 250), ("quiet", 450),
                        ("speech", 350), ("quiet", 450),
                    ], False),
                    daemon=True,
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=12)
                feeder.join(timeout=5)
                out = proc.stdout.decode("utf-8", errors="replace")
                self.assertEqual(proc.returncode, 0, proc.stderr.decode("utf-8", errors="replace"))
                self.assertEqual(ws_srv.asr_calls, 2, f"expected 2 ASR turns, got {ws_srv.asr_calls}\n{out}")
                self.assertEqual(len(llm_srv.llm_requests), 0, "single-char fragment and goodbye must not call LLM")
                self.assertIn("[信息] 收到结束词，退出流式级联对话", out)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_07_keyword_barge_in_and_mid_playback_goodbye(self):
        """Full-duplex: keyword barge-in ('等一下') cancels active playback, and mid-playback goodbye ('结束对话') exits cleanly."""
        with tempfile.TemporaryDirectory() as td:
            sock_path = Path(td) / "ctrl.sock"
            ctrl_srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            ctrl_srv.bind(str(sock_path))
            ctrl_srv.listen(2)
            ctrl_srv.settimeout(8.0)

            scripted_ctrl = ["等一下", "好了结束对话"]
            ctrl_events = []

            def ctrl_loop():
                try:
                    conn, _ = ctrl_srv.accept()
                    conn.settimeout(5.0)
                    idx = 0
                    while idx < len(scripted_ctrl):
                        pkt = conn.recv(4096)
                        if not pkt:
                            break
                        if pkt[:1] in (b"S", b"V"):
                            epoch = int.from_bytes(pkt[1:5], "little") if len(pkt) >= 5 else 1
                            dlg = f"dlg_{idx + 1}"
                            conn.send(json.dumps({"type": "ready", "epoch": epoch, "dialog": dlg}).encode())
                            time.sleep(0.08)
                            txt = scripted_ctrl[idx]
                            idx += 1
                            ctrl_events.append(txt)
                            conn.send(json.dumps({
                                "header": {"dialog_id": dlg, "namespace": "SpeechRecognizer", "name": "RecognizeResult"},
                                "payload": {"is_final": True, "results": [{"text": txt}]},
                            }).encode())
                    # Keep socket open until client closes cleanly
                    try:
                        while conn.recv(4096):
                            pass
                    except Exception:
                        pass
                    conn.close()
                except Exception:
                    pass

            cth = threading.Thread(target=ctrl_loop, daemon=True)
            cth.start()

            def slow_llm(req):
                chunks = []
                for seg in ["这是一段很长的回复，", "专门用来测试全双工打断，", "今天天气真不错，", "阳光明媚适合出门。"]:
                    time.sleep(0.35)
                    chunks.append(json.dumps({"choices": [{"delta": {"content": seg}}]}))
                chunks.append("[DONE]")
                return chunks

            llm_srv = MockOpenAiServer(slow_llm)
            ws_srv = MockVolcWsServer(["讲一个长故事", "再讲一个长故事"], use_gzip=False)
            try:
                fifo = Path(td) / "mic.fifo"
                os.mkfifo(fifo)
                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(Path(td) / "apps"),
                    "MODEL_GREETING": "",
                    "CS_BARGE_ANY": "0",
                    "CS_INTERRUPT": "等一下,等等,停一下",
                    "CS_GOODBYE": "再见,结束对话",
                    "LX06_CONTROL_ASR_SOCKET": str(sock_path),
                    "CS_ALLOW_OPUS_STUB": "1",
                    "CS_PLAYBACK": "0",
                    "CS_PLAYBACK_TAIL_MUTE_MS": "100",
                    "CS_IDLE_SECONDS": "10",
                    "CS_SHORT_SILENCE_MS": "220",
                    "CS_LONG_SILENCE_MS": "320",
                })
                feeder = threading.Thread(
                    target=feed_segments,
                    args=(fifo, [
                        ("quiet", 200), ("speech", 300), ("quiet", 900),
                        ("speech", 300), ("quiet", 1500),
                    ], False),
                    daemon=True,
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)
                out = proc.stdout.decode("utf-8", errors="replace")
                self.assertEqual(proc.returncode, 0, proc.stderr.decode("utf-8", errors="replace"))
                self.assertIn("[警告] 检测到打断词，已停止当前播报", out)
                self.assertIn("[信息] 收到结束词，退出流式级联对话", out)
                self.assertEqual(ctrl_events, ["等一下", "好了结束对话"])
            finally:
                ws_srv.close()
                llm_srv.close()
                ctrl_srv.close()

    def test_08_echo_filter_and_listen_pause_end_word(self):
        """Verify CS_LISTEN_PAUSE_MS + CS_LISTEN_END_WORD stripping and xz_text_is_echo self-echo drop."""
        reply_text = "今天北京晴转多云，气温二十度，非常适合出门散步。"

        def llm_handler(req):
            return [
                json.dumps({"choices": [{"delta": {"content": reply_text}}]}),
                "[DONE]",
            ]

        llm_srv = MockOpenAiServer(llm_handler)
        # Turn 1: ends with listen_end_word ('请回答'); Turn 2: self-echo of reply_text -> must be dropped; Turn 3: goodbye
        ws_srv = MockVolcWsServer([
            "今天北京天气怎么样 请回答。",
            "今天北京晴转多云，气温二十度",
            "结束对话",
        ], use_gzip=False)
        try:
            with tempfile.TemporaryDirectory() as td:
                fifo = Path(td) / "mic.fifo"
                os.mkfifo(fifo)
                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(Path(td) / "apps"),
                    "MODEL_GREETING": "",
                    "CS_BARGE_ANY": "1",
                    "CS_LISTEN_PAUSE_MS": "1500",
                    "CS_LISTEN_END_WORD": "请回答",
                    "CS_PLAYBACK": "0",
                    "CS_PLAYBACK_TAIL_MUTE_MS": "50",
                    "CS_IDLE_SECONDS": "12",
                })
                feeder = threading.Thread(
                    target=feed_segments,
                    args=(fifo, [
                        ("quiet", 200), ("speech", 350), ("quiet", 1800),
                        ("speech", 300), ("quiet", 1800),
                        ("speech", 300), ("quiet", 1800),
                    ], False),
                    daemon=True,
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=18)
                feeder.join(timeout=5)
                out = proc.stdout.decode("utf-8", errors="replace")
                self.assertEqual(proc.returncode, 0, proc.stderr.decode("utf-8", errors="replace"))
                self.assertEqual(len(llm_srv.llm_requests), 1, f"self-echo must not reach LLM\n{out}")
                user_msg = llm_srv.llm_requests[0]["messages"][-1]["content"]
                self.assertIn("今天北京天气怎么样", user_msg)
                self.assertNotIn("请回答", user_msg)
                self.assertIn("[信息] 收到结束词，退出流式级联对话", out)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_09_news_search_query_priority_and_large_payload(self):
        """self.news.search must prefer LLM-corrected query over ASR utterance, preserve >1KB evidence, and keep UTF-8 log truncation clean."""
        long_padding = "根据天津市公安局关于继续实施机动车限行交通管理措施的通告详情说明，" * 22
        long_evidence = f"1. [2026-09-25] 天津限行轮换：{long_padding}周四限行尾号3和8。"
        self.assertGreater(len(long_evidence.encode("utf-8")), 1500)

        def llm_handler(req):
            msgs = req.get("messages", [])
            has_tool = any(m.get("role") == "tool" for m in msgs)
            if not has_tool:
                # Simulate LLM correcting ASR typo ("油耗限行" -> "机动车限行尾号") without passing utterance
                return [
                    json.dumps({"choices": [{"delta": {"tool_calls": [{
                        "index": 0,
                        "id": "call_news_1",
                        "type": "function",
                        "function": {
                            "name": "self_news_search",
                            "arguments": json.dumps({"query": "2026年12月17日天津机动车限行尾号是多少"}, ensure_ascii=False),
                        },
                    }]}}]}),
                    "[DONE]",
                ]
            return [
                json.dumps({"choices": [{"delta": {"content": "明天天津周四限行尾号是3和8。"}}]}),
                "[DONE]",
            ]

        llm_srv = MockOpenAiServer(llm_handler)
        ws_srv = MockVolcWsServer(["查一下子，天津明天的油耗限行是多少？", "结束对话"], use_gzip=False)
        try:
            with tempfile.TemporaryDirectory() as td:
                apps = Path(td) / "apps"
                apps.mkdir()
                arg_log = Path(td) / "news_args.txt"
                news_sh = apps / "news_mcp.sh"
                payload_json = json.dumps({"code": 0, "message": long_evidence}, ensure_ascii=False)
                news_sh.write_text(
                    "#!/bin/sh\n"
                    "# LX06-MCP-TOOL: self.news.search\n"
                    "# LX06-MCP-DESCRIPTION: 网络搜索\n"
                    f"printf '%s|%s|%s\\n' \"$1\" \"$2\" \"$3\" > '{arg_log}'\n"
                    f"printf '%s\\n' '{payload_json}'\n",
                    encoding="utf-8",
                )
                news_sh.chmod(0o755)
                fifo = Path(td) / "mic.fifo"
                os.mkfifo(fifo)
                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(apps),
                    "CS_MCP_SCRIPTS": json.dumps([{"script": "news_mcp.sh"}]),
                    "CS_SETTINGS_BIN": "/nonexistent-settings",
                    "MODEL_GREETING": "",
                    "CS_PLAYBACK": "0",
                    "CS_IDLE_SECONDS": "10",
                    "CS_SHORT_SILENCE_MS": "220",
                    "CS_LONG_SILENCE_MS": "320",
                })
                feeder = threading.Thread(
                    target=feed_segments,
                    args=(fifo, [
                        ("quiet", 200), ("speech", 350), ("quiet", 900),
                        ("speech", 300), ("quiet", 600),
                    ], False),
                    daemon=True,
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)
                self.assertEqual(proc.returncode, 0, proc.stderr.decode("utf-8", errors="replace"))
                # Verify stdout is strictly valid UTF-8 (no mid-codepoint truncation)
                out = proc.stdout.decode("utf-8", errors="strict")
                self.assertTrue(arg_log.exists(), f"news_mcp.sh was not invoked\n{out}")
                recorded = arg_log.read_text(encoding="utf-8").strip()
                self.assertEqual(recorded, "--mcp-tool|self.news.search|2026年12月17日天津机动车限行尾号是多少")
                self.assertEqual(len(llm_srv.llm_requests), 2)
                tool_msgs = [m for m in llm_srv.llm_requests[1]["messages"] if m.get("role") == "tool"]
                self.assertEqual(len(tool_msgs), 1)
                self.assertIn("周四限行尾号3和8", tool_msgs[0]["content"])
                self.assertIn("明天天津周四限行尾号是3和8", out)
        finally:
            ws_srv.close()
            llm_srv.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
