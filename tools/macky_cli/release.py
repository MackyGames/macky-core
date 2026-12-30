"""macky release: from a built .app to what a player downloads. Guide: docs/release.md.

One order for every game: a copy of the app is signed inside out, notarized and stapled; from that same app come the .zip of the updater and the .dmg of a new player. Nothing is published here:
--draft leaves a draft that only the maintainers see.
"""
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from . import common, ds_store

HELP = "Signs a built .app and makes its .dmg (new players) and its .zip (updates); --draft uploads them as a draft release."
TITLE_BAR = 32  # Finder's bounds count it, the picture starts under it
# What a player reads before downloading an app that Apple does not know yet. The first signed version is the final one.
UNSIGNED = """> [!WARNING]
> **This is a test version and it is not signed yet.** macOS will say that it cannot check it. The first final release will be signed and notarized by Apple.

**To open it the first time**

1. Open the `.dmg` and drag *%(name)s* to *Applications*.
2. Open it. macOS stops it: close that message.
3. Go to *System Settings > Privacy & Security*, scroll down to the message about *%(name)s* and choose *Open Anyway*.

Only do this with the file from this page. SHA-256 of `%(file)s`: `%(sha)s`

**What you need:** a Mac with Apple silicon, macOS %(system)s or newer, and your own copy of the game. Nothing of the game comes in the app. This version does not update itself: the next one has to be downloaded from here.
"""
LOCAL_CODE = {"com.apple.security.cs.disable-library-validation": True}


def configure(p):
    p.add_argument("app", help="the built .app; it is copied, never changed")
    p.add_argument("--out", required=True, metavar="FOLDER")
    p.add_argument("--key", metavar="FILE", help="private key of the updates (macky_seed keygen); without it there is no .zip")
    p.add_argument("--identity", default="-", help="'Developer ID Application: …'; by default ad hoc, only for tests")
    p.add_argument("--notary", metavar="PROFILE", help="keychain profile saved with `notarytool store-credentials`")
    p.add_argument("--seed-tool", default=os.path.join(common.repo_root(), "build", "macky_seed"), help="path of macky_seed (by default, build/macky_seed)")
    p.add_argument("--draft", metavar="OWNER/REPO", help="upload it there as a draft (publishing it stays by hand)")
    p.add_argument("--prerelease", metavar="N", type=int, help="pre-release vX.Y.Z-beta.N (unsigned without --identity/--notary/--key, or signed+notarized for the Beta update channel)")


def call(*command, text=True, **more):
    r = subprocess.run([str(c) for c in command], capture_output=True, text=text, **more)
    if r.returncode:
        raise RuntimeError("%s failed: %s" % (Path(str(command[0])).name, ((r.stderr or r.stdout) if text else "").strip()[-600:]))
    return r.stdout


# ---- The app ----

def is_code(path):
    if path.is_symlink() or not path.is_file():
        return False
    with open(path, "rb") as f:
        return f.read(4) in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe")


def is_program(path):
    with open(path, "rb") as f:
        head = f.read(16)
    return head[:4] == b"\xcf\xfa\xed\xfe" and int.from_bytes(head[12:16], "little") == 2


def art(app, info, folder):
    """The launcher draws the window of the .dmg with the game's skin. Returns where things go."""
    place = json.loads(call(app / "Contents/MacOS" / info["CFBundleExecutable"], "--disk-image", folder).strip().splitlines()[-1])
    call("tiffutil", "-cathidpicheck", folder / "background.png", folder / "background@2x.png", "-out", folder / "background.tiff")
    if (folder / "volume.iconset").is_dir():
        call("iconutil", "-c", "icns", folder / "volume.iconset", "-o", folder / "volume.icns")
    return place


def icon_of(app, info):
    return app / "Contents/Resources" / (info.get("CFBundleIconFile", "AppIcon").removesuffix(".icns") + ".icns")


def newest_system(app):
    """The newest macOS that something inside asks for, and what asks for it."""
    worst = ((0, 0), "")
    for path in filter(is_code, app.rglob("*")):
        for line in call("vtool", "-show-build", path).splitlines():
            if line.split()[:1] == ["minos"]:
                worst = max(worst, (tuple(int(n) for n in line.split()[1].split(".")[:2]), path.name))
    return worst


