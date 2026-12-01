import { env } from "cloudflare:workers";
import { beforeEach, describe, expect, it } from "vitest";
import worker, { Env } from "../src/index";
import { validatePsoLine } from "../src/validate";

const SHA_A = "a".repeat(64);
const SHA_B = "b".repeat(64);
const GAMES = JSON.stringify({ "juego-a": [SHA_A], "juego-b": [SHA_B] });
// Linea real de una lista de pipelines (macky-core, pso_user.tsv): su checksum fija la compatibilidad con C++.
const P2 = "P2\tfc97a04157907979\t0\t80000000\t3\t200,501,202\tc,0,4\t1\t14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0\t0\t0\t0\tf\t50,0,0,0\t104\t1\t0\t0\t0\t0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0\t87b162fd";

function fnv(s: string): string {
  let h = 2166136261;
  for (let i = 0; i < s.length; i++) h = Math.imul(h ^ s.charCodeAt(i), 16777619) >>> 0;
  return h.toString(16);
}
// Una linea P2 valida distinta por semilla (cambia el hash del vertex shader y recalcula el checksum).
function line(seed: number): string {
  const f = P2.split("\t");
  f[1] = (0x1000 + seed).toString(16);
  const body = f.slice(0, 20).join("\t");
  return body + "\t" + fnv(body);
}

async function gz(bytes: Uint8Array | string): Promise<string> {
  const data = typeof bytes === "string" ? new TextEncoder().encode(bytes) : bytes;
  const cs = new Blob([data]).stream().pipeThrough(new CompressionStream("gzip"));
  const out = new Uint8Array(await new Response(cs).arrayBuffer());
  let s = "";
  for (const b of out) s += String.fromCharCode(b);
  return btoa(s);
}
function varints(offsets: number[]): Uint8Array {
  const out: number[] = [];
  let prev = 0;
  for (const o of offsets) {
    let d = o - prev;
    prev = o;
    do { out.push((d & 0x7f) | (d > 0x7f ? 0x80 : 0)); d = Math.floor(d / 128); } while (d > 0);
  }
  return new Uint8Array(out);
}

const INSTALL = "0123456789abcdef0123456789abcdef";
function body(extra: Record<string, unknown> = {}): Record<string, unknown> {
  return { v: 1, game_id: "juego-a", exe_sha256: SHA_A, app_version: "1.0.0", install_id: INSTALL, pso: [line(1)], ...extra };
}
function post(b: unknown, headers: Record<string, string> = {}): Request {
  return new Request("https://t.example/v1/upload", { method: "POST", body: typeof b === "string" ? b : JSON.stringify(b), headers: { "cf-connecting-ip": "203.0.113.7", ...headers } });
}
function call(req: Request, over: Partial<Env> = {}): Promise<Response> {
  return worker.fetch(req, { ...(env as unknown as Env), GAMES, RL_IP: undefined, RL_INSTALL: undefined, ...over });
}
async function listKeys(): Promise<string[]> {
  return (await env.BUCKET.list()).objects.map((o) => o.key).filter((k) => !k.startsWith("_control/"));
}

beforeEach(async () => {
  const l = await env.BUCKET.list();
  for (const o of l.objects) await env.BUCKET.delete(o.key);
});

describe("pipelines P2", () => {
  it("la linea real y las generadas validan (mismo checksum que C++)", () => {
    validatePsoLine(P2);
    validatePsoLine(line(7));
  });
  it("rechaza checksum malo, version, rangos y basura", () => {
    expect(() => validatePsoLine(P2.replace("87b162fd", "87b162fe"))).toThrow();
    const f = P2.split("\t"); f[0] = "P1";
    const b = f.slice(0, 20).join("\t");
    expect(() => validatePsoLine(b + "\t" + fnv(b))).toThrow();
    const g = P2.split("\t"); g[15] = "0"; // sample_count 0
    const c = g.slice(0, 20).join("\t");
    expect(() => validatePsoLine(c + "\t" + fnv(c))).toThrow();
    expect(() => validatePsoLine("hola")).toThrow();
    expect(() => validatePsoLine(P2 + "é")).toThrow();
  });
});

