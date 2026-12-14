#!/usr/bin/env python3
"""Host E2E & Web88 C schema regression suite for LX06 pure C11 standalone cascade."""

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


def ws_send_close(sock: socket.socket):
    sock.sendall(b"\x88\x02\x03\xe8")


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
    payload = data[off : off + plen]
    return ev, sid, payload


# ---- Mock Volcengine WS Server (handles both SAUC ASR and Bidi TTS) ----
class MockVolcWsServer:
    def __init__(self, asr_texts, use_gzip=True, slow_tts_frame=False):
        self.asr_texts = list(asr_texts)
        self.use_gzip = use_gzip
        self.slow_tts_frame = slow_tts_frame
        self.asr_calls = 0
        self.tts_clauses = []
        self.pong_seen = 0
        self.headers_seen = []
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
            first_line = text.split("\r\n", 1)[0]
            path = first_line.split(" ")[1]
            hdrs = {}
            for line in text.split("\r\n")[1:]:
                if ":" in line:
                    k, v = line.split(":", 1)
                    hdrs[k.strip().lower()] = v.strip()
            self.headers_seen.append((path, hdrs))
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
                    is_last = flags in (0x2, 0x3)
                    if is_last:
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
            if op == 0xA:  # Pong
                self.pong_seen += 1
                continue
            if op != 0x2 or len(data) < 8:
                continue
            ev, fsid, payload = decode_volc_tts_client_frame(data)
            if fsid:
                sid = fsid
            if ev == 1:  # StartConnection
                ws_send_binary(conn, build_volc_tts_frame(50, b"", b"{}", is_connect=True))
            elif ev == 100:  # StartSession
                ws_send_binary(conn, build_volc_tts_frame(150, sid, b"{}"))
            elif ev == 200:  # TaskRequest
                obj = json.loads(payload.decode("utf-8"))
                txt = obj.get("req_params", {}).get("text", "")
                self.tts_clauses.append(txt)
                if self.slow_tts_frame:
                    # Send a WS Ping first, then split a 32KB PCM frame across TCP segments
                    # with delays > 30ms (the cs_ws_recv poll timeout) to verify mid-frame tolerance.
                    conn.sendall(b"\x89\x04ping")
                    pcm_payload = b"\x01\x02" * 16384  # 32768 bytes
                    vframe = build_volc_tts_frame(352, sid, pcm_payload)
                    ws_hdr = bytes([0x82, 126]) + struct.pack("!H", len(vframe))
                    raw = ws_hdr + vframe
                    conn.sendall(raw[:12])
                    time.sleep(0.06)  # 60ms > 30ms poll timeout!
                    pos = 12
                    while pos < len(raw):
                        conn.sendall(raw[pos : pos + 4096])
                        pos += 4096
                        time.sleep(0.01)
                else:
                    # Emit 40ms of 24kHz mono S16_LE PCM (1920 bytes)
                    ws_send_binary(conn, build_volc_tts_frame(352, sid, b"\x01\x02" * 960))
            elif ev == 102:  # FinishSession
                ws_send_binary(conn, build_volc_tts_frame(152, sid, b"{}"))
            elif ev == 2:  # FinishConnection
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
    def __init__(self, llm_responder, asr_text="<|zh|><|NEUTRAL|>测试一下"):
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
                cl = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(cl)
                auth = self.headers.get("Authorization", "")
                if auth == "Bearer bad-llm-key":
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

                    events = outer.llm_responder(req)
                    self.send_response(200)
                    self.send_header("Content-Type", "text/event-stream")
                    self.send_header("Transfer-Encoding", "chunked")
                    self.end_headers()
                    for ev in events:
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
                    req = json.loads(body.decode("utf-8"))
                    outer.tts_requests.append(req)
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


