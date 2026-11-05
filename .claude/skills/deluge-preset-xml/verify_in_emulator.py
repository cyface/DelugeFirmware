#!/usr/bin/env python3
"""Load a preset in DelugEmu with the emulator's own Python library, on a throwaway copy of its card.

    verify_in_emulator.py PRESET.XML [--firmware BIN] [--staging DIR] [--out DIR] [--roundtrip]

The preset's folder on the copy holds only this preset, so the firmware loads it as the first one:
the boot song opens the first synth, and KIT opens the first kit. The real emulator card is only
read, so nothing here can be overwritten by, or overwrite, a running emulator.

The emulator can't read text off the OLED (`oled_text()` is pixel rows and `assert_oled_contains()`
only checks the panel isn't blank), so this prints the path of an OLED image and someone has to LOOK
at it. It must show the preset's name. EXIT 0 DOES NOT MEAN A SYNTH LOADED: the firmware boots anyway
when a synth fails, and only the name on the screen differs. A kit that fails to load exits 1.

--roundtrip also saves the song and prints the path of the saved file. For a synth it also rebuilds a
preset from that song, ready for examples/diff_presets.py (see SKILL.md).
"""

import argparse
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ET
import zlib
from pathlib import Path

APP = Path("/Applications/DelugEmu.app/Contents")
CLONE = Path(
    os.environ.get("DELUGEMU_CLONE", Path.home() / "WebstormProjects/delugemu")
)
SOURCE_CARD = Path.home() / "Library/Application Support/DelugEmu/sdcard_rw"
DEFAULT_FIRMWARE = Path("build/Release/deluge.bin")
FOLDER_FOR_ROOT = {"sound": "SYNTHS", "kit": "KITS"}
BOOT_TIMEOUT_S = 120
LED_TIMEOUT_S = 15
WRITE_BACK_TIMEOUT_S = 300
OLED_SCALE = 4


def preset_folder(preset):
    """The card folder a preset belongs in, from its root element."""
    root = ET.parse(preset).getroot().tag
    if root not in FOLDER_FOR_ROOT:
        sys.exit(f"{preset}: root element <{root}> is not a synth or kit preset")
    return FOLDER_FOR_ROOT[root]


def firmware_version(data):
    """The commit-bearing version string a build embeds, or None."""
    found = re.search(rb"\d+\.\d+\.\d+-[0-9A-Za-z]+-[0-9a-f]{7,}(?:-dirty)?", data)
    return found.group().decode() if found else None


def staging_root_of(preset):
    """The directory holding KITS/, SYNTHS/, SAMPLES/ above a preset, or None."""
    for parent in Path(preset).resolve().parents:
        if parent.name in FOLDER_FOR_ROOT.values():
            return parent.parent
    return None


