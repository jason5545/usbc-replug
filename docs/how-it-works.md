# How it works

These notes come from a MacBook Pro with M5 Max (`Mac17,6`, board `J716c`) running
macOS 27.2.1 (26B131) with AppleHPM 3.4.4. Addresses are from that build's
kernelcache, so they will move in other builds.

## Topology

Each USB-C or MagSafe port has its own controller on SPMI:

```
hpm1@A  <AppleARMSPMIDevice>
  AppleHPMARMSPMI            IONameMatch "usbc,sn201202x,spmi", RID 1,
                             IOCFPlugInTypes {12A1DCCF-… = AppleHPMLib.plugin},
                             IOUserClientClass AppleHPMUserClient
    AppleHPMDeviceHALType3@A Vendor ID 40 (TI), Address 10
      Port-USB-C@2           AppleHPMInterfaceType10
```

On this Mac the controllers map as follows:

| RID | Port |
|----:|------|
| 0 | `Port-USB-C@1` |
| 1 | `Port-USB-C@2` |
| 2 | `Port-USB-C@3` |
| 5 | `Port-MagSafe 3@1` |

`hpmctl` doesn't assume this mapping. It finds each `AppleHPM` service and walks down
to the `Port-*` entries under it, and the port names you pass are matched against
that.

`uhubctl` can't help here. The built-in ports aren't USB hub ports with per-port power
switching, so it reports "No compatible devices detected".

## The plugin

`/System/Library/Extensions/AppleHPM.kext/Contents/PlugIns/AppleHPMLib.plugin` is an
IOCFPlugIn:

| | UUID |
|---|---|
| type | `12A1DCCF-CF7A-4775-BEE5-9C4319F4CD2B` |
| interface | `C13ACDD9-209E-4B01-B7BE-E05CD883C7B1` |

It exposes `Read(chipAddr, reg, buf, maxLen, flags, &len)`,
`Write(chipAddr, reg, buf, len, flags)` and `Command(chipAddr, 4CC, flags)`. This is
the layout macvdmtool uses. Use `chipAddr` 0 for the local controller.

## Who may open it

`AppleHPMUserClient::initWithTask` is at `0xfffffe00094d91bc`. It calls
`IOUserClient::clientHasPrivilege(token, "root")`, then
`copyClientEntitlement(task, "com.apple.USBCEntitlement")`, and accepts the client if
either check passes. Otherwise it logs:

```
AppleHPMUserClient::initWithTask - User client does NOT have kIOClientPrivilegeAdministrator
AppleHPMUserClient::initWithTask - User client does NOT have entitlement: com.apple.USBCEntitlement
```

So root is enough. Without root, `IOCreatePlugInInterfaceForService` fails with
`0xe00002be`.

## How commands are sent

`AppleHPMUserClient::iecsCommand` calls `AppleHPM::hpmIECSCommand`
(`0xfffffe0009521a0c`). That function writes the 4CC to register `0x08` (CMD1). Then it
polls the register until it reads 0 (done) or `!CMD` (`0x444d4321`, rejected). The
kernel has no allow-list for user-client commands. The controller firmware decides
what it accepts.

The kernel has its own 4CC lock as well. `AppleHPMARM::get4ccLockStatus` and
`set4ccLock` (`0xfffffe0009517c28`, `0xfffffe0009517ce4`) read and write the 1-byte SMC
key `D1Vn`, where 1 means locked. `hpmctl` doesn't touch it.

The firmware lock is separate. On this Mac, `DISC` sent right away returns `!CMD`.
After `LOCK` with the board key, the same `DISC` is accepted. macvdmtool
(`UnlockAce`) and charge-guard (`pd_unlock_key`) build the key the same way: the first
four bytes of the `IOPlatformExpertDevice` name as a big-endian `uint32`, written to
DATA1 in little-endian order (`J716` → `36 31 37 4a`).

## The kernel resets controllers itself

`AppleHPMARMSPMI::sendHPMReset` handles a controller stuck in `ADFU` mode when the
`hpm-exit-dfu` property is set. It logs `Workaround entry found, resetting port`,
sends `GAID` (`0x47414944`) with data `01` through `atomic4CC`, and waits for the
mode to become `APP` again. So AppleHPM already copes with a single port's controller
being reset. That makes `Gaid`/`GAID` a reasonable fallback if `DISC` turns out not
to be enough.

## Registers used

These are the TPS6598x host-interface registers; the field meanings are the
TPS6598x ones.

