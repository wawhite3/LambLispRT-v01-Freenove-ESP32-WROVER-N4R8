#!/usr/bin/env python3
# Copyright 2026 by Frobenius Norm LLC 2026-12-04 15:10:00
"""Send a LambLisp VM image to llloader over the board's serial console.

llloader is the factory-slot loader: it writes a new VM image into the OTA slot and boots it.
When it waits in its console rung it prints `CONSOLE READY ... body at N baud`; this tool then
sends a 40-byte header followed by the image in chunks:

    magic[4]    b'LLIB'
    size[4]     image length, uint32 little-endian
    sha256[32]  digest of the image (32 zero bytes with --unverified)

Each chunk is `(db SEQ LEN CRC)\\n` + LEN bytes, CRC = Fletcher-16 of the bytes.  The loader
answers `ACK -1` when the slot is erased and ready -- both ends then switch to the body rate the
banner named -- `ACK N` after chunk N is written to flash, and `NAK N` for a bad chunk, which is
resent on its own.  After the last chunk the loader returns to the console rate, checks the
SHA-256 and reports one line:
    (ota-result (seq 0) (rung console-uart) (digest ok|mismatch|absent) (action ...) (slot ...))

Exit status: 0 the image was installed (digest ok, or absent with --unverified), 1 it was refused,
2 a usage or transfer error, 3 no verdict arrived.

    python3 llloader_send.py /dev/ttyUSB0 LambLisp.bin
"""

import argparse
import hashlib
import re
import struct
import sys
import time

try:
    import serial  # pyserial
except ImportError:
    sys.exit("llloader_send: pyserial is not installed (pip install pyserial)")

ME = "llloader_send"
CHUNK = 4096
WINDOW = 2               # chunks in flight at the console rate; the loader buffers two
#! At the fast body rate the UART's 128-byte hardware FIFO holds ~1.4 ms, and its interrupt cannot
#! run during a flash write, so a chunk arriving then is lost: send one at a time, each after the
#! ACK the loader gives only once the previous chunk is in flash.
FAST_WINDOW = 1
RESEND_S = 5.0           # silence after which unacknowledged chunks are resent
OPEN_TIMEOUT = 90.0      # the first write erases the whole slot: 16.5 s measured for 4 MB
VERDICT = re.compile(rb"\(ota-result .*?\(digest (\w+)\)")
BODY_BAUD = re.compile(rb"body at (\d+) baud")


def fletcher16(b):
    a = c = 0
    for x in b:
        a = (a + x) % 255
        c = (c + a) % 255
    return c * 256 + a


def echo(b):
    if b:
        sys.stdout.write(b.decode("utf-8", "replace"))
        sys.stdout.flush()


