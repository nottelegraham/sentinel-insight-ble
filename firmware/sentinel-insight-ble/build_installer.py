#!/usr/bin/env python3
"""Build Sentinel-InSight-BLE-Setup.html.

Compiles this sketch with arduino-cli, then writes one self-contained HTML
installer (page + USB flasher + firmware). Anyone can double-click it in
Chrome or Edge to erase an ESP32, install the bridge, and set its name and
Wi-Fi. No Arduino, Terminal, or internet needed on their side.

Usage (from this sketch folder):
    python3 build_installer.py                # classic ESP32 (tested)
    python3 build_installer.py esp32 esp32c3  # add chips (untested targets)
    python3 build_installer.py --package-only # rebuild the HTML from the last compile

Requires arduino-cli with the esp32 core installed.
"""

import base64
import datetime
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
SKETCH = ROOT / f"{ROOT.name}.ino"
INSTALLER = ROOT / "installer"
BUILD = ROOT / "build"
OUTPUT = ROOT / "Sentinel-InSight-BLE-Setup.html"

# ESP32-S2 is deliberately absent: it has no Bluetooth.
FQBN = {
    "esp32": "esp32:esp32:esp32:PartitionScheme=min_spiffs",
    "esp32c3": "esp32:esp32:esp32c3:PartitionScheme=min_spiffs",
    "esp32s3": "esp32:esp32:esp32s3:PartitionScheme=min_spiffs",
    "esp32c6": "esp32:esp32:esp32c6:PartitionScheme=min_spiffs",
}
TESTED = {"esp32"}


def firmware_version() -> str:
    text = SKETCH.read_text(errors="replace")
    m = re.search(r'#define\s+FW_VERSION\s+"([^"]+)"', text) or re.search(r"InSight Bridge (v[\w.\-]+)", text)
    return m.group(1) if m else "unknown"


def find_arduino_cli() -> str:
    """arduino-cli from $ARDUINO_CLI, PATH, Homebrew, ~/bin, or inside the Arduino IDE app."""
    import os
    candidates = [os.environ.get("ARDUINO_CLI"), shutil.which("arduino-cli")]
    home = Path.home()
    candidates += [
        "/opt/homebrew/bin/arduino-cli",
        "/usr/local/bin/arduino-cli",
        str(home / "bin" / "arduino-cli"),
        str(home / ".local" / "bin" / "arduino-cli"),
        str(home / "Downloads" / "arduino-cli"),
    ]
    for app in (Path("/Applications"), home / "Applications"):
        candidates += [str(p) for p in app.glob("Arduino*.app/Contents/Resources/app/lib/backend/resources/arduino-cli")]
    for c in candidates:
        if c and Path(c).is_file() and os.access(c, os.X_OK):
            return c
    # Last resort: Spotlight.
    try:
        found = subprocess.run(["mdfind", "kMDItemFSName == 'arduino-cli'"], capture_output=True, text=True, timeout=10).stdout.split("\n")
        for c in found:
            if c and Path(c).is_file() and os.access(c, os.X_OK):
                return c
    except (OSError, subprocess.SubprocessError):
        pass
    sys.exit("Couldn't find arduino-cli. Run:  mdfind -name arduino-cli   and send me the output.")


def compile_chip(chip: str) -> None:
    exe = find_arduino_cli()
    print(f"Using {exe}")
    out = BUILD / chip
    out.mkdir(parents=True, exist_ok=True)
    print(f"\n=== Compiling {chip} ({FQBN[chip]}) ===", flush=True)
    # --wrap lets the sketch limit how many received Wi-Fi frames are held at once
    # (see "Memory protection" in the .ino). Without it the firmware still works,
    # but a burst of network traffic can use up its memory.
    wrap = "compiler.c.elf.extra_flags=-Wl,--wrap=esp_wifi_init"
    subprocess.run([exe, "compile", "--fqbn", FQBN[chip], "--build-property", wrap,
                    "--output-dir", str(out), str(ROOT)], check=True)
    merged = out / f"{SKETCH.name}.merged.bin"
    if not merged.exists():
        sys.exit(f"Compiled {chip}, but {merged.name} wasn't produced in {out}.")


def load_image(chip: str) -> bytes | None:
    merged = BUILD / chip / f"{SKETCH.name}.merged.bin"
    if not merged.exists():
        return None
    data = merged.read_bytes()
    # The merged image is padded with 0xFF to the full flash size. The
    # installer erases the chip first (erased flash reads 0xFF), so the
    # padding doesn't need to be written. Keep 4-byte alignment.
    end = len(data.rstrip(b"\xff"))
    end = (end + 3) & ~3
    return data[:end]


def inline_script(html: str, src: str, code: str) -> str:
    tag = f'<script src="{src}"></script>'
    if tag not in html:
        sys.exit(f"installer/index.html is missing {tag}")
    if "</script" in code.lower():
        sys.exit(f"{src} contains '</script' and can't be inlined safely")
    return html.replace(tag, f"<script>\n{code}\n</script>")


def package() -> None:
    images = {}
    for chip in FQBN:
        data = load_image(chip)
        if data is None:
            continue
        images[chip] = {"data": base64.b64encode(data).decode("ascii"), "tested": chip in TESTED}
        print(f"  {chip}: {len(data) // 1024} KB{'' if chip in TESTED else '  (untested target)'}")
    if not images:
        sys.exit("No compiled firmware found. Run build_installer.py without --package-only first.")

    version = f"{firmware_version()} · built {datetime.datetime.now():%Y-%m-%d %H:%M}"
    firmware_js = "window.BRIDGE_FIRMWARE = " + json.dumps({"version": version, "images": images}) + ";"

    html = (INSTALLER / "index.html").read_text()
    html = inline_script(html, "vendor/esptool-classic.js", (INSTALLER / "vendor" / "esptool-classic.js").read_text())
    html = inline_script(html, "firmware/firmware.js", firmware_js)
    OUTPUT.write_text(html)
    print(f"\nWrote {OUTPUT.name} ({OUTPUT.stat().st_size // 1024} KB), firmware {version}")
    print("Double-click it and open it in Chrome or Edge.")


def main() -> None:
    args = sys.argv[1:]
    if "--package-only" in args:
        package()
        return
    chips = [a for a in args if not a.startswith("-")] or ["esp32"]
    unknown = [c for c in chips if c not in FQBN]
    if unknown:
        extra = " The ESP32-S2 has no Bluetooth and can't be used." if "esp32s2" in unknown else ""
        sys.exit(f"Unknown chip(s): {', '.join(unknown)}. Choose from {', '.join(FQBN)}.{extra}")
    if not SKETCH.exists():
        sys.exit(f"Put this script in the sketch folder next to {ROOT.name}.ino.")
    for chip in chips:
        compile_chip(chip)
    package()


if __name__ == "__main__":
    main()
