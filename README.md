# TES Travels: Shadowkey

A decompilation project for **The Elder Scrolls Travels: Shadowkey**
(Vir2L Studios, 2004), targeting the retail Nokia N-Gage release — and a
playable PC port built from what it found. This repository carries the
**PS Vita** port of that port; its releases here are VPKs.

> **Version 1.0.0 — complete.** The whole game is playable from the opening
> in Azra to the end of the Crypt of Hearts, on its original data and its
> original rules, with the port's extras below. More is possible and may come
> later, but this is a finished release.

## Authors

- **Loki D.S.** ([LokiDSx](https://github.com/LokiDSx)) — the PS Vita port,
  performance work and releases in
  [LokiDSx/TES-shadowkey-PSVIta](https://github.com/LokiDSx/TES-shadowkey-PSVIta).
- **ing156** ([ing156](https://github.com/ing156)) — co-author of the port.
- **samioan** ([samioan](https://github.com/samioan)) — the original PC port,
  [samioan/shadowkey-remastered](https://github.com/samioan/shadowkey-remastered),
  which this project is built on.

## Playing it

### PS Vita (this repository's releases)

Grab `shadowkey-gxm.vpk` from [Releases](../../releases) and install it on a
jailbroken Vita with VitaShell. It does not include the game, and cannot —
the game is Bethesda's and the font it draws with is Nokia's. Both are
yours to supply.

#### Putting the game data on the card

With the memory card mounted (VitaShell: open any folder and press
**Select** for USB, or use its FTP mode), build this tree on `ux0:`:

    ux0:data/shadowkey/
      game/        the CONTENTS of the N-Gage install's system/apps/6r51
                   -- StringTable.eng, 6r51.app, the .s scripts, the zones
                   and the rest, sitting directly in game/: copy the 6r51
                   folder and rename it, or open it and copy what is
                   inside
      game-rus/    optional, Russian: a copy of game/ with the Russian
                   overlay's files from System/Apps/6R51 written over it
      fonts/       Ceurope.gdr -- without it the game still runs, on
                   placeholder glyphs

`ux0:data/shadowkey/language.txt` holding `eng` or `rus` picks the tree at
boot; **Options → Select Language** writes it, so nothing needs editing by
hand. Saves, `dragonstar.set`, `pc_settings.cfg` and the log land beside
them, and `ux0:data/shadowkey/` itself is created on the first launch.

Without the data the game says where it looked: the log line
`shadowkey-port: no game data found` prints the path it wanted.

**Port Settings → Frame Rate** picks how often the 3D view is drawn:
**15**, **17**, **20** or **25 FPS** (25 by default). The simulation keeps
its original 40 ms tick either way -- the choice only paces the drawing,
and the lower rates show the frames between ticks with the camera
interpolated. 25 draws each tick directly and is the smoothest; 15 gives
the most headroom.

Optional but recommended: [CapUnlocker](https://github.com/GrapheneCt/CapUnlocker),
the kernel plugin that lets game apps use the Vita's system-reserved fourth
CPU core. The render worker asks for that core at start-up; with the plugin
it gets its own, and without it the call is simply refused and the worker
keeps running on the three user cores -- the game runs either way.

### Controls

**PS Vita controls** — left stick walks and sidesteps, right stick turns
and looks; the buttons are the game's own actions, so they follow whatever
you set in **Options → Customize Controls**:

| | |
|---|---|
| Left stick | walk forward / backward, sidestep |
| Right stick | turn left / right, look up / down |
| D-pad `←` / `→` | turn left / right |
| D-pad `↑` / `↓` | cycle what is in the right / left hand (in menus: move the selection) |
| Cross | use — doors, people, chests, pickups; confirm in menus |
| Circle / Start | open the menu (Save Game is there); back in menus |
| Square | character manager — inventory, spells, stats |
| Triangle | jump |
| L / R | attack with the left / right hand |
| Select | map |

**Port Settings** — the page in **Options**, reached from both the main
menu and the in-game menu, in the order it lists them:

- **Resolution** — the 3D view drawn at 1× (the original 176×208) up to
  6×, or *Auto* to fill the screen. The HUD, menus and sprites keep their
  original pixels.
- **Aspect Ratio** — widescreen: 4:3, 16:10, 16:9, 21:9, or *Auto* to fill
  the screen. The view widens at the same height, so nothing is stretched —
  you simply see more to each side. The compass banner stays centred, the
  vitals move to the left edge and a weapon to the right; menus keep their
  original shape.
- **Minimap** — ON/OFF: the port's corner map at the screen's left edge,
  On by default; Off leaves the full map at **Select** as the only one.
- **Auto Center** — ON/OFF: the camera's pitch eases back to level on its
  own; Off, it holds the angle you left it at. Off on a clean install.
- **Look Speed** — the vertical look's rate as a percent of the engine's
  own: 50% to 400%, **200%** by default — the device's stick reads slow
  at the original rate.
- **God Mode** — ON/OFF: no damage reaches the player — a creature's swing,
  an arrow, a trap, a fall, lava, a poison and the scripts' own damage all
  stop at one gate, while healing still gets through.
- **Invisibility** — ON/OFF: creatures never notice or chase you — an
  existing chase is dropped at once, and no creature acquires you or fires
  its OnDetect line. The world draws exactly as it always did.

**Fog** is no longer a row on this page: its value still lives in
`pc_settings.cfg` and still applies — it is the floor the Vita's
adaptive fog steps from — but nothing on screen edits it.

**Multiplayer** — the N-Gage's two-player Bluetooth co-op, carried over a
local network: one player hosts, the other finds the game or types its
address, and both play through the campaign together.

Building it yourself: `port\build.bat` for the everyday PC build (then
`port\run_tests.ps1` from the repository root), or `port\build_dist.bat` for
the shipping one. The Vita VPK is the same CMake project under VitaSDK —
configure with `-DCMAKE_TOOLCHAIN_FILE="$VITASDK/share/vita.toolchain.cmake"`
and the offline Cg compiler in `SK_PSP2CGC`, then build the `shadowkey-vpk`
target (a full configure line is in
[`port/tools/render-autotest/README.md`](port/tools/render-autotest/README.md)).
To put the game files on a mounted memory card, `port\install_vita_data.ps1`
copies both language trees and the fonts for you. See
[`docs/PORT_ROADMAP.md`](docs/PORT_ROADMAP.md) — the
port's authoritative record, milestone by milestone.

## The target

The install image (`The-Elder-Scrolls-Travels-Shadowkey_N-Gage_.../`, kept
out of git — see `.gitignore`) is a Symbian OS 6.1 filesystem dump, not a
disc/ROM image. Inside it, exactly one file is the actual game:

- **`system/apps/6r51/6r51.app`** — a Symbian **E32Image** ARM binary (not
  ELF, not PE). This is the whole decompilation target. See
  [`docs/E32IMAGE_FORMAT.md`](docs/E32IMAGE_FORMAT.md) for the file format
  itself (there's no public Symbian E32Image spec and no existing Ghidra
  loader for it, so this had to be worked out from the format's own
  `E32IMAGE.H` and verified against this binary's actual header bytes).

Everything else in the image is either:
- stock Symbian/N-Gage platform middleware (`system/libs/*.dll`:
  `ogles.dll`, `http.dll`, `ssl70.dll`, etc.) — out of scope, and
- [SimKin](http://simkin.co.uk/) script source (`system/apps/6r51/*.s`,
  imported by `6r51.app` via `simkin.dll`) — plaintext dialogue/menu/AI
  scripts, already human-readable, not a decompilation target.

## Structure

- `docs/` — format notes and the project roadmap. Start with
  [`docs/ROADMAP.md`](docs/ROADMAP.md) for current status, then
  [`docs/E32IMAGE_FORMAT.md`](docs/E32IMAGE_FORMAT.md),
  [`docs/COMPILER_TOOLCHAIN.md`](docs/COMPILER_TOOLCHAIN.md), and
  [`docs/IMPORT_NAMES.md`](docs/IMPORT_NAMES.md).
- `tools/` — `e32image.py` (header/import/export parsing + code
  extraction), `resolve_imports.py` (structural import call-site
  resolution), `parse_symbian_lib.py` + `resolve_import_names.py` (real
  import names from a period SDK), `fingerprint_compiler.py` (GCC vs.
  RVCT/ADS detection). See [`tools/README.md`](tools/README.md) for usage.
- `shadowkey/` — the actual decomp project: `ghidra/` (Ghidra project,
  regenerable, plus its `scripts/`), `extracted/` (code section +
  load-address metadata pulled from `6r51.app`, regenerable),
  `import_names.json` (tracked — small derived data, not a copy of any
  SDK; see `docs/IMPORT_NAMES.md`).

## Status

**v1.0.0 — complete.** The port runs the whole game: every zone, every
quest, the shops, guilds and trainers, the traps and their saving throws,
the boss fight and the ending, character creation through to the credits,
saving and loading in the original save format, and two-player co-op. It
was built over 140 milestones, each recorded in
[`docs/PORT_ROADMAP.md`](docs/PORT_ROADMAP.md) with the decompiled function
it came from; [`docs/ROADMAP.md`](docs/ROADMAP.md) tracks the
reverse-engineering behind it.

How it got here:

- **Phase 1 — static analysis.** The E32Image format fully parsed, the code
  section in Ghidra with clean auto-analysis, all 415 import call sites
  resolved (319 to real names), and the toolchain identified (GCC, plus one
  vendored ARM RVCT/ADS library).
- **Phase 2 — decided: behavioral reverse-engineering**, not byte-exact
  recompilation. The goal is a PC port, and matching two period compilers
  byte for byte buys that goal nothing. See
  [`docs/ROADMAP.md`](docs/ROADMAP.md#phase-2--decompilation-strategy-decided--behavioral-re-not-byte-exact).
- **Phase 3 — the port.** Starting from the 40ms `CPeriodic` game loop
  ([`docs/RENDER_LOOP.md`](docs/RENDER_LOOP.md)), every system the game uses
  was decompiled and rebuilt as ordinary C++ around the real SimKin scripts,
  checked against the shipped data by a suite of 118 tests.

**What could still come.** The game is finished as the N-Gage shipped it;
further PC extras (more renderers, platforms beyond Windows, mod support)
are possible, but nothing is required for a full playthrough.
