// SPDX-License-Identifier: MIT
// Runs NetDisc360's statistics Worker (stats/src/worker.js) on plain http
// with its storage in memory, for tests/test_server.py:
//   node tests/stats_worker.mjs
// prints "listening <port>" once it answers, and each report it takes as
// "report <JSON>" (the body as it came), for the test to check.
import http from "node:http";
import worker from "../stats/src/worker.js";
import { makeEnv } from "../stats/test/storage.js";

const { env } = makeEnv();
const server = http.createServer(async (req, res) => {
  const parts = [];
  for await (const part of req) parts.push(part);
  const body = Buffer.concat(parts);
  if (req.method === "POST") console.log("report " + body.toString("utf8"));
  if (req.method === "DELETE") console.log("forget " + req.url);
  const request = new Request("http://" + req.headers.host + req.url, {
    method: req.method, headers: req.headers, body: ["GET", "HEAD"].includes(req.method) ? undefined : body,
  });
  const answer = await worker.fetch(request, env);
  const out = Buffer.from(await answer.arrayBuffer());
  res.writeHead(answer.status, Object.fromEntries(answer.headers));
  res.end(out);
});
server.listen(0, "127.0.0.1", () => console.log("listening " + server.address().port));
