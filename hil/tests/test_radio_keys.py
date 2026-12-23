import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
LOCAL = Path("include/radio_keys_local.h")


class RadioKeysTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        (self.root / "include").mkdir()
        self.script = self.root / "tools/radio/provision.py"
        self.script.parent.mkdir(parents=True)
        shutil.copy(ROOT / "tools/radio/provision.py", self.script)

    def provision(self, success=True):
        run = subprocess.run([sys.executable, self.script], cwd=self.root,
                             capture_output=True)
        self.assertEqual(run.returncode == 0, success)
        self.assertFalse(run.stdout or run.stderr)

    def test_private_and_non_overwriting(self):
        subprocess.run(["git", "check-ignore", "-q", LOCAL], cwd=ROOT, check=True)
        self.provision()
        header = self.root / LOCAL
        first = header.read_bytes()
        self.provision(False)
        self.assertTrue(header.read_bytes() == first)
        keys = re.findall(rb"\{([^{}]+)\}", first)
        self.assertEqual(sorted(len(re.findall(rb"0x..", k)) for k in keys),
                         [16, 16, 16, 32, 32])
        self.assertEqual(len(set(keys)), 5)
        header.unlink()
        self.provision()
        self.assertTrue(all(k not in header.read_bytes() for k in keys))

    def test_missing_keys_hil(self):
        self.compile_run(False)

    def test_pairs_and_authentication(self):
        self.provision()
        self.compile_run(True)

    def compile_run(self, ready):
        compiler = shutil.which("g++") or str(
            Path.home() / ".platformio/packages/toolchain-gccmingw32/bin/g++.exe")
        if not Path(compiler).exists():
            self.skipTest("requires host g++")
        env = os.environ.copy()
        env["PATH"] = str(Path(compiler).parent) + os.pathsep + env["PATH"]
        inc = self.root / "include"
        shutil.copy(ROOT / "include/radio_keys.h", inc)
        (inc / "esp_now.h").write_text("""
#include <stdint.h>
#include <string.h>
#define ESP_OK 0
struct esp_now_peer_info_t { uint8_t lmk[16]; bool encrypt; };
int pmkError;
uint8_t installed[16];
int esp_now_set_pmk(const uint8_t *key) {
  memcpy(installed, key, 16);
  return pmkError;
}
""")
        (inc / "mbedtls").mkdir()
        (inc / "mbedtls/md.h").write_text("""
#define MBEDTLS_MD_SHA256 1
int mdError;
const int *mbedtls_md_info_from_type(int type) {
  return type == 1 ? &mdError : nullptr;
}
// Record library inputs and supply a deterministic test double digest.
uint8_t usedKey[32];
int mbedtls_md_hmac(const int *, const uint8_t *key, size_t n,
                    const uint8_t *data, size_t len, uint8_t *out) {
  if (n != 32 || len != 3) return -1;
  memcpy(usedKey, key, n);
  for (size_t i = 0; i < n; ++i) out[i] = key[i] ^ data[i % len];
  return mdError;
}
""")
        src = self.root / "check.cpp"
        src.write_text("""
#include "radio_keys.h"
#include <assert.h>
struct Packet { uint8_t data[2], crc, tag[16]; };
int main() {
  esp_now_peer_info_t peer = {};
  Packet p = {{1,2},3,{}};
#if READY
  pmkError = 1;
  assert(!configureRadioPeer(peer, false));
  pmkError = 0;
  for (int s = 0; s < 2; ++s) {
    assert(configureRadioPeer(peer, s) && peer.encrypt);
    assert(!memcmp(installed, radio_keys::pmk, 16));
    assert(!memcmp(peer.lmk, s ? radio_keys::s3Lmk : radio_keys::c3Lmk, 16));
    assert(radioSign(p, s));
    for (size_t i = 0; i < sizeof(p.tag); ++i)
      assert(p.tag[i] == (usedKey[i] ^ (1 + i % 3)));
    assert(!memcmp(usedKey, s ? radio_keys::s3Mac : radio_keys::c3Mac, 32));
    assert(radioVerify(p, s) && !radioVerify(p, !s));
    for (size_t i = 0; i < sizeof(p); ++i) {
      Packet bad = p;
      reinterpret_cast<uint8_t*>(&bad)[i] ^= 1;
      assert(!radioVerify(bad, s));
    }
    mdError = 1;
    assert(!radioVerify(p, s) && !radioSign(p, s));
    mdError = 0;
  }
#else
  assert(!configureRadioPeer(peer, false) && !configureRadioPeer(peer, true));
  assert(!radioSign(p, false) && !radioVerify(p, true));
#endif
}
""")
        exe = self.root / "check.exe"
        subprocess.run([compiler, "-std=gnu++11", f"-DREADY={int(ready)}",
                        "-DFAN_CONTROLLER_HIL=1", "-I", inc, src, "-o", exe],
                       env=env, check=True)
        subprocess.run([exe], env=env, check=True)
