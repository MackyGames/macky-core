"""Read-only PE32 / PE32+ reader, meant for untrusted files.

Rules: it never runs or writes anything from the file; every read is checked against the size; every
loop has a cap; a corrupt field produces a warning or PeError, never an odd exception.
"""
import hashlib
import math
import mmap
import struct

MAX_SECTIONS = 96          # Windows limit
MAX_DESCRIPTORS = 1024
MAX_DLL_ENTRIES = 30000
MAX_EXPORTS = 100000
MAX_NAME = 260

FLAG_EXEC = 0x20000000
FLAG_WRITE = 0x80000000
FLAG_READ = 0x40000000

MACHINES = {0x014C: "x86", 0x8664: "x64", 0xAA64: "ARM64", 0x01C4: "ARMNT", 0x0200: "IA64"}
SUBSYSTEMS = {1: "native", 2: "GUI", 3: "console", 9: "WinCE GUI", 14: "Xbox"}


class PeError(Exception):
    pass


class PeFile:
    """Read-only context over the file (mmap)."""

    def __init__(self, path):
        self.path = path
        self._f = open(path, "rb")  # read-only
        self.size = self._f.seek(0, 2)
        self._f.seek(0)
        if self.size == 0:
            self.data = b""
            self._mm = None
        else:
            self._mm = mmap.mmap(self._f.fileno(), 0, access=mmap.ACCESS_READ)
            self.data = self._mm

    def close(self):
        if self._mm is not None:
            try:
                self.data.close()
            except Exception:
                pass
        self._f.close()

    def __enter__(self):
        return self

    def __exit__(self, *a):
        self.close()

    def sha256(self):
        h = hashlib.sha256()
        self._f.seek(0)
        while True:
            b = self._f.read(1 << 20)
            if not b:
                break
            h.update(b)
        return h.hexdigest()


def entropy(buf):
    n = len(buf)
    if n == 0:
        return 0.0
    counts = [buf.count(bytes((i,))) for i in range(256)] if n <= (1 << 22) else None
    if counts is None:  # sample: 32 spread blocks of 64 KB
        step = n // 32
        sample = b"".join(bytes(buf[i * step:i * step + 65536]) for i in range(32))
        return entropy(sample)
    e = 0.0
    for c in counts:
        if c:
            p = c / n
            e -= p * math.log2(p)
    return e


