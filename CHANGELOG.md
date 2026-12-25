# Changelog

All notable changes to the `hako-powerboard` driver, tracked in
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/) form.

## [0.4.0] — Unreleased

### Changed

- **Needs Linux 6.6 or newer.**
- **Reads return at once.** The sensors are polled in the background. A fan
  read used to wait a second for the board, and held up everything else.
- One lost reply no longer makes a read fail. After `update_interval` + 8 s
  without a good reading, reads return `ETIMEDOUT`.
- `update_interval` is now the pause between two polls.
- DKMS gets a root-owned copy of the source instead of a link to the checkout.
  `make install` builds for every kernel with headers and removes old versions.
- The driver sets the default speeds when it loads, as HakoFoundry does.
- `jumper_mode` is polled, and a change of the fan switch is logged once.
  `pwm*` writes no longer log a warning each time.
- Writing `default_pwm*` skips the EEPROM if the value is already there.

### Fixed

- A fan command the board never confirmed was reported as done. It is now sent
  again once, and then fails with `ETIMEDOUT`.
- A late reply could be taken for the answer to the next command, showing power
  values as fan speeds, and stay one behind.
- USB receive errors were retried in a tight loop, a stalled endpoint was never
  cleared, and one failed restart left the driver deaf until it was reloaded.
- After system sleep, setting one row put the other two at their defaults.
- A real Arduino Leonardo lost its `/dev/ttyACM*` for good.
- HW 2.2 / 2.3: shunt 4 read 1 W low from about 102 W up, because rows were
  missing from the offsets table, and values halfway between two 12 W steps
  used the wrong row (12 W off on shunt 3 at exactly 150 W). The note below
  that the table matched HakoFoundry "byte-for-byte" was wrong.

### Added

- Tests: the power calibration against 1,600 results from HakoFoundry's code,
  and the driver in a VM against a simulated board. Both run in CI, along with
  builds on Linux 6.6 and newer.

### Removed

- The kernel-tree documentation and `MAINTAINERS` entry. Getting the driver
  into the kernel is no longer a goal.

## [0.3.0] — 2026-05-28

Reliability and cleanup release. No ABI or feature changes; existing sysfs
attributes behave identically. Verified on HW 2.5 / FW 2.5 hardware.

### Fixed

- **Query/response cross-talk after a timeout.** `hako_query_locked` now
  drains any stale completion (via `try_wait_for_completion`) before
  `reinit_completion`, so a reply that arrives late during the idle gap after
  a timed-out query can't satisfy the next query's wait. Also removes the
  data race between `rx_complete`'s `complete()` and the unlocked store in
  `reinit_completion`. (A reply arriving mid-wait is still indistinguishable —
  the text protocol has no sequence tag — but that window is far narrower.)
- **Redundant USB round-trips under concurrent reads.** `hako_refresh_fan`
  and `hako_refresh_power` now perform the cache-staleness check and the
  cache update both under `xfer_lock` (matching `hako_refresh_pwm`), so two
  readers racing past a stale deadline no longer each issue a query.
- **Signed/unsigned comparison** in `hako_send_cmd` (`actual != len`) that
  could trip `-Wsign-compare`; now `actual < 0 || (size_t)actual != len`.

### Added

- `test/sanity_check.py` — assert-based smoke gate for RPM / PWM / power,
  including a `pwm1` write/read-back round trip; exits non-zero on failure.
- `test/check_dmesg.sh` — scans the kernel log for hako error/warning lines.

### Verified

- The HW 2.2 / 2.3 multivariate `MANUAL_OFFSETS` table (including the
  `shunt-3 / 144 W → [0, -2, -11, 0]` outlier) was confirmed byte-for-byte
  against HakoFoundry's `powerboard.py`; the `-11` is faithful, not a typo.
- Builds and runs on **Linux 7.0** (tested on 7.0.7): DKMS auto-rebuilt across
  the kernel upgrade with no warnings and no source changes; module loads,
  binds, and passes the `test/` sanity checks on HW 2.5 / FW 2.5.

