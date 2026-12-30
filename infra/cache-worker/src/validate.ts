// Strict validation of the /v1/upload body. Anything not recognized is rejected:
// the Worker never stores a field that is not in this list (nothing personal by accident).

export const FORMAT_VERSION = 1;
export const MAX_PSO_LINES = 800;
export const MAX_PSO_LINE_BYTES = 600;
export const MAX_D3D12_LINE_BYTES = 2400; // 236 state words of up to 8 digits, 7 hashes
export const MAX_ADDRS = 100_000;
export const MAX_EDGES = 20_000;
export const MAX_DECOMPRESSED = 1 << 20; // per compressed stream
export const MAX_IMAGE_SIZE = 1 << 28;   // 256 MB of PE image: plenty for a 32-bit exe

// Must match macky-core/include/macky (pipeline_key.hpp and render_core.hpp).
const PSO_VERSION = "P2";
const PSO_MAX_ATTRS = 20;
const GPU_MAX_STREAMS = 16;
const GPU_MAX_RENDER_TARGETS = 4;

const SHA_RE = /^[0-9a-f]{64}$/;
const INSTALL_RE = /^[0-9a-f]{32}$/;
const GAME_RE = /^[a-z0-9][a-z0-9._-]{0,63}$/;
const VERSION_RE = /^[A-Za-z0-9._+-]{1,32}$/;
const HEX_RE = /^[0-9a-f]{1,16}$/;
const EDGE_RE = /^(br|call|icall|ijmp|ret) ([0-9a-f]{1,8}) ([0-9a-f]{1,8})$/;
const B64_RE = /^[A-Za-z0-9+/]*={0,2}$/;

export class Invalid extends Error {}

export interface Upload {
  v: number;
  game_id: string;
  exe_sha256: string;
  app_version: string;
  install_id: string;
  pso: string[];
  cov?: { image_size: number; addrs: string; edges: string };
}

function fnv1a(s: string): number {
  let h = 2166136261;
  for (let i = 0; i < s.length; i++) h = Math.imul(h ^ s.charCodeAt(i), 16777619) >>> 0;
  return h >>> 0;
}

function hex(s: string, maxBits: 32 | 64): bigint {
  if (!HEX_RE.test(s)) throw new Invalid("hex invalido");
  const v = BigInt("0x" + s);
  if (maxBits === 32 && v > 0xffffffffn) throw new Invalid("hex fuera de rango");
  return v;
}

function list(s: string, n: number): bigint[] {
  if (n === 0) {
    if (s !== "-") throw new Invalid("lista vacia mal formada");
    return [];
  }
  const parts = s.split(",");
  if (parts.length !== n) throw new Invalid("largo de lista");
  return parts.map((p) => hex(p, 32));
}

// Same validation as macky::ParsePipelineKey (pipeline_key.hpp): version, 20 fields, ranges and
// the 32-bit FNV-1a of everything before the last tab.
export function validatePsoLine(line: string): void {
  if (line.length > MAX_PSO_LINE_BYTES || /[^\x20-\x7e\t]/.test(line)) throw new Invalid("linea P2 con caracteres no validos");
  const lastTab = line.lastIndexOf("\t");
  if (lastTab < 0) throw new Invalid("linea P2 sin checksum");
  const check = hex(line.slice(lastTab + 1), 32);
  if (BigInt(fnv1a(line.slice(0, lastTab))) !== check) throw new Invalid("checksum P2 incorrecto");
  const f = line.slice(0, lastTab).split("\t");
  if (f.length !== 20 || f[0] !== PSO_VERSION) throw new Invalid("formato P2 incorrecto");
  hex(f[1], 64);
  hex(f[2], 64);
  hex(f[3], 32);
  const attrCount = Number(hex(f[4], 32));
  if (attrCount > PSO_MAX_ATTRS) throw new Invalid("attr_count");
  list(f[5], attrCount);
  list(f[6], attrCount);
  const streamMask = hex(f[7], 32);
  list(f[8], GPU_MAX_STREAMS);
  for (const i of [9, 10, 11, 12]) hex(f[i], 32);
  list(f[13], GPU_MAX_RENDER_TARGETS);
  hex(f[14], 32);
  const samples = hex(f[15], 32);
  hex(f[16], 32);
  const flat = hex(f[17], 32);
  hex(f[18], 32);
  list(f[19], GPU_MAX_STREAMS);
  if (flat > 1n || samples === 0n || samples > 8n || streamMask >> BigInt(GPU_MAX_STREAMS) !== 0n) throw new Invalid("campos fuera de rango");
}