def sdl_folder():
    """Where tools/build_sdl.sh leaves SDL: beside the repos, the same for every worktree."""
    if "MACKY_SDL_DIR" in os.environ:
        return Path(os.environ["MACKY_SDL_DIR"])
    git = subprocess.run(["git", "-C", common.repo_root(), "rev-parse", "--path-format=absolute", "--git-common-dir"], capture_output=True, text=True).stdout.strip()
    return Path(git or common.repo_root()).parent.parent / ".deps/sdl-macos26"


def carry_sdl(app, folder):
    """The build uses this Mac's SDL. A player's Mac has none, or is older: every program gets ours, inside the app."""
    name, frameworks, uses = "libSDL2-2.0.0.dylib", app / "Contents/Frameworks", False
    for path in filter(is_code, app.rglob("*")):
        for line in call("otool", "-L", path).splitlines()[1:]:
            library = line.split(" (")[0].strip()
            if library.endswith("/" + name) and path.name != name:
                uses = True
                call("install_name_tool", "-change", library, "@executable_path/../Frameworks/" + name, path)
    if not uses:
        return
    if not (folder / name).is_file():
        raise RuntimeError("there is no SDL for players' Macs in %s: run tools/build_sdl.sh once" % folder)
    frameworks.mkdir(exist_ok=True)
    for old in frameworks.glob("libSDL*.dylib"):
        old.unlink()
    shutil.copyfile(folder / name, frameworks / name)
    shutil.copyfile(folder / "libSDL3.0.dylib", frameworks / "libSDL3.dylib")  # SDL 2 opens it by this name, next to it
    for new in frameworks.glob("libSDL*.dylib"):
        new.chmod(0o755)


def forget_builder(app, home):
    """Compilers leave the path of every source inside, and with it the name of who built it. Same length, so nothing moves."""
    old = str(home).encode()
    new = (b"/build" + b"_" * len(old))[:len(old)]
    for path in (p for p in app.rglob("*") if p.is_file() and not p.is_symlink()):
        data = path.read_bytes()
        if old in data and is_code(path):
            data = data.replace(old, new)
            path.write_bytes(data)
        if home.name.encode() in data:
            raise RuntimeError("%s has the name of the user of this Mac inside" % path.relative_to(app))


def signed_release(args):
    return bool(args.key or args.notary or args.identity != "-")


def stamp_prerelease(app, info, number):
    """Stamps X.Y.Z-beta.N and a build number strictly below X.Y.Z stable onto the copy's Info.plist."""
    short = info["CFBundleShortVersionString"].split("-", 1)[0]
    parts = [int(p) for p in short.split(".")]
    if len(parts) != 3 or any(p < 0 or p >= 1000 for p in parts):
        raise RuntimeError("CFBundleShortVersionString '%s' is not X.Y.Z" % short)
    base = parts[0] * 1_000_000 + parts[1] * 1_000 + parts[2]
    info["CFBundleShortVersionString"] = "%s-beta.%d" % (short, number)
    info["CFBundleVersion"] = str(base * 1_000 + number)
    (app / "Contents/Info.plist").write_bytes(plistlib.dumps(info))


def check(app, info, args):
    """What a player's copy cannot be missing. In a test it is only said; with --draft it stops."""
    out = []
    wanted = tuple(int(n) for n in info["LSMinimumSystemVersion"].split(".")[:2])
    system, who = newest_system(app)
    if system > wanted:
        out.append("%s needs macOS %d.%d and the app says %d.%d" % (who, *system, *wanted))
    for path in filter(is_code, app.rglob("*")):
        away = [l.split()[0] for l in call("otool", "-L", path).splitlines()[1:] if l.strip().startswith(("/opt/", "/usr/local/", "/Users/"))]
        if away and is_program(path):
            out.append("%s opens libraries that only this Mac has: %s" % (path.name, ", ".join(away)))
    if not icon_of(app, info).exists():
        out.append("the app has no icon")
    if args.prerelease and not signed_release(args):
        return out  # unsigned test version: does not update itself, and its notes say it
    if not info.get("MackyUpdateKey"):
        out.append("the app does not look for updates (resources/update.cfg has no key)")
    elif args.key and call(args.seed_tool, "public-key", args.key).strip() != info["MackyUpdateKey"]:
        out.append("--key is not the one of the app's MackyUpdateKey: no installed app would accept this update")
    if args.draft and info.get("MackyUpdateURL") != "https://github.com/%s/releases/latest/download/" % args.draft:
        out.append("the app looks for updates in another place: %s" % info.get("MackyUpdateURL"))
    want_beta = "https://github.com/%s/releases/download/beta/" % args.draft if args.draft else ""
    if args.draft and args.prerelease and info.get("MackyUpdateBetaURL") != want_beta:
        out.append("the app looks for beta updates in another place: %s" % info.get("MackyUpdateBetaURL"))
    elif args.draft and info.get("MackyUpdateBetaURL") and info.get("MackyUpdateBetaURL") != want_beta:
        out.append("the app looks for beta updates in another place: %s" % info.get("MackyUpdateBetaURL"))
    return out