| Reg | Name | What `hpmctl` reads from it |
|----:|------|-----------------------------|
| `0x03` | MODE | 4 ASCII bytes: `APP ` normally, `DISC` while disconnected by `DISC` |
| `0x08` | CMD1 | 4CC to run. 0 after success, `!CMD` when rejected |
| `0x09` | DATA1 | Command input. The low nibble of byte 0 after a command is the result (0 = success) |
| `0x1a` | STATUS | Bit 0 plug present, bits 1–3 connection state |
| `0x3f` | POWER_STATUS | Bit 0 connection, bit 1 0 = controller is source and 1 = sink, bits 2–3 Type-C current (3 = 3.0 A) |

With a phone attached and charging from the Mac, the port read `STATUS 0x100280ff`
and `POWER_STATUS 0d 0f`. MagSafe, where the Mac is the sink, read `0f 0f`.

## `DISC`

TI documents `DISC` as "disconnect for N seconds, then reconnect", with N in DATA1.
N = 0 means never reconnect, so `hpmctl` refuses 0. A TI engineer notes in E2E
thread 647451 that some later TPS65982 firmware stopped acting on the `DISC` 4CC
directly. Apple's firmware for this controller does act on it once unlocked.

What happened during `DISC 2` on `Port-USB-C@2`:

```
t+0.25s mode="DISC" status=0x58000002 plug=0 pwr_stat[0]=0x00
t+0.50s mode="DISC" status=0x18000002 plug=0 pwr_stat[0]=0x00
t+2.00s mode="APP " status=0x10000000 plug=0
t+2.50s mode="APP " status=0x108240ff plug=1
t+2.75s mode="APP " status=0x100280ff plug=1 pwr_stat[0]=0x0d
```

## Why the port gets stuck

This is the case observed on 2026-11-30. The device was a OnePlus 13 (OxygenOS 16)
on `Port-USB-C@2`, rebooted while plugged in. The Mac's kernel log can still be read
afterwards with `log show`. The phone's `dmesg` was read right after the port was
recovered. Twice (07:55 and 08:20) the sequence on the Mac was the same:

1. The phone shuts down and its USB device goes away.
2. 3 to 4 s later, CC detaches. 0.7 s later CC attaches again and USB2 appears briefly:
   this is the bootloader.
3. About 6 s later, the cable is discovered on SOP'.
4. About 12 s after that, AppleHPM logs `AppleHPMLDCM::setVbusPresent - called setting 0`.
   5 ms later it logs `setCurrentModeFlags ... No plug detected, all flags cleared`, and
   `ConnectionActive` becomes NO. Nothing more is logged for the port until it is
   replugged.

The phone's side of step 4, in kernel time (kernel 0 was about 08:20:31.5; that
estimate is good to about 1 s):

```
6.213  oplus_otg_ap_enable, rc=0
6.214  cid_status = 1, online = 1
6.214  Oplus_otg_ap_enable,flag bcdev->cid_status != 0
6.214  oplus_ccdetect_enable: reg0x2b44[0x0], bit[2:0]=0(DRP)
6.268  oplus_chg_8350_input_suspend: set suspend / disable wired input
6.786  BC_PLUGIN_IRQ, vbus_rising=0
6.833  typec_state=0
7.037  typec_state=2
```

OnePlus's charger driver is open source. In `oplus_hal_adsp.c`, `oplus_otg_ap_enable`
checks the CC-detect status. If something is attached (`cid_status != 0`), it calls
`oplus_ccdetect_enable`, which writes the port's Type-C mode to DRP through the ADSP.
`0x2b44` is the PMIC's Type-C mode register: Qualcomm's smb5 driver defines
`TYPE_C_MODE_CFG_REG` as offset 0x44 of the Type-C block, and bits 0–2 are disable,
sink-only and source-only. So this only happens when the phone boots with a cable
attached.

The phone detaches at 6.8 s and attaches again as a sink 0.2 s later. After that it
reports the partner present, the power role sink, 3.0 A advertised, and VBUS 0. In
other words, it is waiting for the source.

The USB Type-C state machine allows for this. In Linux's reference implementation
(`drivers/usb/typec/tcpm/tcpm.c`), a source in `SRC_ATTACH_WAIT` attaches only when
VBUS is at vSafe0V. If VBUS reaches vSafe0V later, `_tcpm_pd_vbus_vsafe0v`
re-evaluates the port and moves to `SRC_ATTACHED` after `tCCDebounce` (100–200 ms).
`tSafe0V` is 650 ms. So a sink that re-attaches during the discharge should only
delay the attach. Apple's controller doesn't recover. `DISC`, which changes nothing
on the phone and only restarts detection on the Mac, fixes it at once, which puts the
fault on the Mac's side.

