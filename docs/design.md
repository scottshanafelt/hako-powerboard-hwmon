# Design

How the board talks, and why the driver is built the way it is. For the sysfs files and troubleshooting see [reference.md](reference.md).

## The board

An ATmega32U4 running an Arduino sketch, on USB as a CDC ACM serial device with the stock Arduino Leonardo IDs (`2341:8036`) and no serial number. It spreads 12 V from four PCIe inputs over the disk backplanes, drives three rows of PWM fans, counts one tach signal per row and measures the current through four shunts.

## Protocol

One command per line, one reply line per command, both ending in `\n`. The sketch ignores input until the host raises DTR, and handles one command at a time. Times and replies are from HW 2.5 / FW 2.5, captured with usbmon.

|Command|Reply|Takes|Meaning|
|-|-|-|-|
|`V:`|`2.5,2.5,1`|1 ms|hardware revision, firmware version, location|
|`P:`|`0,127,127`|1 ms|EEPROM default PWM, 0-255, as **row 2, row 3, row 1**|
|`T:`|`37,0,6`|**1 s**|tach pulses counted in one second, rows 1-3; × 30 = RPM|
|`W:`|`-18,1,1141,-30`|75 ms|signed ADC values, shunts 1-4|
|`J:`|`1`|1 ms|fan switch position|
|`U:a,b,c`|`New PWM updated.`|1 ms|set live PWM, 0-100, as **row 2, row 3, row 1**|
|`F:a,b,c`|`New PWM set.`|1 ms|the same, and store it in the EEPROM|

Things that are easy to get wrong:

- Replies do not say which command they answer.
- Nothing returns the live PWM. `P:` is always the EEPROM.
- `U:` and `F:` set all three rows at once.
- `F:` changes the live speeds too.
- The firmware has no watchdog. It keeps the last `U:` value through a DTR drop and a host crash, until it loses power.

### Differences between revisions

|Version|Difference|
|-|-|
|FW 2.2|`U:` takes 100 - percent (`F:` does not)|
|FW 2.3|`P:` returns 255 - value|
|before HW 2.5|`J:` 0 = powerboard, 1 = motherboard; HW 2.5 is the other way round|
|HW 2.0, 2.1, 2.4+|linear power calibration, each with its own constants|
|HW 2.2, 2.3|power from a regression over all four shunts, then a table of corrections|

Only HW 2.5 / FW 2.5 has been tested on a real board. The rest follows [HakoFoundry](https://github.com/HakoForge/HakoFoundry)'s `powerboard.py`.

### Power calibration

`src/hako_power.c` reproduces HakoFoundry's results. `test/power_vectors.csv` holds results from their code. When they change `powerboard.py`, run `test/gen_power_vectors.py` on it: a diff in the CSV is a change to follow. One deliberate difference: their corrections can take an idle shunt to -1 to -3 W, which the driver shows as 0.

HakoFoundry adds shunts 3 + 4 as "Section 1-2" and shunts 1 + 2 as "Section 3-4".

## Decisions

**A kernel driver, not a daemon.** Every hwmon tool then works with the board. Fan curves stay in userspace.

**DKMS only.** Not aimed at the kernel tree: the driver would have to claim an ID that belongs to every Arduino Leonardo.

**Linux 6.6 or newer,** for `guard()` and const channel info. Keep CI building on 6.6.

**Binding.** `cdc_acm` takes any CDC ACM device. When the driver is loaded first it owns the data interface and `cdc_acm` fails with -EBUSY, which is harmless. Otherwise the udev rule runs `hako-powerboard-bind`, which moves the data interface over, or gives a real Leonardo back. Probe tells them apart with `V:`.

**Reads never wait for the board.** `poll_work` runs `J:`, `W:` and `T:`, then pauses for `update_interval`. Fan commands get in between. A reading older than the interval + 8 s is an error, so one lost reply stays hidden and a dead board does not.

**Getting back in step.** After a timeout or a reply in the wrong format, the driver waits for 1.5 s of silence before the next command. Otherwise a late reply would be taken for the next answer, and every reply after that too.

**A fan command that is not confirmed is an error,** after one repeat. A fan controller must not believe in a speed the fans never got.

**The driver sets the defaults at probe.** The live speeds cannot be read, and `U:` needs all three.

**The driver leaves the defaults behind at unload,** because the board would hold the last speed for good. This needs `soft_unbind` in `struct usb_driver`; without it the USB core cuts the endpoints before `disconnect()`. A reboot does not unload drivers: there it is up to the fan controller (`fan2go` restores the speeds it found).

**USB buffers are allocated separately,** since USB transfers cannot use the stack.

## Files

|Path|What|
|-|-|
|`src/hako_main.c`|the driver|
|`src/hako_power.c`|power calibration, no hardware access|
|`udev/`|the rule and the hand-over script|
|`dkms-install.sh`|gives DKMS a root-owned copy of the source|
|`test/run_power_test.sh`|power calibration against HakoFoundry's results, any OS|
|`test/vm/run.sh`|the driver in a VM against a simulated board, needs Docker|
|`test/sanity_check.py`, `set_pwm.sh`, `read_hwmon.py`, `check_dmesg.sh`|on a machine with a board|