def sign(app, info, identity):
    """Inside out, never --deep. Only the programs named in MackyLocalCode may load what is made on the player's Mac."""
    local = set(info.get("MackyLocalCode", []))
    time = ["--timestamp"] if identity != "-" else []
    code = sorted(filter(is_code, app.rglob("*")), key=lambda p: (is_program(p), -len(p.parts)))
    main = app / "Contents/MacOS" / info["CFBundleExecutable"]
    with tempfile.NamedTemporaryFile(suffix=".plist") as rights:
        rights.write(plistlib.dumps(LOCAL_CODE))
        rights.flush()
        for path in [*(p for p in code if p != main), app]:
            name = info["CFBundleExecutable"] if path == app else path.name
            options = ["-o", "runtime"] if path == app or is_program(path) else []
            if options and (name in local or identity == "-"):  # ad hoc has no team: not even its own libraries would load
                options += ["--entitlements", rights.name]
            call("codesign", "--force", "--sign", identity, *time, *options, *([] if path == app else ["-i", "%s.%s" % (info["CFBundleIdentifier"], path.stem)]), path)
    call("codesign", "--verify", "--deep", "--strict", app)


def notarize(path, profile):
    """Sends it to Apple, waits, and staples the answer. What is sent is the .dmg, or the app inside a .zip."""
    with tempfile.TemporaryDirectory() as tmp:
        sent = path
        if path.suffix == ".app":
            sent = Path(tmp) / "app.zip"
            call("ditto", "-c", "-k", "--keepParent", path, sent)
        answer = json.loads(call("xcrun", "notarytool", "submit", sent, "-p", profile, "--wait", "--output-format", "json"))
        if answer.get("status") != "Accepted":
            log = call("xcrun", "notarytool", "log", answer["id"], "-p", profile)
            raise RuntimeError("Apple did not accept %s:\n%s" % (path.name, log))
    call("xcrun", "stapler", "staple", path)


# ---- The disk image ----

def make_dmg(app, info, place, drawn, out):
    name = info["CFBundleName"]
    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        size = sum(f.stat().st_size for f in app.rglob("*") if f.is_file() and not f.is_symlink())
        call("hdiutil", "create", "-size", "%dm" % (size * 1.1 / 1048576 + 24), "-fs", "HFS+", "-volname", name, tmp / "work.dmg")
        volume = tmp / "volume"
        volume.mkdir()
        call("hdiutil", "attach", tmp / "work.dmg", "-nobrowse", "-noautoopen", "-mountpoint", volume)
        try:
            call("ditto", app, volume / app.name)
            (volume / "Applications").symlink_to("/Applications")
            (volume / ".background").mkdir()
            picture = volume / ".background/background.tiff"
            shutil.copyfile(drawn / "background.tiff", picture)
            icon = drawn / "volume.icns"  # a drive with the app's icon on it
            if icon.exists():
                shutil.copyfile(icon, volume / ".VolumeIcon.icns")
                call("xattr", "-wx", "com.apple.FinderInfo", "00" * 8 + "0400" + "00" * 22, volume)
            root, folder, file = volume.stat(), picture.parent.stat(), picture.stat()
            link = ds_store.alias(name, ".background", picture.name, int(root.st_birthtime), folder.st_ino, file.st_ino, int(file.st_birthtime))
            w, h = place["size"]
            (volume / ".DS_Store").write_bytes(ds_store.build(ds_store.records(
                (240, 160, w, h + TITLE_BAR), place["icon"], place["text"], link, {app.name: place["app"], "Applications": place["applications"]})))
            shutil.rmtree(volume / ".fseventsd", ignore_errors=True)
        finally:
            call("hdiutil", "detach", volume)
        out.unlink(missing_ok=True)
        call("hdiutil", "convert", tmp / "work.dmg", "-format", "UDZO", "-imagekey", "zlib-level=9", "-o", out)


