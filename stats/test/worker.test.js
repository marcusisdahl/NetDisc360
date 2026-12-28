// Tests the statistics Worker with its storage in memory: node --test test/
import { test } from "node:test";
import assert from "node:assert/strict";
import worker from "../src/worker.js";
import { makeEnv } from "./storage.js";

const DAY = 86400000;
let clock = Date.UTC(2026, 11, 28, 12);

function setup() {
  const made = makeEnv(() => clock);
  const call = (method, path, body) =>
    worker.fetch(new Request("https://stats.example" + path, { method, body: body === undefined ? undefined : typeof body === "string" ? body : JSON.stringify(body) }), made.env);
  return { ...made, call };
}

const id = (n) => n.toString(16).padStart(32, "0");
const report = (n, more = {}) => ({
  v: 1, install: id(n), version: "1.2.0", os: "windows-11", games: 100, consoles: 2, streamedGB: 12.34, gameStarts: 7,
  kinds: { iso: 80, extracted: 10, god: 5, compressed: 5, xbox1: 3 }, hoursPlayed: 40, peakMBps: 22.5, tileMode: "folder", features: ["tray", "sync"], ...more,
});

test("takes a report and adds everyone up", async () => {
  const { call } = setup();
  assert.equal((await call("POST", "/v1/report", report(1))).status, 204);
  assert.equal((await call("POST", "/v1/report", report(2, { os: "docker", games: 50, consoles: 1, streamedGB: 1, version: "1.1.0" }))).status, 204);
  const s = await (await call("GET", "/v1/summary")).json();
  assert.equal(s.installs, 2);
  assert.equal(s.games, 150);
  assert.equal(s.consoles, 3);
  assert.equal(s.streamedGB, 13.3);
  assert.equal(s.gameStarts, 14);
  assert.deepEqual(s.systems, [{ name: "docker", count: 1 }, { name: "windows-11", count: 1 }]);
  assert.equal(s.hoursPlayed, 80);
  assert.equal(s.peakMBps, 22.5);
  assert.deepEqual(s.kinds, { iso: 160, extracted: 20, god: 10, compressed: 10, xbox1: 6 });
  assert.deepEqual(s.features, [{ name: "sync", count: 2 }, { name: "tray", count: 2 }]);
  assert.deepEqual(s.tileModes, [{ name: "folder", count: 2 }]);
  assert.equal(s.daily.length, 30);
  assert.deepEqual(s.daily.at(-1), { day: "2026-12-28", installs: 2 });
});

test("refuses anything a report doesn't hold", async () => {
  const { call, storage } = setup();
  for (const bad of [
    report(1, { gamertag: "Marcus" }), report(1, { games: "100" }), report(1, { games: -1 }), report(1, { os: "Windows 11 Pro" }),
    report(1, { install: "not-hex" }), report(1, { features: ["tray", "tray"] }), report(1, { features: ["gamertag"] }),
    report(1, { kinds: { iso: 1, names: 2 } }), report(1, { tileMode: "x" }), report(1, { peakMBps: "fast" }), report(1, { version: "1.2 beta" }), report(1, { v: 2 }), report(1, { streamedGB: -1 }),
    [1, 2], "not json", "x".repeat(3000),
  ]) assert.equal((await call("POST", "/v1/report", bad)).status, 400, JSON.stringify(bad).slice(0, 60));
  assert.equal(storage.data.size, 0);
});

test("one install counts once, with its newest numbers", async () => {
  const { call } = setup();
  await call("POST", "/v1/report", report(1, { games: 10 }));
  await call("POST", "/v1/report", report(1, { games: 20 }));  // Too soon: nothing new.
  clock += DAY;
  await call("POST", "/v1/report", report(1, { games: 30 }));
  clock += 11 * 60 * 1000;  // Past the kept summary.
  const s = await (await call("GET", "/v1/summary")).json();
  assert.equal(s.installs, 1);
  assert.equal(s.games, 30);
  assert.deepEqual(s.daily.slice(-2).map((d) => d.installs), [1, 1]);
});