def send_chunks(ser, data, body_baud, base_baud, corrupt, stop_after, log):
    """Go-back-N over db chunks.  Nothing is sent before `ACK -1`: the loader is erasing."""
    n = (len(data) + CHUNK - 1) // CHUNK
    frames = [b"(db %d %d %d)\n" % (i, len(p), fletcher16(p)) + p
              for i, p in ((i, data[i * CHUNK:(i + 1) * CHUNK]) for i in range(n))]
    limit = n if not stop_after else min(n, (stop_after + CHUNK - 1) // CHUNK)
    window = FAST_WINDOW if body_baud != base_baud else WINDOW
    base = nxt = naks = resends = 0
    opened = False
    last = time.time()
    t0 = time.time()
    while base < limit:
        while opened and nxt < limit and nxt < base + window:
            f = frames[nxt]
            if nxt == corrupt:                  # test: flip one payload byte once, keep the CRC
                f = f[:-1] + bytes([f[-1] ^ 0xFF])
                corrupt = None
                print(f"\n  *** corrupting chunk {nxt} on purpose ***", flush=True)
            ser.write(f)
            nxt += 1
        line = ser.readline()
        log.append(line)
        m = re.match(rb"(ACK|NAK) (-?\d+)\s*$", line.strip()) if line else None
        if m:
            k = int(m.group(2))
            last = time.time()
            if m.group(1) == b"ACK":
                if not opened:
                    opened = True
                    t0 = time.time()
                    if body_baud != base_baud:
                        ser.baudrate = body_baud
                base = max(base, k + 1)
                nxt = max(nxt, base)
            else:
                naks += 1
                base = max(base, k)
                nxt = base
            print(f"\r  sent {min(base * CHUNK, len(data))}/{len(data)} bytes "
                  f"(NAK {naks}, resends {resends})", end="", flush=True)
        elif line:
            echo(b"\n" + line)
        elif time.time() - last > (RESEND_S if opened else OPEN_TIMEOUT):
            if not opened:
                print(f"\n{ME}: no `ACK -1` in {OPEN_TIMEOUT:.0f}s", file=sys.stderr)
                return False
            resends += 1
            nxt = base
            last = time.time()
    if body_baud != base_baud:
        time.sleep(0.05)                        # the loader drains its last ACK, then switches
        ser.baudrate = base_baud
    dt = max(time.time() - t0, 1e-6)
    print(f"\n  {limit} chunks in {dt:.1f}s ({min(limit * CHUNK, len(data)) / dt / 1024:.1f} KB/s"
          f" at {body_baud} baud), {naks} NAK, {resends} resends")
    if limit < n:
        print(f"{ME}: *** TEST: stopped after {limit} of {n} chunks; the loader will abort the "
              f"write and the slot will not boot until a full image is sent ***")
    return True


def main():
    ap = argparse.ArgumentParser(description="Send a VM image to llloader over the serial console.")
    ap.add_argument("port", help="serial port of the board, e.g. /dev/ttyUSB0 or COM5")
    ap.add_argument("image", help="the VM image (LambLisp.bin)")
    ap.add_argument("--baud", type=int, default=115200, help="the console rate (default 115200)")
    ap.add_argument("--no-reset", action="store_true",
                    help="do not pulse EN/IO0 to reset the board first (native-USB boards)")
    ap.add_argument("--wait-ready", action="store_true",
                    help="wait for CONSOLE READY even with --no-reset")
    ap.add_argument("--ready-timeout", type=float, default=120.0)
    ap.add_argument("--unverified", action="store_true",
                    help="send no digest; the loader installs without checking")
    ap.add_argument("--drain", type=float, default=60.0,
                    help="seconds to wait for the verdict after the last chunk")
    # Test affordances: each drives the loader down a failure path on purpose.
    ap.add_argument("--digest-of", metavar="FILE", help=argparse.SUPPRESS)
    ap.add_argument("--corrupt-chunk", type=int, metavar="N", help=argparse.SUPPRESS)
    ap.add_argument("--stop-after", type=int, metavar="BYTES", default=0, help=argparse.SUPPRESS)
    args = ap.parse_args()

    def usage(msg):
        print(f"{ME}: {msg}", file=sys.stderr)
        sys.exit(2)

    with open(args.image, "rb") as f:
        data = f.read()
    if not data:
        usage("image is empty")
    if args.unverified and args.digest_of:
        usage("--unverified and --digest-of are mutually exclusive")
    if args.unverified:
        digest = b"\x00" * 32
    elif args.digest_of:
        with open(args.digest_of, "rb") as f:
            digest = hashlib.sha256(f.read()).digest()
        print(f"{ME}: *** TEST: sending the digest of {args.digest_of}; the loader is EXPECTED "
              f"to refuse this image ***", file=sys.stderr)
    else:
        digest = hashlib.sha256(data).digest()
    print(f"image {args.image}: {len(data)} bytes, "
          f"sha256 {'(none)' if args.unverified else digest.hex()}")

    ser = serial.Serial(args.port, args.baud, timeout=1)
    log = []
    banner = b""
    if not args.no_reset:
        print("resetting the board...")
        ser.setDTR(False)        # IO0 high: normal boot, not the ROM bootloader
        ser.setRTS(True)         # EN low: reset
        time.sleep(0.1)
        ser.reset_input_buffer()
        ser.setRTS(False)
    if args.wait_ready or not args.no_reset:
        print("waiting for CONSOLE READY...")
        deadline = time.time() + args.ready_timeout
        while time.time() < deadline:
            line = ser.readline()
            echo(line)
            if b"CONSOLE READY" in line:
                banner = line
                break
        else:
            usage("timed out waiting for CONSOLE READY")
    m = BODY_BAUD.search(banner)
    body_baud = int(m.group(1)) if m else args.baud

    ser.write(b"LLIB" + struct.pack("<I", len(data)) + digest)
    ser.flush()
    if not send_chunks(ser, data, body_baud, args.baud, args.corrupt_chunk, args.stop_after, log):
        ser.close()
        sys.exit(2)

    print("image sent; waiting for the loader's verdict...")
    end = time.time() + args.drain
    verdict = None
    while time.time() < end and verdict is None:
        line = ser.readline()
        echo(line)
        log.append(line)
        m = VERDICT.search(b"".join(log[-4:]))
        if m:
            verdict = m.group(1).decode()
    ser.close()

    if verdict is None:
        print(f"{ME}: no verdict from the loader within {args.drain:.0f}s", file=sys.stderr)
        sys.exit(3)
    if verdict == "ok" or (verdict == "absent" and args.unverified):
        print(f"{ME}: image installed (digest {verdict})")
        sys.exit(0)
    print(f"{ME}: image REFUSED (digest {verdict})", file=sys.stderr)
    sys.exit(1)


if __name__ == "__main__":
    main()
