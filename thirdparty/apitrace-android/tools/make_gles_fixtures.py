"""Generate device-free synthetic apitrace GLES validation fixtures."""
from __future__ import annotations

import argparse
import json
import subprocess
from pathlib import Path

# apitrace Snappy container: magic "at", then little-endian compressed length
# and a Snappy raw literal chunk (varint uncompressed size, literal tag, data).

def varuint(value):
    out = bytearray()
    while True:
        byte, value = value & 0x7F, value >> 7
        out.append(byte | (0x80 if value else 0))
        if not value:
            return bytes(out)


def snappy_literal(payload: bytes):
    n = len(payload) - 1
    if n < 60:
        tag = bytes([n << 2])
    elif n < 1 << 8:
        tag = bytes([60 << 2, n])
    elif n < 1 << 16:
        tag = bytes([61 << 2]) + n.to_bytes(2, "little")
    elif n < 1 << 24:
        tag = bytes([62 << 2]) + n.to_bytes(3, "little")
    elif n < 1 << 32:
        tag = bytes([63 << 2]) + n.to_bytes(4, "little")
    else:
        raise ValueError("payload too long")
    raw = varuint(len(payload)) + tag + payload
    return len(raw).to_bytes(4, "little") + raw


def minimal_frame_trace() -> bytes:
    """Emit one valid apitrace 14.0 schema-6 Snappy trace with one EGL frame."""

    def u(value: int) -> bytes:  # apitrace 7-bit little-endian varint
        out = bytearray()
        while True:
            byte, value = value & 0x7F, value >> 7
            out.append(byte | (0x80 if value else 0))
            if not value:
                return bytes(out)

    def s(text: str) -> bytes:  # length-prefixed string, no NUL in stream
        data = text.encode("ascii")
        return u(len(data)) + data

    def chunk(payload: bytes) -> bytes:
        n = len(payload) - 1  # Snappy literal tag's (length - 1)
        if n < 60:
            tag = bytes([n << 2])
        elif n < 1 << 8:
            tag = bytes([60 << 2, n])
        elif n < 1 << 16:
            tag = bytes([61 << 2]) + n.to_bytes(2, "little")
        elif n < 1 << 24:
            tag = bytes([62 << 2]) + n.to_bytes(3, "little")
        elif n < 1 << 32:
            tag = bytes([63 << 2]) + n.to_bytes(4, "little")
        else:
            raise ValueError("payload too long")
        raw = u(len(payload)) + tag + payload
        return len(raw).to_bytes(4, "little") + raw

    payload = bytearray()
    payload += u(6) + u(6) + u(0)  # version, semantic version, empty properties
    payload += b"\x00" + u(0) + u(1)  # EVENT_ENTER, thread 0, signature ID 1
    payload += s("eglSwapBuffers") + u(2) + s("dpy") + s("surface")
    payload += b"\x01" + u(0) + b"\x00"  # CALL_ARG 0, TYPE_NULL
    payload += b"\x01" + u(1) + b"\x00"  # CALL_ARG 1, TYPE_NULL
    payload += b"\x00"                  # CALL_END (enter)
    payload += b"\x01" + u(0)            # EVENT_LEAVE, call number 0
    payload += b"\x02" + b"\x02"         # CALL_RET, TYPE_TRUE
    payload += b"\x00"                  # CALL_END (leave)
    return b"at" + chunk(bytes(payload))



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--validator", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    fixture = Path(args.output) / "valid-gles.trace"
    fixture.write_bytes(minimal_frame_trace())
    validator = str(args.validator) if args.validator else ""
    if validator and Path(validator).is_file():
        info = subprocess.run([validator, "info", "--dump-frames", str(fixture)], capture_output=True, text=True)
        (args.output / "validator-info.json").write_text(json.dumps({
            "returncode": info.returncode, "stdout": info.stdout, "stderr": info.stderr}, indent=2))
    (args.output / "truncated-snappy.trace").write_bytes(b"at\x04\x00")
    (args.output / "unsupported-schema.trace").write_bytes(b"at" + snappy_literal(varuint(99) + varuint(99) + b"\x00"))
    (args.output / "header-only.trace").write_bytes(b"at")
    print(args.output)


if __name__ == "__main__":
    main()
