"""The .DS_Store of a disk image: how big its window is, its picture and where each icon goes.

Finder is not asked to write it: that needs a permission, a session with a screen and luck with the timing
(knowledge/macos-games/disk-image-installer.md#window-layout-in-ds_store). The file is one page of a B-tree inside a
buddy allocator; this writes exactly the one page a disk image needs.
"""
import plistlib
import struct

HFS_EPOCH = 2082844800  # seconds from 1904 to 1970


def alias(volume, folder, name, volume_date, folder_id, file_id, file_date):
    """A classic alias to /<folder>/<name> of an HFS+ volume. Only this one still shows the picture (macOS 26.2 and later).

    Written by hand and not by the system, which would add the path of the .dmg on the Mac that made it.
    """
    def pascal(text, size):
        data = text.encode("mac_roman")
        if len(data) >= size:
            raise ValueError("'%s' is too long: %d characters at most" % (text, size - 1))
        return bytes([len(data)]) + data.ljust(size - 1, b"\0")

    body = struct.pack(">H28sI2sHI64sII4s4shhI2s10x", 0, pascal(volume, 28), volume_date + HFS_EPOCH, b"H+", 0, folder_id,
                       pascal(name, 64), file_id, file_date + HFS_EPOCH, b"\0" * 4, b"\0" * 4, -1, -1, 0, b"\0\0")

    def wide(text):
        data = text.encode("utf-16-be")
        return struct.pack(">H", len(data) // 2) + data

    tags = [(0, folder.encode()), (1, struct.pack(">I", folder_id)), (2, ("%s:%s:%s" % (volume, folder, name)).encode("mac_roman")),
            (14, wide(name)), (15, wide(volume)), (16, struct.pack(">Q", (volume_date + HFS_EPOCH) << 16)), (17, struct.pack(">Q", (file_date + HFS_EPOCH) << 16)),
            (18, ("/%s/%s" % (folder, name)).encode()), (19, ("/Volumes/" + volume).encode())]
    for tag, data in tags:
        body += struct.pack(">hH", tag, len(data)) + data + b"\0" * (len(data) % 2)
    body += struct.pack(">hH", -1, 0)
    return struct.pack(">4sHH", b"\0" * 4, len(body) + 8, 2) + body


def records(window, icon, text, picture_alias, places):
    """What Finder reads. window: (x, y, w, h) with the title bar; places: {file name: (x, y) of the middle of its icon}."""
    view = {"viewOptionsVersion": 1, "backgroundType": 2, "backgroundImageAlias": picture_alias,
            "backgroundColorRed": 1.0, "backgroundColorGreen": 1.0, "backgroundColorBlue": 1.0,
            "iconSize": float(icon), "textSize": float(text), "labelOnBottom": True, "arrangeBy": "none", "showIconPreview": True,
            "showItemInfo": False, "gridSpacing": 100.0, "gridOffsetX": 0.0, "gridOffsetY": 0.0, "scrollPositionX": 0.0, "scrollPositionY": 0.0}
    bars = {k: False for k in ("ShowSidebar", "ContainerShowSidebar", "ShowToolbar", "ShowStatusBar", "ShowTabView", "ShowPathbar", "PreviewPaneVisibility")}
    bounds = {"WindowBounds": "{{%d, %d}, {%d, %d}}" % tuple(window), "SidebarWidth": 180}

    def blob(data):
        return b"blob" + struct.pack(">I", len(data)) + data

    out = [(".", b"bwsp", blob(plistlib.dumps({**bars, **bounds}, fmt=plistlib.FMT_BINARY))),
           (".", b"icvp", blob(plistlib.dumps(view, fmt=plistlib.FMT_BINARY))),
           (".", b"icvl", b"type" + b"icnv"), (".", b"vSrn", b"long" + struct.pack(">I", 1))]
    out += [(name, b"Iloc", blob(struct.pack(">II", x, y) + b"\xff" * 6 + b"\0\0")) for name, (x, y) in places.items()]
    return sorted(out, key=lambda r: (r[0].lower(), r[1]))


def build(entries):
    page = struct.pack(">II", 0, len(entries))
    for name, code, value in entries:
        wide = name.encode("utf-16-be")
        page += struct.pack(">I", len(wide) // 2) + wide + code + value
    if len(page) > 4096:
        raise ValueError("too much for one page")
    tree = struct.pack(">5I", 2, 0, len(entries), 1, 4096)
    # Blocks: 0 this list at 2048 (2^11), 1 the tree's header at 32 (2^5), 2 its only page at 4096 (2^12).
    root = struct.pack(">II", 3, 0) + struct.pack(">3I", 2048 | 11, 32 | 5, 4096 | 12) + b"\0" * 4 * 253
    root += struct.pack(">I", 1) + b"\x04DSDB" + struct.pack(">I", 1)
    for power in range(32):  # what is free, by size
        free = [1 << power] if power in range(6, 11) or 13 <= power < 31 else []
        root += struct.pack(">I", len(free)) + b"".join(struct.pack(">I", f) for f in free)
    space = bytearray(8192)
    space[0:32] = struct.pack(">4s3I16s", b"Bud1", 2048, 2048, 2048, bytes.fromhex("0000100c0000008700002 00b00000000".replace(" ", "")))
    space[32:32 + len(tree)] = tree
    space[2048:2048 + len(root)] = root
    space[4096:4096 + len(page)] = page
    return b"\0\0\0\x01" + bytes(space)


def parse(data):
    """The records of a file written by build(), for the tests."""
    at = 4 + 4096
    count, = struct.unpack_from(">I", data, at + 4)
    at, out = at + 8, {}
    for _ in range(count):
        n, = struct.unpack_from(">I", data, at)
        name = data[at + 4:at + 4 + 2 * n].decode("utf-16-be")
        code, kind = data[at + 4 + 2 * n:at + 8 + 2 * n], data[at + 8 + 2 * n:at + 12 + 2 * n]
        at += 12 + 2 * n
        size = struct.unpack_from(">I", data, at)[0] if kind == b"blob" else 4
        at += 4 if kind == b"blob" else 0
        out[(name, code.decode())] = data[at:at + size]
        at += size
    return out
