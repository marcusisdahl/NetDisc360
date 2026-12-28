# Branches

- **`dev`** is where new work goes. Target feature pull requests at `dev`. Each push builds `ghcr.io/marcusisdahl/netdisc360:dev` and `dev-<commit>` for testing with `NETDISC_TAG=dev` in `.env`. Publication requires the matching Xbox bundle below.
- **`main`** is the released code: it only changes when `dev` is merged into it for a release (a pull request from `dev` into `main`, merged with a merge commit so the two stay in step), plus an urgent fix now and then, which is then merged back into `dev`.

# Dev launchers for the dev Docker image

The Windows PC with the Xbox 360 SDK builds the plugin, both launchers and
the party app. Server-only changes reuse the verified bundle. When Xbox
sources change, including `plugin/`, `shared/`, `launcher/` or `party/`, refresh it.

1. From the clean `dev` commit, run `.\build.ps1` and then
   `python tools/dev_bundle.py prepare build`. The manifest records the commit,
   the Xbox build inputs and the SHA-256 of the executable.
2. Attach `build\NetDisc360.exe` and `build\dev-launchers.json` together to
   the **`dev-launchers`** GitHub prerelease. Replace the two previous assets.
   Keep this tag marked as a prerelease. It supplies files for `dev` only.
3. Push `dev` or rerun its **Docker image** workflow. The workflow verifies the
   two assets against the Xbox sources in the checkout, extracts all four
   files and logs the plugin hash. Missing or stale files stop publication,
   leaving the previous image in place.

On each Xbox, open Aurora with FTP enabled. Run **Health** on the dashboard,
choose **Update plugin** if offered and confirm the console address. Restart
that Xbox after the copy finishes.

# Making a release

0. On `dev`, the README's Quick install downloads `docker-compose.yml` and `.env.example` from the `dev` branch (`raw.githubusercontent.com/marcusisdahl/NetDisc360/dev/...`). In the pull request from `dev` into `main`, change those two links to `main`, check CI is green, test the `dev` image and a build from it, and merge it; then merge `main` back into `dev` and set the links to `dev` again. Steps 1 to 6 happen on `main`.
1. Set the new version in `server/version.h` (`NETDISC_VERSION` and `NETDISC_VERSION_NUMBERS`) and commit it: on `dev` it carries `-dev` (`1.1.0-dev`), which comes off for the release (`1.1.0`). After the release, set `dev` to the next one (`1.2.0-dev`). The tag must be that version with a `v` in front: the installed apps compare it with their own version to see that an update is out, and the Docker workflow stops if the two differ.
2. On the PC with Visual Studio and the Xbox 360 SDK, on the commit to release: `.\build.ps1 -Tests`, then `.\store\package.ps1` (needs 7-Zip) for the console 7z and the Homebrew Store entry.
3. Test on a console: the new `NetDisc360.xex` (without NetISO.xex in launch.ini), and a game started from its tile with the new `NetDisc360.exe`.
4. On GitHub, draft a new release with a tag like `v1.0.0`, and attach these files from `build\` **before publishing**:
   - `NetDisc360.exe` (exactly this name: the in-app update looks for it)
   - `NetDisc360-<version>.7z`, the console download (from `.\store\package.ps1`): `NetDisc360.xex`, the example `NetDisc360.ini` (`server=192.168.1.1`), `readme.txt` and the license. The Homebrew Store uses the same file.
   - `NetDisc360.exe.sig`, once `NETDISC_UPDATE_KEY` is set in `server/version.h`: `python tools\sign_release.py sign <your key.pem> build\NetDisc360.exe` makes it. Builds with a key install an update only when its signature matches, so a release without it can't be installed from the app. To start signing: `python tools\sign_release.py new-key <somewhere safe, outside the repo>\netdisc-update.pem`, put the printed key in `version.h`, and release; from that version on, sign every release.

   Nothing else: `NetDisc360.xex` is only in the 7z (the dashboard knows the plugin's version by comparing it with the one `NetDisc360.exe` carries), and `NetISO Sync` isn't a release file any more (it is for other NetISO servers, see `docs/how-it-works.md`). GitHub shows each file's SHA-256 on the release page, so no checksum file is needed.

Start the release notes with the downloads, so nobody has to guess which file is theirs:

```markdown
## Downloads

| File | For |
|---|---|
| `NetDisc360.exe` | The server for your Windows PC. Linux or a NAS: the Docker image `ghcr.io/marcusisdahl/netdisc360`. |
| `NetDisc360-<version>.7z` | Everything for the console: `NetDisc360.xex`, `NetDisc360.ini`, a readme and the license. Unpack it onto your USB drive and set `server=` in `NetDisc360.ini` to your PC's address. |
```

Write the rest of the release notes for people updating: the dashboard shows them under **Settings > Updates** before they install. Say when `NetDisc360.xex` changed, since that one is copied to the console by hand (from the 7z, or with the dashboard's Health page). Mark a test version as a pre-release: only those who turn on **Include test versions** are offered it.
