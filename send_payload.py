#!/usr/bin/env python3
"""Send a PS5 payload ELF to the payload listener on TCP port 9021.

The listener reads the raw ELF from the socket until the peer closes, so
there is no length prefix and no handshake: send the bytes, shut the write
side, done. This mirrors `prospero-deploy`, which is `socat ... < payload`.

Usage:
    python3 send_payload.py out/dualsenseplus.elf
    python3 send_payload.py out/dualsenseplus.elf --host 192.168.1.50
    python3 send_payload.py out/dualsenseplus.elf --follow

The host defaults to $PS5_HOST, then to "ps5".

With --follow the socket is not closed after the upload: the payload's stdout
is read and printed live until Ctrl+C, so the [DualSensePlus+] lines appear in
the terminal as they are produced.
"""

from __future__ import annotations

import argparse
import os
import socket
import sys
import time

DEFAULT_PORT = 9021
DEFAULT_HOST = os.environ.get("PS5_HOST", "ps5")
WEBUI_PORT = 8899


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Upload a payload ELF to a PS5 payload listener.",
    )
    parser.add_argument("elf", help="path to the payload ELF")
    parser.add_argument(
        "--host",
        default=DEFAULT_HOST,
        help=f"PS5 address (default: $PS5_HOST or {DEFAULT_HOST!r})",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=int(os.environ.get("PS5_PORT", DEFAULT_PORT)),
        help=f"payload listener port (default: {DEFAULT_PORT})",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=10.0,
        help="connect timeout in seconds (default: 10)",
    )
    parser.add_argument(
        "--follow",
        action="store_true",
        help="after uploading, keep printing payload output until Ctrl+C",
    )
    parser.add_argument(
        "--no-stop",
        action="store_true",
        help="do not ask an already-running instance to shut down first",
    )
    return parser.parse_args()


def stop_existing_instance(host: str, webui_port: int = WEBUI_PORT) -> None:
    """Ask a running payload to exit cleanly before the new one is uploaded.

    The payload serves POST /api/shutdown on its own web UI port, which releases
    USB and /dev/hid through its normal exit path. Without this the replacement
    copy would start while the old one still owns the controller and would run
    blind until the old process happened to be killed.
    """
    try:
        probe = socket.create_connection((host, webui_port), timeout=1.0)
    except OSError:
        # Nothing listening on the web UI port: no previous instance.
        return

    request = (
        f"POST /api/shutdown HTTP/1.1\r\n"
        f"Host: {host}\r\n"
        f"Content-Length: 0\r\n"
        f"Connection: close\r\n"
        f"\r\n"
    ).encode("ascii")

    print("requested clean shutdown of running DualSensePlus+ instance...")
    try:
        probe.settimeout(2.0)
        probe.sendall(request)
        while probe.recv(4096):
            pass
    except OSError:
        # A reset once the payload exits is expected; the port probe decides.
        pass
    finally:
        probe.close()

    deadline = time.monotonic() + 3.0
    while time.monotonic() < deadline:
        try:
            closing = socket.create_connection((host, webui_port), timeout=0.4)
        except OSError:
            # Refused: the old listener is gone and the descriptors behind it
            # are closing now.
            time.sleep(0.25)
            print("previous instance stopped, uploading the new payload")
            return
        closing.close()
        time.sleep(0.15)

    print(
        f"warning: port {webui_port} still open after 3 s, "
        "the new payload may find the controller busy"
    )


def follow_output(sock: socket.socket) -> None:
    """Print whatever the payload host sends back until the user interrupts."""
    out = sys.stdout.buffer
    print("--- following payload output, Ctrl+C to stop ---", flush=True)

    # A 0.5 s timeout keeps Winsock's blocking recv() interruptible: on Windows
    # Ctrl+C is only handled once recv() returns, so a blocking read would sit
    # there until the next packet instead of stopping on the keypress.
    sock.settimeout(0.5)
    try:
        while True:
            try:
                chunk = sock.recv(4096)
            except (TimeoutError, socket.timeout):
                # Nothing pending yet; loop so the interpreter can raise
                # KeyboardInterrupt within half a second of the keypress.
                continue
            if not chunk:
                print("--- connection closed by the payload host ---", flush=True)
                return
            out.write(chunk)
            out.flush()
    except KeyboardInterrupt:
        print("\n--- follow interrupted ---", flush=True)
    except OSError as exc:
        print(f"\n--- follow ended: {exc} ---", flush=True)


def main() -> int:
    args = parse_args()

    try:
        with open(args.elf, "rb") as handle:
            payload = handle.read()
    except OSError as exc:
        print(f"error: cannot read {args.elf}: {exc}", file=sys.stderr)
        return 1

    if not payload.startswith(b"\x7fELF"):
        print(f"error: {args.elf} is not an ELF file", file=sys.stderr)
        return 1

    # Stop whatever is already running before the listener starts this copy:
    # the old instance still owns USB interface 0 and /dev/hid until it exits.
    if not args.no_stop:
        stop_existing_instance(args.host)

    print(f"sending {len(payload)} bytes to {args.host}:{args.port} ...")
    started = time.monotonic()

    try:
        sock = socket.create_connection((args.host, args.port), args.timeout)
    except OSError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    try:
        sock.sendall(payload)
        sock.shutdown(socket.SHUT_WR)
    except OSError as exc:
        sock.close()
        print(f"error: {exc}", file=sys.stderr)
        return 1

    elapsed = time.monotonic() - started
    print(f"sent {len(payload)} bytes in {elapsed * 1000:.0f} ms")

    if args.follow:
        follow_output(sock)
    else:
        print("check the PS5 kernel log for the [DualSensePlus+] banner,")
        print("or re-run with --follow to stream it here")

    sock.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
