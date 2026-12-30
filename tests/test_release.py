"""Tests of `macky release`: the .DS_Store it writes, what it refuses to publish and, on a Mac, a whole .dmg of a pretend app.

Run: python3 -I tests/test_release.py   (ctest registers it as release). Stdlib only, no network, nothing signed by a developer.
"""
import argparse
import os
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, "tools"))
sys.dont_write_bytecode = True

from macky_cli import ds_store, release  # noqa: E402

MAC = sys.platform == "darwin" and shutil.which("clang") and shutil.which("hdiutil")
# Draws like a launcher does: two pictures and where things go.
LAUNCHER = """#include <stdio.h>
#include <stdlib.h>
int main(int n, char **a) {
    char c[4096];
    snprintf(c, sizeof c, "mkdir -p '%s' && cp '%s/small.png' '%s/background.png' && cp '%s/big.png' '%s/background@2x.png'", a[2], ART, a[2], ART, a[2]);
    if (system(c)) return 1;
    snprintf(c, sizeof c, "mkdir -p '%s/volume.iconset' && cp '%s/icon.png' '%s/volume.iconset/icon_128x128.png'", a[2], ART, a[2]);
    if (WITH_ICON && system(c)) return 1;
    puts("{\\"size\\": [66, 42], \\"icon\\": 64, \\"text\\": 13, \\"app\\": [17, 26], \\"applications\\": [49, 26]}");
}
"""


def options(app, out, *more):
    p = argparse.ArgumentParser()
    release.configure(p)
    return p.parse_args([str(app), "--out", str(out), *more])


class Window(unittest.TestCase):
    def test_round_trip(self):
        link = ds_store.alias("Pretend Game", ".background", "background.tiff", 1000, 20, 21, 1001)
        data = ds_store.build(ds_store.records((240, 160, 660, 452), 128, 13, link, {"Pretend Game.app": (172, 256), "Applications": (488, 256)}))
        self.assertEqual(data[:8], b"\0\0\0\x01Bud1")
        self.assertEqual(len(data), 4 + 8192)
        found = ds_store.parse(data)
        self.assertEqual(plistlib.loads(found[(".", "bwsp")])["WindowBounds"], "{{240, 160}, {660, 452}}")
        view = plistlib.loads(found[(".", "icvp")])
        self.assertEqual((view["backgroundType"], view["iconSize"], view["backgroundImageAlias"]), (2, 128.0, link))
        self.assertEqual(struct.unpack(">II", found[("Applications", "Iloc")][:8]), (488, 256))
        self.assertNotIn((".", "pBBk"), found)  # with it macOS 26.2 and later show no picture

    def test_alias(self):
        link = ds_store.alias("Pretend Game", ".background", "background.tiff", 1000, 20, 21, 1001)
        self.assertEqual(struct.unpack(">HH", link[4:8]), (len(link), 2))
        self.assertNotIn(b"/Users/", link)
        with self.assertRaises(ValueError):
            ds_store.alias("A name that Finder cannot hold", ".background", "b.tiff", 0, 1, 2, 0)


class Refuses(unittest.TestCase):
    def test_draft_needs_everything(self):
        for more in (["--draft", "o/r"], ["--draft", "o/r", "--key", "k"], ["--notary", "p"],
                     ["--prerelease", "1", "--draft", "o/r", "--key", "k"], ["--prerelease", "0"], ["--prerelease", "999"]):
            with self.assertRaises(RuntimeError):
                release.release(options("/nowhere/App.app", "/nowhere/out", *more), lambda _: None)

    def test_stamp_prerelease(self):
        with tempfile.TemporaryDirectory() as tmp:
            app = Path(tmp) / "Game.app"
            (app / "Contents").mkdir(parents=True)
            info = {"CFBundleShortVersionString": "0.2.0", "CFBundleVersion": "2000999"}
            (app / "Contents/Info.plist").write_bytes(plistlib.dumps(info))
            release.stamp_prerelease(app, info, 3)
            self.assertEqual(info["CFBundleShortVersionString"], "0.2.0-beta.3")
            self.assertEqual(info["CFBundleVersion"], "2000003")
            on_disk = plistlib.loads((app / "Contents/Info.plist").read_bytes())
            self.assertEqual((on_disk["CFBundleShortVersionString"], on_disk["CFBundleVersion"]), ("0.2.0-beta.3", "2000003"))

    def test_unsigned_notice(self):
        text = release.UNSIGNED % {"name": "Pretend Game", "file": "Pretend-Game.dmg", "sha": "ab", "system": "26.0"}
        self.assertIn("not signed yet", text)
        self.assertIn("*Pretend Game*", text)


