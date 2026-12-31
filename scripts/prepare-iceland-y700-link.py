#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Remove the previous 4K XNU link outputs before the final Y700 link.

Run as the last archive-phase step, after the Y700 link gate has validated its
baseline.  The gate needs the previous native kernel as a symbol reference;
this step runs after that use and forces the following XNU link to rebuild
from the freshly built archive set.  Compile records and object files stay.
"""
import shutil
from pathlib import Path


def main() -> int:
    obj = Path.cwd() / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    removed = []
    for path in sorted(obj.glob("mach.development.bcm2837*")):
        if path.is_dir():
            shutil.rmtree(path)
        else:
            path.unlink()
        removed.append(path.name)
    print(f"Removed {len(removed)} previous native kernel link outputs")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