test("an install that said no is forgotten, and old ones fall out", async () => {
  const { call } = setup();
  await call("POST", "/v1/report", report(1));
  await call("POST", "/v1/report", report(2));
  assert.equal((await call("DELETE", "/v1/report/" + id(1))).status, 204);
  let s = await (await call("GET", "/v1/summary")).json();
  assert.equal(s.installs, 1);
  clock += 31 * DAY;
  s = await (await call("GET", "/v1/summary")).json();
  assert.equal(s.installs, 0);
  assert.equal((await call("DELETE", "/v1/report/xyz")).status, 404);
});

test("only the API is answered without the page's files", async () => {
  const { call } = setup();
  assert.equal((await call("GET", "/v1/report")).status, 404);
  assert.equal((await call("GET", "/")).status, 404);
});

test("play requires an increase, counts installs once, and expires at UTC day boundaries", async () => {
  clock = Date.UTC(2026, 10, 30);
  const { call, tally } = setup();
  const send = (n, gameStarts) => call("POST", "/v1/report", report(n, { gameStarts }));
  const counts = async () => {
    const s = await tally.work(clock);
    return [s.installs, s.reporting7, s.active7, s.active30, s.starts7];
  };
  await send(1, 900);
  await send(2, 99);
  await send(1, 2000); // Too soon.
  assert.deepEqual(await counts(), [2, 2, 0, 0, 0]);
  clock += DAY / 2;
  await send(1, 903);
  clock += DAY / 2;
  await send(1, 907);
  await send(2, 99);
  assert.deepEqual(await counts(), [2, 2, 1, 1, 7]);
  clock += DAY;
  await send(1, 1); // Reset is a new baseline.
  await send(2, 100);
  assert.deepEqual(await counts(), [2, 2, 2, 2, 8]);
  clock += 5 * DAY;
  assert.deepEqual(await counts(), [2, 2, 1, 2, 1]);
  clock += DAY;
  assert.deepEqual(await counts(), [2, 2, 0, 2, 0]);
  clock += DAY;
  await send(1, 15); // Earlier reading is outside the week.
  assert.deepEqual(await counts(), [2, 1, 0, 2, 0]);
  clock += 22 * DAY;
  assert.deepEqual(await counts(), [2, 0, 0, 1, 0]);
  clock += DAY;
  await send(2, 2000); // Long absence.
  assert.deepEqual(await counts(), [2, 1, 0, 0, 0]);
});

test("opt-out clears activity, cached summary and all chart contributions", async () => {
  const { call, storage } = setup();
  for (let day = 0; day < 36; day++) {
    clock += DAY;
    await call("POST", "/v1/report", report(1, { gameStarts: day }));
    if (day === 32) await call("POST", "/v1/report", report(2));
  }
  const summary = async () => (await call("GET", "/v1/summary")).json();
  const s = await summary();
  assert.equal(s.daily.reduce((n, d) => n + d.installs, 0), 31);
  assert.equal(s.active7, 1);
  assert.equal(s.starts7, 6);
  assert.equal(JSON.stringify(s).includes(id(1)), false);
  await call("DELETE", "/v1/report/" + id(1));
  const after = await summary();
  assert.equal(storage.data.has("i:" + id(1)), false);
  assert.deepEqual([after.active7, after.starts7, after.active30], [0, 0, 0]);
  assert.deepEqual(after.daily.filter(d => d.installs), [s.daily.at(-4)].map(d => ({ ...d, installs: 1 })));
});

test("older saved reports and their daily totals still count exactly once", async () => {
  clock = Date.UTC(2026, 11, 28, 12);
  const { storage, call, tally } = setup();
  await storage.put({ ["i:" + id(5)]: { ...report(5), at: clock - DAY / 2, day: "2026-12-28" }, "d:2026-12-28": 1 });
  await call("POST", "/v1/report", report(5, { gameStarts: 9 }));
  clock += DAY;
  await call("POST", "/v1/report", report(5, { gameStarts: 9 }));
  const s = await tally.work(clock);
  assert.deepEqual(s.daily.slice(-2).map(d => d.installs), [1, 1]);
  assert.deepEqual([s.active7, s.active30, s.starts7], [1, 1, 2]);
});
