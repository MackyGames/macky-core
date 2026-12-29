import { env } from "cloudflare:workers";
import { beforeEach, describe, expect, it } from "vitest";
import worker, { Env } from "../src/index";
import { validateD3D12Line, validatePsoLine } from "../src/validate";

const SHA_A = "a".repeat(64);
const SHA_B = "b".repeat(64);
const GAMES = JSON.stringify({ "juego-a": [SHA_A], "juego-b": [SHA_B] });
// Real line of a pipeline list (macky-core, pso_user.tsv): its checksum pins compatibility with C++.
const P2 = "P2\tfc97a04157907979\t0\t80000000\t3\t200,501,202\tc,0,4\t1\t14,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0\t0\t0\t0\tf\t50,0,0,0\t104\t1\t0\t0\t0\t0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0\t87b162fd";

// Real lines of Age of Mythology: Retold (pso_user_d3d12.tsv): tests/test_shared_cache.cpp validates the same two.
const D1_GRAPHICS = "D1\tg\t3e7351d949fb8d9c,1573ea3e96afa102,84d056afb804df0f,d8887d47ea804fea,0\tc806c0987d674584\t0.4.0.0.0.0.0.0.0.0.0.37.1.0.ffffffff.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.3.3.0.fffffffa.0.c0000000.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.6.7808e88a.0.6.0.0.0.0.3c329992.0.6.0.c.0.0.e7c308f8.0.1c.0.18.0.0.e7c308f8.1.1c.0.1c.0.0.bc45413.0.10.0.20.0.0.bc45413.1.10.0.28\tba9d311443e56486";
const D1_COMPUTE = "D1\tc\t7f095635092c44f3,0,0,0,0\tc806c0987d674584\t1\te81ed61894bf2fd7";
function d1(body: string): string {
  let h = 0xcbf29ce484222325n;
  for (const c of body + "\t") h = ((h ^ BigInt(c.charCodeAt(0))) * 0x100000001b3n) & 0xffffffffffffffffn;
  return body + "\t" + h.toString(16);
}
// D1_GRAPHICS with other state words, and its checksum right.
function d1With(words: Record<number, string>): string {
  const f = D1_GRAPHICS.split("\t");
  const w = f[4].split(".");
  for (const [i, v] of Object.entries(words)) w[Number(i)] = v;
  return d1([...f.slice(0, 4), w.join(".")].join("\t"));
}

