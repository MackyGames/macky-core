#!/usr/bin/env python3
"""Generates src/x64_recomp/x64_steam_api_methods.inc: per Steamworks interface version, the method signatures in
MSVC x64 vtable order, each with its Itanium (native ARM64) slot.

Input: the Steamworks SDK headers of a read-only clone (referentes/Proton/lsteamclient/steamworks_sdk_*).
MSVC lays overloaded virtuals out grouped at the first declaration, later overloads first; Itanium keeps the
declaration order. That is the only reordering (the Steam interfaces have no virtual destructors).

Usage: tools/gen_steam_iface_table.py [lsteamclient dir] > src/x64_recomp/x64_steam_api_methods.inc
Signature = "<ret>:<args>". ret: v void, b bool, i 32-bit int, q 64-bit int, f float, d double, s const char* (copied
to the guest), I interface pointer (wrapped in a guest proxy), C 8-byte id class (CSteamID/CGameID: MSVC hidden
pointer), Y 16-byte struct (hidden pointer), x unsupported. args: q integer/handle (full register), b 8-bit, w 16-bit, p pointer, f float,
d double, V version string (pointer), h SteamAPIWarningMessageHook_t, x unsupported (struct by value, other callbacks).
"""
import re, sys, os

BASE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(__file__), '..', 'referentes', 'Proton', 'lsteamclient')
# (version string, sdk dir, header, class)
IF = [
 ("SteamClient021", "steamworks_sdk_159", "isteamclient.h", "ISteamClient"),
 ("SteamUser023", "steamworks_sdk_157", "isteamuser.h", "ISteamUser"),
 ("SteamUtils010", "steamworks_sdk_150", "isteamutils.h", "ISteamUtils"),
 ("SteamFriends018", "steamworks_sdk_162", "isteamfriends.h", "ISteamFriends"),
 ("STEAMAPPS_INTERFACE_VERSION008", "steamworks_sdk_137", "isteamapps.h", "ISteamApps"),
 ("STEAMUSERSTATS_INTERFACE_VERSION013", "steamworks_sdk_161", "isteamuserstats.h", "ISteamUserStats"),
 ("STEAMREMOTESTORAGE_INTERFACE_VERSION016", "steamworks_sdk_152", "isteamremotestorage.h", "ISteamRemoteStorage"),
 ("SteamMatchMaking009", "steamworks_sdk_116x", "isteammatchmaking.h", "ISteamMatchmaking"),
 ("SteamMatchMakingServers002", "steamworks_sdk_143x", "isteammatchmaking.h", "ISteamMatchmakingServers"),
 ("SteamParties002", "steamworks_sdk_143x", "isteammatchmaking.h", "ISteamParties"),
 ("SteamNetworking006", "steamworks_sdk_147", "isteamnetworking.h", "ISteamNetworking"),
 ("SteamInput006", "steamworks_sdk_153a", "isteaminput.h", "ISteamInput"),
 ("SteamController008", "steamworks_sdk_151", "isteamcontroller.h", "ISteamController"),
 ("STEAMSCREENSHOTS_INTERFACE_VERSION003", "steamworks_sdk_138a", "isteamscreenshots.h", "ISteamScreenshots"),
 ("STEAMUGC_INTERFACE_VERSION021", "steamworks_sdk_162", "isteamugc.h", "ISteamUGC"),
 ("STEAMHTTP_INTERFACE_VERSION003", "steamworks_sdk_143x", "isteamhttp.h", "ISteamHTTP"),
 ("STEAMINVENTORY_INTERFACE_V003", "steamworks_sdk_143x", "isteaminventory.h", "ISteamInventory"),
 ("STEAMMUSIC_INTERFACE_VERSION001", "steamworks_sdk_128x", "isteammusic.h", "ISteamMusic"),
 ("STEAMMUSICREMOTE_INTERFACE_VERSION001", "steamworks_sdk_130x", "isteammusicremote.h", "ISteamMusicRemote"),
 ("STEAMREMOTEPLAY_INTERFACE_VERSION003", "steamworks_sdk_162", "isteamremoteplay.h", "ISteamRemotePlay"),
 ("STEAMVIDEO_INTERFACE_V007", "steamworks_sdk_160", "isteamvideo.h", "ISteamVideo"),
]
ID8 = ('CSteamID', 'CGameID')
STRUCT_RET16 = ('InputAnalogActionData_t', 'ControllerAnalogActionData_t')

