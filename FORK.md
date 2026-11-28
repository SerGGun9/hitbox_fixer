# Hitbox Fixer, serggun fork

Fork of [Garey27/hitbox_fixer](https://github.com/Garey27/hitbox_fixer) (branch `experimental`, commit `3238205`).
The goal: the server hitbox of every player is where the shooter saw the model.

Tested on Windows: ReHLDS 3.15.0.896-dev, ReGameDLL 5.30, Metamod-r 1.3.0.149, AMXX 1.10, ReAPI 5.29,
YaPB bots, CS 1.6 client `steam_legacy` (build 8684). The commit messages explain every change in detail.

## What changed

| Version | Change |
| --- | --- |
| 2.0.3.2 | Legs (gait) turn per client frame from the usercmd durations, like the client, instead of once per packet. Needs ReHLDS (`SV_EstablishTimeBase` hook); plain HLDS keeps the old timing. |
| 2.0.3.3 | MSVC vtable layout for the ReHLDS interfaces when built with a GNU-ABI compiler (zig/mingw). |
| 2.0.3.4 | `hbf_gait_log`. |
| 2.0.3.5 | Position interpolated on the packet send time and only on states really sent in the last 64 packets. |
| 2.0.3.6 | Only players the packet carried go to the history (out of PVS / `EF_NODRAW` states hold leftovers of other entities); `hbf_mark`. |
| 2.0.3.7 | The death pose (legs snap to the body) is decided on the sequence the client draws, not the newest one: no wrong turn speed after a respawn. |
| 2.0.3.8-9 | hitbox_vis data rides inside the regular packet (a packet of its own took a sequence number: jerky interpolation, wrong ping). Only the hitbox bones, the player nearest the crosshair first, not counted toward the rate. |
| 2.0.3.10 | Test switches `hbf_anim_drawn`, `hbf_lerp_shift`. |
| 2.0.3.11 | The client views one update interval past the newest packet (measured with `hbf_lerp_shift`: best +10 ms at 101 upd/s, follows the update rate). |
| 2.0.3.12 | Upper body frame from the player's own params (was taken from the last bone setup, another player); the 0.2 s blend out of the previous sequence really uses the old sequence at its last frame; animation clock = the same moment as the position. |

## Cvars (`dist/hbf.cfg`, can be changed at runtime)

| Cvar | Default | Meaning |
| --- | --- | --- |
| `hbf_enabled` | 1 | The fix itself. |
| `hbf_gait_clientframes` | 1 | Legs per client frame (ReHLDS only). 0 = original timing. |
| `hbf_lerp_packet` | 1 | View time = newest packet + one update interval. 0 = old timing. |
| `hbf_debug` | 0 | Data for hitbox_vis.asi: 1 = params, 2 = hitboxes. Testing only. |
| `hbf_gait_log` | 0 | Gait events to `hbf_gait.log` next to the plugin; 2 = plus a snapshot every second. Testing only. |
| `hbf_anim_drawn` | 0 | Test: 1 = animation from the drawn state (tested worse, the client uses the newest). |
| `hbf_lerp_shift` | 0 | Test: shifts the view time by N ms. Changes the real hit registration, keep 0. |

Client command `hbf_mark` (with `hbf_gait_log` on) marks the moment in the log. Bind it together with a screenshot:
`bind F6 "hbf_mark; snapshot"`. The log keeps the events before the mark, so pressing a bit late is fine.

## hitbox_vis.asi

Debug only, the hit registration does not depend on it. Red = the server hitbox for the client's view at the command
the server answered last; green = the client's own hitbox at that command (history, so it lags the model by about the ping).
Red and green are the comparison that matters. With several players only the one nearest the crosshair fits into the packet.

## How it was tested

1. Standing bot, spawns: red on green (`hbf_mark` on every crooked spawn, log + screenshot).
2. Running bot seen from the side: tuned `hbf_lerp_shift` until red lay on green, then checked 101/60/30 upd/s and `ex_interp` 0.1/0.05.
3. Animation changes (crouch, jump, shooting, reload, plant): red changes pose together with green.

## Known limits and open points

- Legs can differ by 1-2 degrees after a turn: the client turns them by its exact frame time, the server knows it in whole ms.
- Server pause: the world is frozen and commands are cleared (no shooting); the client keeps animating, so green moves and red does not.
  After unpause they should match again within a second; if not, mark it.
- Rare: a crooked spawn or legs not reaching the angle after crouch + turn (2-3 per hour of tests). Catch with `hbf_gait_log 1` + `hbf_mark`.
- Not fixable server-side: packet loss (client extrapolates), ping above `sv_maxunlag`, client hitches.

## Build

Linux, for Windows: `pip install ziglang`, cmake, ninja, then `tools/zig-win32/build.sh` -> `build-win32/bin/hitbox_fix_mm_i386.dll`.
Rename it to the name metamod's plugins.ini uses. `.github/workflows/build.yml` runs the same build on GitHub
(artifact per push to any branch, zip attached to a release on a tag). MSVC builds were not checked: upstream code fails
on the current MSVC (`__builtin_bswap*` in `include/cssdk/common/mathlib.h`).
`dist/vis/hitbox_vis.asi` is the upstream visualizer binary, shipped in the release zip.

`tools/hbf_log_summary.py hbf_gait.log` prints one line per logged gait update.