// ---- D1: Direct3D 12 lines (macky-core/include/macky/d3d12/d3d12_pso_key.hpp) ----
const D3D12_ELEMENTS = 16;
const ANY = 0xffffffff; // bit masks, signed numbers and floats
const times = (n: number, v: number[]): number[] => Array.from({ length: n }, () => v).flat();
// The largest value of each state word, in the order of D3D12PsoState (StateLimits in d3d12_pso_key.cpp).
const D3D12_LIMITS = [
  1, 4, 8, // compute, topology type, render targets
  ...times(9, [0xff]), // formats of the targets and of the depth buffer
  32, ANY, ANY, 1, 1, // samples, quality, mask, flags
  ...times(8, [1, 0xff, 0xff, 5, 0xff, 0xff, 5, 0xf, 1, 15]), // blend of each target
  3, 3, 1, ANY, ANY, ANY, 1, 1, 1, 16, 1, // rasterizer
  1, 1, 8, 1, 0xff, 0xff, // depth, stencil
  ...times(8, [8]), // stencil operations and functions
  2, D3D12_ELEMENTS, // strip cut, input elements
  ...times(D3D12_ELEMENTS, [ANY, 0xff, 0xff, 31, 0xffff, 1, 0xffff]),
];
const TARGETS = 2, FORMATS = 3, INDEPENDENT_BLEND = 16, BLEND = 17, BLEND_WORDS = 10, DEPTH = 108, STENCIL = 111, ELEMENT_COUNT = 123, ELEMENTS = 124, ELEMENT_WORDS = 7;
const CANONICAL_HEX_RE = /^(0|[1-9a-f][0-9a-f]{0,15})$/;

// 64-bit FNV-1a in 16-bit limbs: BigInt would take most of the free plan's CPU time on a full upload.
function fnv64(s: string): string {
  let a = 0x2325, b = 0x8422, c = 0x9ce4, d = 0xcbf2; // low to high
  for (let i = 0; i < s.length; i++) {
    a ^= s.charCodeAt(i);
    // times 0x100000001b3 = 2^40 + 0x1b3
    const p = a * 0x1b3, q = b * 0x1b3 + (p >>> 16), r = c * 0x1b3 + ((a << 8) & 0xffff) + (q >>> 16);
    const t = d * 0x1b3 + ((b << 8) & 0xffff) + (a >>> 8) + (r >>> 16);
    a = p & 0xffff; b = q & 0xffff; c = r & 0xffff; d = t & 0xffff;
  }
  return ((BigInt(d) << 48n) | (BigInt(c) << 32n) | (BigInt(b) << 16n) | BigInt(a)).toString(16);
}

function canonical(s: string): string {
  if (!CANONICAL_HEX_RE.test(s)) throw new Invalid("hex D1 invalido");
  return s;
}

