// SPDX-License-Identifier: GPL-3.0-or-later
// NetDisc360's anonymous usage statistics on Cloudflare. A NetDisc360 whose
// user said yes sends a few totals once a day; this keeps the newest report
// of each install and adds them up for the public page (public/index.html)
// and the dashboard's Statistics page.
//
//   POST   /v1/report         {v, install, version, os, games, consoles,
//                             streamedGB, gameStarts, kinds, hoursPlayed,
//                             peakMBps, tileMode, features}  -> 204
//   DELETE /v1/report/<id>    forget an install (its user said no) -> 204
//   GET    /v1/summary        everyone's totals (installs seen in 30 days)
//
// What a report may hold is fixed below: any other field is refused, so
// nothing more can slip in. No game names, gamertags, console names, paths
// or addresses are sent, and the sender's address isn't read or kept (and
// the Worker's request logs are off, see wrangler.jsonc). The install id is
// random, made by NetDisc360 when its user says yes and thrown away when
// they say no; it only keeps one install from counting twice.
//
// Everything is in one Durable Object (TALLY), in its own storage:
//   i:<install>   newest report and bounded counters derived from it
//   d:<day>       legacy daily counts (no new writes)
//   n:<day>       how many new installs that day (capped, so a flood of
//                 made-up ids can't swamp the totals)

export const FIELDS = ["v", "install", "version", "os", "games", "consoles", "streamedGB", "gameStarts", "kinds", "hoursPlayed", "peakMBps", "tileMode", "features"];
export const KINDS = ["iso", "extracted", "god", "compressed", "xbox1"];
export const TILE_MODES = ["folder", "god", "none"];
export const FEATURES = ["tray", "password", "otherDevices", "sync", "saveBackups", "savesFollow", "tuAuto", "updateCheck", "updateAuto",
  "auroraScripts", "tidyAurora", "autoOff", "showName", "skipInstalled", "wake"];
export const SYSTEMS = ["windows-11", "windows-10", "windows", "docker", "linux", "macos", "other"];
const INSTALL = /^[0-9a-f]{32}$/;
const VERSION = /^[0-9A-Za-z][0-9A-Za-z.+-]{0,31}$/;
const BODY_MOST = 2048;
const ACTIVE_DAYS = 30;   // An install counts in the totals this long after its last report.
const DAY = 86400000;
const dayNumber = ms => Math.floor(ms / DAY);
const reportMask = (1 << ACTIVE_DAYS) - 1;

// The first report is a baseline. Only count a gain if BOTH readings
// fall inside the window. A PC coming back after months offline should
// never add its whole backlog to this week. No session times are known.
function activity(was, now, starts) {
  const today = dayNumber(now);
  const previous = was ? dayNumber(was.at) : -Infinity;
  const gap = today - previous;
  const reports = gap >= ACTIVE_DAYS ? 0 : ((was.reports || 0) << gap) & reportMask;
  const gain = gap < ACTIVE_DAYS ? Math.max(0, starts - was.gameStarts) : 0;
  const after = gain ? previous : was?.after;
  const week = {};
  for (const [day, count] of Object.entries(was?.week || {})) {
    if (+day > today - 7) week[day] = count;
  }
  if (gain && gap < 7) week[previous] = (week[previous] || 0) + gain;
  // Old d: totals already include a same-day report made before this update.
  return { reports: reports | (gap === 0 && was?.reports == null ? 0 : 1),
    after: after > today - ACTIVE_DAYS ? after : null, week };
}
const FORGET_DAYS = 180;  // And is forgotten this long after it.
const NEW_PER_DAY = 2000;
const REPORT_EVERY_MS = 12 * 3600 * 1000;  // A second report from the same install sooner is taken as nothing new.
const SUMMARY_MS = 10 * 60 * 1000;          // How long a worked-out summary is kept.
const TOP = 12;

function json(value, status = 200, cache = "no-store") {
  return new Response(JSON.stringify(value), {
    status,
    headers: { "content-type": "application/json; charset=utf-8", "cache-control": cache, "access-control-allow-origin": "*" },
  });
}
const refuse = (status, error) => json({ ok: false, error }, status);
const done = () => new Response(null, { status: 204, headers: { "access-control-allow-origin": "*" } });

const whole = (value, most) => Number.isInteger(value) && value >= 0 && value <= most;
export const dayOf = (ms) => new Date(ms).toISOString().slice(0, 10);

