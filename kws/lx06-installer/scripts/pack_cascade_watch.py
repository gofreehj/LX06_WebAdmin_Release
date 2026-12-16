#!/usr/bin/env python3
"""Pack compiled ARMhf cascade-bridge binary into a standalone WebAdmin rc105 cascade_watch.sh."""

import argparse
import gzip
import hashlib
import sys
from pathlib import Path

DEFAULT_MAX_SCRIPT_BYTES = 1024 * 1024  # 1 MiB (matches SCRIPT_EXEC_MAX_BYTES)


def encode_octal_lines(gz_bytes: bytes, chunk_size: int = 128) -> str:
    lines = []
    for i in range(0, len(gz_bytes), chunk_size):
        chunk = gz_bytes[i : i + chunk_size]
        octal = "".join(f"\\{b:03o}" for b in chunk)
        lines.append(f"printf '{octal}' >> \"$WORK/client.gz\"")
    return "\n".join(lines)


def pack(
    template_path: Path,
    binary_path: Path,
    output_path: Path,
    max_bytes: int = DEFAULT_MAX_SCRIPT_BYTES,
    strict_size: bool = False,
) -> None:
    bin_bytes = binary_path.read_bytes()
    client_sha = hashlib.sha256(bin_bytes).hexdigest()
    gz_bytes = gzip.compress(bin_bytes, compresslevel=9, mtime=0)
    payload_text = encode_octal_lines(gz_bytes)

    tpl = template_path.read_text(encoding="utf-8")
    if "__CLIENT_SHA256__" not in tpl or "__CLIENT_PAYLOAD__" not in tpl:
        raise ValueError("Template missing __CLIENT_SHA256__ or __CLIENT_PAYLOAD__ placeholder")

    out = tpl.replace("__CLIENT_SHA256__", client_sha).replace("__CLIENT_PAYLOAD__", payload_text)
    out = out.replace("\r\n", "\n")
    out_bytes = out.encode("utf-8")
    output_path.parent.mkdir(parents=True, exist_ok=True)
    output_path.write_bytes(out_bytes)
    print(
        f"Packed {output_path} ({len(out_bytes)} bytes) "
        f"[bin={len(bin_bytes)} B, gz={len(gz_bytes)} B, sha256={client_sha}]"
    )
    if max_bytes > 0 and len(out_bytes) > max_bytes:
        msg = (
            f"WARNING: {output_path} size ({len(out_bytes)} B) exceeds {max_bytes} B; "
            f"consider linking dynamically against LX06_LEGACY_LIB (glibc 2.25)."
        )
        print(msg, file=sys.stderr)
        if strict_size:
            raise SystemExit(1)


def main() -> None:
    parser = argparse.ArgumentParser(description="Pack cascade_watch.sh for WebAdmin rc105")
    parser.add_argument("--template", required=True, type=Path)
    parser.add_argument("--binary", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--max-bytes", type=int, default=DEFAULT_MAX_SCRIPT_BYTES)
    parser.add_argument("--strict-size", action="store_true")
    args = parser.parse_args()
    pack(args.template, args.binary, args.output, args.max_bytes, args.strict_size)


if __name__ == "__main__":
    main()