// Same validation as macky::d3d12::ParseShareablePsoLine: the exact text FormatPsoKey writes for a normalized key, with every
// field in range.
export function validateD3D12Line(line: string): void {
  if (line.length > MAX_D3D12_LINE_BYTES || /[^\x20-\x7e\t]/.test(line)) throw new Invalid("linea D1 con caracteres no validos");
  const at = line.lastIndexOf("\t") + 1;
  if (at === 0 || fnv64(line.slice(0, at)) !== line.slice(at)) throw new Invalid("checksum D1 incorrecto");
  const f = line.slice(0, at - 1).split("\t");
  if (f.length !== 5 || f[0] !== "D1" || (f[1] !== "g" && f[1] !== "c")) throw new Invalid("formato D1 incorrecto");
  const shaders = f[2].split(",").map(canonical);
  canonical(f[3]);
  if (shaders.length !== 5 || shaders[0] === "0") throw new Invalid("shaders D1");
  const words = f[4] === "-" ? [] : f[4].split(".");
  if (words.length > D3D12_LIMITS.length || words[words.length - 1] === "0") throw new Invalid("estado D1");
  const w = new Array<number>(D3D12_LIMITS.length).fill(0);
  words.forEach((s, i) => {
    w[i] = parseInt(canonical(s), 16);
    if (w[i] > D3D12_LIMITS[i]) throw new Invalid("campos D1 fuera de rango");
  });
  const zero = (from: number, n: number): boolean => w.slice(from, from + n).every((v) => v === 0);
  let normal: boolean;
  if (f[1] === "c") {
    normal = f[4] === "1" && shaders.slice(1).every((s) => s === "0");
  } else {
    // NormalizePsoState: what no pipeline reads is zero, and every target blends as the first one.
    normal = w[0] === 0 && w[INDEPENDENT_BLEND] === 0 && (w[DEPTH] === 1 || zero(DEPTH + 1, 2)) && (w[STENCIL] === 1 || zero(STENCIL + 1, 10));
    for (let i = 0; i < 8; i++) {
      const b = BLEND + i * BLEND_WORDS;
      if (i >= w[TARGETS]) normal &&= zero(b, BLEND_WORDS) && w[FORMATS + i] === 0;
      else normal &&= (w[b] === 1 || zero(b + 1, 6)) && (w[b + 8] === 1 || w[b + 9] === 0) && w.slice(b, b + BLEND_WORDS).every((v, j) => v === w[BLEND + j]);
    }
    for (let i = 0; i < D3D12_ELEMENTS; i++) {
      const e = ELEMENTS + i * ELEMENT_WORDS;
      normal &&= i >= w[ELEMENT_COUNT] ? zero(e, ELEMENT_WORDS) : w[e + 5] === 1 || w[e + 6] === 0;
    }
  }
  if (!normal) throw new Invalid("estado D1 sin normalizar");
}

function exactKeys(o: Record<string, unknown>, allowed: string[], required: string[]): void {
  for (const k of Object.keys(o)) if (!allowed.includes(k)) throw new Invalid("campo desconocido: " + k.slice(0, 32));
  for (const k of required) if (!(k in o)) throw new Invalid("falta " + k);
}

function isObj(x: unknown): x is Record<string, unknown> {
  return typeof x === "object" && x !== null && !Array.isArray(x);
}

export function validateShape(raw: unknown): Upload {
  if (!isObj(raw)) throw new Invalid("el cuerpo debe ser un objeto JSON");
  exactKeys(raw, ["v", "game_id", "exe_sha256", "app_version", "install_id", "pso", "cov"], ["v", "game_id", "exe_sha256", "app_version", "install_id"]);
  if (raw.v !== FORMAT_VERSION) throw new Invalid("version de formato no soportada");
  if (typeof raw.game_id !== "string" || !GAME_RE.test(raw.game_id)) throw new Invalid("game_id invalido");
  if (typeof raw.exe_sha256 !== "string" || !SHA_RE.test(raw.exe_sha256)) throw new Invalid("exe_sha256 invalido");
  if (typeof raw.app_version !== "string" || !VERSION_RE.test(raw.app_version)) throw new Invalid("app_version invalida");
  if (typeof raw.install_id !== "string" || !INSTALL_RE.test(raw.install_id)) throw new Invalid("install_id invalido");
  let pso: string[] = [];
  if ("pso" in raw) {
    if (!Array.isArray(raw.pso) || raw.pso.length > MAX_PSO_LINES) throw new Invalid("pso invalido");
    const seen = new Set<string>();
    for (const l of raw.pso) {
      if (typeof l !== "string") throw new Invalid("linea de pipeline no es texto");
      if (l.startsWith("D1\t")) validateD3D12Line(l);
      else validatePsoLine(l);
      seen.add(l);
    }
    pso = [...seen];
  }
  let cov: Upload["cov"];
  if ("cov" in raw) {
    const c = raw.cov;
    if (!isObj(c)) throw new Invalid("cov invalido");
    exactKeys(c, ["image_size", "addrs", "edges"], ["image_size", "addrs", "edges"]);
    if (!Number.isInteger(c.image_size) || (c.image_size as number) <= 0 || (c.image_size as number) > MAX_IMAGE_SIZE || (c.image_size as number) % 8 !== 0)
      throw new Invalid("image_size invalido");
    for (const k of ["addrs", "edges"] as const) {
      if (typeof c[k] !== "string" || !B64_RE.test(c[k] as string) || (c[k] as string).length % 4 !== 0) throw new Invalid(k + " no es base64");
    }
    cov = { image_size: c.image_size as number, addrs: c.addrs as string, edges: c.edges as string };
  }
  if (pso.length === 0 && (!cov || (cov.addrs === "" && cov.edges === ""))) throw new Invalid("el envio no trae datos");
  return { v: FORMAT_VERSION, game_id: raw.game_id, exe_sha256: raw.exe_sha256, app_version: raw.app_version, install_id: raw.install_id, pso, cov };
}