# ---- All of it ----

def release(args, say):
    if args.prerelease is not None and not (1 <= args.prerelease <= 998):
        raise RuntimeError("--prerelease must be between 1 and 998")
    if args.draft and (not args.prerelease or signed_release(args)) and not (args.key and args.notary):
        raise RuntimeError("--draft needs --key and --notary: what a player downloads is always notarized and can update itself")
    if args.notary and args.identity == "-":
        raise RuntimeError("--notary needs --identity: Apple does not take an app without a developer")
    source, out = Path(common.expand(args.app)), Path(common.expand(args.out))
    if not (source / "Contents/Info.plist").is_file():
        raise RuntimeError("%s is not an app" % source)
    out.mkdir(parents=True, exist_ok=True)
    made = []
    with tempfile.TemporaryDirectory() as tmp:
        info = plistlib.loads((source / "Contents/Info.plist").read_bytes())
        app = Path(tmp) / (info["CFBundleName"] + ".app")  # what Finder shows is the game's name, not the build's
        call("ditto", source, app)
        if args.prerelease:
            stamp_prerelease(app, info, args.prerelease)
        carry_sdl(app, sdl_folder())
        problems = check(app, info, args)
        if problems and args.draft:
            raise RuntimeError("; ".join(problems))
        for problem in problems:
            say("warning: " + problem)
        place = art(app, info, Path(tmp) / "art")
        if not (Path(tmp) / "art/volume.icns").exists():  # the rule of every game (AGENTS.md, Rules for this repo)
            text = "the volume has no icon of its own: the launcher drew none"
            if args.draft:
                raise RuntimeError(text)
            say("warning: " + text)
        forget_builder(app, Path.home())
        sign(app, info, args.identity)
        say("signed: %s %s (%s)" % (info["CFBundleName"], info["CFBundleShortVersionString"], info["CFBundleVersion"]))
        if args.notary:
            notarize(app, args.notary)
            say("notarized: the app")
        if args.key:
            call(args.seed_tool, "app", app, "--out", out, "--key", args.key)
            made += [out / n for n in ("update.json", "update.json.sig", json.loads((out / "update.json").read_text())["zip"])]
        dmg = out / (app.stem.replace(" ", "-") + ".dmg")
        make_dmg(app, info, place, Path(tmp) / "art", dmg)
        if args.identity != "-":
            call("codesign", "--force", "--sign", args.identity, "--timestamp", "-i", info["CFBundleIdentifier"] + ".dmg", dmg)
        if args.notary:
            notarize(dmg, args.notary)
            call("spctl", "--assess", "--type", "open", "--context", "context:primary-signature", dmg)
            say("notarized: the .dmg")
        made.append(dmg)
    for f in made:
        say("%s  %.1f MB  sha256 %s" % (f.name, f.stat().st_size / 1e6, hashlib.sha256(f.read_bytes()).hexdigest()))
    if args.draft:
        tag = "v" + info["CFBundleShortVersionString"]
        if args.prerelease and not signed_release(args):
            notes = UNSIGNED % {"name": info["CFBundleName"], "file": dmg.name, "sha": hashlib.sha256(dmg.read_bytes()).hexdigest(), "system": info["LSMinimumSystemVersion"]}
            say("draft: " + call("gh", "release", "create", tag, "--repo", args.draft, "--draft", "--prerelease", "--title", "%s %s" % (info["CFBundleName"], tag[1:]), "--notes", notes, *made).strip())
            return made
        extra = ["--prerelease"] if args.prerelease else []
        say("draft: " + call("gh", "release", "create", tag, "--repo", args.draft, "--draft", *extra, "--title", "%s %s" % (info["CFBundleName"], tag[1:]), "--generate-notes", *made).strip())
    return made


def run(args):
    try:
        release(args, lambda line: print(line, flush=True))
    except (RuntimeError, OSError, ValueError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 1
    return 0
