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
  no. It lets the Worker count each install once and compare its reports.
- `os`: one of `windows-11`, `windows-10`, `windows`, `docker`, `linux`,
  `macos`, `other`.
- `consoles` counts distinct Xboxes known to this install, including those
  still offline after a restart. Only the number goes to the Worker.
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

## How consoles are counted

NetDisc360 matches addresses on this server using a digest of the Xbox
serial number, then the media sharing device ID (UDN), then a token derived
from the network adapter's MAC address. These stay on the local network.
The server keeps the digests and UDN in its settings. Two consoles can have
the same name. Console controls still use individual addresses.

With media sharing off, install the updated `NetDisc360.xex` on each Xbox
and reboot it. On connection, the plugin checks for server support before
sending the adapter token. Older clients can still connect. An address
with no matching ID counts separately, so a previous IP saved without any
ID may need to be forgotten on the dashboard. A forgotten address counts
again if it reconnects. Each install does this independently.

## How activity is counted

The public page counts installs. One person can run several installs, and
several people can play on the same one. All windows use UTC calendar days,
including today.

- `installs` and `reporting7` count installs that reported in the last
  30 and 7 days respectively. Each day's chart counts an install once.
- `active7` and `active30` count installs whose game start total went up
  between two reports within the last 7 or 30 days. The page divides each
  count by the number of installs reporting in that same window.
- `starts7` adds up the confirmed increases within the last 7 days. The
  first report sets a baseline. A counter reset starts a new baseline.
  A gap across a window boundary can leave some real play uncounted.
- Games, consoles and settings come from the most recent report per
  install. Game starts, hours and data streamed include the full history
  reported by those installs. Top speed is the highest of their peaks.

No new fields are sent. Alongside each latest report the Worker stores a
30-bit record of reporting days, the earlier report day for the last
increase and up to seven daily totals of confirmed increases. These are
trimmed on the next report and expire from the counts even without a new
report. They are removed with that install on opt-out. Older anonymous
daily totals from before the update expire from the chart after 30 days.
The public summary contains aggregates only and can be cached for ten
minutes. When there are no reports, the optional sample runs in the
browser and never submits anything to the Worker.

## API

| Call | What it does |
| --- | --- |
| `POST /v1/report` | Takes a report like the one above (once per install in 12 hours). |
| `DELETE /v1/report/<install>` | Forgets an install. |
| `GET /v1/summary` | Totals for reporting installs, confirmed activity, category counts and daily reports. |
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
