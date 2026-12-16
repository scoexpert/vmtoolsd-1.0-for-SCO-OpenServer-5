# vmtoolsd-sco — VMware Tools (lite) for SCO OpenServer 5

A minimal VMware Tools daemon that gives a SCO OpenServer 5 VM the
operations its admins actually need:

- **Time sync** — guest clock kept in step with the VMware host
- **"Tools Running" status** — VMware UI shows the green tick
- **Power operations**. Host-initiated *Shutdown Guest* and *Restart Guest*
  trigger a graceful `shutdown(8)` on SCO. To make *Shutdown Guest* also
  power the VM off rather than stopping at "Safe to Power Off", see
  [ACPI.md](ACPI.md)
- **Hook scripts** — drop a script in `/usr/local/etc/vmtoolsd/halt`
  (etc.) and it runs before the action

14 KB binary, no kernel modules, no external libraries. Pure
userspace — talks directly to the VMware backdoor at I/O port `0x5658`.

```
$ vmtoolsd-sco -v -f
vmtoolsd: starting (interval=60)
vmtoolsd: channel opened: id=0x0004
vmtoolsd: registered with host: tools.set.version 9216
vmtoolsd: clock synced to host
vmtoolsd: rpc in: reset
vmtoolsd: rpc in: Capabilities_Register
```

## What this is *not*

Not full open-vm-tools. Specifically missing:

- **Kernel-side bits**: vmxnet (paravirt NIC), vmhgfs (shared folders),
  balloon driver, vmsync. These need kernel modules SCO 5 can't easily
  build. If you need shared folders or paravirt NIC, you can't have them.
- **Toolbox GUI / vmware-user**: X11-based, not relevant for a
  server-style SCO box.
- **HGFS, drag-and-drop, copy-paste**: these need the kernel modules above.

What we *do* provide is the stuff a SCO admin uses every week.

## Install

### From the VOLs package

On the SCO box, as root:

```sh
/usr/local/bin/curl -LO https://github.com/scoexpert/vmtoolsd-1.0-for-SCO-OpenServer-5/releases/download/v1.0.0/vmtoolsd-1.0-vols.tar.gz
/bin/gunzip -c vmtoolsd-1.0-vols.tar.gz | /usr/bin/tar xf -
/etc/custom -i -z `pwd`/vmtoolsd-1.0-vols -p Scoexpert:VMTOOLSD
```

The archive unpacks to a directory holding `VOL.000.000` to `VOL.000.003`,
which is the media `custom` reads.

Note the full path to `curl`. OpenServer's own curl at `/usr/bin/curl` is from
2005, wins on the default `PATH`, and cannot verify a current GitHub
certificate.

That installs the daemon, installs and links the init script, creates the
hook directory and starts the daemon, in one step. It registers as
**`Scoexpert vmtoolsd-sco, VMware guest tools`**, so it is listed by
`customquery swconfig`, verifiable with `custom -v strict` and removable:

```sh
/etc/custom -p Scoexpert:VMTOOLSD -r
```

Removal stops the daemon and takes the init script and its `rc` links with
it. Hook scripts you wrote are left alone.

All of that beyond placing the files is done by the package's **control
script**, `packaging/ccs`, which `custom` runs at each phase. It writes what it
did to **`/var/adm/vmtoolsd-sco-ccs.log`**, which is where to look afterwards:
`custom` is a full-screen application, so a control script is not allowed to
print anything.

`vols/build-vols.sh` rebuilds the package from this repository, on the SCO
build server where CDMT lives. The media itself is not carried in git: the
release asset above is the published package, and a copy in the repository
could only drift out of step with it.

