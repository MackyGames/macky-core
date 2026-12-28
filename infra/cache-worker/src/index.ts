// MackyGames' multi-game shared-cache Worker (opt-in).
// POST /v1/upload takes a small delta (new P2 or D1 pipelines and new coverage), validates it
// strictly and stores it in R2. GET /v1/health. Neither the IP nor any personal data is stored.
// The error texts of the responses are part of the API and stay as they are.
import { Invalid, Upload, validateCoverage, validateShape } from "./validate";

export interface Env {
  BUCKET: R2Bucket;
  RL_IP?: RateLimit;       // Rate Limiting binding (every plan); skipped when missing
  RL_INSTALL?: RateLimit;
  GAMES: string;           // JSON {"<game_id>": ["<exe_sha256>", ...]}
  MAX_UPLOAD_BYTES?: string;
  DAILY_UPLOADS_PER_INSTALL?: string;
  MAX_TOTAL_BYTES?: string;
}

const CONTROL_KEY = "_control/total.json";
const RECOUNT_AFTER_MS = 10 * 60 * 1000;

function json(status: number, body: Record<string, unknown>, extra: Record<string, string> = {}): Response {
  return new Response(JSON.stringify(body), { status, headers: { "content-type": "application/json", "cache-control": "no-store", ...extra } });
}

function num(v: string | undefined, def: number): number {
  const n = v === undefined ? NaN : Number(v);
  return Number.isFinite(n) && n > 0 ? n : def;
}

function allowedGames(env: Env): Record<string, string[]> {
  try {
    const g = JSON.parse(env.GAMES);
    return typeof g === "object" && g !== null ? g : {};
  } catch {
    return {};
  }
}

async function sha256Hex(data: Uint8Array | string): Promise<string> {
  const bytes = typeof data === "string" ? new TextEncoder().encode(data) : data;
  const d = new Uint8Array(await crypto.subtle.digest("SHA-256", bytes as BufferSource));
  return [...d].map((b) => b.toString(16).padStart(2, "0")).join("");
}

async function gzip(text: string): Promise<Uint8Array> {
  const cs = new Blob([text]).stream().pipeThrough(new CompressionStream("gzip"));
  return new Uint8Array(await new Response(cs).arrayBuffer());
}

// Stored bytes (without _control/): recounted with a list every 10 min, so what the importer
// deletes from the bucket frees the cap on its own, without anyone touching the counter.
async function totalBytes(env: Env, now: number): Promise<number> {
  const obj = await env.BUCKET.get(CONTROL_KEY);
  if (obj) {
    try {
      const c = (await obj.json()) as { bytes: number; at: number };
      if (Number.isFinite(c.bytes) && now - c.at < RECOUNT_AFTER_MS) return c.bytes;
    } catch { /* recount */ }
  }
  let bytes = 0;
  let cursor: string | undefined;
  for (let page = 0; page < 50; page++) {
    const l = await env.BUCKET.list({ cursor, limit: 1000 });
    for (const o of l.objects) if (!o.key.startsWith("_control/")) bytes += o.size;
    if (!l.truncated) break;
    cursor = l.cursor;
  }
  await env.BUCKET.put(CONTROL_KEY, JSON.stringify({ bytes, at: now }));
  return bytes;
}

async function addBytes(env: Env, now: number, added: number, before: number): Promise<void> {
  await env.BUCKET.put(CONTROL_KEY, JSON.stringify({ bytes: before + added, at: now }));
}

