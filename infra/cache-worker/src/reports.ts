// POST /v1/report: a failure report from a player who turned on "Send failure reports" (macky/reports.hpp).
// Stored under reports/<game_id>/<YYYY-MM-DD>/<report_id>-<hash>.json.gz for 30 days (docs/reports.md). The app already
// cleaned it; a field that is not in the list, or a log that still shows a personal folder or an e-mail, is refused.
import type { Env } from "./index";
import { gzip, json, num, sha256Hex } from "./http";
import { Invalid } from "./validate";

export const REPORT_FIELDS: Record<string, RegExp> = {
  game_id: /^[a-z0-9][a-z0-9._-]{0,63}$/,
  exe_sha256: /^([0-9a-f]{64})?$/, // empty: the copy was not there yet
  app_version: /^[A-Za-z0-9._+-]{1,32}$/,
  core_version: /^[A-Za-z0-9._+-]{1,40}$/,
  report_id: /^[0-9a-f]{32}$/,
  mac_model: /^[A-Za-z0-9,]{1,32}$/,
  chip: /^[A-Za-z0-9 ]{1,40}$/,
  macos: /^[A-Za-z0-9.]{1,16}$/,
  kind: /^(crash|step)$/,
  where: /^[A-Za-z0-9_-]{1,40}$/,
  code: /^[A-Za-z0-9_-]{1,40}$/,
  at: /^[0-9a-f]{0,16}$/,
};
const PERSONAL = /\/Users\/|[A-Za-z0-9._%+-]@[A-Za-z0-9-]+\.[A-Za-z]/;
const MAX_LOG_LINES = 200;

export function validateReport(raw: unknown): Record<string, string | number> {
  if (typeof raw !== "object" || raw === null || Array.isArray(raw)) throw new Invalid("not an object");
  const r = raw as Record<string, unknown>;
  for (const k of Object.keys(r)) if (!Object.hasOwn(REPORT_FIELDS, k) && !["v", "memory_gb", "log"].includes(k)) throw new Invalid("unknown field");
  if (r.v !== 1) throw new Invalid("version");
  for (const [k, re] of Object.entries(REPORT_FIELDS)) if (typeof r[k] !== "string" || !re.test(r[k])) throw new Invalid(k);
  if (!Number.isInteger(r.memory_gb) || (r.memory_gb as number) < 0 || (r.memory_gb as number) > 4096) throw new Invalid("memory_gb");
  if (typeof r.log !== "string" || r.log.split("\n").length > MAX_LOG_LINES + 1) throw new Invalid("log");
  if (PERSONAL.test(r.log)) throw new Invalid("log not clean");
  return r as Record<string, string | number>;
}

// Reports have a cap of their own, well under the bucket's: a flood of them never stops the shared cache.
async function storedBytes(env: Env): Promise<number> {
  let bytes = 0, cursor: string | undefined;
  for (let page = 0; page < 50; page++) {
    const l = await env.BUCKET.list({ prefix: "reports/", cursor, limit: 1000 });
    for (const o of l.objects) bytes += o.size;
    if (!l.truncated) break;
    cursor = l.cursor;
  }
  return bytes;
}

export async function handleReport(request: Request, env: Env, games: Record<string, string[]>): Promise<Response> {
  const max = num(env.MAX_REPORT_BYTES, 128 * 1024);
  if (Number(request.headers.get("content-length") ?? "0") > max) return json(413, { error: "too large" });
  // The IP only lives in memory during this call: it goes to the limit binding and nowhere else.
  const ip = request.headers.get("cf-connecting-ip") ?? "unknown";
  if (env.RL_IP && !(await env.RL_IP.limit({ key: ip })).success) return json(429, { error: "too many requests" }, { "retry-after": "60" });
  const buf = new Uint8Array(await request.arrayBuffer());
  if (buf.length > max) return json(413, { error: "too large" });

  let r: Record<string, string | number>;
  try {
    let raw: unknown;
    try { raw = JSON.parse(new TextDecoder("utf-8", { fatal: true, ignoreBOM: false }).decode(buf)); } catch { throw new Invalid("not JSON"); }
    r = validateReport(raw);
  } catch (e) {
    if (e instanceof Invalid) return json(400, { error: e.message });
    throw e;
  }
  // The exe may be one we do not know: that is worth a report. The game may not.
  if (!Object.hasOwn(games, r.game_id)) return json(403, { error: "game not allowed" });
  if (env.RL_INSTALL && !(await env.RL_INSTALL.limit({ key: `report-${r.report_id}` })).success) return json(429, { error: "too many requests" }, { "retry-after": "60" });

  const day = new Date().toISOString().slice(0, 10);
  const prefix = `reports/${r.game_id}/${day}/${r.report_id}-`;
  const key = `${prefix}${(await sha256Hex(JSON.stringify(r))).slice(0, 16)}.json.gz`;
  if (await env.BUCKET.head(key)) return json(200, { status: "duplicate" });
  const daily = num(env.DAILY_REPORTS_PER_INSTALL, 10);
  // Accepted and not kept: the same Mac failing all day adds nothing, and the app must not try again.
  if ((await env.BUCKET.list({ prefix, limit: daily })).objects.length >= daily) return json(200, { status: "enough for today" });
  const body = await gzip(JSON.stringify({ ...r, received: day }));
  if ((await storedBytes(env)) + body.length > num(env.MAX_REPORTS_TOTAL_BYTES, 100 * 1024 * 1024)) return json(507, { error: "full" }, { "retry-after": "86400" });
  await env.BUCKET.put(key, body, { httpMetadata: { contentType: "application/json", contentEncoding: "gzip" } });
  return json(200, { status: "ok" });
}
