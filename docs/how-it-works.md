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

## Extracting the kernelcache

The kernelcache is at
`/System/Volumes/Preboot/<UUID>/boot/<hash>/System/Library/Caches/com.apple.kernelcaches/kernelcache`,
and any user can read it. It is an IMG4 file whose `IM4P` payload is LZFSE (`bvx2`).
Decode the payload with `compression_decode_buffer(..., COMPRESSION_LZFSE)` from
`/usr/lib/libcompression.dylib`. That gives an arm64e `MH_FILESET`. Then
`ipsw kernel extract <file> com.apple.driver.AppleHPM` pulls out the kext. The symbols
above are from `nm` on that kext, and the disassembly is from `ipsw macho disass`.
