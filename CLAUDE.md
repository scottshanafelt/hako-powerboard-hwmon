# CLAUDE.md

Guidance for Claude Code when working in this repo.

## What this is

A Linux kernel `hwmon` driver for the HakoForge Hako-Core Powerboard (USB CDC ACM, VID/PID `2341:8036`), packaged with DKMS and a udev rule. Getting it into the kernel tree is not a goal.

**Read `docs/design.md` first:** the protocol, the differences between revisions and the reason for each decision. `docs/reference.md` is for users.

## License — non-negotiable

GPL-2.0-or-later. Per-file SPDX `// SPDX-License-Identifier: GPL-2.0-or-later`. C source uses `MODULE_LICENSE("GPL v2")` (kernel's recognized string for GPL-2.0-compatible). Do **not** switch to GPL-3.0 — kernel modules must be GPL-2.0-compatible to resolve `EXPORT_SYMBOL_GPL` symbols (every hwmon/USB API the driver needs). The `LICENSE` file holds canonical GPLv2 text on purpose.

## Build and test

- `test/run_power_test.sh` - power calibration, any OS.
- `test/vm/run.sh` - builds the driver and runs it in a VM against a simulated board (`test/vm/fakeboard.c`). Needs Docker, works on macOS, takes a minute. **Run it for every driver change**, and add a check to `test/vm/init` for every bug fixed: the simulated board can lose, delay and fail replies.
- CI also builds on Linux 6.6 with warnings as errors.
- On a machine with a board: `sudo make install`, stop the fan controller, reload the module, start it again, `sudo test/sanity_check.py`.

## Conventions

- Linux 6.6 is the oldest supported kernel. No compatibility code for older ones.
- `src/hako_power.c` has no hardware access, so that it can be tested in userspace. Keep it that way.
- Live speeds go through `U:`, never `F:`: that wears out the EEPROM.
- Everything sent to the board goes through `hako_transact()` with `xfer_lock` held.
- Readers must not take `xfer_lock`: `T:` holds it for a second.
- The version is in `dkms.conf` and `MODULE_VERSION`; change both.
- `.mcp.json` is gitignored. Do not commit it.

## fan2go integration notes (if you choose to use fan2go for fan control)

This driver is a generic hwmon producer; userspace can use `fancontrol`, `fan2go`, custom scripts, etc. The notes below come from a real fan2go deployment and are worth knowing if you go that route — none of this is intrinsic to the driver.

- **Default `controlAlgorithm` is PID and can oscillate** with the PWM↔RPM map fan2go calibrates for typical disk-shelf fans — PWM bounces between target and 100% every ~10 s. Add `controlAlgorithm: { direct: {} }` per fan to write the curve PWM through the PWM map without RPM-based feedback. Don't go back to PID without re-tuning P/I/D gains.
- **`steps:` value units are subtle.** Keys are temperatures (°C); values are strings — bare integers are raw PWM (0-255), `40%` is a percentage. Curves expressed as `35: 40` look reasonable but mean "at 35°C, write PWM 40 (≈16%)" which is below typical `startPwm`, so the fan never starts. Use `%` notation to express Foundry-style 40-100 % curves.
- **First-run calibration takes ~10 min** per fan: fan2go sweeps PWM 0→255 to learn each fan's RPM response on first start, regardless of explicit `startPwm`/`minPwm`. Disks/CPU are without active cooling during the sweep. Cached in `/var/lib/fan2go/fan2go.db`; subsequent restarts are instant.
- **Below first knee, linear curves clamp to the first step's value** (not extrapolated). Above the last step, clamp to the last step's value. So a curve `35: 40%, 45: 80%, 50: 100%` returns 40 % for any temp ≤ 35 °C.
- **`function: maximum` aggregation works** as you'd expect — evaluates each sub-curve and returns the max. Useful for "this fan wall cools several things; drive it from whichever is hottest."
