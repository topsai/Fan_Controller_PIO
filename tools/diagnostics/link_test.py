#!/usr/bin/env python3
"""Exercise V3 HIL over USB serial with hardware outputs locked."""

import argparse
from contextlib import ExitStack
import math
from pathlib import Path
import struct
import sys
import time

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from hil.protocol import HilClient
from hil.transport import SerialTransport


SHORT_SECONDS = 10
LONG_SECONDS = 30 * 60
SOURCES = {"transmitter": "c3", "s3_transmitter": "s3"}


def parse_args():
    parser = argparse.ArgumentParser(description="Run remote/receiver diagnostic connectivity tests.")
    parser.add_argument("--receiver-port", required=True, help="Receiver serial port, e.g. COM4")
    parser.add_argument("--remote-port", help="Single remote serial port, e.g. COM3 or COM5")
    parser.add_argument("--remote-a", help="Primary/basic remote serial port for switching tests, e.g. COM5")
    parser.add_argument("--remote-b", help="Secondary/S3 remote serial port for switching tests, e.g. COM3")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument("--duration", type=int, default=SHORT_SECONDS, help="Test duration in seconds")
    parser.add_argument("--long", action="store_true", help="Run the explicit 30 minute stability test")
    parser.add_argument("--allow-long", action="store_true", help="Allow custom durations longer than 10 seconds")
    parser.add_argument("--interval", type=float, default=1.0, help="HIL sample interval in seconds")
    args = parser.parse_args()
    if args.long:
        args.duration = LONG_SECONDS
        args.allow_long = True
    if args.duration > SHORT_SECONDS and not args.allow_long:
        parser.error("duration > 10 seconds requires --allow-long, or use --long for the 30 minute test")
    if args.remote_port and (args.remote_a or args.remote_b):
        parser.error("--remote-port cannot be combined with --remote-a/--remote-b")
    if not args.remote_port and not (args.remote_a and args.remote_b):
        parser.error("provide --remote-port, or provide both --remote-a and --remote-b")
    if args.duration <= 0 or not math.isfinite(args.interval) or args.interval <= 0:
        parser.error("duration and interval must be positive and finite")
    return args


def status_frame(sequence, accepted):
    # Packed StatusPacket through session, then CRC-8 and the unused HIL tag.
    body = struct.pack("<BBBIhH4BHBIQ", 0x5A, 2, 3, sequence, -55, 4800,
                       0, 0, 0, 0, 0, 2, accepted, 1)
    crc = 0
    for byte in body:
        crc ^= byte
        for _ in range(8):
            crc = ((crc << 1) ^ (7 if crc & 0x80 else 0)) & 0xFF
    return (body + bytes([crc]) + bytes(16)).hex()


def locked_status(client, roles):
    state = client.command("STATUS")
    role = state.get("role")
    if role not in roles or state.get("outputs_unlocked") is not False:
        raise RuntimeError(f"unexpected role or hardware lock: {state}")
    outputs = state["actual_outputs"]
    if role == "receiver":
        if state.get("radio_protocol") != 3 or outputs.get("pwm") != 76:
            raise RuntimeError(f"expected V3 receiver with neutral PWM: {state}")
    elif outputs.get("radio_send") is not False:
        raise RuntimeError(f"radio output not locked: {state}")
    return state


def acquire(receiver, source, takeover=False, challenger=None):
    # Keep the large STATUS response outside the 80 ms inter-frame window.
    flags = 9 if takeover else 8
    previous = None
    for flag in (flags, flags, flags, 0):
        now = time.monotonic()
        if previous is not None and now - previous > 0.080:
            raise RuntimeError(f"{source} control gap exceeded 80 ms")
        previous = now
        receiver.command(f"REMOTE CONTROL {source} 0 1 0 {flag}")
    accepted = receiver.sequence
    if challenger:
        receiver.command(f"REMOTE CONTROL {challenger} 0 1 0 8")
    state = locked_status(receiver, ("receiver",))
    if (state.get("active_controller") != source or state.get("connected") is not True
            or state.get("drive_enabled") is not True or state.get("source_locked") is not False
            or state["remote"]["sequence"] != accepted):
        raise RuntimeError(f"expected neutral authorization for {source}: {state}")
    return accepted


def run(args):
    ports = [args.remote_port] if args.remote_port else [args.remote_a, args.remote_b]
    with ExitStack() as stack:
        def open_client(port):
            transport = SerialTransport(port, args.baud)
            stack.callback(transport.close)
            return HilClient(transport)

        receiver = open_client(args.receiver_port)
        remotes = [open_client(port) for port in ports]
        time.sleep(1.5)
        for client in [receiver, *remotes]:
            client.command("OUTPUTS LOCK")
            client.command("RESET")
        locked_status(receiver, ("receiver",))
        roles = [locked_status(tx, SOURCES)["role"] for tx in remotes]
        if len(roles) == 2 and roles != ["transmitter", "s3_transmitter"]:
            raise RuntimeError("expected C3 on --remote-a and S3 on --remote-b")

        active = SOURCES[roles[0]]
        end = time.monotonic() + args.duration
        samples = 0
        while time.monotonic() < end:
            tick = time.monotonic()
            challenger = None
            if len(roles) == 2:
                challenger = "s3" if active == "c3" else "c3"
            accepted = acquire(receiver, active, challenger=challenger)
            if challenger:
                accepted = acquire(receiver, challenger, takeover=True)
                active = challenger

            frame = status_frame(samples + 1, accepted)
            for tx, role in zip(remotes, roles):
                tx.command(f"STATUS FRAME {frame}")
                state = locked_status(tx, (role,))
                if state.get("connected") is not True or state.get("accepted_sequence") != accepted:
                    raise RuntimeError(f"{role} did not apply HIL status: {state}")
            samples += 1
            print(f"HIL sample={samples} active={active} accepted={accepted}")
            time.sleep(max(0, min(end, tick + args.interval) - time.monotonic()))
        if not samples:
            raise RuntimeError("no HIL samples collected")
    print(f"PASS serial HIL duration={args.duration}s samples={samples}")


def main():
    try:
        run(parse_args())
    except Exception as exc:
        print(f"FAIL {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
