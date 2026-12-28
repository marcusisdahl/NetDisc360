# Installing NetDisc360

NetDisc360 has two halves: the **server**, which runs on the computer or NAS with your games, and the **plugin**, `NetDisc360.xex`, which runs on the console. This guide is about the server, step by step for each kind of computer. For the console, follow [Set up the console](../README.md#1-set-up-the-console) in the README; it's the same whatever the server runs on.

## Which one is yours?

| Your games are on | Use | Starts by itself | Guide |
|---|---|---|---|
| A Linux server, a mini PC, a Raspberry Pi, a VM or LXC on Proxmox | **Docker Compose** | yes, with Docker | [Docker Compose](#docker-compose) |
| A NAS (Unraid, TrueNAS, Synology) | Docker, from the NAS's own app screen | yes | [NAS guide](nas.md) |
| A Windows PC | `NetDisc360.exe` | yes, when you sign in | [Windows](#windows) |
| A Mac, or a Windows PC that already runs Docker Desktop | Docker Desktop | while Docker Desktop runs | [Docker Desktop](#docker-desktop-mac-and-windows) |

Whichever you pick, you end up with the same dashboard in your browser, and the same setup wizard opens the first time.

**Before you start**, have these ready:

- **The address of the computer with your games**, like `192.168.1.20`. The console's `NetDisc360.ini` names it. Give that computer a fixed address in your router, so it doesn't change.
- **Aurora's FTP login** (Aurora: **Settings**, **Network**, FTP). It's `xboxftp` / `xboxftp` unless you changed it.
- **A password for the dashboard**, so nobody else on your network can change its settings.

## Docker Compose

This is the way to run it on Linux. It takes about five minutes, and updating later is two commands.

### 1. Install Docker

If `docker compose version` already prints a version, skip this. Otherwise, on Debian, Ubuntu, Raspberry Pi OS and most other distributions, Docker's own script installs it:

```sh
curl -fsSL https://get.docker.com | sh
sudo usermod -aG docker $USER      # use docker without sudo; sign out and in again after
```

On Proxmox, run Docker in a VM or an LXC container rather than on the Proxmox host itself. An LXC container needs **nesting** turned on (container **Options**, **Features**), and its own address on your network (a bridged `vmbr0` network, not NAT), so the consoles can reach it.

### 2. Make a folder for it

```sh
mkdir -p ~/netdisc360 && cd ~/netdisc360
curl -fsSLO https://raw.githubusercontent.com/marcusisdahl/NetDisc360/main/docker-compose.yml
curl -fsSLO https://raw.githubusercontent.com/marcusisdahl/NetDisc360/main/.env.example
mv .env.example .env
```

`docker-compose.yml` says how to run the server. `.env` holds your own settings, so the compose file never needs editing.

### 3. Fill in `.env`

Open it with `nano .env` and change at least these lines:

```ini
NETDISC_GAMES_DIR=/mnt/games/xbox360     # the folder with your games (subfolders count)
NETDISC_WEB_PASSWORD=a password of your own
TZ=Europe/Oslo                           # your time zone, for the log
```

Change `NETDISC_FTP_USER` and `NETDISC_FTP_PASSWORD` too if you changed Aurora's FTP login, and `NETDISC_WEB_PORT` if something else uses port 8360. Every setting is explained in the file and in the README's [Settings](../README.md#settings) table.

> [!IMPORTANT]
> The file must be named `.env` exactly. Docker Compose doesn't read `.env.example`.

### 4. Let the server keep its settings

The server runs as user 1000:1000, not as root. Give it the settings folder:

```sh
mkdir config && sudo chown 1000:1000 config
```

It also needs to read your games. Check with `sudo -u '#1000' ls /mnt/games/xbox360` (with your folder). If that says *Permission denied*, either make the games readable for everyone (`sudo chmod -R o+rX /mnt/games/xbox360`), or run the server as a user who can read them: add `user: "<uid>:<gid>"` under `netdisc360:` in `docker-compose.yml` (find the numbers with `id <user>`) and give `config` to that user instead.

Games on another computer's share (NFS or SMB) work too: mount the share on this machine first (in `/etc/fstab`, say), and point `NETDISC_GAMES_DIR` at the mount.

### 5. Start it

```sh
docker compose up -d
docker compose ps          # within a minute or two: "healthy"
```

Open `http://<this machine's address>:8360` from any browser on your network. The setup wizard walks you through your game folders, finding your Xbox, and Aurora's login. **Your game folders** already lists `/games`, the folder from `NETDISC_GAMES_DIR`: inside the container, your games are always under `/games`.

### 6. Let the consoles in

The compose file uses **host networking**: the server listens on the machine's own ports, and the consoles connect to it there. If the machine has a firewall, open these:

| Port | For |
|---|---|
| 4323/tcp | the consoles, which load their games from it |
| 8360/tcp (or your `NETDISC_WEB_PORT`) | the dashboard, from your browser |

With `ufw`: `sudo ufw allow 4323/tcp && sudo ufw allow 8360/tcp`. With `firewalld`: `sudo firewall-cmd --permanent --add-port=4323/tcp --add-port=8360/tcp && sudo firewall-cmd --reload`. A firewall between networks (a VLAN for the consoles, say) needs the same two ports from the consoles to the server, and port 21 from the server to the consoles, for Aurora's FTP.

Now set up the console ([Set up the console](../README.md#1-set-up-the-console)) with this machine's address in `NetDisc360.ini`, and restart it. Within a minute or two its games are in Aurora.

### Everyday use

| To | Run, in `~/netdisc360` |
|---|---|
| see what it's doing | `docker compose logs -f` (or the dashboard's **Log** page) |
| update to the newest release | `docker compose pull && docker compose up -d` |
| stop it, or start it again | `docker compose stop`, `docker compose start` |
| try the next version early | set `NETDISC_TAG=dev` in `.env`, then pull and up as above |
| remove it | `docker compose down`, then delete the folder (your games stay where they are) |

It starts again by itself when the machine restarts (`restart: unless-stopped`). The dashboard says when a new version is out. Your settings live in `config/`, so back up that folder, or use the dashboard's **Settings**, **Backups**.

**Already have a `docker-compose.yml`** for your other containers? Paste the service from the README's [Quick install with Docker Compose](../README.md#quick-install-with-docker-compose) into it, with the values written in instead of read from `.env`.

**No Compose?** One command does the same:

```sh
docker run -d --name netdisc360 --network host --restart unless-stopped \
  -v /mnt/games/xbox360:/games:ro -v ~/netdisc360/config:/config \
  -e NETDISC_WEB_PASSWORD='a password of your own' -e TZ=Europe/Oslo \
  ghcr.io/marcusisdahl/netdisc360:latest
```

### If something's wrong

- **`docker compose logs` says `/config isn't writable`.** Step 4: `sudo chown 1000:1000 config` (or the user you set with `user:`), then `docker compose restart`.
- **The dashboard says it serves 0 games.** The server can't see or read your games. Check that `NETDISC_GAMES_DIR` is the right folder, and the permissions in step 4. `docker compose exec netdisc360 ls /games` shows what it sees.
- **The dashboard doesn't open.** Check the address and port, and the firewall in step 6. `docker compose ps` should say *healthy*; if it keeps restarting, `docker compose logs` says why (another program on the port, for example).
- **The setup wizard finds no Xbox.** Is it on, in Aurora, with the FTP server on? Without host networking (some NAS apps) the wizard can't look around your network: type the console's address instead.
- **The console says the server doesn't answer.** Its `NetDisc360.ini` must name this machine's address on your network (`ip -4 addr` lists it), not `127.0.0.1` or a Docker address like `172.17.x.x`, and port 4323 must be open (step 6).

More in the README's [Troubleshooting](../README.md#troubleshooting).

## Windows

1. From the [latest release](https://github.com/marcusisdahl/NetDisc360/releases/latest), download **`NetDisc360.exe`**.
2. Put it anywhere you like, for example in the folder with your games, and double-click it. It opens the dashboard in your browser and keeps running behind its icon by the clock.
3. Follow the setup wizard. Under **Extras**, keep **Start with Windows** on, so the server is there whenever the PC is.
4. When Windows Firewall asks, allow it on **private networks**. If your network is set to Public, the dashboard's **Check my setup** offers to change it.

The README's [Start the server](../README.md#2-start-the-server) shows every page of the dashboard. Updates install themselves from the dashboard (**Settings**, **Updates**).

## Docker Desktop (Mac and Windows)

Docker Desktop runs the same image on a Mac (Apple silicon or Intel) or on Windows. It runs containers in a small virtual machine of its own, so two things differ from Linux: the server is reached through **published ports** instead of host networking, and it doesn't see the consoles' own addresses, so you name them in `NETDISC_XBOX`.

1. Install [Docker Desktop](https://www.docker.com/products/docker-desktop/) and start it. In its settings, turn on **Start Docker Desktop when you sign in**, so NetDisc360 starts with it.
2. Make a folder, for example `NetDisc360` in your home folder, and in it a file named `docker-compose.yml` with this (your own paths, password and console addresses):

   ```yaml
   services:
     netdisc360:
       image: ghcr.io/marcusisdahl/netdisc360:latest
       container_name: netdisc360
       ports:
         - "4323:4323"                         # the consoles
         - "8360:8360"                         # the dashboard
       environment:
         - TZ=Europe/Oslo
         - NETDISC_WEB_PASSWORD=a password of your own
         - NETDISC_FTP_USER=xboxftp
         - NETDISC_FTP_PASSWORD=xboxftp
         - NETDISC_XBOX=192.168.1.30           # your consoles' addresses, separated by commas
       volumes:
         - ./config:/config
         - /Users/you/Xbox 360:/games:ro       # on Windows, like C:/Xbox 360:/games:ro
       restart: unless-stopped
   ```

3. In a terminal in that folder: `docker compose up -d`. Open `http://127.0.0.1:8360`.
4. In the console's `NetDisc360.ini`, put **your computer's own address**: on a Mac, **System Settings**, **Network**, your connection, **Details**; on Windows, `ipconfig`. The dashboard may show the virtual machine's address (`172.x` or `192.168.65.x`) instead; that one doesn't work from the console.
5. When the Mac or Windows asks whether Docker may accept incoming connections, allow it.

The setup wizard can't search your network from inside Docker Desktop, so type the console's address in **Your Xbox**. Games on an external drive or a network share must be shared with Docker Desktop first (its settings, **Resources**, **File sharing**). Update with `docker compose pull && docker compose up -d`, as on Linux.

A Mac app of its own, without Docker, is planned for later.
