"""every flat resource of the app folders is listed in the ipa tables of meow.toml

meow puts a tree under a name and never at the root of the bundle, so the icons, the interface glyphs, the textures and the launch
images are files of the ipa. a file added to those folders and left out of meow.toml would ship in no package
"""

import plistlib
import struct
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SKIPPED = {"app/icons/yozora-source.png"}


def main():
    config = tomllib.loads((ROOT / "meow.toml").read_text())
    failures = []
    info = plistlib.loads((ROOT / "app/Info.plist").read_bytes())
    for key in ("FoxClassic", "FoxModern"):
        sizes = config["icons"][key.lower()]["sizes"]
        for family in ("CFBundleIcons", "CFBundleIcons~ipad"):
            alternate = info[family]["CFBundleAlternateIcons"][key]
            expected = {name for name in sizes if family == "CFBundleIcons" or name.startswith((key + "-72", key + "-76"))}
            if set(alternate["CFBundleIconFiles"]) != expected or not alternate["UIPrerenderedIcon"]:
                failures.append(f"{family}: wrong icon files for {key}")
        for name, side in sizes.items():
            png = (ROOT / "app/icons" / name).read_bytes()
            if struct.unpack_from(">IIBB", png, 16) != (side, side, 8, 6):
                failures.append(f"{name}: expected {side} by {side} RGBA")
    for name, ipa in config["ipa"].items():
        listed = {entry["from"] for entry in ipa.get("file", [])}
        for folder in ("app/icons", "app/icons/ui", "app/launch", "app/textures"):
            for path in sorted((ROOT / folder).iterdir()):
                relative = path.relative_to(ROOT).as_posix()
                if path.is_file() and relative not in SKIPPED and relative not in listed:
                    failures.append(f"{name}: {relative} is not listed")
        for entry in ipa.get("file", []):
            if not (ROOT / entry["from"]).exists() and not entry["from"].startswith("build/"):
                failures.append(f"{name}: {entry['from']} does not exist")
    if failures:
        sys.exit("\n".join(failures))
    print("bundle inputs: every flat resource is listed in every ipa")


if __name__ == "__main__":
    main()