// The report as kept, or why it isn't one.
export function check(body) {
  if (!body || typeof body !== "object" || Array.isArray(body)) return { error: "Send a JSON object." };
  for (const key of Object.keys(body)) if (!FIELDS.includes(key)) return { error: `"${key}" isn't something NetDisc360 sends.` };
  if (body.v !== 1) return { error: "Unknown report version." };
  if (typeof body.install !== "string" || !INSTALL.test(body.install)) return { error: "The install id is 32 hex digits." };
  if (typeof body.version !== "string" || !VERSION.test(body.version)) return { error: "Bad version." };
  if (!SYSTEMS.includes(body.os)) return { error: "Unknown system." };
  if (!whole(body.games, 1000000)) return { error: "Bad number of games." };
  if (!whole(body.consoles, 1000)) return { error: "Bad number of consoles." };
  if (typeof body.streamedGB !== "number" || !(body.streamedGB >= 0) || body.streamedGB > 1e7) return { error: "Bad amount streamed." };
  if (!whole(body.gameStarts, 10000000)) return { error: "Bad number of game starts." };
  // Added later: each may be missing, but if there it's checked as strictly.
  const kinds = {};
  if (body.kinds !== undefined) {
    if (!body.kinds || typeof body.kinds !== "object" || Array.isArray(body.kinds)) return { error: "Bad kinds." };
    for (const key of Object.keys(body.kinds)) if (!KINDS.includes(key) || !whole(body.kinds[key], 1000000)) return { error: "Bad kinds." };
    for (const key of KINDS) kinds[key] = body.kinds[key] || 0;
  }
  if (body.hoursPlayed !== undefined && !whole(body.hoursPlayed, 10000000)) return { error: "Bad hours played." };
  if (body.peakMBps !== undefined && (typeof body.peakMBps !== "number" || !(body.peakMBps >= 0) || body.peakMBps > 10000)) return { error: "Bad peak speed." };
  if (body.tileMode !== undefined && !TILE_MODES.includes(body.tileMode)) return { error: "Bad tile mode." };
  if (body.features !== undefined && (!Array.isArray(body.features) || body.features.length > FEATURES.length ||
      body.features.some((f) => !FEATURES.includes(f)) || new Set(body.features).size !== body.features.length)) return { error: "Bad features." };
  return {
    install: body.install,
    report: {
      version: body.version, os: body.os, games: body.games, consoles: body.consoles,
      streamedGB: Math.round(body.streamedGB * 10) / 10, gameStarts: body.gameStarts,
      kinds, hoursPlayed: body.hoursPlayed || 0, peakMBps: Math.round((body.peakMBps || 0) * 10) / 10,
      tileMode: body.tileMode || "", features: body.features || [],
    },
  };
}

async function readJson(request) {
  const text = await request.text();
  if (text.length > BODY_MOST) return undefined;
  try { return JSON.parse(text); } catch { return undefined; }
}

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const path = url.pathname;
    if (request.method === "OPTIONS") {
      return new Response(null, { status: 204, headers: { "access-control-allow-origin": "*", "access-control-allow-methods": "GET", "access-control-max-age": "86400" } });
    }
    if (!path.startsWith("/v1/")) return env.ASSETS ? env.ASSETS.fetch(request) : refuse(404, "Not found.");
    const tally = env.TALLY.get(env.TALLY.idFromName("all"));
    if (path === "/v1/summary" && request.method === "GET") return tally.fetch("https://tally/summary");
    if (path === "/v1/report" && request.method === "POST") {
      const body = await readJson(request);
      if (body === undefined) return refuse(400, "Send a small JSON object.");
      const checked = check(body);
      if (checked.error) return refuse(400, checked.error);
      return tally.fetch("https://tally/report", { method: "POST", body: JSON.stringify(checked) });
    }
    const forget = /^\/v1\/report\/([0-9a-f]{32})$/.exec(path);
    if (forget && request.method === "DELETE") return tally.fetch("https://tally/forget/" + forget[1], { method: "POST" });
    return refuse(404, "Not found.");
  },
};

export class Tally {
  constructor(ctx, env) {
    this.ctx = ctx;
    this.storage = ctx.storage;
    this.summary = null;
    this.summaryAt = 0;
    this.now = (env && env.NOW) || (() => Date.now());  // The tests set the clock.
  }

  async fetch(request) {
    const path = new URL(request.url).pathname;
    if (path === "/summary") return this.read();
    if (path === "/report") return this.report(JSON.parse(await request.text()));
    if (path.startsWith("/forget/")) return this.forget(path.slice(8));
    return refuse(404, "Not found.");
  }