Unlike [`openssh-sco`](https://github.com/scoexpert/OpenSSH-10.5p1-for-SCO-OpenServer-5),
this package can safely be removed over an ssh session: nothing in it is
serving that session.

This does **not** apply the ACPI patch, which modifies and relinks the
kernel; see [ACPI.md](ACPI.md) and run it yourself when you want it.

### By hand

The daemon is a single binary and needs nothing else. On the SCO box, as root:

```sh
/usr/local/bin/curl -LO https://github.com/scoexpert/vmtoolsd-1.0-for-SCO-OpenServer-5/releases/download/v1.0.0/vmtoolsd-sco
chmod +x vmtoolsd-sco
mv vmtoolsd-sco /usr/local/sbin/vmtoolsd-sco
mkdir -p /usr/local/etc/vmtoolsd

# Test once in foreground (Ctrl-C to stop):
/usr/local/sbin/vmtoolsd-sco -v -f
```

`prebuilt/vmtoolsd-sco` in this repository is the same binary, if you would
rather clone than download. Installed this way nothing starts it at boot: see
[Run at boot](#run-at-boot) below, which the package does for you.

### Run at boot

Easiest is via `/etc/inittab` as a respawning entry:

```
vmt:23:respawn:/usr/local/sbin/vmtoolsd-sco -f -i 60
```

Then `init q` (or reboot). `init` will keep the daemon up.

Whichever method you use, note that the daemon registers with the host a
little after the network does. `sshd` answers before it. A script that powers
a guest on, waits for ssh and then asks the host to shut the guest down will
get `Cannot complete operation because VMware Tools is not running in this
virtual machine`. Wait for the host to report `toolsStatus = "toolsOk"`.

Alternatively, copy `extras/vmtoolsd-sco.init` to
`/etc/rc2.d/S99vmtoolsd-sco`:

```sh
cp extras/vmtoolsd-sco.init /etc/rc2.d/S99vmtoolsd-sco
chmod +x /etc/rc2.d/S99vmtoolsd-sco
```

## Modes

```
vmtoolsd-sco           Daemonize, default 60-sec time sync, log to syslog
vmtoolsd-sco -v        Verbose (also log to stderr)
vmtoolsd-sco -i N      Time-sync interval, seconds (default 60, min 5)
vmtoolsd-sco -f        Foreground, don't daemonize
vmtoolsd-sco -h        Help
```

Must run as root (raw `inl` instruction + `settimeofday()` + `shutdown`).

## Hook scripts

If a script exists and is executable at any of these paths, it runs at
the matching event:

| Path | When |
|---|---|
| `/usr/local/etc/vmtoolsd/poweron` | Daemon startup |
| `/usr/local/etc/vmtoolsd/halt` | Before host-initiated halt |
| `/usr/local/etc/vmtoolsd/reboot` | Before host-initiated reboot |
| `/usr/local/etc/vmtoolsd/suspend` | Host requested suspend |
| `/usr/local/etc/vmtoolsd/resume` | After resume from suspend |

Use these to flush database journals, sync filesystems, send a
notification — whatever you need before the VM stops.

`extras/halt.example` is a simple example.

## Verifying it works

After starting the daemon:

1. **In vSphere/Workstation/Player**, the VM should now show "VMware
   Tools: Running" (where it previously said "Not Installed" or
   "Outdated").

2. **Time sync**: deliberately set the SCO clock wrong and watch
   it get corrected:
   ```sh
   date -t 010100002000  # set to year 2000
   # Within `interval` seconds, daemon will resync.
   ```

3. **Graceful shutdown**: from the host, choose *Shut Down Guest*
   (not "Power Off"). The daemon receives `OS_Halt`, runs your
   `halt` hook (if any), then runs `shutdown -y -g0 -i0`. SCO
   shuts down cleanly.

## How it works (brief)

VMware hypervisors expose a "backdoor" — the guest writes magic
values to CPU registers, then issues `inl` from I/O port `0x5658`.
The hypervisor intercepts and replies via the same registers. SCO
root userspace is allowed to issue the privileged `inl` instruction,
so we don't need a kernel module.

The daemon does three things on a loop:

1. **GETTIMEFULL / GETTIME** for the host's UTC time → `settimeofday()`
2. **TCLO RPC channel** — periodically polls for incoming messages from
   the host via `RECVSIZE`/`RECVPAYLOAD`. Replies with `OK` (or `OK ATR
   toolbox` for `reset`). Recognises `OS_Halt`, `OS_PowerOff`,
   `OS_Reboot`, `OS_Suspend`, `OS_Resume` and dispatches.
3. **Heartbeat**. Sends `tools.set.versiontype 2147483647 4` after channel
   open, falling back to `tools.set.version` on hosts that do not know
   versiontype. This is what makes VMware show "Tools Running".
   `2147483647` is `0x7fffffff`, `TOOLS_VERSION_UNMANAGED`, the value
   open-vm-tools itself uses. vSphere renders it as
   `Running, version:2147483647 (Guest Managed)`. The integer is ugly but the
   `Guest Managed` half is the point: it stops vCenter offering a tools
   upgrade that could not work, since VMware ship no package for OpenServer.

The whole thing is one C file plus a tiny x86 assembly helper for the
backdoor I/O. The assembly helper exists
because GCC 3.4's inline-asm operand cap (10) can't fit all six
registers as in/out parameters in one statement.

## Building from source

Native build on SCO. No autotools, no dependencies beyond stock libc.

```sh
sh build.sh      # stages everything into ./install
```

or, equivalently:

```sh
make             # produces ./vmtoolsd-sco (~14 KB stripped)
make install     # /usr/local/sbin/vmtoolsd-sco + /usr/local/etc/vmtoolsd/
```

`build.sh` honours `$CC` and sets a sane `PATH`, which `make` on its own does
not.

Default `Makefile` uses `gcc` from `PATH` — that's the SCO-shipped
GCC 2.95.3 in `/usr/gnu/bin/`, which builds this fine. No need for the
GCC 3.4.6 we used for Python/curl/lua — this code is plain C89 by
design.

## Repository layout

```
vmtoolsd-sco.c               C source
bdoor.s                      x86 backdoor I/O helper
Makefile                     Native build
build.sh                     Native build, stages into ./install
vmtoolsd-sco.init            sysv-style init script

ACPI.md                      Powering the VM off: the uapm patch
POWEROPS.md                  The state-change protocol, in detail

acpi/
  patch-uapm.pl              Applies the four changes ACPI.md describes
  acpiprobe.c                Reads the ACPI port addresses from /dev/mem

packaging/
  ccs                        Control script custom(ADM) runs at each phase

vols/
  build-vols.sh              Rebuilds the custom-installable VOLs package

prebuilt/
  vmtoolsd-sco               14 KB stripped binary, start here

extras/
  vmtoolsd-sco.init          sysv-style init script
  halt.example               sample halt hook
```

## Limitations

- **VMware only**. Won't work under VirtualBox, KVM, Hyper-V, etc. —
  they don't implement the same backdoor protocol.
- **No NTP fanciness**. Each sync is a hard `settimeofday` jump. If
  the initial drift is large, anything time-sensitive (databases, cron
  fire-times, build timestamps) may see a discontinuity. After the first
  sync the jumps are tiny.
- **No kernel-module features**. As covered above.
- **Hooks block the daemon**. If your `halt` hook takes 30 seconds, the
  shutdown is delayed 30 seconds. Keep them quick.

## License

MIT — see [LICENSE](LICENSE).

## See also

If you're keeping a SCO OpenServer 5 box alive, head over to
[my SCO OpenServer 5 binaries page](https://scoexpert.com/guides/sco-openserver-5-binaries/)
for other compiled software (bash, rsync, Python, curl and more) and notes
on running these systems day to day.
