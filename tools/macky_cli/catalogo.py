"""Catálogos de DLLs y señales. Son pistas para leer imports; ninguna es una afirmación.

Para cada categoría hay prefijos de nombre de DLL (sin .dll) y, donde la DLL es genérica
(winmm, user32), prefijos de funciones.
"""
import re

CATEGORIAS = [
    ("grafico", "Gráficos",
     ("d3d8", "d3d9", "d3d10", "d3d11", "d3d12", "dxgi", "ddraw", "opengl32", "glu32", "vulkan-1", "d3dx9_", "d3dx10_",
      "d3dx11_", "d3dcompiler_", "d3dim", "d3drm", "glew", "libgl"),
     ("Direct3DCreate", "D3D11CreateDevice", "D3D12CreateDevice", "CreateDXGIFactory", "DirectDrawCreate", "wglCreateContext",
      "ChangeDisplaySettings", "EnumDisplaySettings")),
    ("audio", "Audio",
     ("dsound", "dsound3d", "xaudio2_", "x3daudio", "openal32", "fmod", "fmodex", "fmodstudio", "mss32", "bass", "audioses",
      "mmdevapi", "avrt", "wwise", "libogg", "libvorbis", "portaudio", "dmusic", "dmband", "dmime", "dmloader", "dswave"),
     ("waveOut", "waveIn", "midiOut", "midiStream", "mciSend", "PlaySound", "mixer", "DirectSoundCreate")),
    ("entrada", "Entrada",
     ("dinput", "dinput8", "xinput", "hid", "sdl2", "xinputuap", "gameinput"),
     ("GetRawInput", "RegisterRawInputDevices", "joyGet", "joySet", "GetAsyncKeyState", "GetKeyboardState", "GetCursorPos",
      "DirectInput8Create", "DirectInputCreate", "XInputGet", "HidD_")),
    ("video", "Video",
     ("binkw32", "bink2w64", "bink2w32", "smackw32", "quartz", "amstream", "mfplat", "mfreadwrite", "mf", "msvfw32", "avifil32",
      "vfw32", "avcodec", "avformat", "libvlc", "msacm32", "wmvcore"),
     ("AVIFile", "AVIStream", "MCIWnd", "ICOpen", "DrawDib")),
    ("steam", "Steam",
     ("steam_api", "steam_api64", "steamclient", "steamclient64", "gameoverlayrenderer"),
     ("SteamAPI_", "SteamInternal_")),
    ("xbox", "Xbox / cuenta Microsoft",
     ("xgameruntime", "xlive", "xboxlive", "webview2loader", "xal", "xcurl", "gameinput", "microsoft.xbox", "xblpcsp"),
     ()),
    ("drm", "Antitrampas / DRM",
     ("easyanticheat", "eossdk", "beclient", "battleye", "vgk", "npggnt", "securom", "sdbe", "drm", "uplay_r1", "uplay_r2",
      "galaxy", "origin", "eaanticheat", "denuvo"),
     ()),
]

# Nombres de sección que sugieren empaquetador o protección (indicio, no prueba).
SECCIONES_PACKER = {
    "upx0": "UPX", "upx1": "UPX", "upx2": "UPX", ".upx": "UPX",
    ".aspack": "ASPack", ".adata": "ASPack", ".petite": "Petite",
    ".themida": "Themida", ".winlice": "WinLicense", ".vmp0": "VMProtect", ".vmp1": "VMProtect", ".vmp2": "VMProtect",
    ".enigma1": "Enigma", ".enigma2": "Enigma", ".mpress1": "MPRESS", ".mpress2": "MPRESS", ".nsp0": "NsPack", ".nsp1": "NsPack",
    ".rlpack": "RLPack", ".securom": "SecuROM", ".cms_t": "SecuROM", ".cms_d": "SecuROM",
    ".sforce": "StarForce", ".sforce3": "StarForce", ".tages": "Tages (SafeDisc-like)",
    ".stxt371": "SafeDisc", ".stxt774": "SafeDisc", ".bind": "SteamStub", ".arch": "Arxan/SteamStub (por confirmar)",
    ".xtls": "Cifrado de TLS (protector)", ".gfids": None,
}

