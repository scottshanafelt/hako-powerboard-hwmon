# Reference

## hwmon files

In the `/sys/class/hwmon/hwmon*` directory whose `name` is `hako_powerboard`:

|File|Access|Meaning|
|-|-|-|
|`fan[1-3]_input`|read|RPM of rows 1-3, in steps of 30|
|`fan[1-3]_label`|read|`Row 1` to `Row 3`|
|`pwm[1-3]`|read, write|live speed of rows 1-3, 0-255. The board works in whole percent. Not stored in the EEPROM|
|`pwm[1-3]_enable`|read, write|always `1`, manual; the board has no automatic mode|
|`pwm[1-3]_mode`|read|always `1`, PWM|
|`power[1-4]_input`|read|microwatts through each 12 V shunt|
|`power[1-4]_label`|read|`Shunt 1` to `Shunt 4`|
|`update_interval`|read, write|pause between two polls of the sensors, 100 to 60000 ms, default 1000. A poll itself takes 1.1 s|

Reads return the latest poll at once. They fail with `ETIMEDOUT` once that is more than `update_interval` + 8 s old. Writing `pwm*` waits for the board's confirmation, up to about a second when it is counting tach pulses, and fails with `ETIMEDOUT` if none comes.

## Files on the USB interface

In `/sys/bus/usb/devices/<bus>-<port>:1.1/`, which is also the hwmon directory's `device` link:

|File|Access|Meaning|
|-|-|-|
|`hardware_revision`|read|such as `2.5`|
|`firmware_version`|read|such as `2.5`|
|`location`|read|the board's number, to tell two apart|
|`jumper_mode`|read|`1`: the powerboard drives the fans. `0`: the motherboard header does, and `pwm*` has no effect. The same for all revisions|
|`default_pwm[1-3]`|read, write|speeds the board starts with, 0-255, in its EEPROM. Meant for setting once: the EEPROM lasts about 100,000 writes|

Set `default_pwm*` to something safe for your disks, typically 50-80 %. The driver uses these speeds when it loads and unloads. The board has no watchdog: after a crash of the host, the fans stay at their last speed.

## Troubleshooting

**`cdc_acm 1-N:1.0: probe with driver cdc_acm failed with error -16` at boot.** Harmless. The driver was first and has the device already.

**`pwm*` does not move the fans.** Check `jumper_mode`. If it is `0`, move the board's fan switch to POWERBOARD. The kernel log also says when the switch changes.

**A fan spins but reads 0 RPM.** Only the first header of each row has its tach wire connected. Move the fan you want to read to that one.

**Reads or writes fail with `ETIMEDOUT`.** The board is not answering. The driver keeps trying. If it does not come back, replug it or power-cycle the machine.

**HakoFoundry cannot open `/dev/ttyACM0`.** Expected: the driver has the device. `sudo make uninstall` and a replug give it back.

**Fans at the wrong speed after unloading.** They are at `default_pwm*`. Load the driver again to change those.

**More detail.** `echo 'module hako_powerboard +p' | sudo tee /sys/kernel/debug/dynamic_debug/control` logs dropped and unexpected replies.

## Sample `/etc/fancontrol`

`pwmconfig` writes this for you; the `hwmon` numbers differ per machine.

```
INTERVAL=10
DEVPATH=hwmon5=devices/pci0000:00/0000:00:14.0/usb1/1-12/1-12:1.1
DEVNAME=hwmon5=hako_powerboard
FCTEMPS=hwmon5/pwm1=hwmon4/temp1_input
FCFANS=hwmon5/pwm1=hwmon5/fan1_input
MINTEMP=hwmon5/pwm1=40
MAXTEMP=hwmon5/pwm1=70
MINSTART=hwmon5/pwm1=64
MINSTOP=hwmon5/pwm1=32
```