  async report({ install, report }) {
    const now = this.now(), day = dayOf(now);
    const key = "i:" + install;
    const was = await this.storage.get(key);
    if (was && now - was.at < REPORT_EVERY_MS) return done();
    const changes = { [key]: { ...report, day, at: now, ...activity(was, now, report.gameStarts) } };
    if (!was) {
      const fresh = (await this.storage.get("n:" + day)) || 0;
      if (fresh >= NEW_PER_DAY) return refuse(429, "Too many new installs today; try again tomorrow.");
      changes["n:" + day] = fresh + 1;
    }
    await this.storage.put(changes);
    // Now and then, installs long gone and old day counts go.
    if (Math.random() < 0.02) await this.prune(now);
    return done();
  }

  async forget(install) {
    await this.storage.delete("i:" + install);
    this.summary = null;
    return done();
  }

  async prune(now) {
    const old = [];
    const cutoff = dayOf(now - FORGET_DAYS * 86400000);
    for (const [key, value] of await this.storage.list({ prefix: "i:" })) if (value.day < cutoff) old.push(key);
    for (const prefix of ["d:", "n:"]) for (const key of (await this.storage.list({ prefix })).keys()) if (key.slice(2) < cutoff) old.push(key);
    for (let i = 0; i < old.length; i += 128) await this.storage.delete(old.slice(i, i + 128));
  }

  async read() {
    const now = this.now();
    if (!this.summary || now - this.summaryAt > SUMMARY_MS) {
      this.summary = await this.work(now);
      this.summaryAt = now;
    }
    return json(this.summary, 200, "public, max-age=600");
  }

  async work(now) {
    const since = dayOf(now - (ACTIVE_DAYS - 1) * 86400000);
    const today = dayNumber(now);
    const reports = Array(ACTIVE_DAYS).fill(0);
    const out = { ok: true, updated: now, days: ACTIVE_DAYS, installs: 0, games: 0, consoles: 0, streamedGB: 0, gameStarts: 0, hoursPlayed: 0,
      reporting7: 0, active7: 0, active30: 0, starts7: 0,
      peakMBps: 0, kinds: Object.fromEntries(KINDS.map((k) => [k, 0])), versions: [], systems: [], tileModes: [], features: [], daily: [] };
    const versions = new Map(), systems = new Map(), modes = new Map(), features = new Map();
    for (const r of (await this.storage.list({ prefix: "i:" })).values()) {
      if (r.day < since) continue;
      out.installs++;
      const age = today - dayNumber(r.at);
      if (age < 7) out.reporting7++;
      if (r.after != null && r.after > today - ACTIVE_DAYS) out.active30++;
      if (r.after != null && r.after > today - 7) out.active7++;
      for (const [day, count] of Object.entries(r.week || {})) {
        if (+day > today - 7) out.starts7 += count;
      }
      // One bit per UTC reporting day. Deleting the single install key
      // now removes its contributions from the chart as well as the cards.
      for (let i = age, bits = r.reports; bits && i < ACTIVE_DAYS; i++, bits >>>= 1) {
        reports[i] += bits & 1;
      }
      out.games += r.games; out.consoles += r.consoles; out.streamedGB += r.streamedGB; out.gameStarts += r.gameStarts;
      versions.set(r.version, (versions.get(r.version) || 0) + 1);
      systems.set(r.os, (systems.get(r.os) || 0) + 1);
      out.hoursPlayed += r.hoursPlayed || 0;
      out.peakMBps = Math.max(out.peakMBps, r.peakMBps || 0);
      for (const k of KINDS) out.kinds[k] += (r.kinds && r.kinds[k]) || 0;
      if (r.tileMode) modes.set(r.tileMode, (modes.get(r.tileMode) || 0) + 1);
      for (const f of r.features || []) features.set(f, (features.get(f) || 0) + 1);
    }
    out.streamedGB = Math.round(out.streamedGB * 10) / 10;
    const top = (m) => [...m].sort((a, b) => b[1] - a[1] || (a[0] < b[0] ? -1 : 1)).slice(0, TOP).map(([name, count]) => ({ name, count }));
    out.versions = top(versions);
    out.systems = top(systems);
    out.tileModes = top(modes);
    out.features = [...features].sort((a, b) => b[1] - a[1] || (a[0] < b[0] ? -1 : 1)).map(([name, count]) => ({ name, count }));
    const counts = await this.storage.list({ prefix: "d:" });
    for (let i = ACTIVE_DAYS - 1; i >= 0; i--) {
      const day = dayOf(now - i * 86400000);
      out.daily.push({ day, installs: reports[i] + (counts.get("d:" + day) || 0) });
    }
    return out;
  }
}
