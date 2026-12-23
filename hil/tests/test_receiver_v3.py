"""Exercise receiver firmware and the desktop scenario runner without a serial device."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from hil.protocol import HilClient
from hil.runner import ScenarioRunner, load_scenario

ROOT = Path(__file__).resolve().parents[2]


class ReceiverRegression(unittest.TestCase):
    def exchange(self, line, timeout):
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        return self.proc.stdout.readline()

    def test_firmware_scenarios(self):
        compiler = shutil.which("g++") or str(
            Path.home() / ".platformio/packages/toolchain-gccmingw32/bin/g++.exe")
        if not Path(compiler).exists():
            self.skipTest("requires host g++")
        env = os.environ.copy()
        env["PATH"] = str(Path(compiler).parent) + os.pathsep + env["PATH"]
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            for name in ("tx_safety_test", "tx_link_test"):
                with self.subTest(host=name):
                    program = tmp / (name + ".exe")
                    subprocess.run([compiler, "-std=c++11", "-Iinclude",
                                    f"tools/tests/{name}.cpp", "-o", program],
                                   cwd=ROOT, env=env, check=True)
                    subprocess.run([program], env=env, timeout=10, check=True)
            for h in ("VescUart.h", "Arduino.h", "esp_now.h", "WiFi.h", "esp_wifi.h", "radio_keys.h"):
                (tmp / h).touch()
            # Host radio stubs never read the provisioned device secrets.
            exe = tmp / "receiver.exe"
            subprocess.run([compiler, "-std=c++11", "-I", folder, "-Iinclude",
                            "tools/tests/receiver_host.cpp", "-o", exe], cwd=ROOT,
                           env=env, check=True)
            with subprocess.Popen([exe], text=True, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, env=env) as self.proc:
                try:
                    self.assertEqual("READY", self.proc.stdout.readline().strip())
                    runner = ScenarioRunner(HilClient(self))
                    for path in [ROOT / "hil/scenarios/protocol.json",
                                 *sorted((ROOT / "hil/scenarios").glob("receiver*.json"))]:
                        with self.subTest(path=path.name):
                            result = runner.run(load_scenario(path), tmp)
                            self.assertTrue(result["passed"], result["steps"][-1])
                finally:
                    self.proc.stdin.close()
                    self.proc.wait(timeout=3)
                    self.assertEqual(self.proc.returncode, 0)
