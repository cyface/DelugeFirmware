"""Tests for the parts of verify_in_emulator.py that don't need the emulator."""

import struct
import tempfile
import unittest
from pathlib import Path

import verify_in_emulator as vie


class VerifyHelpersTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.dir = Path(temp.name)

    def test_folder_comes_from_the_root_element(self):
        synth, kit = self.dir / "a.XML", self.dir / "b.XML"
        synth.write_text("<sound/>")
        kit.write_text("<kit/>")
        self.assertEqual(vie.preset_folder(synth), "SYNTHS")
        self.assertEqual(vie.preset_folder(kit), "KITS")

    def test_a_song_is_not_a_preset(self):
        song = self.dir / "s.XML"
        song.write_text("<song/>")
        with self.assertRaises(SystemExit):
            vie.preset_folder(song)

    def test_version_is_found_with_and_without_dirty(self):
        self.assertEqual(
            vie.firmware_version(b"\0x1.3.0-dev-af4f4d1a3\0"), "1.3.0-dev-af4f4d1a3"
        )
        self.assertEqual(
            vie.firmware_version(b"\x001.3.0-dev-af4f4d1a3-dirty\0"),
            "1.3.0-dev-af4f4d1a3-dirty",
        )
        self.assertIsNone(vie.firmware_version(b"no version here"))

    def test_staging_root_is_above_the_preset_folder(self):
        preset = self.dir / "stage/KITS/Tim/k.XML"
        self.assertEqual(vie.staging_root_of(preset), (self.dir / "stage").resolve())
        self.assertIsNone(vie.staging_root_of(self.dir / "loose.XML"))

    def test_oled_png_has_the_scaled_size(self):
        path = self.dir / "o.png"
        vie.write_oled_png([[True, False, True]] * 2, path)
        data = path.read_bytes()
        self.assertEqual(data[:8], b"\x89PNG\r\n\x1a\n")
        self.assertEqual(
            struct.unpack(">II", data[16:24]), (3 * vie.OLED_SCALE, 2 * vie.OLED_SCALE)
        )

    def test_splice_moves_the_clip_params_into_the_sound(self):
        song = self.dir / "song.XML"
        song.write_text(
            '<song><instruments><sound mode="subtractive"><osc1 type="saw"/></sound></instruments>'
            '<sessionClips><instrumentClip><soundParams volume="0x1"><envelope1 attack="0x2"/></soundParams>'
            "</instrumentClip></sessionClips></song>"
        )
        out = self.dir / "spliced.XML"
        vie.splice_saved_synth(song, out)
        import xml.etree.ElementTree as ET

        sound = ET.parse(out).getroot()
        self.assertEqual(sound.tag, "sound")
        self.assertEqual(sound.find("osc1").get("type"), "saw")
        self.assertEqual(sound.find("defaultParams").get("volume"), "0x1")
        self.assertEqual(sound.find("defaultParams/envelope1").get("attack"), "0x2")


if __name__ == "__main__":
    unittest.main()