async function handleUpload(request: Request, env: Env): Promise<Response> {
  const maxBytes = num(env.MAX_UPLOAD_BYTES, 256 * 1024);
  const declared = Number(request.headers.get("content-length") ?? "0");
  if (declared > maxBytes) return json(413, { error: "envio demasiado grande" });

  // The IP only lives in memory during this call: it goes to the limit binding and nowhere else.
  const ip = request.headers.get("cf-connecting-ip") ?? "desconocida";
  if (env.RL_IP && !(await env.RL_IP.limit({ key: ip })).success) return json(429, { error: "demasiadas peticiones" }, { "retry-after": "60" });

  const buf = new Uint8Array(await request.arrayBuffer());
  if (buf.length > maxBytes) return json(413, { error: "envio demasiado grande" });

  let up: Upload;
  try {
    let raw: unknown;
    try {
      raw = JSON.parse(new TextDecoder("utf-8", { fatal: true, ignoreBOM: false }).decode(buf));
    } catch {
      throw new Invalid("JSON invalido");
    }
    up = validateShape(raw);
    if (up.cov) await validateCoverage(up.cov);
  } catch (e) {
    if (e instanceof Invalid) return json(400, { error: e.message });
    throw e;
  }

  const games = allowedGames(env);
  if (!Object.prototype.hasOwnProperty.call(games, up.game_id)) return json(403, { error: "juego no permitido" });
  if (!games[up.game_id].includes(up.exe_sha256)) return json(403, { error: "ejecutable no permitido" });

  if (env.RL_INSTALL && !(await env.RL_INSTALL.limit({ key: up.install_id })).success) return json(429, { error: "demasiadas peticiones" }, { "retry-after": "60" });

  const now = Date.now();
  const day = new Date(now).toISOString().slice(0, 10);
  const stored = JSON.stringify({ ...up, received_at: new Date(now).toISOString() });
  const content = JSON.stringify({ ...up }); // without the date: the hash identifies the content
  const hash = (await sha256Hex(content)).slice(0, 16);
  const prefix = `${up.game_id}/${up.exe_sha256}/${day}/${up.install_id}-`;
  const key = `${prefix}${hash}.json.gz`;

  // Dedupe by content: the same install sending the same thing again stores nothing new.
  if (await env.BUCKET.head(key)) return json(200, { status: "duplicate" });

  const daily = num(env.DAILY_UPLOADS_PER_INSTALL, 20);
  const today = await env.BUCKET.list({ prefix, limit: daily });
  if (today.objects.length >= daily) return json(429, { error: "limite diario alcanzado" }, { "retry-after": "86400" });

  const body = await gzip(stored);
  const before = await totalBytes(env, now);
  if (before + body.length > num(env.MAX_TOTAL_BYTES, 1024 * 1024 * 1024)) return json(507, { error: "almacenamiento lleno hasta la proxima importacion" }, { "retry-after": "86400" });

  await env.BUCKET.put(key, body, { httpMetadata: { contentType: "application/json", contentEncoding: "gzip" } });
  await addBytes(env, now, body.length, before);
  return json(200, { status: "ok" });
}

const SEED_FILES = new Set(["version.json", "version.json.sig", "pso_manifest.tsv", "pso_list_d3d12.tsv", "exec.bin.gz", "edges.txt.gz"]);

// GET /v1/seed/<game_id>/<exe_sha256>/<file>: serves the signed seed package the daily task published
// under seeds/ in R2. Public, read only, no data about the caller is kept.
async function handleSeed(request: Request, env: Env, parts: string[]): Promise<Response> {
  if (parts.length !== 3) return json(404, { error: "no existe" });
  const [game, sha, file] = parts;
  const games = allowedGames(env);
  if (!Object.prototype.hasOwnProperty.call(games, game) || !games[game].includes(sha) || !SEED_FILES.has(file)) return json(404, { error: "no existe" });
  const ip = request.headers.get("cf-connecting-ip") ?? "desconocida";
  if (env.RL_IP && !(await env.RL_IP.limit({ key: ip })).success) return json(429, { error: "demasiadas peticiones" }, { "retry-after": "60" });
  const obj = await env.BUCKET.get(`seeds/${game}/${sha}/${file}`);
  if (!obj) return json(404, { error: "sin semilla publicada" });
  const type = file.endsWith(".json") ? "application/json" : file.endsWith(".gz") ? "application/gzip" : "text/plain";
  return new Response(obj.body, { headers: { "content-type": type, "cache-control": "public, max-age=300", "content-length": String(obj.size) } });
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    const url = new URL(request.url);
    if (url.pathname === "/v1/health") {
      if (request.method !== "GET") return json(405, { error: "metodo no permitido" }, { allow: "GET" });
      return json(200, { ok: true, version: 1 });
    }
    if (url.pathname === "/v1/upload") {
      if (request.method !== "POST") return json(405, { error: "metodo no permitido" }, { allow: "POST" });
      return handleUpload(request, env);
    }
    if (url.pathname.startsWith("/v1/seed/")) {
      if (request.method !== "GET") return json(405, { error: "metodo no permitido" }, { allow: "GET" });
      return handleSeed(request, env, url.pathname.slice("/v1/seed/".length).split("/"));
    }
    return json(404, { error: "no existe" });
  },
};
