// Validacion estricta del cuerpo de /v1/upload. Todo lo que no se reconoce se rechaza:
// el Worker nunca guarda un campo que no este en esta lista (nada personal por accidente).

export const FORMAT_VERSION = 1;
export const MAX_PSO_LINES = 800;
export const MAX_PSO_LINE_BYTES = 600;
export const MAX_ADDRS = 100_000;
export const MAX_EDGES = 20_000;
export const MAX_DECOMPRESSED = 1 << 20; // por cada flujo comprimido
export const MAX_IMAGE_SIZE = 1 << 28;   // 256 MB de imagen PE: de sobra para un exe de 32 bits

// Debe coincidir con macky-core/include/macky (pipeline_key.hpp y render_core.hpp).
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

// Misma validacion que macky::ParsePipelineKey (pipeline_key.hpp): version, 20 campos, rangos y
// el FNV-1a de 32 bits de todo lo anterior al ultimo tabulador.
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
      if (typeof l !== "string") throw new Invalid("linea P2 no es texto");
      validatePsoLine(l);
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

// Direcciones: offsets (bit del bitmap) ordenados, como diferencias en varint LEB128. La primera
// es el offset; las demas son >= 1 (estrictamente crecientes).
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
