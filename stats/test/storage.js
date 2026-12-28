// SPDX-License-Identifier: GPL-3.0-or-later
// A Durable Object's storage and namespace kept in memory, for the tests
// (test/*.test.js, tests/stats_worker.mjs): the parts the Worker uses.
import { Tally } from "../src/worker.js";

export class Storage {
  constructor() { this.data = new Map(); }
  async get(key) { const v = this.data.get(key); return v === undefined ? undefined : structuredClone(v); }
  async put(entries) { for (const [k, v] of Object.entries(entries)) this.data.set(k, structuredClone(v)); }
  async delete(keys) {
    let n = 0;
    for (const k of Array.isArray(keys) ? keys : [keys]) n += this.data.delete(k) ? 1 : 0;
    return Array.isArray(keys) ? n : n > 0;
  }
  async list({ prefix = "" } = {}) {
    return new Map([...this.data].filter(([k]) => k.startsWith(prefix)).sort(([a], [b]) => (a < b ? -1 : 1)).map(([k, v]) => [k, structuredClone(v)]));
  }
}

// env for the Worker: TALLY with one object, and the clock (now()).
export function makeEnv(now = () => Date.now()) {
  const storage = new Storage();
  const tally = new Tally({ storage }, { NOW: () => now() });
  const env = {
    TALLY: {
      idFromName: (name) => name,
      get: () => ({ fetch: (url, init) => tally.fetch(new Request(url, init)) }),
    },
  };
  return { env, storage, tally };
}
