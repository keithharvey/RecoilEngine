# Read-only trace build of Recoil 2026.09.03, trace format 2

This branch is the exact upstream tag `2026.09.03`
(`8688dcc2690a8db4e6624dd516ef5da8cf3c5ec8`) plus the read-only trace hook commits. It is the corresponding source for
the `spring-headless` binaries published at
`https://cdn.battleloom.com/engines/recoil-trace/2026.09.03-t2/`. Format 1
(no aircraft or weapon streams) is branch `trace/2026.09.03`, published
at `.../recoil-trace/2026.09.03/`. Recoil is
GPL v2 or later; so is this patch.

## What the patch adds

Two new files, `rts/System/Sync/ReadOnlyTrace.{h,cpp}`, and observation
hooks in six existing files:

- `rts/System/GlobalRNG.h`: every synced RNG seed and draw, with the
  caller's `std::source_location` (a defaulted trailing parameter; no call
  site edited, no member added, nothing emitted for the unsynced RNG).
- `rts/Sim/Path/QTPFS/PathManager.cpp` and
  `rts/Sim/Path/QTPFS/Utils/SyncUpdatedPathsSystemUtils.h`: synced path
  requests and completions (raw, partial, full, failed, immediate) with their
  waypoints as exact binary32.
- `rts/Sim/MoveTypes/GroundMoveType.h` and `rts/Game/Game.cpp`: a `friend`
  declaration and an end-of-`SimFrame` snapshot of private ground movement
  state (path ids, speeds, heading, waypoints, state flags).
- `rts/Sim/MoveTypes/AAirMoveType.h`, `StrafeAirMoveType.h`,
  `HoverAirMoveType.h`, `rts/Sim/Weapons/Weapon.h`, `Cannon.h` and
  `BombDropper.h`: a `friend struct ReadOnlyTrace::Access` declaration, so
  the end-of-`SimFrame` pass can read private aircraft flight state and
  weapon aim state (wanted and requested direction, error vector and its
  step, target position, reload, salvo, cannon and bomb internals).
- `rts/System/CMakeLists.txt`: builds the new file.

Tracing is off unless an environment variable names an output file:
`RECOIL_TRACE_RNG`, `RECOIL_TRACE_QTPFS`, `RECOIL_TRACE_GMT`,
`RECOIL_TRACE_AIR`, `RECOIL_TRACE_WPN`. Frame filters: `RECOIL_TRACE_WINDOW`
and per-stream `RECOIL_TRACE_<STREAM>_WINDOW`, each `all` or
`start:end[,start:end...]` (inclusive). Output is little-endian binary
(magic `RTRNG01\0`, `RTQTP01\0`, `RTGMT01\0`, `RTAIR01\0`, `RTWPN01\0`).
The weapon stream writes a slot only when it changed, beyond the per-frame
error vector step (`errorVector += errorVectorAdd`), which readers replay.
Record layouts are written out in `rts/System/Sync/ReadOnlyTrace.cpp`.

## Read-only guarantee and how it is checked

The hooks only read: no synced variable is written, the RNG draw order and
object layouts are unchanged, and no `/cheat` or config change is needed.
Each release is gated by replaying two complete demos with the stock and the
traced build and comparing `Spring.GetPrevFrameSyncChecksum()` on every
frame. For 2026.09.03 format 2: 0 differences over 97,310 frames on Linux and
the same 97,310 frames with the Windows build under Wine; identical QTPFS
checksums and winners; all five traces byte-identical between Linux and
Windows.

## Build recipe

Built with the official `docker-build-v2` containers, pinned by digest:

| Platform | Container |
| --- | --- |
| amd64-linux | `ghcr.io/beyond-all-reason/recoil-build-amd64-linux@sha256:31b3667ba0d37620b4ad9b45d1840c8d3e95317f2b233044d2e17697ce8fe61d` |
| amd64-windows | `ghcr.io/beyond-all-reason/recoil-build-amd64-windows@sha256:3ba630ac0c181a95dde522c3a4a81df2302914c7c4e6674e6bde0d4f6bf058ef` |

```bash
git clone --branch trace-t2/2026.09.03 https://github.com/keithharvey/RecoilEngine.git
cd RecoilEngine
git submodule update --init --recursive
docker-build-v2/build.sh --configure linux -DAI_TYPES=NONE -DBUILD_TESTING=OFF
docker-build-v2/build.sh --compile -j 4 linux -t install-spring-headless
docker-build-v2/build.sh --configure windows -DAI_TYPES=NONE -DBUILD_TESTING=OFF
docker-build-v2/build.sh --compile -j 4 windows -t install-spring-headless
```

With BAR-Devtools, check out this branch in its `RecoilEngine` folder and
run `just engine::build`.

Run the result with `SPRING_DATADIR=<BAR data dir>:<engine dir>` (`;` on
Windows) and an isolated `--write-dir`, so the BAR install is never
written to.