describe("GET /v1/seed", () => {
  const base = `https://t.example/v1/seed/juego-a/${SHA_A}/`;
  it("sirve lo publicado en seeds/ y solo la lista blanca de archivos", async () => {
    await env.BUCKET.put(`seeds/juego-a/${SHA_A}/version.json`, '{"format":1}');
    await env.BUCKET.put(`seeds/juego-a/${SHA_A}/secreto.txt`, "x");
    const r = await call(new Request(base + "version.json"));
    expect(r.status).toBe(200);
    expect(await r.text()).toBe('{"format":1}');
    expect(r.headers.get("content-type")).toBe("application/json");
    expect((await call(new Request(base + "pso_manifest.tsv"))).status).toBe(404); // no publicado
    expect((await call(new Request(base + "secreto.txt"))).status).toBe(404);       // fuera de la lista blanca
    expect((await call(new Request(`https://t.example/v1/seed/otro/${SHA_A}/version.json`))).status).toBe(404);
    expect((await call(new Request(`https://t.example/v1/seed/juego-a/${SHA_B}/version.json`))).status).toBe(404);
    expect((await call(new Request(base + "../version.json"))).status).toBe(404);
    expect((await call(new Request(base + "version.json", { method: "POST" }))).status).toBe(405);
  });
  it("los objetos de seeds/ cuentan en el tope total pero el control no", async () => {
    await env.BUCKET.put(`seeds/juego-a/${SHA_A}/version.json`, "x".repeat(100));
    const r = await call(post(body()), { MAX_TOTAL_BYTES: "50" });
    expect(r.status).toBe(507);
  });
});