def feed_utterance_to_fifo(fifo_path: Path, speech_ms: int = 350, silence_ms: int = 700, close_after: bool = True):
    """Write synthetic 16kHz mono speech + silence frames into mic FIFO."""
    # Quiet lead-in (100ms), loud tone (speech_ms), trailing silence (silence_ms)
    quiet = struct.pack("<" + "h" * 1600, *([20] * 1600))
    speech_chunk = struct.pack("<" + "h" * 800, *([4000 if (i % 8) < 4 else -4000 for i in range(800)]))
    sil_chunk = struct.pack("<" + "h" * 800, *([15] * 800))

    try:
        with open(fifo_path, "wb", buffering=0) as f:
            f.write(quiet)
            time.sleep(0.05)
            for _ in range(max(1, speech_ms // 50)):
                f.write(speech_chunk)
                time.sleep(0.03)
            for _ in range(max(1, silence_ms // 50)):
                f.write(sil_chunk)
                time.sleep(0.03)
            if not close_after:
                time.sleep(2.5)
    except BrokenPipeError:
        pass


class TestCascadeStandalone(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        assert HOST_BIN.exists(), f"Missing host binary: {HOST_BIN}"

    def test_01_web88_c_extension_schema_validation(self):
        """Validate cascade_standalone_watch.sh.tpl against real C app-extension.h ext_read()."""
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
            harness_c = tdp / "harness.c"
            harness_so = tdp / "harness.so"
            harness_c.write_text(
                f'#include <fcntl.h>\n'
                f'#include "{APP_EXT_H}"\n'
                f'int check_file(const char *path) {{\n'
                f'  int fd = open(path, O_RDONLY);\n'
                f'  if (fd < 0) return -99;\n'
                f'  struct ext_schema s;\n'
                f'  int rc = ext_read(fd, &s);\n'
                f'  close(fd);\n'
                f'  if (rc != 1) return rc;\n'
                f'  if (!ext_greeting_field(&s)) return -10;\n'
                f'  const char *ev = "{{\\"step\\":\\"configure\\",\\"message\\":\\"ok\\",'
                f'\\"options\\":{{\\"CS_MCP_CATALOG\\":[{{\\"value\\":\\"mijia_mcp.sh\\",\\"label\\":\\"mijia_mcp.sh\\"}}]}},'
                f'\\"values\\":{{\\"CS_ASR_PROVIDER\\":\\"volc_sauc\\",\\"CS_TTS_PROVIDER\\":\\"volc_bidi\\",\\"MODEL_GREETING\\":\\"我在呢\\"}}}}";\n'
                f'  if (!ext_public_schema(ev, &s)) return -11;\n'
                f'  return s.nf;\n'
                f'}}\n',
                encoding="utf-8",
            )
            subprocess.check_call(
                ["gcc", "-shared", "-fPIC", "-O2", str(harness_c), "-lm", "-o", str(harness_so)]
            )
            lib = ctypes.CDLL(str(harness_so))
            lib.check_file.argtypes = [ctypes.c_char_p]
            lib.check_file.restype = ctypes.c_int
            nf = lib.check_file(str(packed).encode())
            self.assertGreaterEqual(nf, 20, f"ext_read failed with rc={nf}")
            self.assertLessEqual(nf, 28)

            # Verify no built-in weather/search tool toggle exists
            tpl_text = TPL_PATH.read_text(encoding="utf-8")
            self.assertNotIn("CS_AX5_BUILTIN_TOOLS", tpl_text)

            # Verify self-extracting gzip octal payload roundtrip matches SHA-256
            extract_sh = tdp / "extract.sh"
            extract_sh.write_text(
                f'#!/bin/sh\n'
                f'SCRIPT="{packed}"\n'
                f'OUT="{tdp}/extracted"\n'
                f'LC_ALL=C awk \'/$^/{{}} $0=="# LX06-GZIP-BEGIN client"{{p=1;next}} '
                f'$0=="# LX06-GZIP-END client"&&p{{exit}} '
                f'p&&NF{{split($0,r,"\\047");print r[2]}}\' "$SCRIPT" | '
                f'while IFS= read -r o; do printf "$o"; done | gzip -dc > "$OUT"\n',
                encoding="utf-8",
            )
            extract_sh.chmod(0o755)
            subprocess.check_call(["/bin/sh", str(extract_sh)])
            orig_sha = hashlib.sha256(stripped_bin.read_bytes()).hexdigest()
            ext_sha = hashlib.sha256((tdp / "extracted").read_bytes()).hexdigest()
            self.assertEqual(orig_sha, ext_sha)

    def test_02_check_mode_pass_and_failures(self):
        ws_srv = MockVolcWsServer([])
        llm_srv = MockOpenAiServer(lambda req: ["[DONE]"])
        try:
            base_env = os.environ.copy()
            base_env.update({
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
            rc = subprocess.run([str(HOST_BIN), "--check"], env=base_env, capture_output=True)
            self.assertEqual(rc.returncode, 0, rc.stderr.decode())

            # Bad LLM key -> exit code 2
            bad_llm = base_env.copy()
            bad_llm["CS_LLM_API_KEY"] = "bad-llm-key"
            rc2 = subprocess.run([str(HOST_BIN), "--check"], env=bad_llm, capture_output=True)
            self.assertEqual(rc2.returncode, 2)

            # Bad ASR key -> exit code 5
            bad_asr = base_env.copy()
            bad_asr["CS_ASR_API_KEY"] = "bad-key"
            rc5 = subprocess.run([str(HOST_BIN), "--check"], env=bad_asr, capture_output=True)
            self.assertEqual(rc5.returncode, 5)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_03_volc_streaming_e2e_with_greeting_and_no_weather_search(self):
        """Full Volcengine SAUC (gzip) + SSE LLM + Volcengine Bidi TTS + local greeting.cache."""
        def responder(req):
            return [
                json.dumps({"choices": [{"delta": {"content": "你好呀，今天心情很不错！"}}]}),
                json.dumps({"choices": [{"delta": {"content": "有什么我可以帮你的吗？"}}]}),
                "[DONE]",
            ]

        ws_srv = MockVolcWsServer(["你好小爱，打个招呼"], use_gzip=True)
        llm_srv = MockOpenAiServer(responder)
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                fifo = tdp / "mic.fifo"
                os.mkfifo(fifo)
                aplay_log = tdp / "aplay.pcm"
                fake_aplay = tdp / "fake_aplay.sh"
                fake_aplay.write_text(f"#!/bin/sh\ncat >> '{aplay_log}'\n", encoding="utf-8")
                fake_aplay.chmod(0o755)

                # Create valid native greeting.cache
                gdir = tdp / "greetings" / "cascade_standalone_watch.sh"
                gdir.mkdir(parents=True)
                greeting = "我在呢，请说。"
                gbytes = greeting.encode("utf-8")
                gheader = gbytes + b"\x00" * (241 - len(gbytes))
                (gdir / "greeting.cache").write_bytes(gheader + make_wav_16k_mono(400))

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
                    "CS_PLAYBACK_TAIL_MUTE_MS": "50",
                    "CS_IDLE_TIMEOUT_MS": "2000",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })

                feeder = threading.Thread(
                    target=feed_utterance_to_fifo, args=(fifo, 350, 600, True), daemon=True
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)

                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                stdout_txt = proc.stdout.decode("utf-8")
                self.assertIn("[成功] 独立流式级联已就绪", stdout_txt)
                self.assertIn("[我说] 你好小爱，打个招呼", stdout_txt)
                self.assertIn("[回复] 你好呀，今天心情很不错！", stdout_txt)
                self.assertEqual(len(llm_srv.llm_requests), 1)
                tool_names = [t["function"]["name"] for t in llm_srv.llm_requests[0].get("tools", [])]
                self.assertIn("volume_control", tool_names)
                self.assertNotIn("get_weather", tool_names)
                self.assertNotIn("web_search", tool_names)
                self.assertGreaterEqual(len(ws_srv.tts_clauses), 1)
                self.assertTrue(aplay_log.exists() and aplay_log.stat().st_size > 2000)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_04_openai_http_asr_tts_and_local_mcp_tools(self):
        """OpenAI HTTP ASR + SSE LLM MCP tool calling (music_control + end_dialog) + OpenAI HTTP TTS."""
        call_no = {"n": 0}

        def responder(req):
            call_no["n"] += 1
            if call_no["n"] == 1:
                return [
                    json.dumps({
                        "choices": [{
                            "delta": {
                                "tool_calls": [{
                                    "index": 0,
                                    "id": "call_music_1",
                                    "type": "function",
                                    "function": {"name": "music_control", "arguments": "{\"action\":\"play\",\"query\":\"晴天\"}"},
                                }]
                            }
                        }]
                    }),
                    "[DONE]",
                ]
            # Round 2: verify brief-play hint was injected into tool result
            tool_msgs = [m for m in req["messages"] if m.get("role") == "tool"]
            self.assertEqual(len(tool_msgs), 1)
            self.assertIn("播放《晴天》", tool_msgs[0]["content"])
            self.assertIn("极简短的一句话确认即可", tool_msgs[0]["content"])
            return [
                json.dumps({"choices": [{"delta": {"content": "好的，马上为你播放晴天。"}}]}),
                "[DONE]",
            ]

        llm_srv = MockOpenAiServer(responder, asr_text="<|zh|><|HAPPY|>播放周杰伦的晴天")
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                apps = tdp / "apps"
                apps.mkdir()
                mcp_log = tdp / "mcp.log"
                music_sh = apps / "online_music_mcp.sh"
                music_sh.write_text(
                    "#!/bin/sh\n"
                    "# LX06-MUSIC-MCP: 1\n"
                    "# LX06-MCP-XIAOAI-REPLY: native\n"
                    "# LX06-MUSIC-MCP-SKIP-TITLE: 1\n"
                    f"printf 'ARGS=%s|%s|%s ENV=%s|%s\\n' \"$1\" \"$2\" \"$3\" \"$LX06_MCP_XIAOAI_REPLY\" \"$LX06_MCP_SKIP_TITLE\" >> '{mcp_log}'\n"
                    "printf '{\"code\":0,\"message\":\"即将播放《晴天》\",\"end_dialog\":true}\\n'\n",
                    encoding="utf-8",
                )
                music_sh.chmod(0o755)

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
                    "CS_ASR_MODEL": "FunAudioLLM/SenseVoiceSmall",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_LLM_MODEL": "qwen-test",
                    "CS_TTS_PROVIDER": "openai_http",
                    "CS_TTS_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_TTS_API_KEY": "good-key",
                    "CS_TTS_MODEL": "CosyVoice2",
                    "CS_TTS_VOICE": "bella",
                    "CS_TTS_FORMAT": "wav",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(apps),
                    "CS_MCP_SCRIPTS": '[{"id":"r1","fields":{"script":"online_music_mcp.sh"}}]',
                    "CS_SETTINGS_BIN": "/nonexistent/settings",
                    "CS_APLAY_BIN": str(fake_aplay),
                    "MODEL_GREETING": "",
                    "CS_PLAYBACK_TAIL_MUTE_MS": "20",
                    "CS_IDLE_TIMEOUT_MS": "2000",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })

                feeder = threading.Thread(
                    target=feed_utterance_to_fifo, args=(fifo, 350, 600, False), daemon=True
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)

                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                self.assertEqual(len(llm_srv.asr_uploads), 1)
                self.assertEqual(len(llm_srv.llm_requests), 2)
                self.assertGreaterEqual(len(llm_srv.tts_requests), 1)
                # Verify 16kHz -> 24kHz resampled PCM reached aplay (1600 samples * 1.5 * 2B = 4800B)
                self.assertGreaterEqual(aplay_log.stat().st_size, 4500)
                logged = mcp_log.read_text(encoding="utf-8")
                self.assertIn("ARGS=--music-mcp|play|晴天", logged)
                self.assertIn("ENV=1|0", logged)
                stdout_txt = proc.stdout.decode("utf-8")
                self.assertIn("[我说] 播放周杰伦的晴天", stdout_txt)
                self.assertIn("[工具] 正在调用 MCP：音乐控制：play 晴天", stdout_txt)
                self.assertIn("[回复] 好的，马上为你播放晴天。", stdout_txt)
                self.assertIn("[信息] MCP 操作播报完成，结束本次对话", stdout_txt)
        finally:
            llm_srv.close()

    def test_05_local_exit_intent_bypasses_llm(self):
        ws_srv = MockVolcWsServer(["退下吧"], use_gzip=False)
        llm_srv = MockOpenAiServer(lambda req: ["[DONE]"])
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                fifo = tdp / "mic.fifo"
                os.mkfifo(fifo)
                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_LLM_MODEL": "doubao-test",
                    "CS_TTS_PROVIDER": "volc_bidi",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(tdp / "apps"),
                    "MODEL_GREETING": "",
                    "CS_PLAYBACK": "0",
                    "CS_IDLE_TIMEOUT_MS": "2000",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })
                feeder = threading.Thread(
                    target=feed_utterance_to_fifo, args=(fifo, 350, 600, False), daemon=True
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)
                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                self.assertEqual(len(llm_srv.llm_requests), 0)
                stdout_txt = proc.stdout.decode("utf-8")
                self.assertIn("[我说] 退下吧", stdout_txt)
                self.assertIn("[信息] 收到结束词，退出流式级联对话", stdout_txt)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_06_mijia_rewrite_and_task_match_guard(self):
        """Verify mijia_control '操作指令已受理' rewrite and self.task.run --mcp-match guard."""
        call_no = {"n": 0}

        def responder(req):
            call_no["n"] += 1
            if call_no["n"] == 1:
                return [
                    json.dumps({
                        "choices": [{
                            "delta": {
                                "tool_calls": [
                                    {
                                        "index": 0,
                                        "id": "call_mijia_1",
                                        "type": "function",
                                        "function": {"name": "mijia_control", "arguments": "{\"action\":\"native\",\"device\":\"客厅\",\"value\":\"打开客厅灯\"}"},
                                    },
                                    {
                                        "index": 1,
                                        "id": "call_task_1",
                                        "type": "function",
                                        "function": {"name": "self_task_run", "arguments": "{\"query\":\"测试任务\"}"},
                                    },
                                ]
                            }
                        }]
                    }),
                    "[DONE]",
                ]
            tool_msgs = [m for m in req["messages"] if m.get("role") == "tool"]
            self.assertEqual(len(tool_msgs), 2)
            self.assertIn("智能家居指令已下发执行", tool_msgs[0]["content"])
            self.assertNotIn("操作指令已受理", tool_msgs[0]["content"])
            self.assertIn("未匹配本机 MCP 通道词", tool_msgs[1]["content"])
            return [
                json.dumps({"choices": [{"delta": {"content": "客厅灯已打开。"}}]}),
                "[DONE]",
            ]

        ws_srv = MockVolcWsServer(["打开客厅灯"], use_gzip=False)
        llm_srv = MockOpenAiServer(responder)
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                apps = tdp / "apps"
                apps.mkdir()
                mijia_sh = apps / "mijia_mcp.sh"
                mijia_sh.write_text(
                    "#!/bin/sh\n"
                    "# LX06-HOME-MCP: 1\n"
                    "printf '{\"code\":0,\"message\":\"操作指令已受理\"}\\n'\n",
                    encoding="utf-8",
                )
                mijia_sh.chmod(0o755)

                task_sh = apps / "mcp_task_watch.sh"
                task_sh.write_text(
                    "#!/bin/sh\n"
                    "# LX06-MCP-TOOL: self.task.run\n"
                    "# LX06-MCP-DESC: 执行本机任务脚本\n"
                    "# 小爱通道唤醒词=开门\n"
                    "if [ \"$1\" = --mcp-match ]; then printf 'nomatch\\n'; exit 1; fi\n"
                    "printf '{\"code\":0,\"message\":\"SHOULD_NOT_RUN\"}\\n'\n",
                    encoding="utf-8",
                )
                task_sh.chmod(0o755)

                fifo = tdp / "mic.fifo"
                os.mkfifo(fifo)
                env = os.environ.copy()
                env.update({
                    "CS_ASR_PROVIDER": "volc_sauc",
                    "CS_ASR_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/sauc/bigmodel_async",
                    "CS_ASR_API_KEY": "good-key",
                    "CS_LLM_BASE_URL": f"http://127.0.0.1:{llm_srv.port}/v1",
                    "CS_LLM_API_KEY": "good-key",
                    "CS_LLM_MODEL": "doubao-test",
                    "CS_TTS_PROVIDER": "volc_bidi",
                    "CS_TTS_URL": f"ws://127.0.0.1:{ws_srv.port}/api/v3/tts/bidirection",
                    "CS_MIC_FIFO": str(fifo),
                    "CS_APPS_DIR": str(apps),
                    "CS_MCP_SCRIPTS": '[{"id":"r1","fields":{"script":"mijia_mcp.sh"}},{"id":"r2","fields":{"script":"mcp_task_watch.sh"}}]',
                    "CS_SETTINGS_BIN": "/nonexistent/settings",
                    "MODEL_GREETING": "",
                    "CS_PLAYBACK": "0",
                    "CS_IDLE_TIMEOUT_MS": "2000",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })
                feeder = threading.Thread(
                    target=feed_utterance_to_fifo, args=(fifo, 350, 600, True), daemon=True
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)
                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                self.assertEqual(len(llm_srv.llm_requests), 2)
        finally:
            ws_srv.close()
            llm_srv.close()

    def test_07_slow_chunked_tts_ws_frame_and_async_aplay_backpressure(self):
        """Regression test: multi-segment TTS WS frame spanning >30ms poll slice + WS Ping + slow aplay."""
        def responder(req):
            return [
                json.dumps({"choices": [{"delta": {"content": "今天是星期一，天津限行尾号是五和零。"}}]}),
                json.dumps({"choices": [{"delta": {"content": "限行时间一般为工作日七点至十九点。"}}]}),
                "[DONE]",
            ]

        ws_srv = MockVolcWsServer(["今天天津限号几和几"], use_gzip=False, slow_tts_frame=True)
        llm_srv = MockOpenAiServer(responder)
        try:
            with tempfile.TemporaryDirectory() as td:
                tdp = Path(td)
                fifo = tdp / "mic.fifo"
                os.mkfifo(fifo)
                aplay_log = tdp / "aplay.pcm"
                # Slow fake aplay simulating real-time ALSA drain backpressure
                fake_aplay = tdp / "fake_aplay.sh"
                fake_aplay.write_text(
                    f"#!/bin/sh\n"
                    f"python3 -c \"import sys, time\n"
                    f"with open('{aplay_log}', 'ab') as f:\n"
                    f"  while True:\n"
                    f"    b = sys.stdin.buffer.read(8192)\n"
                    f"    if not b: break\n"
                    f"    f.write(b)\n"
                    f"    time.sleep(0.03)\"\n",
                    encoding="utf-8",
                )
                fake_aplay.chmod(0o755)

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
                    "CS_APLAY_BIN": str(fake_aplay),
                    "MODEL_GREETING": "",
                    "CS_PLAYBACK_TAIL_MUTE_MS": "30",
                    "CS_IDLE_TIMEOUT_MS": "2000",
                    "CS_SHORT_SILENCE_MS": "250",
                    "CS_LONG_SILENCE_MS": "350",
                })

                feeder = threading.Thread(
                    target=feed_utterance_to_fifo, args=(fifo, 350, 600, True), daemon=True
                )
                feeder.start()
                proc = subprocess.run([str(HOST_BIN)], env=env, capture_output=True, timeout=15)
                feeder.join(timeout=5)

                self.assertEqual(proc.returncode, 0, proc.stderr.decode())
                stdout_txt = proc.stdout.decode("utf-8")
                self.assertNotIn("TTS ws recv error", stdout_txt)
                self.assertNotIn("语音合成异常", stdout_txt)
                self.assertIn("[回复] 今天是星期一，天津限行尾号是五和零。", stdout_txt)
                self.assertGreaterEqual(ws_srv.pong_seen, 1)
                expected_pcm = 32768 * len(ws_srv.tts_clauses)
                self.assertEqual(aplay_log.stat().st_size, expected_pcm)
        finally:
            ws_srv.close()
            llm_srv.close()


if __name__ == "__main__":
    unittest.main(verbosity=2)
