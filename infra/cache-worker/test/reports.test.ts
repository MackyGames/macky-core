import { env } from "cloudflare:workers";
import { beforeEach, describe, expect, it } from "vitest";
import worker, { Env } from "../src/index";

const GAMES = JSON.stringify({ "game-a": ["a".repeat(64)] });
const ID = "0123456789abcdef0123456789abcdef";
const report = (extra: Record<string, unknown> = {}) => ({
  v: 1, memory_gb: 24, game_id: "game-a", exe_sha256: "a".repeat(64), app_version: "1.0.0", core_version: "163d1ee", report_id: ID, mac_model: "Mac16,1",
  chip: "Apple M4 Pro", macos: "27.4", kind: "crash", where: "play", code: "signal_11", at: "1400abcde", log: "start ~/x\nend\n", ...extra,
});
function send(body: unknown, over: Partial<Env> = {}, method = "POST"): Promise<Response> {
  const init: RequestInit = { method, headers: { "cf-connecting-ip": "203.0.113.7" } };
  if (method === "POST") init.body = typeof body === "string" ? body : JSON.stringify(body);
  return worker.fetch(new Request("https://t.example/v1/report", init), { ...(env as unknown as Env), GAMES, RL_IP: undefined, RL_INSTALL: undefined, ...over });
}
const keys = async () => (await env.BUCKET.list()).objects.map((o) => o.key);

beforeEach(async () => { for (const k of await keys()) await env.BUCKET.delete(k); });

describe("reports", () => {
  it("keeps one under its own prefix, with the day and without the IP", async () => {
    expect((await send(report())).status).toBe(200);
    const [key, ...rest] = await keys();
    expect(rest).toEqual([]);
    expect(key).toMatch(new RegExp(`^reports/game-a/\\d{4}-\\d\\d-\\d\\d/${ID}-[0-9a-f]{16}\\.json\\.gz$`));
    const stored = await new Response((await env.BUCKET.get(key))!.body.pipeThrough(new DecompressionStream("gzip"))).text();
    expect(stored).not.toContain("203.0.113.7");
    const { received, ...same } = JSON.parse(stored);
    expect(same).toEqual(report());
    expect(received).toMatch(/^\d{4}-\d\d-\d\d$/);
    expect(await (await send(report())).json()).toEqual({ status: "duplicate" });
  });
  it("takes a failed step without an exe, a log or an address, and an exe we do not know", async () => {
    expect((await send(report({ kind: "step", where: "copy", code: "write_error", exe_sha256: "", at: "", log: "" }))).status).toBe(200);
    expect((await send(report({ exe_sha256: "b".repeat(64) }))).status).toBe(200);
  });
  it("refuses unknown, missing and malformed fields", async () => {
    const { chip: _, ...missing } = report();
    for (const bad of ["no", "[]", missing, report({ user: "x" }), report({ code: "a b" }), report({ code: "@you" }), report({ mac_model: "<b>" }), report({ kind: "other" }),
      report({ v: 2 }), report({ memory_gb: "24" }), report({ report_id: "1" }), report({ log: "x\n".repeat(202) }), report({ __proto__x: 1 })])
      expect((await send(bad)).status, JSON.stringify(bad)).toBe(400);
    expect(await keys()).toEqual([]);
  });
  it("refuses a log that was not cleaned", async () => {
    for (const log of ["at /Users/maria/x", "from maria@example.com"]) expect((await send(report({ log }))).status).toBe(400);
  });
  it("limits: game, method, size, day and total", async () => {
    expect((await send(report({ game_id: "other" }))).status).toBe(403);
    expect((await send("", {}, "GET")).status).toBe(405);
    expect((await send(report(), { MAX_REPORT_BYTES: "100" })).status).toBe(413);
    expect((await send(report(), { MAX_REPORTS_TOTAL_BYTES: "10" })).status).toBe(507);
    for (let i = 0; i < 4; i++) expect((await send(report({ code: `exit_${i}` }), { DAILY_REPORTS_PER_INSTALL: "3" })).status).toBe(200);
    expect((await keys()).length).toBe(3);
  });
  it("asks for calm when there are too many", async () => {
    const no = { limit: async () => ({ success: false }) } as unknown as RateLimit;
    expect((await send(report(), { RL_IP: no })).status).toBe(429);
    expect((await send(report(), { RL_INSTALL: no })).status).toBe(429);
  });
});
