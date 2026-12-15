# Powering the VM off: the `uapm` ACPI patch

`vmtoolsd-sco` makes a host-initiated **Shut Down Guest** arrive and run
`shutdown`. That brings OpenServer down cleanly, and then it stops at

```
**   Safe to Power Off   **
          -or-
**  Press Any Key to Reboot  **
```

The machine is still powered on as far as the hypervisor is concerned. This
document covers the other half: making the halt actually power the VM off.

The two halves are independent. The daemon is useful without this patch, and
this patch is useful without the daemon if something else already runs the
shutdown. Neither alone gives you a power off from the host.

## Why the stock system cannot do it

OpenServer asks the APM BIOS to set the power state, from 32-bit protected
mode. VMware honours Set Power State only from real mode, so the call is
ignored. There is no APM route to a power off on a VMware guest, which is why
this went unsolved for a long time.

ACPI does work. The emulated PIIX4 acts on an S5 sleep write to
`PM1a_CNT_BLK`, and `uapm_pwrdown` is already called at exactly the right
moment, with the stack set up and its registers dead afterwards. So the APM
call is replaced in place by the ACPI write, in the same number of bytes.

## What has to change: four things, not two

The two binary edits are useless on their own, because a stock 5.0.7 does not
have the driver that holds them.

| Change | File | Why |
|---|---|---|
| Enable `pwr` | `/etc/conf/sdevice.d/pwr` | Defines `pm_qmaxdepth` and `pm_qflush`. Enable `uapm` without it and the relink fails with unresolved symbols. |
| Enable `uapm` | `/etc/conf/sdevice.d/uapm` | Ships `N` on a stock install, so the driver is not linked into the kernel and the two edits below change nothing at all. |
| ACPI write | `/etc/conf/pack.d/uapm/Driver.a` | 22 bytes: the APM Set Power State call becomes an ACPI S5 write. |
| Halt reaches the driver | `/etc/conf/pack.d/uapm/space.c` | `uapm_offstates[AD_HALT]` becomes `APMPWR_OFF`. |

A box that already has `pwr Y` and `uapm Y` needs only the last two, which is
why a machine set up for VMware can look as though the patch is simpler than
it is.

## Doing it

`acpi/patch-uapm.pl` makes all four changes. It runs under the stock perl
5.8.8, locates the call site by byte signature rather than a fixed offset,
refuses to act unless that signature appears exactly once, keeps a `.preacpi`
copy of every file it touches, and is safe to run twice.

```sh
/usr/bin/perl patch-uapm.pl --dry-run     # report, change nothing
/usr/bin/perl patch-uapm.pl
/etc/conf/cf.d/link_unix -y
/etc/shutdown -y -g0 -i6
```

To undo it:

```sh
/usr/bin/perl patch-uapm.pl --revert
/etc/conf/cf.d/link_unix -y
```

## The edit itself

`uapm_pwrdown` ends with the APM call. The 22 bytes are:

```
 ddc:  85 d2              test %edx,%edx        ; state from uapm_offstates[]
 dde:  74 16              je   df6              ; zero means do nothing
 de0:  8d 45 fc           lea  -0x4(%ebp),%eax  ; &result
 de3:  50                 push %eax
 de4:  52                 push %edx
 de5:  6a 01              push $0x1             ; device 0x0001, all devices
 de7:  6a 07              push $0x7             ; APM 0x07, Set Power State
 de9:  68 08 4d 50 41     push $0x41504d08      ; call signature
 dee:  e8 ad f5 ff ff     call 3a0              ; uapm_cmd
 df3:  83 c4 14           add  $0x14,%esp
```

replaced, from `0xde0`, by:

```
 de0:  66 ba b2 00        mov  $0x00b2,%dx      ; SMI_CMD
 de4:  b0 f0              mov  $0xf0,%al        ; ACPI_ENABLE
 de6:  ee                 out  %al,%dx
 de7:  66 ba 04 10        mov  $0x1004,%dx      ; PM1a_CNT_BLK
 deb:  66 b8 00 20        mov  $0x2000,%ax      ; (SLP_TYPa 0 << 10) | SLP_EN
 def:  66 ef              out  %ax,%dx
 df1:  90 x5              nop
```

Three things make this safe in place. The `test`/`je` above it is untouched,
so a reboot still skips the block, which matters because `AD_BOOT` must not
power the machine off. The five pushes and the matching `add $0x14,%esp` go
together, so the stack stays balanced. And `eax` and `edx`, the only registers
clobbered, are both dead at `0xdf6`.

The failure mode is benign. If the write is not honoured, execution falls
through and the machine halts exactly as it did before.

## Confirming the port addresses on your own box

`0xb2`, `0xf0`, `0x1004` and `SLP_TYPa = 0` are read from the guest's own ACPI
tables. They have been the same on every VMware guest tested here, but they
are not guaranteed, and the patch writes them as immediates. `acpiprobe.c`
reads them from `/dev/mem`:

```sh
gcc -O2 -o acpiprobe acpiprobe.c && ./acpiprobe
```

It needs a compiler, which a stock box has not got; build it on another 5.0.7
machine and copy the binary over. Expect:

```
  SMI_CMD       0x000000b2
  ACPI_ENABLE   0xf0   ACPI_DISABLE 0xf1
  **PM1a_CNT_BLK  0x00001004**
  **SLP_TYPa = 0**   SLP_TYPb = 0
```

If your values differ, the immediates in the patch have to change with them.

## How to tell it worked

From the host, in the VM's `vmware.log`:

```
Tools: sending 'OS_Halt' (state = 1) state change request
TOOLS state change 1 returned status 1
PIIX4: PM Soft Off.  Good-bye.
ConfigDB: Setting softPowerOff = "TRUE"
```

`PIIX4: PM Soft Off` is the emulated power management chip acting on the S5
write, and `softPowerOff = "TRUE"` records it as a soft power off rather than
the VM being killed. Verified on OpenServer 5.0.7 on ESXi 7.0.3: the VM powers
off about 20 seconds after the host asks, and the next boot is clean with no
`fsck`.

Note that `vim-cmd vmsvc/power.shutdown` fails with `Cannot complete operation
because VMware Tools is not running in this virtual machine` if it is issued
too soon after a power on. `sshd` answers well before `vmtoolsd-sco` has
registered its heartbeat, so a script that waits for ssh and then asks the
host to shut the guest down will hit this. Wait for the host to report
`toolsStatus = "toolsOk"` instead.
