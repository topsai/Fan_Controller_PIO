#include <cassert>
#include <cstdio>
#include "tx_safety.h"

struct Rig {
  TxSafety tx;
  uint32_t t = 0;
  uint32_t seq = 0;
  void step(int raw, bool locked = true, bool standby = false, bool failsafe = false) {
    t += 25;
    assert(tx.status(t, 42, ++seq, standby, failsafe, locked, 12));
    tx.sample(t, t, raw, 2, 3, false);
  }
  void brake() {
    for (int i = 0; i <= 120; ++i) {
      step(-1000);
      assert(tx.view(t).locked && !tx.view(t).throttle);
    }
  }
  void drive() {
    step(0);
    brake();
    step(0);
    assert(!tx.view(t).locked && !tx.view(t).drive);
    tx.sentNeutral(t, 12);
    for (int i = 1; i <= 6; ++i) {
      step(0, false);
      assert(tx.view(t).drive == (i == 6));
    }
    step(800, false);
    auto v = tx.view(t);
    assert(v.throttle == 40 && v.speed == 2 && v.buttons == 3);
  }
};

int main() {
  TxSafety wide;
  assert(wide.status(0, 1, 1, false, false, true, 0));
  assert(wide.status(1, 1, 65537, false, false, true, 70000));
  assert(wide.view(1).accepted == 70000);
  Rig r;
  r.tx.sample(0, 0, 0, 1, 0, false);
  assert(!r.tx.view(0).connected && r.tx.view(0).locked);
  r.brake();
  r.step(0);
  assert(r.tx.view(r.t).locked);
  r.drive();
  auto stale = r.tx.view(r.t + 100);
  assert(!stale.sampleFresh && stale.locked && !stale.throttle && !stale.buttons);
  r.t += 100;
  r.step(800, false);
  assert(r.tx.view(r.t).locked);
  r.drive();
  assert(r.tx.status(r.t, 99, 1, false, false, false, 12));
  assert(r.tx.view(r.t).locked && r.tx.view(r.t).session == 99);
  assert(!r.tx.status(r.t, 99, 1, false, false, false, 12));

  assert(!r.tx.status(r.t, 42, 999, false, false, false, 12));
  assert(r.tx.view(r.t).session == 99);
  Rig s;
  s.drive();
  s.step(900, true);
  assert(s.tx.view(s.t).locked);
  s.drive();
  s.step(900, true, true);
  auto standby = s.tx.view(s.t);
  assert(standby.statusFresh && !standby.connected && standby.locked && standby.session == 42);
  s.brake();
  s.step(0);
  assert(s.tx.view(s.t).locked);
  s.drive();
  s.step(900, false, false, true);
  assert(s.tx.view(s.t).locked && s.tx.view(s.t).session == 42);
  s.drive();
  for (int i = 0; i < 25; ++i) {
    s.t += 25;
    s.tx.sample(s.t, s.t, 800, 1, 0, false);
  }
  assert(!s.tx.view(s.t).connected && s.tx.view(s.t).locked);
  s.step(800, false);
  assert(!s.tx.view(s.t).throttle);
  s.drive();
  s.tx.sample(s.t + 150, s.t, 800, 2, 1, false);
  assert(s.tx.view(s.t + 150).locked);

  Rig a;
  a.step(0);
  a.brake();
  a.step(1000);
  assert(a.tx.view(a.t).locked);
  a.step(0);
  a.tx.sentNeutral(a.t, 13);
  for (int i = 0; i < 10; ++i) a.step(0, false);
  assert(!a.tx.view(a.t).drive);
  a.step(1000, false);
  assert(a.tx.view(a.t).locked);

  TxSafety w;
  w.takeover(UINT32_MAX - 499);
  assert(w.view(499).takeover && w.view(499).locked);
  assert(!w.view(500).takeover && !w.view(UINT32_MAX - 100).takeover);
  puts("TX safety passed");
}
