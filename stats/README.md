# Anonymous usage statistics

When sharing is on (the setup wizard's last step has it on; turn it off
there or any time in **Settings, Statistics**; those who skip the wizard are
asked once on the dashboard), NetDisc360 sends a few totals once a day
to this small Cloudflare Worker, which adds up everyone's and shows them on a
public page and on the dashboard's **Statistics** page.

## What is sent

Exactly this, which **Settings, Statistics** shows as it is:

```json
{
  "v": 1,
  "install": "4c03327386d1df9fff5dfdcbd5faa54f",
  "version": "1.2.0",
  "os": "windows-11",
  "games": 312,
  "consoles": 3,
  "streamedGB": 841.5,
  "gameStarts": 210,
  "kinds": { "iso": 280, "extracted": 12, "god": 15, "compressed": 5, "xbox1": 9 },
  "hoursPlayed": 431,
  "peakMBps": 23.4,
  "tileMode": "folder",
  "features": ["tray", "password", "saveBackups", "savesFollow", "tuAuto", "updateCheck", "auroraScripts", "showName", "skipInstalled", "wake"]
}
```

- `install`: a random id, made when you say yes and thrown away when you say
  no. It only keeps one NetDisc360 from counting twice.
- `os`: one of `windows-11`, `windows-10`, `windows`, `docker`, `linux`,
  `macos`, `other`.
- `kinds`: how many games are ISOs, extracted, Games on Demand, compressed
  and original Xbox games. `hoursPlayed`: all play time on that computer.
  `peakMBps`: the most streamed to all consoles in one second.
- `tileMode` and `features`: how new consoles get the games, and which
  settings are on, from a fixed list (see `FEATURES` in `src/worker.js`).
- `streamedGB` and `gameStarts`: since NetDisc360 started counting (kept in
  `stats.ini` next to its settings), whatever you chose.

Never game names, gamertags, console names, folders, passwords or addresses.
The Worker refuses any field not listed above, doesn't read the sender's
address, and has its request logs turned off. Saying no asks the Worker to
remove that install's numbers. An install that stops reporting drops out of
the totals after 30 days and is forgotten after 180.

In Docker, `NETDISC_STATS=yes` or `no` answers the question before it's
asked.

## API

| Call | What it does |
| --- | --- |
| `POST /v1/report` | Takes a report like the one above (once per install in 12 hours). |
| `DELETE /v1/report/<install>` | Forgets an install. |
| `GET /v1/summary` | Everyone's totals over the last 30 days: installs, games, consoles, streamed GB, game starts, versions, systems and installs per day. |
| `GET /` | The public statistics page (`public/index.html`). |

## Deploy

Everything lives in one Durable Object's own storage, so there's nothing to
make first. From this folder, signed in to Cloudflare:

```
npm install
npx wrangler deploy
```

NetDisc360 sends to `https://netdisc360-stats.isdahl.workers.dev`
(`statsUrl` in `server/main.cpp`; `--stats-url` for the tests).

## Test

```
node --test test/*.test.js
```
