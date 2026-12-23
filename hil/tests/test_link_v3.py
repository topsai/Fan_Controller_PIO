import json
import unittest
from unittest.mock import Mock, patch

from tools.diagnostics import link_test as link


class Dongle:
    def __init__(self, role):
        self.role = role
        self.commands = []
        self.closed = False
        self.active = None
        self.override = {}

    def exchange(self, line, timeout):
        prefix, seq, command = line.split(" ", 2)
        assert prefix == "HIL"
        self.commands.append(command)
        reply = dict(sequence=int(seq), type="ack", ok=True)
        if command.startswith("REMOTE CONTROL"):
            _, _, source, _, _, _, flags = command.split()
            if not self.active or flags == "9":
                self.active = source
            if self.active == source:
                self.enabled = flags == "0"
                self.accepted = int(seq)
        if command.startswith("STATUS FRAME "):
            packet = bytes.fromhex(command.split()[-1])
            self.accepted = int.from_bytes(packet[18:22], "little")
        if command == "STATUS":
            reply.update(type="status", role=self.role, outputs_unlocked=False,
                         connected=hasattr(self, "accepted"))
            if self.role == "receiver":
                reply.update(actual_outputs={"pwm": 76}, radio_protocol=3,
                             active_controller=self.active, drive_enabled=getattr(self, "enabled", False),
                             source_locked=not getattr(self, "enabled", False),
                             remote={"sequence": getattr(self, "accepted", 0)})
            else:
                reply.update(actual_outputs={"radio_send": False},
                             accepted_sequence=getattr(self, "accepted", 0))
            if reply["connected"]:
                reply.update(self.override)
        return json.dumps(reply)

    def close(self):
        self.closed = True


class LinkTest(unittest.TestCase):
    def setUp(self):
        self.rx = Dongle("receiver")
        self.a = Dongle("transmitter")
        self.b = Dongle("s3_transmitter")
        self.ports = {"rx": self.rx, "a": self.a, "b": self.b}

    def run_cli(self, *options):
        argv = ["link_test.py", "--receiver-port", "rx", "--duration", "1", *options]
        with patch.object(link, "SerialTransport", side_effect=lambda port, baud: self.ports[port]), \
                patch("sys.argv", argv), patch.object(link, "time") as clock, \
                patch("builtins.print"):
            clock.monotonic.side_effect = lambda: clock.now
            clock.now = 0
            clock.sleep.side_effect = lambda seconds: setattr(clock, "now", clock.now + seconds)
            return link.main()

    def test_packet_golden(self):
        self.assertEqual(link.status_frame(0x12345678, 0x87654321),
                         "5a020378563412c9ffc01200000000000002214365870100000000000000fe" + "00" * 16)

    def test_duration(self):
        for options, seconds in [([], 10), (["--long"], 1800)]:
            with patch("sys.argv", ["link", "--receiver-port", "rx", "--remote-port", "a", *options]):
                self.assertEqual(link.parse_args().duration, seconds)

    def test_single_s3(self):
        self.assertEqual(self.run_cli("--remote-port", "b"), 0)
        self.assertEqual([c for c in self.rx.commands if c.startswith("REMOTE")],
                         ["REMOTE CONTROL s3 0 1 0 8"] * 3 + ["REMOTE CONTROL s3 0 1 0 0"])
        self.assertIn("STATUS FRAME " + link.status_frame(1, self.rx.accepted), self.b.commands)

    def test_switch(self):
        self.assertEqual(self.run_cli("--remote-a", "a", "--remote-b", "b"), 0)
        self.assertEqual([c for c in self.rx.commands if c.startswith("REMOTE")],
                         ["REMOTE CONTROL c3 0 1 0 8"] * 3 +
                         ["REMOTE CONTROL c3 0 1 0 0", "REMOTE CONTROL s3 0 1 0 8"] +
                         ["REMOTE CONTROL s3 0 1 0 9"] * 3 + ["REMOTE CONTROL s3 0 1 0 0"])
        for port in self.ports.values():
            self.assertEqual(port.commands[0], "OUTPUTS LOCK")
            self.assertNotIn("OUTPUTS UNLOCK", port.commands)
            self.assertTrue(port.closed)
        for tx in (self.a, self.b):
            self.assertTrue(any(c.startswith("STATUS FRAME ") for c in tx.commands))

    def test_reverse_takeover(self):
        self.assertEqual(self.run_cli("--remote-a", "a", "--remote-b", "b", "--duration", "2"), 0)
        self.assertEqual(self.rx.active, "c3")
        self.assertEqual(self.rx.commands.count("REMOTE CONTROL c3 0 1 0 9"), 3)
        for tx in (self.a, self.b):
            self.assertIn("STATUS FRAME " + link.status_frame(2, self.rx.accepted), tx.commands)

    def test_gap_stops_before_neutral_authorization(self):
        receiver = Mock()
        with patch.object(link.time, "monotonic", side_effect=[0, 0.01, 0.02, 0.101]):
            with self.assertRaisesRegex(RuntimeError, "80 ms"):
                link.acquire(receiver, "c3")
        self.assertEqual(receiver.command.call_count, 3)

    def test_fail_closed(self):
        for port, field, value in [
            (self.rx, "drive_enabled", False), (self.rx, "source_locked", True),
            (self.rx, "active_controller", "s3"), (self.rx, "actual_outputs", {"pwm": 77}),
            (self.rx, "outputs_unlocked", True), (self.a, "outputs_unlocked", True),
            (self.a, "actual_outputs", {"radio_send": True}), (self.a, "connected", False),
        ]:
            with self.subTest(field=field):
                with patch.dict(port.override, {field: value}):
                    self.assertEqual(self.run_cli("--remote-port", "a"), 1)
