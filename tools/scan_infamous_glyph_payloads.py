from __future__ import annotations

import re
from pathlib import Path

from xpps_texture_replace import dds_info, swizzle_blocks


def main() -> int:
    game_root = Path(r"E:\Games\infam\CUSA00004")
    log_path = Path(r"C:\Users\avish\AppData\Roaming\shadPS4\log\shad_log.txt")
    reference_path = Path("tools/inf2nd/common-test/textures/18730073a6b593c8.dds")
    replacement_path = Path("tools/inf2nd/common-test/drain_q_256.dds")
    log = log_path.read_text(errors="replace")
    archives = sorted(set(re.findall(r"open: path = /app0/art/cache/([^\s]+\.xpps)", log)))
    _, _, _, _, ref_pixels = dds_info(reference_path.read_bytes(), reference_path)
    replacement = replacement_path.read_bytes()
    width, height, _, _, _ = dds_info(replacement, replacement_path)
    original_payload = swizzle_blocks(ref_pixels, width, height)
    hits = 0
    for filename in archives:
        path = game_root / "art" / "cache" / filename
        if not path.is_file():
            continue
        data = path.read_bytes()
        offset = data.find(original_payload)
        if offset >= 0:
            hits += 1
            print(f"{filename}\t0x{offset:X}\t{len(data)}")
    print(f"scanned={len(archives)} duplicate_payload_hits={hits}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