class Builder(unittest.TestCase):
    def test_forget(self):
        with tempfile.TemporaryDirectory() as tmp:
            app, home = Path(tmp), Path("/Users/pretenduser")
            (app / "program").write_bytes(b"\xcf\xfa\xed\xfe a /Users/pretenduser/src/a.mm\0 b")
            size = (app / "program").stat().st_size
            release.forget_builder(app, home)
            data = (app / "program").read_bytes()
            self.assertNotIn(b"pretenduser", data)
            self.assertEqual(len(data), size)
            (app / "notes.txt").write_text("by pretenduser")
            with self.assertRaises(RuntimeError):
                release.forget_builder(app, home)


@unittest.skipUnless(MAC, "needs a Mac")
class Whole(unittest.TestCase):
    def test_dmg(self):
        with tempfile.TemporaryDirectory() as tmp:
            tmp = Path(tmp).resolve()
            app = tmp / "Pretend Game.app"
            for folder in ("MacOS", "Helpers", "Resources"):
                (app / "Contents" / folder).mkdir(parents=True)
            picture = tmp / "one.ppm"
            picture.write_bytes(b"P6 66 42 255\n" + b"\x60" * (66 * 42 * 3))
            for name, w, h in (("small", 66, 42), ("big", 132, 84), ("icon", 128, 128)):
                subprocess.run(["sips", "-s", "format", "png", "-z", str(h), str(w), picture, "--out", tmp / (name + ".png")], check=True, capture_output=True)
            (tmp / "l.c").write_text('#define ART "%s"\n#define WITH_ICON 1\n%s' % (tmp, LAUNCHER))
            for to in ("MacOS/Launcher", "Helpers/loads", "Helpers/plain"):
                subprocess.run(["clang", "-mmacosx-version-min=26.0", tmp / "l.c", "-o", app / "Contents" / to], check=True, capture_output=True)
            (app / "Contents/Info.plist").write_bytes(plistlib.dumps({
                "CFBundleName": "Pretend Game", "CFBundleExecutable": "Launcher", "CFBundleIdentifier": "test.pretend", "CFBundlePackageType": "APPL",
                "CFBundleShortVersionString": "0.1.0", "CFBundleVersion": "1", "LSMinimumSystemVersion": "26.0", "MackyLocalCode": ["loads"]}))
            said = []
            made = release.release(options(app, tmp / "out"), said.append)
            self.assertEqual([f.name for f in made], ["Pretend-Game.dmg"])
            self.assertIn("warning: the app has no icon", said)
            self.assertFalse([line for line in said if "volume" in line])
            self.assertFalse((app / "Contents/_CodeSignature").exists(), "the app that was given changed")
            volume = tmp / "volume"
            volume.mkdir()
            subprocess.run(["hdiutil", "attach", made[0], "-nobrowse", "-readonly", "-mountpoint", volume], check=True, capture_output=True)
            try:
                self.assertEqual(os.readlink(volume / "Applications"), "/Applications")
                self.assertTrue((volume / ".background/background.tiff").is_file())
                self.assertTrue((volume / ".VolumeIcon.icns").is_file())
                info = subprocess.run(["xattr", "-px", "com.apple.FinderInfo", volume], check=True, capture_output=True, text=True).stdout
                self.assertEqual(bytes.fromhex(info)[8:10], b"\x04\x00", "Finder would not look at the volume's icon")
                self.assertIn((".", "icvp"), ds_store.parse((volume / ".DS_Store").read_bytes()))
                subprocess.run(["codesign", "--verify", "--deep", "--strict", volume / app.name], check=True, capture_output=True)
                flags = subprocess.run(["codesign", "-dv", volume / app.name], capture_output=True, text=True).stderr
                self.assertIn("runtime", flags)
            finally:
                subprocess.run(["hdiutil", "detach", volume], check=True, capture_output=True)


if __name__ == "__main__":
    unittest.main()