export function base64ToBytes(b64: string): Uint8Array {
  const bin = atob(b64);
  const out = new Uint8Array(bin.length);
  for (let i = 0; i < bin.length; i++) out[i] = bin.charCodeAt(i);
  return out;
}

export async function gunzipLimited(bytes: Uint8Array, limit: number): Promise<Uint8Array> {
  if (bytes.length === 0) return new Uint8Array(0);
  const ds = new Blob([bytes]).stream().pipeThrough(new DecompressionStream("gzip"));
  const reader = ds.getReader();
  const chunks: Uint8Array[] = [];
  let total = 0;
  try {
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      total += value.length;
      if (total > limit) {
        await reader.cancel();
        throw new Invalid("descompresion excede el limite");
      }
      chunks.push(value);
    }
  } catch (e) {
    if (e instanceof Invalid) throw e;
    throw new Invalid("gzip invalido");
  }
  const out = new Uint8Array(total);
  let o = 0;
  for (const c of chunks) { out.set(c, o); o += c.length; }
  return out;
}

// Addresses: sorted offsets (bitmap bit), as LEB128 varint deltas. The first one
// is the offset; the rest are >= 1 (strictly increasing).
export function decodeAddrs(raw: Uint8Array, imageSize: number): number[] {
  const out: number[] = [];
  let pos = 0;
  let cur = 0;
  while (pos < raw.length) {
    let v = 0, shift = 0, b = 0;
    do {
      if (pos >= raw.length || shift > 28) throw new Invalid("varint truncado");
      b = raw[pos++];
      v += (b & 0x7f) * 2 ** shift;
      shift += 7;
    } while (b & 0x80);
    if (out.length > 0 && v < 1) throw new Invalid("direcciones repetidas");
    cur += v;
    if (cur >= imageSize) throw new Invalid("direccion fuera de la imagen");
    out.push(cur);
    if (out.length > MAX_ADDRS) throw new Invalid("demasiadas direcciones");
  }
  return out;
}

export function decodeEdges(raw: Uint8Array): string[] {
  if (raw.length === 0) return [];
  let text: string;
  try {
    text = new TextDecoder("utf-8", { fatal: true, ignoreBOM: false }).decode(raw);
  } catch {
    throw new Invalid("aristas no son texto");
  }
  const lines = text.endsWith("\n") ? text.slice(0, -1).split("\n") : text.split("\n");
  if (lines.length > MAX_EDGES) throw new Invalid("demasiadas aristas");
  for (const l of lines) if (!EDGE_RE.test(l)) throw new Invalid("arista invalida");
  return lines;
}

export async function validateCoverage(cov: NonNullable<Upload["cov"]>): Promise<void> {
  const addrs = decodeAddrs(await gunzipLimited(base64ToBytes(cov.addrs), MAX_DECOMPRESSED), cov.image_size);
  const edges = decodeEdges(await gunzipLimited(base64ToBytes(cov.edges), MAX_DECOMPRESSED));
  if (addrs.length === 0 && edges.length === 0) throw new Invalid("cobertura vacia");
}
