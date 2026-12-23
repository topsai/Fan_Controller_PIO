"""Create one installation's radio keys without printing or replacing them."""
import os
from pathlib import Path
import secrets


def main():
    target = Path(__file__).resolve().parents[2] / "include/radio_keys_local.h"
    lines = ["#pragma once", "namespace radio_keys {"]
    for name, size in (("pmk", 16), ("c3Lmk", 16), ("s3Lmk", 16),
                       ("c3Mac", 32), ("s3Mac", 32)):
        values = ", ".join(f"0x{b:02x}" for b in secrets.token_bytes(size))
        lines.append(f"static constexpr uint8_t {name}[] = {{{values}}};")
    lines.append("}")
    try:
        fd = os.open(target, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    except FileExistsError:
        return 1
    with os.fdopen(fd, "w", encoding="ascii") as stream:
        stream.write("\n".join(lines) + "\n")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