## [0.2.0] — 2026-04-30

First packaged release. v0.1 was an internal milestone (read-only fan
plus PWM read/write) that landed in the repository but was never tagged.

### Added — hwmon class device

- `power[1-4]_input` (microwatts) with per-rev calibration:
  - HW 2.0 — linear, slope = 3.574, intercept = -1.375
  - HW 2.1 — linear, slope = 3.284, intercept = -1.069
  - HW 2.4+ — linear, slope = 925.25, intercept = 0
  - HW 2.2 / 2.3 — 4 × 11 multivariate regression matching
    HakoFoundry's `_calculate_wattage_22` exactly (verified against
    Foundry's float reference on 10 test vectors)
- `power[1-4]_label` — `Shunt 1` … `Shunt 4`
- `update_interval` — RW chip attr exposing the per-class cache TTL
  (milliseconds, range 100–60000, default 1000)
- `pwm[1-3]_enable` is now writable (accepts `1` for manual mode; rejects
  other values with `-EOPNOTSUPP`)

### Added — interface-device attrs (under `/sys/bus/usb/devices/<bus>-<port>:1.1/`)

- `default_pwm[1-3]` (RW, 0–255) — EEPROM-stored boot-time PWM, equivalent
  to HakoFoundry's "Default Fan Speed" settings page. Read maps to `P:`,
  write maps to `F:`. Writing also restores live PWM via a follow-up `U:`
  so the running fans aren't disturbed.

### Added — operational

- DKMS package (`PACKAGE_VERSION="0.2.0"`)
- udev rule (`udev/99-hako-powerboard.rules`) to rebind the device's CDC
  Data interface from `cdc_acm` to `hako_powerboard` whenever cdc_acm
  binds it. Treat installation as a one-way migration step — incompatible
  with HakoFoundry running concurrently.
- Top-level `Makefile` with `install` / `uninstall` / `dkms-install` /
  `install-udev` targets. `make install` is a one-shot deploy that pulls
  the udev rule into `/etc/udev/rules.d/` and registers + builds the module
  via DKMS against the working tree (symlinked into `/usr/src/`).
- Safety push on disconnect: before deasserting DTR, the driver issues
  `U:` with the EEPROM defaults so fans land in the user-configured safe
  state on `rmmod` / DKMS reinstall. Uses `usb_driver.soft_unbind = 1` to
  keep the interface alive across teardown.
- Rate-limited `dev_warn_ratelimited` when `pwm[N]` is written while the
  jumper says motherboard owns PWM (writes are silently ignored at the
  hardware level in that mode).

### Added — driver internals

- USB driver matching VID/PID `2341:8036` filtered to interface class
  `USB_CLASS_CDC_DATA`
- Probe-time discrimination: send `V:`, parse `<hw>,<fw>,<location>`,
  return `-ENODEV` on parse failure so `cdc_acm` gets the device back if
  the underlying device is a real Arduino Leonardo
- DTR/RTS assertion via `SET_CONTROL_LINE_STATE` on the CDC Comm interface
  before the first query (Arduino's CDC firmware ignores serial input
  without DTR)
- Per-device DMA-safe TX scratch buffer (`devm_kzalloc`); `hako_send_cmd`
  copies into it before `usb_bulk_msg`
- Per-class jiffies cache for fan / power readings; PWM cache becomes
  authoritative after the first `P:` read (because `P:` returns the
  EEPROM-stored value, not the live `U:`-set value)
- Quirks bitfield encoding: `FW22_U_INVERT`, `FW23_P_INVERT`,
  `J_INVERT_PRE25` (canonicalizes `jumper_mode` to "1 = firmware-active"
  regardless of hw rev)

### Notes

- `pwm[1-3]_label` is intentionally absent: `HWMON_PWM_LABEL` is not in
  Linux 6.19's `linux/hwmon.h` enum. Add it when targeting a kernel where
  the slot was added.
- Cooling-device class binding is not implemented; users wire their own
  fan-curve daemon (fancontrol, thermald) to `pwm[1-3]`.