Two other devices for comparison:

- The same phone, rebooted on a Samsung USB-C hub, was detected again, but USB-PD was
  not renegotiated and charging stayed slow. So the phone's boot-time switch to DRP
  can upset other hosts too, just at a higher layer.
- A Xiaomi phone (codename `myron`; the ROM checked is the HyperOS 3.0.1 global
  build) gets stuck at the opposite moment: only when the Mac reboots or installs a
  macOS update with the phone attached, never when the phone reboots. The Type-C
  attach does happen, but the roles are resolved the other way: the phone becomes
  the power source and charges the Mac.
  Its notifications then show 「反向充電中」 ("reverse charging") and a USB
  notification at the same time, and adb doesn't work. The ROM and Xiaomi's kernel
  source explain both notifications:
  - 「反向充電中」 is Security Center's wired "high-power reverse charging"
    notification (`pc_18W_high_power_reverse_charging_title`, channel
    `powerui_18W_REVERSE_CHARGE`). The kernel's `mca_strategy_buckchg` raises
    `POWER_SUPPLY_REVERSE_QUICK_CHARGE` only while
    `protocol_class_pd_get_otg_plugin_status` reports OTG, that is, while the phone
    is the USB host supplying VBUS, and the battery is above 69 % (29 % for an
    authenticated partner) and the board is at or below 40 °C. `miui-services`
    passes it on as `EXTRA_WIRED_REVERSE_QUICK_CHARGE`. The feature is enabled on
    this model by `support_reverse_quick_charge` in the device tree. Xiaomi's own
    summary string for it says 「USB僅限於充電」 ("the USB connection is only used for
    charging").
  - The USB notification is AOSP's 「正在透過 USB 為連接的裝置充電」
    (`usb_supplying_notification_title`). `UsbDeviceManager` shows it whenever the
    port's power role is source, with or without a data connection.

  So the phone sits in OTG host mode, and a Mac's USB-C port can't act as a USB
  device, so there is no data link and no adb. Two dual-role ports may legally
  resolve either way; phones usually avoid this with Try.SNK. That decision is made
  in the ADSP firmware and can't be read from the ROM (not verified). Nothing in
  the boot path changes the Type-C mode: `/sys/class/xm_power/typec/cc_toggle` is
  the Settings 「OTG開關」 (OTG switch), which turns itself off after 10 minutes
  unused. This is a different failure from the OnePlus one, and not the Mac
  missing an attach. `usbc-replug` isn't the fix for it: the port is attached, so
  `usbc-replug-watch` has no drop to react to, and if the Mac counts the phone as its
  power source, `hpmctl` refuses that port (neither tried on the Xiaomi phone).

  Why each phone fails at a different moment, from the two vendors' charger code:
  - OnePlus's driver (`oplus_mms_wired.c`; the OnePlus 13's `oplus_chg_v2.ko` has
    the same log strings) prefers to be the sink. With a cable detected it sets the
    port to Try.SNK; with no cable and the OTG switch off, to sink-only. The one
    exception is the DRP write at boot described above, so OnePlus breaks when it
    reboots. When the Mac reboots instead, a Try.SNK port facing a dual-role
    partner waits for that partner to become the source. That fits OnePlus not
    getting stuck then. Whether the Mac's port is dual-role while the Mac boots
    hasn't been checked; against a sink-only port even Try.SNK ends up as source.
  - Xiaomi's kernel never sets the Type-C mode (nothing calls
    `protocol_class_pd_set_typec_mode`), so the port keeps the Qualcomm firmware's
    default, which can't be read from the ROM. When the phone reboots, the Mac's
    port is already a steady source and the booting phone attaches as a sink. When
    the Mac reboots, the Mac's port restarts role resolution while the phone stays
    up, and a dual-role port without a sink preference can end up as the source.

## Extracting the kernelcache

The kernelcache is at
`/System/Volumes/Preboot/<UUID>/boot/<hash>/System/Library/Caches/com.apple.kernelcaches/kernelcache`,
and any user can read it. It is an IMG4 file whose `IM4P` payload is LZFSE (`bvx2`).
Decode the payload with `compression_decode_buffer(..., COMPRESSION_LZFSE)` from
`/usr/lib/libcompression.dylib`. That gives an arm64e `MH_FILESET`. Then
`ipsw kernel extract <file> com.apple.driver.AppleHPM` pulls out the kext. The symbols
above are from `nm` on that kext, and the disassembly is from `ipsw macho disass`.