# DLLs de Windows o redistribuibles de Microsoft. El resto se marca "propia o de terceros".
SISTEMA = (
    "kernel32", "kernelbase", "user32", "gdi32", "advapi32", "shell32", "ole32", "oleaut32", "comctl32", "comdlg32", "winmm",
    "ws2_32", "wsock32", "msvcrt", "msvcp", "vcruntime", "ucrtbase", "api-ms-win-", "ext-ms-win-", "ntdll", "version", "imm32",
    "d3d8", "d3d9", "ddraw", "dsound", "dinput", "dinput8", "dxgi", "d3d10", "d3d11", "d3d12", "xinput", "opengl32", "glu32",
    "winspool", "wininet", "urlmon", "shlwapi", "psapi", "dbghelp", "setupapi", "netapi32", "iphlpapi", "rpcrt4", "crypt32",
    "wintrust", "secur32", "mpr", "msacm32", "msvfw32", "avifil32", "quartz", "wldap32", "uxtheme", "dwmapi", "bcrypt", "ncrypt",
    "powrprof", "wtsapi32", "d3dx9_", "d3dx10_", "d3dx11_", "d3dcompiler_", "xaudio2_", "x3daudio", "mscoree", "msi", "oleacc",
    "hid", "winhttp", "mfplat", "mf", "mfreadwrite", "shcore", "userenv", "cfgmgr32", "normaliz", "gdiplus", "avrt", "amstream",
    "dmusic", "dmband", "dmime", "dmloader", "dswave", "dplayx", "dpnet", "vfw32", "msimg32", "comsvcs", "mmdevapi", "audioses",
    "webservices", "xinputuap", "gameinput", "xgameruntime", "wsock32", "ntmarta", "authz", "dnsapi", "winscard", "msdmo",
    "d3dim", "d3drm", "mapi32", "olepro32", "oledlg", "sensapi", "shfolder", "lz32", "tapi32", "rasapi32", "wsnmp32",
)


def _nombre_base(dll):
    d = dll.lower()
    return d[:-4] if d.endswith(".dll") else d


def es_sistema(dll):
    b = _nombre_base(dll)
    return any(b == p or (p.endswith(("_", "-")) and b.startswith(p)) or (not p.endswith(("_", "-")) and re.fullmatch(re.escape(p) + r"\d*", b))
               for p in SISTEMA)


def _coincide(b, p):
    if p.endswith("_"):
        return b.startswith(p)
    if b == p or re.fullmatch(re.escape(p) + r"[\d_]*(x64|x86|64|32)?", b):
        return True
    return len(p) >= 5 and b.startswith(p)  # fmod -> fmodex, steam_api -> steam_api64


GENERICAS = ("user32", "winmm", "gdi32", "kernel32", "d3d9", "ddraw", "opengl32", "dsound", "dinput8", "dinput")


def categorias_de(dll, funcion):
    """Categorías a las que apunta un import; puede ser más de una o ninguna.

    Una DLL dedicada (d3d9, fmod) cuenta por su nombre; una genérica (user32, winmm) solo por la función.
    """
    b = _nombre_base(dll)
    res = []
    for clave, _, dlls, funcs in CATEGORIAS:
        por_dll = any(_coincide(b, p) for p in dlls)
        por_fn = bool(funcion) and b in GENERICAS and any(funcion.startswith(p) for p in funcs)
        if (por_dll and b not in ("user32", "winmm", "gdi32", "kernel32")) or por_fn:
            res.append(clave)
    return res


def etiqueta(clave):
    for c, nombre, *_ in CATEGORIAS:
        if c == clave:
            return nombre
    return clave