describe("POST /v1/upload", () => {
  it("health", async () => {
    const r = await call(new Request("https://t.example/v1/health"));
    expect(r.status).toBe(200);
    expect(((await r.json()) as { ok: boolean }).ok).toBe(true);
  });

  it("guarda pipelines en R2 con la clave game/sha/fecha/install-hash y dedupe por contenido", async () => {
    const r = await call(post(body()));
    expect(r.status).toBe(200);
    expect(((await r.json()) as { status: string }).status).toBe("ok");
    const keys = await listKeys();
    expect(keys).toHaveLength(1);
    expect(keys[0]).toMatch(new RegExp(`^juego-a/${SHA_A}/\\d{4}-\\d{2}-\\d{2}/${INSTALL}-[0-9a-f]{16}\\.json\\.gz$`));
    const obj = await env.BUCKET.get(keys[0]);
    const text = await new Response(new Blob([await obj!.arrayBuffer()]).stream().pipeThrough(new DecompressionStream("gzip"))).text();
    const saved = JSON.parse(text);
    expect(saved.pso).toEqual([line(1)]);
    expect(Object.keys(saved).sort()).toEqual(["app_version", "exe_sha256", "game_id", "install_id", "pso", "received_at", "v"]);
    const again = await call(post(body()));
    expect(((await again.json()) as { status: string }).status).toBe("duplicate");
    expect(await listKeys()).toHaveLength(1);
  });

  it("nunca guarda la IP", async () => {
    await call(post(body(), { "cf-connecting-ip": "198.51.100.99" }));
    const keys = await listKeys();
    const obj = await env.BUCKET.get(keys[0]);
    const text = await new Response(new Blob([await obj!.arrayBuffer()]).stream().pipeThrough(new DecompressionStream("gzip"))).text();
    expect(text).not.toContain("198.51.100.99");
    expect(JSON.stringify(obj!.customMetadata ?? {})).not.toContain("198.51.100.99");
  });

  it("acepta cobertura comprimida y la guarda", async () => {
    const cov = { image_size: 4096, addrs: await gz(varints([0, 5, 6, 100, 4095])), edges: await gz("call 401000 402000\nbr 1 2\n") };
    const r = await call(post(body({ pso: [], cov })));
    expect(r.status).toBe(200);
    expect(await listKeys()).toHaveLength(1);
  });

  it("rechaza cobertura mala", async () => {
    const mk = async (c: Record<string, unknown>) => (await call(post(body({ pso: [], cov: c })))).status;
    expect(await mk({ image_size: 4096, addrs: await gz(varints([4096])), edges: await gz("") })).toBe(400); // fuera de la imagen
    expect(await mk({ image_size: 4096, addrs: await gz(new Uint8Array([5, 0])), edges: await gz("") })).toBe(400); // repetida
    expect(await mk({ image_size: 4096, addrs: await gz(varints([1])), edges: await gz("jmp 1 2\n") })).toBe(400); // arista invalida
    expect(await mk({ image_size: 4095, addrs: await gz(varints([1])), edges: await gz("") })).toBe(400); // no multiplo de 8
    expect(await mk({ image_size: 4096, addrs: "no-es-gzip!", edges: "" })).toBe(400);
    expect(await mk({ image_size: 4096, addrs: btoa("esto no es gzip"), edges: "" })).toBe(400);
    expect(await mk({ image_size: 4096, addrs: await gz(varints([1])), edges: "", extra: 1 })).toBe(400); // campo desconocido
    // bomba de descompresion: 4 MB de ceros comprimen a casi nada
    expect(await mk({ image_size: 1 << 28, addrs: await gz(new Uint8Array(4 << 20).fill(1)), edges: await gz("") })).toBe(400);
    expect(await listKeys()).toHaveLength(0);
  });

  it("rechaza campos desconocidos, datos faltantes y formatos malos", async () => {
    const s = async (b: unknown) => (await call(post(b))).status;
    expect(await s(body({ email: "a@b.c" }))).toBe(400);
    expect(await s(body({ install_id: "XYZ" }))).toBe(400);
    expect(await s(body({ app_version: "1 0" }))).toBe(400);
    expect(await s(body({ v: 2 }))).toBe(400);
    expect(await s(body({ pso: [] }))).toBe(400);
    expect(await s(body({ pso: ["P2\tmal"] }))).toBe(400);
    expect(await s(body({ pso: [P2.replace("87b162fd", "00000000")] }))).toBe(400);
    expect(await s("no es json")).toBe(400);
    expect(await s("[1,2]")).toBe(400);
    expect(await listKeys()).toHaveLength(0);
  });

  it("lista permitida multi-juego: game_id y exe deben coincidir", async () => {
    expect((await call(post(body({ game_id: "otro" })))).status).toBe(403);
    expect((await call(post(body({ exe_sha256: SHA_B })))).status).toBe(403); // exe de juego-b bajo juego-a
    expect((await call(post(body({ game_id: "juego-b", exe_sha256: SHA_B })))).status).toBe(200);
    expect((await call(post(body({ game_id: "constructor" })))).status).toBe(403);
    expect((await call(post(body()), { GAMES: "{}" })).status).toBe(403);
    expect((await call(post(body()), { GAMES: "basura" })).status).toBe(403);
  });

  it("tamano maximo por envio", async () => {
    const big = JSON.stringify(body({ app_version: "1" })) + " ".repeat(300 * 1024);
    expect((await call(post(big))).status).toBe(413);
    expect((await call(post(body()), { MAX_UPLOAD_BYTES: "50" })).status).toBe(413);
  });

  it("solo POST en /v1/upload y 404 en lo demas", async () => {
    expect((await call(new Request("https://t.example/v1/upload"))).status).toBe(405);
    expect((await call(new Request("https://t.example/otra"))).status).toBe(404);
    expect((await call(new Request("https://t.example/v1/health", { method: "POST" }))).status).toBe(405);
  });

  it("tope diario por install_id", async () => {
    const over = { DAILY_UPLOADS_PER_INSTALL: "2" };
    expect((await call(post(body({ pso: [line(1)] })), over)).status).toBe(200);
    expect((await call(post(body({ pso: [line(2)] })), over)).status).toBe(200);
    expect((await call(post(body({ pso: [line(3)] })), over)).status).toBe(429);
    // otra instalacion no se ve afectada
    expect((await call(post(body({ install_id: "f".repeat(32), pso: [line(3)] })), over)).status).toBe(200);
  });

  it("tope total de almacenamiento: 507 hasta que se importe y se borre", async () => {
    const over = { MAX_TOTAL_BYTES: "1500" };
    let status = 200, n = 0;
    while (status === 200 && n < 30) status = (await call(post(body({ install_id: n.toString(16).padStart(32, "0"), pso: [line(100 + n)] })), over)).status, n++;
    expect(status).toBe(507);
    expect(n).toBeGreaterThan(1);
    // el importador borra lo importado; el Worker recuenta (pasados 10 min) y vuelve a aceptar
    for (const k of await listKeys()) await env.BUCKET.delete(k);
    await env.BUCKET.put("_control/total.json", JSON.stringify({ bytes: 1500, at: Date.now() - 11 * 60 * 1000 }));
    expect((await call(post(body({ pso: [line(500)] })), over)).status).toBe(200);
  });

  it("rate limit por IP e install_id (binding local de miniflare)", async () => {
    const e = env as unknown as Env;
    expect(e.RL_INSTALL).toBeDefined();
    const over = { RL_IP: e.RL_IP, RL_INSTALL: e.RL_INSTALL, DAILY_UPLOADS_PER_INSTALL: "1000" };
    let limited = 0;
    for (let i = 0; i < 12; i++) {
      const r = await call(post(body({ pso: [line(900 + i)] })), over);
      if (r.status === 429) limited++;
    }
    expect(limited).toBeGreaterThan(0);
  });
});
