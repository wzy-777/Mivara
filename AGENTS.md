# AGENTS.md

Mivara (幻屏): C++17 LAN screen-mirroring / wireless second monitor. Cross-platform (Windows / Linux X11 / macOS). Sources live under `src/` grouped by module (`core/ net/ capture/ codec/ kvm/ transfer/ update/ ui/`), with the three entry points `sender.cpp`, `receiver.cpp`, `app.cpp` at the root; one `makefile`.

User docs: `README.md` / `README_EN.md` are the short landing pages; long-form documentation lives in `docs/zh/` and `docs/en/` (index: `docs/README.md`, screenshots in `docs/assets/`).

## Docs sync rules

- Any edit to `README.md` must be mirrored in `README_EN.md`, and vice versa.
- Every `docs/zh/<page>.md` has a `docs/en/<page>.md` twin with the same heading order, tables and code blocks; edit both.
- Keep the README anchors exact: badges link to `#环境要求` / `#requirements`, and the SmartScreen anchors depend on those headings.
- Terminology: say 「扩展 / Extend」 for the real extended desktop (virtual-display mode); no "真·扩展屏 / True extend" qualifiers.

## Build

```bash
make fetch-ffmpeg     # download the pinned LGPL FFmpeg shared build into tmp/ffmpeg-lgpl (required before building sender/receiver)
make                  # portable build: bin/sender, bin/receiver, bin/app (+ bin/stitchcap.exe on Windows)
make NATIVE=1         # local-only host-tuned build (-march=native) — never package/distribute
make sender           # one binary (also: receiver, app)
make debug            # -g -O0 -DDEBUG — note: runs clean first, full rebuild
make run              # run the GUI from bin/
make run-sender       # run bin/sender directly
make run-receiver     # run bin/receiver directly
make check            # env/source self-check (the only "verification" step)
make install-deps     # apt/dnf/pacman/brew + MSYS2
# On Windows, make also runs copy-dlls, which copies the mingw64 runtime DLL closure into bin/.
make package-linux    # Linux host only: portable tar.gz + .deb + SHA256SUMS-linux.txt
```

Linux release packages are built by CI (`release-linux.yml`) from the pushed tag and uploaded together with the Windows installer; `release.sh` drives this automatically (`--no-linux` opts out). Details: [installer guide](docs/agents/installer.md).

- **Default build flags are portable**: `-O3 -march=x86-64 -flto` on x86_64, `-O3 -flto` on other architectures. `-march=native` is opt-in through `make NATIVE=1` (or an explicit `OPT_FLAGS=…`) for local use only — such binaries may use instructions (e.g. AVX-512) missing from other CPUs and crash with `STATUS_ILLEGAL_INSTRUCTION` (`0xC000001D`). The makefile writes `bin/portable.stamp` only for the default portable flags; `NATIVE=1`/custom `OPT_FLAGS` remove it, and `installer/Mivara.iss` plus the release scripts refuse to package without it. Changing flags also forces a full object rebuild, and `make clean` removes all of `bin/` (no stale local artifacts/DLLs can leak into a package). Never distribute a `NATIVE=1` build.
- Binaries + runtime DLL closure output to `bin/`; objects go to `build/`.
- FFmpeg must be the pinned LGPL-3.0-or-later shared build fetched by `scripts/release/fetch-ffmpeg.sh` into `tmp/ffmpeg-lgpl` (no x264/x265/GPL components). Do not link the MSYS2 or distro FFmpeg packages; `make fetch-ffmpeg` / `make clean` leaves `tmp/ffmpeg-lgpl` intact.
- `src/update/tweetnacl.c` is the only C source (gcc); all other sources are C++17 (g++). Do not edit the vendored C file or make it non-C.
- Makefile header deps are listed manually (see `Header Change Tracking Maps` block). `make check` keeps a second hand-written source list (the `check:` target). Add new or renamed sources/headers to both, or builds go stale / `make check` reports MISSING.
- SDL flags are added only to the `app`/`receiver` objects and to `theme.o` (`OBJ_APP OBJ_RECEIVER OBJ_THEME` — theme.h pulls in `<SDL2/SDL.h>`, and theme.o is linked into `app` only). Never add them to `sender` — pkg-config sdl2 cflags contain `-Dmain=SDL_main`, which breaks sender's link since it has no SDL2main.
- No CMake, no test suite, no lint/format/typecheck config; do not invent test commands. CI lives only under `.github/workflows/`: `release-installer.yml` (Windows installer), `release-linux.yml` (Linux packages), `publish-release.yml` (publish from CI artifacts).

### Toolchain

- Windows: `make`/`g++` are not on PATH; run builds through MSYS2 bash with `OS=Windows_NT` exported. The makefile's whole Windows branch is keyed on `$(OS)`; without it, links silently lose all system libs (`-lws2_32`, `-lgdi32`, `-lsetupapi`, …) and there is no `.exe` suffix. The exact command for this machine is in `CLAUDE.local.md`.
- Git and `gh` are expected on PATH (or set `GH=`). If direct GitHub access is blocked, set `PROXY=<http proxy>`; `release.sh` only falls back to it after a direct attempt fails.
- Machine-specific notes stay in `CLAUDE.local.md` (gitignored) — keep this file portable.

## Task-specific maintainer guides

Read every guide that matches your task; they are authoritative project rules, not optional background.

| Change area | Required guide |
|-------------|----------------|
| Installer, packaging, releases, winget or signing | [Installer and release](docs/agents/installer.md) |
| Windows manifests, DPI, runtime DLLs, VDD or stitch input | [Windows specifics](docs/agents/windows.md) |
| Source wiring, CLI behavior, services, transfer | [Architecture](docs/agents/architecture.md) |
| Desktop GUI (`src/app.cpp`, theme, tray, config), updater | [Desktop UI and updater](docs/agents/gui.md) |
| Handshakes, packets, STAT/stdin channels, ports or discovery | [Protocol](docs/agents/protocol.md) |

- Link guides with plain Markdown links, never `@` imports: imports load every session, linked guides are read on demand.
- Keep each guide synchronized with the code it describes. Add detailed rules to the matching guide; reserve this file for cross-cutting constraints needed in every session.

## Repo hygiene (`.gitignore` is aggressive)

- Never commit: `test/` (local diagnostics — not a test suite), `build/`, `bin/`, `dist/`, `.mimocode/`, all `*.txt`, all `*.json`, `vdd/VDD Control.exe`, `vdd/VDD Control.pdb`, `vdd/vdd.zip` (>100 MB vendor binaries; download separately if needed), `.claude/settings.local.json`, `CLAUDE.local.md`.
- Consequence: any `*.txt`/`*.json` file you create will never be committed — use another extension for anything meant to be tracked. `res/` (manifest resources) IS tracked.