def parse(path, cls):
    s = open(path, encoding='utf-8', errors='ignore').read()
    s = re.sub(r'//[^\n]*', '', s)
    s = re.sub(r'/\*.*?\*/', '', s, flags=re.S)
    m = re.search(r'class\s+' + cls + r'\s*\{', s)
    i, d = m.end(), 1
    while d:
        d += (s[i] == '{') - (s[i] == '}')
        i += 1
    out = []
    for mm in re.finditer(r'virtual\s+(.*?)\)\s*(?:const\s*)?=\s*0\s*;', s[m.end():i - 1], flags=re.S):
        t = ' '.join(mm.group(1).split())
        k = t.index('(')
        head = re.sub(r'STEAM_\w+\([^)]*\)|STEAM_\w+', '', t[:k]).strip()
        name = head.split()[-1]
        ret = head[:-len(name)].strip()
        if name.startswith('*'):
            name, ret = name[1:], ret + '*'
        out.append((ret, name, t[k + 1:]))
    return out

def ret_kind(ret):
    r = ret.replace('const', '').strip()
    if r.endswith('*'):
        return 's' if r.startswith('char') else 'I' if re.match(r'ISteam\w+\*$', r) else ('p' if False else 'x')
    if r == 'void': return 'v'
    if r == 'bool': return 'b'
    if r == 'float': return 'f'
    if r == 'double': return 'd'
    if r in ID8: return 'C'
    if r in STRUCT_RET16: return 'Y'
    if r in ('int64', 'uint64', 'SteamAPICall_t', 'UGCHandle_t', 'PublishedFileId_t', 'PublishedFileUpdateHandle_t',
             'UGCQueryHandle_t', 'UGCUpdateHandle_t', 'SteamLeaderboard_t', 'SteamLeaderboardEntries_t', 'InputHandle_t',
             'InputActionSetHandle_t', 'InputDigitalActionHandle_t', 'InputAnalogActionHandle_t', 'SNetSocket_t',
             'SNetListenSocket_t', 'UGCFileWriteStreamHandle_t', 'ScreenshotHandle'):
        return 'q' if r not in ('ScreenshotHandle', 'SNetSocket_t', 'SNetListenSocket_t') else 'i'
    if r in ('InputDigitalActionData_t', 'ControllerDigitalActionData_t'): return 'q'  # 2 bytes: in rax (MSVC) and x0 (Itanium ARM64)
    if r.endswith('Data_t'): return 'x'
    return 'i'

def arg_kinds(args):
    args = re.sub(r'\s*=\s*[^,]+', '', args)
    # split on commas that are not inside parentheses (function pointer types)
    parts, depth, cur = [], 0, ''
    for ch in args:
        if ch == '(': depth += 1
        if ch == ')': depth -= 1
        if ch == ',' and depth == 0:
            parts.append(cur); cur = ''
        else:
            cur += ch
    parts.append(cur)
    out = ''
    for p in parts:
        p = ' '.join(p.split())
        if not p or p == 'void': continue
        if 'SteamAPIWarningMessageHook_t' in p: out += 'h'; continue
        if '(*' in p or p.startswith('SteamAPI_') or p.startswith('SteamInputActionEventCallbackPointer'): out += 'x'; continue
        if '*' in p or '&' in p or '[' in p:
            out += 'V' if 'pchVersion' in p else 'p'; continue
        t = ' '.join(p.split()[:-1])
        if t == 'float': out += 'f'
        elif t == 'double': out += 'd'
        elif t.startswith('SteamIPAddress') or t.startswith('SteamNetworking'): out += 'x'
        elif t in ('bool', 'uint8', 'char', 'unsigned char', 'int8'): out += 'b'
        elif t in ('uint16', 'unsigned short', 'short', 'int16'): out += 'w'
        else: out += 'q'
    return out

def msvc_order(methods):
    groups, order = {}, []
    for idx, (_, name, _) in enumerate(methods):
        if name not in groups: groups[name] = []; order.append(name)
        groups[name].append(idx)
    return [idx for n in order for idx in reversed(groups[n])]

print('// Generated by tools/gen_steam_iface_table.py from the Steamworks SDK headers. Do not edit by hand.')
print('// One table per interface version, in MSVC x64 vtable order; `native` is the Itanium (ARM64) vtable slot.')
print()
tables = []
for ver, sdk, hdr, cls in IF:
    ms = parse(os.path.join(BASE, sdk, hdr), cls)
    ident = re.sub(r'\W', '_', ver)
    print(f'static const SteamMethodSig kSteamSigs_{ident}[] = {{')
    for idx in msvc_order(ms):
        ret, name, args = ms[idx]
        print(f'    {{"{name}", {idx}, "{ret_kind(ret)}:{arg_kinds(args)}"}},')
    print('};')
    tables.append((ver, ident, len(ms)))
print()
print('static const SteamIfaceTable kSteamIfaceTables[] = {')
for ver, ident, n in tables:
    print(f'    {{"{ver}", kSteamSigs_{ident}, {n}}},')
print('};')