def check_app_matches_library():
    """pylib reads properties the matching app adds, so a mismatch fails in confusing ways."""
    with (APP / "Info.plist").open("rb") as fh:
        app = plistlib.load(fh)["CFBundleVersion"]
    clone = subprocess.run(
        ["git", "-C", str(CLONE), "rev-parse", "--short", "HEAD"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()
    if not (clone.startswith(app) or app.startswith(clone)):
        sys.exit(
            f"DelugEmu app is {app} but the library in {CLONE} is {clone}: update them together"
        )
    return app


def write_oled_png(rows, path):
    """Save read_oled() rows as a scaled-up greyscale PNG."""
    lines = []
    for row in rows:
        line = b"\0" + bytes(
            255 if pixel else 0 for pixel in row for _ in range(OLED_SCALE)
        )
        lines.extend([line] * OLED_SCALE)
    width, height = len(rows[0]) * OLED_SCALE, len(rows) * OLED_SCALE

    def chunk(kind, body):
        return (
            struct.pack(">I", len(body))
            + kind
            + body
            + struct.pack(">I", zlib.crc32(kind + body))
        )

    header = struct.pack(">IIBBBBB", width, height, 8, 0, 0, 0, 0)
    png = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", header)
        + chunk(b"IDAT", zlib.compress(b"".join(lines)))
    )
    Path(path).write_bytes(png + chunk(b"IEND", b""))


def prepare_card(card, preset, folder, staging):
    """Clone the emulator card, leaving this preset as the only one directly in its folder."""
    subprocess.run(["cp", "-cR", str(SOURCE_CARD), str(card)], check=True)
    for entry in (card / folder).iterdir():
        if entry.is_file() and entry.suffix.upper() == ".XML":
            entry.unlink()
    shutil.copy(preset, card / folder / ("! " + Path(preset).name))
    samples = staging / "SAMPLES" if staging else None
    if samples and samples.is_dir():
        subprocess.run(["cp", "-cR", f"{samples}/.", str(card / "SAMPLES")], check=True)


def wait_for_led(dz, name, timeout):
    return dz.wait_until(lambda s: s.read_leds().get(name), timeout=timeout, poll=0.25)


def save_song(dz):
    """In clip view SAVE opens SAVE SONG, and SELECT saves under the next free SONGn name."""
    dz.press("SAVE")
    dz.wait(1.0)
    dz.press("SELECT_ENC")
    dz.wait(1.0)
    if not dz.wait_sd_idle(quiet=1.5, timeout=60):
        sys.exit("the card never went quiet after saving")


def splice_saved_synth(song, out_path):
    """Rebuild a synth preset from a saved song: the <sound> under <instruments> holds the structure,
    and the clip's <soundParams> holds what a preset keeps in <defaultParams>."""
    root = ET.parse(song).getroot()
    sound = root.find("instruments/sound")
    params = next(root.iter("soundParams"))
    params.tag = "defaultParams"
    sound.append(params)
    ET.ElementTree(sound).write(out_path)


def quit_and_write_back(dz, qmp_error):
    """Quit and wait for run.sh to finish copying an _rw card back. close() alone allows it 4 s
    before SIGKILL, which a slow copy could exceed (it was fast enough in testing, on a small save)."""
    try:
        dz.q.execute("quit")
    except (qmp_error, OSError):
        pass  # QEMU drops the socket as it exits
    dz.proc.wait(timeout=WRITE_BACK_TIMEOUT_S)
    dz.close(quit_qemu=False)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("preset", type=Path)
    parser.add_argument(
        "--firmware", type=Path, default=DEFAULT_FIRMWARE, help="default: %(default)s"
    )
    parser.add_argument(
        "--staging",
        type=Path,
        help="root holding SAMPLES/; default: found above the preset",
    )
    parser.add_argument(
        "--out", type=Path, help="working directory; default: a new temporary one"
    )
    parser.add_argument(
        "--roundtrip",
        action="store_true",
        help="save the song so the result can be diffed",
    )
    args = parser.parse_args()

    app_version = check_app_matches_library()
    sys.path.insert(0, str(CLONE / "pylib"))
    from delugemu import DelugeSession
    from delugemu.qmp import QmpError

    folder = preset_folder(args.preset)
    out = args.out or Path(tempfile.mkdtemp(prefix="deluge-preset-"))
    out.mkdir(parents=True, exist_ok=True)
    firmware = (
        out / "firmware.bin"
    )  # pinned: another session may rebuild build/Release mid-run
    shutil.copy(args.firmware, firmware)
    # Only a folder named *_rw is written back on exit, and only a round trip needs that.
    card = out / ("card_rw" if args.roundtrip else "card")
    prepare_card(
        card, args.preset, folder, args.staging or staging_root_of(args.preset)
    )
    songs_before = {p.name for p in (card / "SONGS").glob("*.XML")}
    print(
        f"emulator {app_version}, firmware {firmware_version(firmware.read_bytes())}, card {card}",
        flush=True,
    )

    start = time.monotonic()
    dz = DelugeSession.launch(
        firmware=str(firmware),
        sd=str(card),
        sock=f"/tmp/dz_preset_{os.getpid()}.sock",  # the OS limits socket paths to ~104 characters
        repo_root=str(APP / "Resources"),
        env={
            "DELUGEMU_QEMU_BIN": str(APP / "MacOS/qemu-system-arm"),
            "DELUGEMU_MIDI_BRIDGE": str(APP / "Resources/midi_bridge"),
        },
        int_log=str(out / "int.log"),
        run_log=str(out / "run.log"),
        artifacts_dir=str(out),
    )
    try:
        if not wait_for_led(dz, "SYNTH", BOOT_TIMEOUT_S):
            sys.exit(
                f"the SYNTH LED never lit: the firmware didn't reach clip view (see {out / 'run.log'})"
            )
        if not dz.wait_sd_idle(quiet=2.0, timeout=BOOT_TIMEOUT_S):
            sys.exit("the card never went quiet after boot")
        print(f"booted in {time.monotonic() - start:.0f} s", flush=True)

        if folder == "KITS":
            dz.press("KIT")
            if not wait_for_led(dz, "KIT", LED_TIMEOUT_S):
                write_oled_png(dz.read_oled(), out / "oled.png")
                sys.exit(
                    f"the KIT LED never lit, so the kit probably failed to load: LOOK AT {out / 'oled.png'}"
                )
            if not dz.wait_sd_idle(quiet=1.5, timeout=60):
                sys.exit("the card never went quiet after loading the kit")

        dz.wait(1.0)
        write_oled_png(dz.read_oled(), out / "oled.png")
        dz.screenshot("panel.png")
        dz.assert_oled_contains(args.preset.stem)  # only proves the panel isn't blank
        dz.assert_no_aborts()
        print(
            f"LOOK AT {out / 'oled.png'}: it must show the preset's name (it may be mid-scroll)",
            flush=True,
        )

        if args.roundtrip:
            save_song(dz)
            write_oled_png(dz.read_oled(), out / "oled_after_save.png")
            quit_and_write_back(dz, QmpError)
            saved = sorted(
                {p.name for p in (card / "SONGS").glob("*.XML")} - songs_before
            )
            if not saved:
                sys.exit(
                    f"no new song on the card after saving; see {out / 'oled_after_save.png'}"
                )
            print(f"saved song: {card / 'SONGS' / saved[0]}", flush=True)
            if folder == "SYNTHS":
                splice_saved_synth(card / "SONGS" / saved[0], out / "roundtrip.XML")
                print(f"rebuilt preset to diff: {out / 'roundtrip.XML'}", flush=True)
    finally:
        dz.close()


if __name__ == "__main__":
    main()
