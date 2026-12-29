"""Check release images and flash offsets before publishing the installer."""
import json
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CHIPS = {"ESP32": 0, "ESP32-C3": 5, "ESP32-S3": 9, "ESP32-C6": 13}

for surface in ("docs", "installer"):
    for manifest in sorted((ROOT / surface / "firmware").glob("*/manifest.json")):
        release = json.loads(manifest.read_text(encoding="utf-8"))
        version = release["version"]
        for build in release["builds"]:
            family = build["chipFamily"]
            images = {
                part["offset"]: (manifest.parent / part["path"]).read_bytes()
                for part in build["parts"]
            }
            boot = 0x1000 if family == "ESP32" else 0
            assert set(images) == {boot, 0x8000, 0x10000}, manifest
            assert images[boot][0] == 0xE9 and boot + len(images[boot]) <= 0x8000, manifest
            assert images[0x8000][:2] == b"\xaa\x50" and len(images[0x8000]) <= 0x1000, manifest
            app = images[0x10000]
            assert app[0] == 0xE9, manifest
            assert int.from_bytes(app[12:14], "little") == CHIPS[family], manifest
            assert app[48:80].split(b"\0", 1)[0].decode() == version, manifest
        print(f"{surface}/{manifest.parent.name}: {version} flash layout OK")