function fnv(s: string): string {
  let h = 2166136261;
  for (let i = 0; i < s.length; i++) h = Math.imul(h ^ s.charCodeAt(i), 16777619) >>> 0;
  return h.toString(16);
}
// A different valid P2 line per seed (changes the vertex shader hash and recomputes the checksum).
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
  it("the real line and the generated ones validate (same checksum as C++)", () => {
    validatePsoLine(P2);
    validatePsoLine(line(7));
  });
  it("rejects bad checksum, version, ranges and garbage", () => {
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

describe("pipelines D1 (Direct3D 12)", () => {
  it("real lines validate (same text and checksum as C++)", () => {
    validateD3D12Line(D1_GRAPHICS);
    validateD3D12Line(D1_COMPUTE);
    validateD3D12Line(d1With({}));
    validateD3D12Line(d1With({ 100: "5" })); // depth bias: any number
  });
  it("rejects checksum, ranges, what is not normalized and any other text", () => {
    const bad = (l: string) => expect(() => validateD3D12Line(l), l.slice(0, 80)).toThrow();
    bad(D1_GRAPHICS.slice(0, -1) + "0");
    bad(D1_GRAPHICS.replace("D1", "D2"));
    bad(d1With({ 1: "9" }));      // topology type
    bad(d1With({ 2: "9" }));      // nine render targets
    bad(d1With({ 97: "4" }));     // fill mode
    bad(d1With({ 99: "2" }));     // a flag
    bad(d1With({ 123: "11" }));   // seventeen input elements
    bad(d1With({ 1: "04" }));     // leading zero
    bad(d1With({ 1: "A" }));      // upper case
    bad(d1With({ 1: "hola" }));
    bad(d1With({ 109: "1" }));    // depth write with depth off
    bad(d1With({ 112: "ff" }));   // stencil mask with stencil off
    bad(d1With({ 18: "5" }));     // blend of a target that does not exist
    bad(d1With({ 165: "7" }));    // more than what the count says
    bad(d1(D1_COMPUTE.split("\t").slice(0, 4).join("\t") + "\t1.4"));   // compute with graphics state
    bad(d1(D1_COMPUTE.split("\t").slice(0, 5).join("\t").replace(",0,", ",7,")));
    bad(d1("D1\tg\t1,2,0,0\t0\t0.3"));       // four shaders
    bad(d1("D1\tg\t0,2,0,0,0\t0\t0.3"));     // no first shader
    bad(d1("D1\tg\t1,2,0,0,0\t0\t0.3\t/Users/x"));
    bad("D1\tmal");
  });
});

describe("GET /v1/seed", () => {
  const base = `https://t.example/v1/seed/juego-a/${SHA_A}/`;
  it("serves what is published under seeds/ and only the allow-listed files", async () => {
    await env.BUCKET.put(`seeds/juego-a/${SHA_A}/version.json`, '{"format":1}');
    await env.BUCKET.put(`seeds/juego-a/${SHA_A}/secreto.txt`, "x");
    const r = await call(new Request(base + "version.json"));
    expect(r.status).toBe(200);
    expect(await r.text()).toBe('{"format":1}');
    expect(r.headers.get("content-type")).toBe("application/json");
    expect((await call(new Request(base + "pso_manifest.tsv"))).status).toBe(404); // not published
    expect((await call(new Request(base + "secreto.txt"))).status).toBe(404);       // outside the allow list
    expect((await call(new Request(`https://t.example/v1/seed/otro/${SHA_A}/version.json`))).status).toBe(404);
    expect((await call(new Request(`https://t.example/v1/seed/juego-a/${SHA_B}/version.json`))).status).toBe(404);
    expect((await call(new Request(base + "../version.json"))).status).toBe(404);
    expect((await call(new Request(base + "version.json", { method: "POST" }))).status).toBe(405);
  });
  it("seeds/ objects count toward the total cap but the control file does not", async () => {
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

  it("stores pipelines in R2 under game/sha/date/install-hash and dedupes by content", async () => {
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

  it("stores D1 lines, and one bad line rejects the upload", async () => {
    expect((await call(post(body({ pso: [D1_GRAPHICS, D1_COMPUTE] })))).status).toBe(200);
    expect(await listKeys()).toHaveLength(1);
    expect((await call(post(body({ pso: [D1_COMPUTE, d1With({ 1: "9" })] })))).status).toBe(400);
    expect((await call(post(body({ pso: ["D9\tg\t1"] })))).status).toBe(400);
    expect(await listKeys()).toHaveLength(1);
  });

  it("never stores the IP", async () => {
    await call(post(body(), { "cf-connecting-ip": "198.51.100.99" }));
    const keys = await listKeys();
    const obj = await env.BUCKET.get(keys[0]);
    const text = await new Response(new Blob([await obj!.arrayBuffer()]).stream().pipeThrough(new DecompressionStream("gzip"))).text();
    expect(text).not.toContain("198.51.100.99");
    expect(JSON.stringify(obj!.customMetadata ?? {})).not.toContain("198.51.100.99");
  });

  it("accepts compressed coverage and stores it", async () => {
    const cov = { image_size: 4096, addrs: await gz(varints([0, 5, 6, 100, 4095])), edges: await gz("call 401000 402000\nbr 1 2\n") };
    const r = await call(post(body({ pso: [], cov })));
    expect(r.status).toBe(200);
    expect(await listKeys()).toHaveLength(1);
  });

  it("rejects bad coverage", async () => {
    const mk = async (c: Record<string, unknown>) => (await call(post(body({ pso: [], cov: c })))).status;
    expect(await mk({ image_size: 4096, addrs: await gz(varints([4096])), edges: await gz("") })).toBe(400); // outside the image
    expect(await mk({ image_size: 4096, addrs: await gz(new Uint8Array([5, 0])), edges: await gz("") })).toBe(400); // repeated
    expect(await mk({ image_size: 4096, addrs: await gz(varints([1])), edges: await gz("jmp 1 2\n") })).toBe(400); // invalid edge
    expect(await mk({ image_size: 4095, addrs: await gz(varints([1])), edges: await gz("") })).toBe(400); // not a multiple of 8
    expect(await mk({ image_size: 4096, addrs: "no-es-gzip!", edges: "" })).toBe(400);
    expect(await mk({ image_size: 4096, addrs: btoa("esto no es gzip"), edges: "" })).toBe(400);
    expect(await mk({ image_size: 4096, addrs: await gz(varints([1])), edges: "", extra: 1 })).toBe(400); // unknown field
    // decompression bomb: 4 MB of zeros compress to almost nothing
    expect(await mk({ image_size: 1 << 28, addrs: await gz(new Uint8Array(4 << 20).fill(1)), edges: await gz("") })).toBe(400);
    expect(await listKeys()).toHaveLength(0);
  });

  it("rejects unknown fields, missing data and bad formats", async () => {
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

  it("multi-game allow list: game_id and exe must match", async () => {
    expect((await call(post(body({ game_id: "otro" })))).status).toBe(403);
    expect((await call(post(body({ exe_sha256: SHA_B })))).status).toBe(403); // game-b exe under game-a
    expect((await call(post(body({ game_id: "juego-b", exe_sha256: SHA_B })))).status).toBe(200);
    expect((await call(post(body({ game_id: "constructor" })))).status).toBe(403);
    expect((await call(post(body()), { GAMES: "{}" })).status).toBe(403);
    expect((await call(post(body()), { GAMES: "basura" })).status).toBe(403);
  });

  it("max size per upload", async () => {
    const big = JSON.stringify(body({ app_version: "1" })) + " ".repeat(300 * 1024);
    expect((await call(post(big))).status).toBe(413);
    expect((await call(post(body()), { MAX_UPLOAD_BYTES: "50" })).status).toBe(413);
  });

  it("only POST on /v1/upload and 404 elsewhere", async () => {
    expect((await call(new Request("https://t.example/v1/upload"))).status).toBe(405);
    expect((await call(new Request("https://t.example/otra"))).status).toBe(404);
    expect((await call(new Request("https://t.example/v1/health", { method: "POST" }))).status).toBe(405);
  });

  it("daily cap per install_id", async () => {
    const over = { DAILY_UPLOADS_PER_INSTALL: "2" };
    expect((await call(post(body({ pso: [line(1)] })), over)).status).toBe(200);
    expect((await call(post(body({ pso: [line(2)] })), over)).status).toBe(200);
    expect((await call(post(body({ pso: [line(3)] })), over)).status).toBe(429);
    // another install is not affected
    expect((await call(post(body({ install_id: "f".repeat(32), pso: [line(3)] })), over)).status).toBe(200);
  });

  it("total storage cap: 507 until it is imported and cleared", async () => {
    const over = { MAX_TOTAL_BYTES: "1500" };
    let status = 200, n = 0;
    while (status === 200 && n < 30) status = (await call(post(body({ install_id: n.toString(16).padStart(32, "0"), pso: [line(100 + n)] })), over)).status, n++;
    expect(status).toBe(507);
    expect(n).toBeGreaterThan(1);
    // the importer deletes what it imported; the Worker recounts (after 10 min) and accepts again
    for (const k of await listKeys()) await env.BUCKET.delete(k);
    await env.BUCKET.put("_control/total.json", JSON.stringify({ bytes: 1500, at: Date.now() - 11 * 60 * 1000 }));
    expect((await call(post(body({ pso: [line(500)] })), over)).status).toBe(200);
  });

  it("rate limit per IP and install_id (local miniflare binding)", async () => {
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
