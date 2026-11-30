# usbc-replug

Unplug and replug a USB-C port of an Apple Silicon Mac in software, without touching
the cable.

`usbc-replug Port-USB-C@2` makes the port's Type-C controller drop the connection for
two seconds and then attach again. It also recovers a port that failed to detect a
device at all. The device on the other end sees a real unplug:
VBUS goes to 0 V, the Type-C partner disappears, and USB enumerates again when the
port comes back.

I wrote it for a phone that is plugged into a Mac and often isn't detected after the
phone reboots. Until now the only fix was to pull the cable out and put it back in.

## How it works

Every USB-C port of an Apple Silicon Mac has its own Type-C/USB-PD controller, a TI
TPS6598x-family part with Apple firmware (`sn201202x` on M5 Macs, CD3217 "Ace2" on
M1). macOS ships a user-space plugin, `AppleHPM.kext/Contents/PlugIns/AppleHPMLib.plugin`,
that can read the controller's registers and send it 4CC host-interface commands.
[macvdmtool](https://github.com/AsahiLinux/macvdmtool) uses the same plugin to send
Apple VDMs.

`usbc-replug` sends two commands to the chosen port:

1. `LOCK` with the unlock key: the first four characters of the Mac's board name
   (for example `J716` for `J716cAP`). Without this step the firmware answers `!CMD`
   to `DISC`.
2. `DISC` with a 1-byte duration in seconds. The controller enters the `DISC` mode,
   drops the connection, and returns to `APP` mode after the timeout. Then it attaches
   again.

The reverse-engineering notes are in [docs/how-it-works.md](docs/how-it-works.md):
why root is enough, where the commands are checked, and the register layout used
here.

## Requirements

- An Apple Silicon Mac. Tested on a MacBook Pro with M5 Max (`Mac17,6`, board `J716c`),
  macOS 27.2.1 (26B131), AppleHPM 3.4.4. Other Apple Silicon Macs probably work, since
  macvdmtool's `LOCK` key scheme has worked from M1 on; they have not been tested.
- Root. `AppleHPMUserClient` accepts a root client or one with Apple's
  `com.apple.USBCEntitlement` entitlement. SIP stays on, and nothing needs to be
  signed.
- Xcode Command Line Tools, to build.

## Install

```sh
git clone https://github.com/jason5545/usbc-replug
cd usbc-replug
./install.sh            # asks for your password once
```

`install.sh` builds `hpmctl`. It installs `/usr/local/libexec/hpmctl` and
`/usr/local/bin/usbc-replug`, both owned by root. It also adds
`/etc/sudoers.d/hpmctl`, which contains one line:

```
<you> ALL=(root) NOPASSWD: /usr/local/libexec/hpmctl
```

With this rule, later replugs never ask for a password, and nothing else is exempted.
Because the binary is owned by root, the rule cannot be abused by replacing the file.
Use `./install.sh --no-sudoers` to skip the rule; then run the commands with `sudo`.

## Use

Find the port name. `list` only reads registers:

```console
$ sudo /usr/local/libexec/hpmctl list
RID 0: Port-USB-C@1 (USB-C, ConnectionActive=No)
  0x03 mode     = "APP "
  0x1a status   = 0x10000000  [00 00 00 10]  plug=0 conn_state=0
  0x3f pwr_stat = [00 00 00 00 00 00]  conn=0 source_sink=0 typec_current=0
RID 1: Port-USB-C@2 (USB-C, ConnectionActive=Yes)
  0x03 mode     = "APP "
  0x1a status   = 0x100280ff  [ff 80 02 10]  plug=1 conn_state=7
  0x3f pwr_stat = [0d 0f 00 00 00 00]  conn=1 source_sink=0 typec_current=3
RID 5: Port-MagSafe 3@1 (MagSafe 3, ConnectionActive=Yes, Mac is drawing power here)
  ...
```

Replug it:

```console
$ usbc-replug Port-USB-C@2
LOCK key = 'J716'
4CC LOCK data=[36 31 37 4a] -> IOReturn=0x0 result=0 cmd1="...." [00 00 00 00]
4CC DISC data=[02] -> IOReturn=0x0 result=0 cmd1="...." [00 00 00 00]
  status before=0x100240ff plug=1
  t+0.25s mode="DISC" status=0x58000002 plug=0 pwr_stat[0]=0x00
  ...
  t+2.00s mode="APP " status=0x10000000 plug=0 pwr_stat[0]=0x00
  t+2.50s mode="APP " status=0x108240ff plug=1 pwr_stat[0]=0x0d
  saw plug=0 (disconnected)
```

An optional second argument sets the duration in seconds (1 to 10).

`hpmctl` also has `disc <port> [seconds]` and `cmd <port> <4CC> [hexdata]`.
`cmd` only accepts `DISC HRST CRST Gaid GAID LOCK`.

## Automatic: replug when a device drops off and doesn't come back

```sh
./install-watch.sh Port-USB-C@2      # LaunchAgent, no password; --remove to uninstall
```

The Mac can't tell "a device is plugged in but wasn't detected" from "nothing is
plugged in". In both cases the controller reports plug=0, exactly like an empty port.
It doesn't have to tell them apart, because a replug of an empty port does nothing
except run Type-C detection again. So `usbc-replug-watch` reacts to the one thing it
can see: the port's `ConnectionActive` changing from Yes to No.

A device that reboots while plugged in drops off and comes back several times while it
boots. The failure is that the controller misses the last re-attach. So the watcher
waits until the port has stayed disconnected for 20 s since the last drop, replugs
once, and checks whether the port came back. It doesn't retry that disconnect either
way. As a guard against a device that keeps dropping off, it replugs at most 3 times
in 10 minutes.

If you unplug the cable on purpose, the watcher sends one replug to the empty port and
then leaves it alone. Reading `ConnectionActive` needs no privileges. The replug goes through
`sudo -n`, so it can never prompt. The log is at `~/Library/Logs/usbc-replug-watch.log`.

## Safety

- Only ports whose type is `USB-C` are accepted, so MagSafe is refused.
- A port the Mac is drawing power from is refused. The check looks for a
  `WinningPowerSourceOption` under the port. Don't replug the port your charger is on.
- `DISC` with 0 seconds is refused, because TI defines 0 as "never reconnect".
- No command writes controller firmware, flash or configuration.
- The unlock only lasts until the controller resets. Whether it also ends at the
  Mac's next reboot has not been checked.

This talks to undocumented interfaces. Apple can change them in any macOS update.

## What has been verified

On 2026-11-30, with an Android phone connected to `Port-USB-C@2` over USB 2.0 and
USB-PD, `LOCK` + `DISC 2` was tried three times. Each time the Mac's
`ConnectionCount` for the port went up by one (22 → 23 → 24 → 25), and the phone's
USB connection came back by itself. The first run was also logged on the phone, every
0.3 s. The phone saw the partner disappear and VBUS fall to 0 V. About 2.7 s later
the partner came back at 5.2 V, and USB was `configured` again 0.4 s after that.
The logs are in [docs/test-2026-11-30.md](docs/test-2026-11-30.md).

The case that motivated this tool was tested the same morning. The phone was rebooted
while plugged in, and afterwards the Mac didn't detect it. In that state the port's
controller looked exactly like an empty port: `STATUS 0x10000000` (plug=0),
`POWER_STATUS` all zero, and `ConnectionActive = No`. The phone could see the Mac's
CC pull-up but got no VBUS. Resetting things on the phone side had never helped.

`usbc-replug Port-USB-C@2` fixed it. The controller found the phone 0.25 s after
`DISC` ended and was supplying power with a PD contract 0.5 s later. adb was back
about 3 s after the command. So the controller itself missed the attach, and making
it run Type-C detection again is enough. `Gaid` wasn't needed. The log is in
[docs/test-2026-11-30.md](docs/test-2026-11-30.md).

Then `usbc-replug-watch` handled the same failure on its own, with nobody touching
anything. The phone was rebooted into recovery: the port dropped at 08:35:51, and the
watcher replugged once at 08:36:13, 22 s after the drop. The phone was back at
08:36:16. When the phone was rebooted back into Android, the same thing happened:
the drop was at 08:58:27, the replug at 08:58:49, and the phone was back by 08:59:07.

## Why the port gets stuck

For one phone the trigger is now known, and the Mac's side looks like a firmware bug.
The details and sources are in
[docs/how-it-works.md](docs/how-it-works.md#why-the-port-gets-stuck).

The phone is a OnePlus 13. While it boots with the cable attached, its charger driver
switches the port to dual-role (DRP). The port detaches, and the phone attaches again
as a sink 0.2 s later. It sees the Mac's 3.0 A advertisement and waits for VBUS. The
Mac's controller logs the detach (`setVbusPresent 0`, then `No plug detected`) and
never sees the re-attach.

The Type-C state machine shouldn't get stuck like that. In Linux's reference
implementation, a source that sees the sink come back while VBUS is still discharging
waits until VBUS reaches vSafe0V, then attaches. So a fast re-attach should only
delay the connection. Apple's controller instead stays at "nothing plugged in" until
something restarts its detection: a physical replug, or `DISC`.

## Prior art

- [AsahiLinux/macvdmtool](https://github.com/AsahiLinux/macvdmtool) and
  [osy/ThunderboltPatcher](https://github.com/osy/ThunderboltPatcher): the
  `AppleHPMLib` interface, the `LOCK` key and the 4CC calling convention.
- [vikiboy/imac-5k-display-appliance](https://github.com/vikiboy/imac-5k-display-appliance)
  (`tools/imac-tblink/hpmctl.c`): it resets an Intel iMac's PD controller with `Gaid`
  when Thunderbolt doesn't come up, which it calls "an electronic replug".
- [byrvr/charge-guard](https://github.com/byrvr/charge-guard): it unlocks with `LOCK`
  on Apple Silicon to renegotiate charging (`ANeg`, `GSrC`).
- TI E2E thread [TPS65982: 4cc "DISC" command](https://e2e.ti.com/support/interface-group/interface/f/interface-forum/647451/tps65982-4cc-disc-command):
  the meaning of `DISC` and its duration byte.

## License

Apache-2.0. `src/hpmctl.cpp` uses the `AppleHPMLib` definitions from macvdmtool; see
[NOTICE](NOTICE).
