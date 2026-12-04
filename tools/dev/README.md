# le-dev: rebuild and push daemons to a debug Echo in seconds

A signed firmware build takes about 30 minutes, then an OTA install. For a change
to one of the Echo's own programs (ledd, esphomed, the web UI and so on) that is
far too slow to iterate on. `le-dev` rebuilds only what changed and swaps it
onto a **debug** Echo over SSH:

```sh
tools/dev/le-dev push ledd          # build, push, restart ledd
tools/dev/le-dev push esphomed webui
tools/dev/le-dev status             # what is overridden right now
tools/dev/le-dev logs ledd          # follow its log
tools/dev/le-dev revert             # back to the installed build (or just reboot)
```

## One-time setup (macOS or Linux)

1. A container engine: Podman (`brew install podman && podman machine init --now`),
   Docker Desktop or OrbStack. `le-dev` uses whichever it finds.
2. Tell it where the Echo is and which root key opens it:

   ```sh
   tools/dev/le-dev config echo <echo-ip>
   tools/dev/le-dev config key <path to the debug root key>
   ```

   Settings are saved in `.le-dev/config` (git-ignored). `LE_DEV_ECHO`,
   `LE_DEV_KEY` and `LE_DEV_ENGINE` in the environment override them.

The first `push` or `build` builds the dev image (a few minutes: it compiles the
pinned mbedTLS and Opus once). The first daemon build compiles everything
(about 10 to 60 seconds depending on the machine); after that a one-file change
rebuilds in a second or two.

## How it works

**Build.** `tools/dev/Dockerfile` is Ubuntu 24.04 with `gcc-arm-linux-gnueabihf`,
the same compiler family the release workflow uses. It fetches the Platform's
own source locks and builders (`tools/mt8163-arm32/mbedtls`, `ui/build_opus.sh`)
and builds the pinned static mbedTLS and Opus prefixes. `container-build.sh`
then makes the named targets with the release flags (`-Os`, gc-sections,
static, Noise/TLS/Opus linked exactly as `build_ui_bundle.sh` does) and strips
them. The source is rsynced into a cached volume (`libreecho-ui-dev-work`), so
`make` is incremental. The Platform's OTA health adapter (`ota_v3_health.py`)
is applied the same way the signed build applies it, so `web`, the overview
page and the init scripts match what the image runs.

Change the Platform ref with `LE_DEV_PLATFORM_REF=<branch>` (default
`release/0.16.0`). The image tag is a hash of the recipe, so editing the
Dockerfile or the build script rebuilds the image automatically. To start from
a clean object tree: `podman volume rm libreecho-ui-dev-work`.

**Push.** Each file is streamed over the SSH connection into
`/run/le-dev`, a small RAM disk `le-dev` mounts on the Echo, and checked by
SHA-256. The daemon is stopped, the new file is bind-mounted over
`/usr/local/sbin/libreecho-<name>` (or over `/usr/local/share/libreecho/web`
for `webui`), and the daemon is restarted through its own init script. `le-dev`
then checks that the running process is the pushed build.

**Undo.** `le-dev revert [name...]` unmounts and restarts. A reboot does the
same, because nothing is written to the Echo's storage: the signed system and
`/data` are never touched.

**Guards.** It refuses an Echo that is not running a debug build (no
`/etc/libreecho/ssh-debug-root`), and refuses while an update is installing or
waiting to reboot or confirm (`/data/libreecho/update/install.lock`, or an
update `state` other than `installed`). `--force` skips the update check only.

## Limits

* Core daemons only: web, logd, networkd, timed, timerd, watchdogd, audiod,
  micd, ledd, buttond, radiod, btd, airplayd, esphomed, mdnsd, plus `webui`.
  `waked`, `ttsd` and `soundd` ship in signed feature payloads and need the
  TFLM and ONNX Runtime prefixes; they are not supported yet.
* Init scripts and config defaults are not pushed: change those with a real
  build.
* The web UI's build identity shows your commit, marked dirty.
* Dev and debug Echos only. Never use this on an Echo you rely on.

## Echo-canceller test capture

`le-dev aec-capture [SECONDS]` (default 20, at most 60) asks waked to record
what its echo canceller sees: the microphone beam, the playback reference it
used and its output (what the wake engine hears). Start music on the Echo
first. The capture is copied to `.le-dev/aec/<time>/` with waked's live AEC
status and analysed by `tools/dev/aec_analyze.py` (needs `pip3 install numpy`):
echo removed in dB, where the echo sits against the reference (about 10 ms when
the alignment works) and how much echo is left. It also writes `mic.wav`,
`reference.wav` and `output.wav` to listen to.

This needs a waked that has the capture (LibreEcho-UI after the
wake-during-music change). waked ships in the signed wakeword feature payload,
so `le-dev push` cannot replace it yet; it arrives with a dev build.

Live numbers without a capture: `le-dev ssh cat /run/libreecho-audio/waked-aec.status`
(`erle_db`, `echo_peak_ms`, `holdback_ms`, `delay_moves`; refreshed every 10 s).