class Pe:
    def __init__(self, arch):
        self.d = arch.data
        self.size = arch.size
        self.warnings = []
        self._parse()

    # -- safe reads
    def u(self, fmt, off):
        n = struct.calcsize(fmt)
        if off < 0 or off + n > self.size:
            raise PeError("read outside the file at 0x%x" % off)
        return struct.unpack_from("<" + fmt, self.d, off)[0]

    def cstr(self, off, maxn=MAX_NAME):
        if off < 0 or off >= self.size:
            return None
        end = min(self.size, off + maxn)
        raw = bytes(self.d[off:end])
        z = raw.find(b"\0")
        if z < 0:
            if end - off >= maxn:
                return None
            z = len(raw)
        s = raw[:z]
        if not s or any(c < 0x20 or c > 0x7E for c in s):
            return None
        return s.decode("ascii")

    def rva_off(self, rva):
        if rva < 0:
            return None
        if rva < self.headers_size and rva < self.size:
            return rva
        for s in self.sections:
            size = max(s["vsize"], s["rawsize"]) if s["vsize"] else s["rawsize"]
            if s["vaddr"] <= rva < s["vaddr"] + size:
                delta = rva - s["vaddr"]
                if delta >= s["rawsize"]:
                    return None  # part without data on disk (bss)
                off = s["rawptr"] + delta
                return off if off < self.size else None
        return None

    # -- parsing
    def _parse(self):
        if self.size < 0x40 or bytes(self.d[0:2]) != b"MZ":
            raise PeError("not a PE (missing the MZ signature)")
        pe_off = self.u("I", 0x3C)
        if pe_off < 0x40 or pe_off + 24 > self.size or bytes(self.d[pe_off:pe_off + 4]) != b"PE\0\0":
            raise PeError("invalid PE signature (e_lfanew=0x%x)" % pe_off)
        self.pe_off = pe_off
        c = pe_off + 4
        self.machine = self.u("H", c)
        nsec = self.u("H", c + 2)
        self.timestamp = self.u("I", c + 4)
        opt_size = self.u("H", c + 16)
        self.characteristics = self.u("H", c + 18)
        opt = c + 20
        if opt_size < 96 or opt + opt_size > self.size:
            raise PeError("invalid optional header (size %d)" % opt_size)
        magic = self.u("H", opt)
        if magic == 0x10B:
            self.is64 = False
            dd_off, nd_off = opt + 96, opt + 92
            self.image_base = self.u("I", opt + 28)
        elif magic == 0x20B:
            self.is64 = True
            dd_off, nd_off = opt + 112, opt + 108
            if opt_size < 112:
                raise PeError("truncated PE32+ header")
            self.image_base = self.u("Q", opt + 24)
        else:
            raise PeError("unknown optional magic 0x%x (neither PE32 nor PE32+)" % magic)
        self.opt_off = opt
        self.entry_rva = self.u("I", opt + 16)
        self.section_alignment = self.u("I", opt + 32)
        self.image_size = self.u("I", opt + 56)
        self.headers_size = self.u("I", opt + 60)
        self.subsystem = self.u("H", opt + 68)
        self.dll_flags = self.u("H", opt + 70)
        nd = self.u("I", nd_off)
        nd = min(nd, 16, max(0, (opt_size - (dd_off - opt)) // 8))
        self.dirs = []
        for i in range(nd):
            self.dirs.append((self.u("I", dd_off + 8 * i), self.u("I", dd_off + 8 * i + 4)))
        self.dd_off = dd_off

        if nsec > MAX_SECTIONS:
            self.warnings.append("NumberOfSections=%d exceeds the Windows maximum (%d); reading %d" % (nsec, MAX_SECTIONS, MAX_SECTIONS))
            nsec = MAX_SECTIONS
        self.sections = []
        so = opt + opt_size
        for i in range(nsec):
            o = so + 40 * i
            if o + 40 > self.size:
                self.warnings.append("section table truncated at section %d" % i)
                break
            name = bytes(self.d[o:o + 8]).split(b"\0")[0]
            self.sections.append({
                "name": "".join(chr(b) if 0x20 <= b < 0x7F else "?" for b in name),
                "vsize": self.u("I", o + 8), "vaddr": self.u("I", o + 12),
                "rawsize": self.u("I", o + 16), "rawptr": self.u("I", o + 20),
                "flags": self.u("I", o + 36), "header_off": o,
            })
        for s in self.sections:
            start = s["rawptr"]
            if start >= self.size:
                s["read"] = 0
                s["entropy"] = None
                continue
            n = min(s["rawsize"], self.size - start)
            if n < s["rawsize"]:
                self.warnings.append("section %s: RawSize=0x%x goes past the end of the file" % (s["name"], s["rawsize"]))
            s["read"] = n
            s["entropy"] = round(entropy(self.d[start:start + n]), 2) if n else None
        end = max([s["rawptr"] + s["rawsize"] for s in self.sections if s["rawptr"] < self.size] or [self.headers_size])
        self.overlay = max(0, self.size - end)
        self.overlay_off = end

        self.imports = []      # {dll, name|None, ordinal|None, delayed}
        self.exports = []
        self.dll_name = None
        self.tls_callbacks = []
        for fn in (self._imports, self._delay, self._exports, self._tls):
            try:
                fn()
            except PeError as e:
                self.warnings.append("%s: %s" % (fn.__name__.strip("_"), e))

    def dir(self, i):
        return self.dirs[i] if i < len(self.dirs) else (0, 0)

    def _thunks(self, thunk_rva, dll, delayed):
        size = 8 if self.is64 else 4
        bit = 1 << (63 if self.is64 else 31)
        off = self.rva_off(thunk_rva)
        if off is None:
            self.warnings.append("thunk table of %s outside the file (rva 0x%x)" % (dll, thunk_rva))
            return 0
        n = 0
        while n < MAX_DLL_ENTRIES:
            o = off + n * size
            if o + size > self.size:
                self.warnings.append("thunk table of %s truncated" % dll)
                break
            v = self.u("Q" if self.is64 else "I", o)
            if v == 0:
                break
            if v & bit:
                self.imports.append({"dll": dll, "name": None, "ordinal": v & 0xFFFF, "delayed": delayed,
                                     "thunk_off": o, "thunk_rva": thunk_rva + n * size})
            else:
                no = self.rva_off(v & 0x7FFFFFFF)
                name = self.cstr(no + 2) if no is not None else None
                if name is None:
                    self.warnings.append("import with an unreadable name in %s (thunk 0x%x)" % (dll, thunk_rva + n * size))
                else:
                    self.imports.append({"dll": dll, "name": name, "ordinal": None, "delayed": delayed,
                                         "thunk_off": o, "thunk_rva": thunk_rva + n * size})
            n += 1
        else:
            self.warnings.append("table of %s cut to %d entries" % (dll, MAX_DLL_ENTRIES))
        return n

    def _imports(self):
        rva, size = self.dir(1)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None:
            raise PeError("import directory outside the file (rva 0x%x)" % rva)
        for i in range(MAX_DESCRIPTORS):
            o = off + 20 * i
            if o + 20 > self.size:
                self.warnings.append("imports: truncated descriptors")
                break
            oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", self.d, o)
            if oft == 0 and name_rva == 0 and ft == 0:
                break
            no = self.rva_off(name_rva)
            dll = self.cstr(no) if no is not None else None
            if dll is None:
                self.warnings.append("imports: unreadable DLL name (descriptor %d)" % i)
                continue
            self._thunks(oft or ft, dll.lower(), False)

    def _delay(self):
        rva, size = self.dir(13)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None:
            raise PeError("delay-load directory outside the file (rva 0x%x)" % rva)
        for i in range(MAX_DESCRIPTORS):
            o = off + 32 * i
            if o + 32 > self.size:
                self.warnings.append("delay-load: truncated descriptors")
                break
            attrs, name, _, _, int_rva = struct.unpack_from("<IIIII", self.d, o)[:5]
            if attrs == 0 and name == 0:
                break
            if not attrs & 1:  # old format: addresses, not RVAs
                name = (name - self.image_base) & 0xFFFFFFFF
                int_rva = (int_rva - self.image_base) & 0xFFFFFFFF
            no = self.rva_off(name)
            dll = self.cstr(no) if no is not None else None
            if dll is None:
                self.warnings.append("delay-load: unreadable DLL name (descriptor %d)" % i)
                continue
            self._thunks(int_rva, dll.lower(), True)

    def _exports(self):
        rva, size = self.dir(0)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None or off + 40 > self.size:
            raise PeError("export directory outside the file (rva 0x%x)" % rva)
        name_rva = self.u("I", off + 12)
        base = self.u("I", off + 16)
        nfunc = self.u("I", off + 20)
        nnames = min(self.u("I", off + 24), MAX_EXPORTS)
        f_off = self.rva_off(self.u("I", off + 28))
        n_off = self.rva_off(self.u("I", off + 32))
        o_off = self.rva_off(self.u("I", off + 36))
        no = self.rva_off(name_rva)
        self.dll_name = self.cstr(no) if no is not None else None
        self.exports_total = nfunc
        if n_off is None or o_off is None:
            return
        for i in range(nnames):
            if n_off + 4 * i + 4 > self.size or o_off + 2 * i + 2 > self.size:
                self.warnings.append("truncated exports")
                break
            ni = self.rva_off(self.u("I", n_off + 4 * i))
            name = self.cstr(ni) if ni is not None else None
            if name:
                self.exports.append({"name": name, "ordinal": base + self.u("H", o_off + 2 * i)})

    def _tls(self):
        rva, size = self.dir(9)
        if not rva:
            return
        off = self.rva_off(rva)
        if off is None:
            raise PeError("TLS directory outside the file")
        ptr_size = 8 if self.is64 else 4
        cb_va = self.u("Q" if self.is64 else "I", off + 3 * ptr_size)
        if not cb_va:
            return
        o = self.rva_off(cb_va - self.image_base) if cb_va >= self.image_base else None
        if o is None:
            return
        for i in range(32):
            if o + ptr_size * (i + 1) > self.size:
                break
            v = self.u("Q" if self.is64 else "I", o + ptr_size * i)
            if not v:
                break
            self.tls_callbacks.append(v)

    # -- helpers
    def section_of_rva(self, rva):
        for s in self.sections:
            if s["vaddr"] <= rva < s["vaddr"] + max(s["vsize"], s["rawsize"]):
                return s
        return None

    @property
    def arch(self):
        return MACHINES.get(self.machine, "unknown 0x%04x" % self.machine)

    @property
    def kind(self):
        return "PE32+" if self.is64 else "PE32"


def open_pe(path):
    arch = PeFile(path)
    try:
        return arch, Pe(arch)
    except Exception:
        arch.close()
        raise
