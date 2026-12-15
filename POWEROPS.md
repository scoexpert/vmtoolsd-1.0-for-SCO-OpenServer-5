# Host-initiated power operations

**Outcome: this works.** A host-initiated *Shut Down Guest* reaches the daemon,
which runs `shutdown`, and OpenServer comes down cleanly; with the `uapm` patch
in [ACPI.md](ACPI.md) the halt then powers the VM off. Both halves are verified
on a stock 5.0.7 guest. [README.md](README.md) describes the behaviour you get;
this document is the protocol work behind it, and its later sections were
written while the state-change receive path was still being traced. Read it for
the detail of the channel and the backdoor, not as a statement of what works.

Protocol notes dated 14 December 2026, tested against the ESXi build server.

## The capability fix is built and the host accepts it

`vmtoolsd-sco.c` has carried the power-op capability advertisement since
6 May 2026, but `prebuilt/vmtoolsd-sco` dates from 3 May and was never
rebuilt, so the advertisement had never actually run. Built natively with the
stock gcc, no warnings, 14152 bytes.

The handshake against ESXi is clean:

```
rpc in: reset
rpci [vmx.capability.unified_loop toolbox]                       -> [1 ]
rpc in: Capabilities_Register
rpci [tools.capability.statechange ]                             -> [1 ]
rpci [tools.capability.softpowerop_retry ]                       -> [1 ]
rpci [tools.capability.guest_conf_directory /usr/local/etc/vmtoolsd] -> [1 ]
rpci [tools.set.versiontype 2147483647 4]  -> [0 Permission denied]
rpci [tools.set.version 2147483647]                              -> [1 ]
```

The host then sends its full modern `Set_Option` set, `toolScripts.beforePowerOff`
included, so it is treating the daemon as a real tools daemon. Note that
`tools.set.versiontype` is refused on this host and the existing fallback to
`tools.set.version` is what succeeds.

## What "Shut Down Guest" actually does here

vSphere's **Shut Down Guest** powers the VM off, which is the behaviour APM
cannot produce on VMware at all. The guest does **not** shut down cleanly:
the filesystems come up dirty and `fsck` runs on the next boot.

The daemon log ends at:

```
rpc in: Vix_1_Relayed_Command "..."
vix opcode: 62 (0x3e)
```

Opcode 62 is `VIX_COMMAND_GET_TOOLS_STATE`, the host asking whether the tools
can perform a soft power operation. **`OS_Halt` never arrives.** The host
probes, declines to send the power-op, and powers the VM off hard.

## What this rules out

The reply to opcode 62 carries 29 `ENABLED` boolean properties, all false, on
the reasoning that their presence alone marks the tools as modern-era. Decoding
the serialized property list against `gen_vix_state.py` shows every one of them
is a **guest-operations** API: `START_PROGRAM`, `LIST_PROCESSES`,
`TERMINATE_PROCESS`, the file-transfer calls, the registry calls, the auth-alias
calls. None is a power operation. Power operations travel over TCLO under
`tools.capability.statechange`, which this host accepted.

So the false `ENABLED` flags are not what withholds `OS_Halt`, and neither is the
capability advertisement, which is accepted in full.

## The host log settles it: no shutdown was ever requested

Read from the ESXi host directly (`/vmfs/volumes/NVMe/SCO_5_DEV/vmware-18.log`,
the generation covering 20:45 UTC). Every power-state request in that log:

```
1 Receiving PowerState.InitiatePowerOff request
5 Receiving PowerState.InitiateReset request
```

and the decision itself:

```
Receiving PowerState.InitiatePowerOff request.
Vix: [vmxCommands.c:558]: VMAutomation_InitiatePowerOff. Trying hard powerOff
```

`InitiatePowerOff` is **Power Off**, the hard one. There is no
`InitiateShutdown`, no soft power-op attempt and no `OS_Halt`. The host was
never asked to shut the guest down, so the daemon was never given the chance to
act and the dirty filesystems are fully accounted for.

That log therefore says nothing about the power-op path either way. The test
that does is **Shut Down Guest** specifically, with the rebuilt daemon running:
from the ESXi host `vim-cmd vmsvc/power.shutdown 34`, or in the UI the Shut Down
Guest OS action rather than Power Off. Run that way it works, which is what the
banner above records.

## A real bug the log did expose

The same log shows the host rejecting the opcode 62 reply outright:

```
Receiving GuestOps.GetToolsProperties request.
VMAutomation: Invalid string received over Guest RPC in OnBackdoorCallReturns.
Error VIX_E_INVALID_ARG in VMAutomationOnBackdoorCallReturns(): One of the
parameters was invalid
```

So `VIX_REPLY_OK_PROPLIST` is malformed on the wire. The host parses the TCLO
reply, fails on the string, and returns `VIX_E_INVALID_ARG` to its caller. This
is independent of the power-op question, since power operations travel over
TCLO under `tools.capability.statechange` rather than through VIX, but it is a
concrete defect with a reproducible error message and worth fixing.

A second entry, from the moment the daemon was stopped between test runs,
confirms the host notices cleanly rather than hanging:

```
Error VIX_E_TOOLS_NOT_RUNNING ... the connection to the guest was closed;
giving up, op=62.
```

## Host access

VM 34 `SCO_5_DEV` on ESXi host 10.1.1.8, datastore path
`/vmfs/volumes/NVMe/SCO_5_DEV`. That settles which host runs 10.1.1.13. The
VCSA at 10.1.1.5 is no use for this: its `shell` is disabled, so the datastore
or the ESXi host is the only route to these logs. **ESXi 7.0.3 accepts RSA keys
only for root**, not ed25519, which fails as an ordinary `Permission denied`.

Two other things worth testing before touching the code again:

* **Workstation 17**, which is what the capability work was written against.
  The ESXi host refuses `tools.set.versiontype`, so the two hosts already differ
  in how they judge a tools daemon.
* The core properties in the opcode 62 reply, which claim
  `GUEST_TOOLS_VERSION` 8900 and `GUEST_OS_FAMILY` 1 (Linux) while the TCLO
  channel reports version `2147483647` (unmanaged). Whether that inconsistency
  matters to the host is untested.

## Running it

The daemon contends with SCO's own `/usr/bin/vmtoolsd`, started by
`/etc/rc2.d/S01vmtoolsd`, because both want the same TCLO channel. Stop that
one first. SCO's daemon contains no `statechange`, no `softpowerop_retry` and no
`OS_Halt` string, and has no plugin directory, so host-initiated shutdown does
not work under it either.

```sh
/etc/rc2.d/S01vmtoolsd stop
/usr/local/sbin/vmtoolsd-sco -v -f      # -v logs the RPC traffic
```

## Tested properly with Shut Down Guest: the capability fix works

14 December 2026, driven from the ESXi host with `vim-cmd vmsvc/power.shutdown 34`
so there is no ambiguity about which action was used. The host now does what it
never did before:

```
Tools: sending 'OS_Halt' (state = 1) state change request
Vix: [vmxCommands.c:536]: VMAutomation_InitiatePowerOff. Tried to soft halt. Success = 1
```

**The capability advertisement is doing its job.** Before it, no soft power-op
was attempted at all.

## A real bug found and fixed: the VIX reply must not carry its NUL

The guest log showed the TCLO channel dying after every VIX exchange:

```
rpc in: Vix_1_Relayed_Command "..."
vix opcode: 62 (0x3e)
channel error, will reopen
```

and the host rejecting the reply with `VMAutomation: Invalid string received
over Guest RPC in OnBackdoorCallReturns` and `VIX_E_INVALID_ARG`.

The reply length was the fault. `dispatch()` sent the VIX reply with `sizeof`,
**including the trailing NUL**, where every other reply uses `strlen`. That one
extra byte mis-frames the host's next message and takes the channel down. The
source comment asserting that VIX requires the NUL is wrong for this host.

Shortening the payload changed nothing, which ruled out length. Dropping the NUL
fixed it outright: the channel now survives the opcode 62 exchange and stays up.

This also retires the standing theory about the 29 `ENABLED` properties. They
were never what blocked shutdown. The reply framing was.

## Where it stands

`OS_Halt` is still not delivered:

```
Tried to soft halt. Success = 1
Tools: Unable to send state change 1: RPC error.
Tools: State change '1' progress: last event 0, event 1, success 0.
```

The failure now lands in **0.8 seconds**, against 13 and 21 seconds before the
framing fix, and the channel survives the VIX exchange for 45 seconds and breaks
only when the state change is attempted. So the remaining fault is localised to
the state-change receive path rather than the VIX reply.

What settled it was the reference implementation rather than further guessing:
`lib/rpcIn` and the TCLO receive loop in the 2010 open-vm-tools source state how
a state-change request is framed and what the guest must do to accept one, and
the source drop is to hand in `sco-vmtools/` as a nested tarball. Anyone
extending the channel should start there for the same reason.

**Source state:** `vmtoolsd-sco.c` carries the NUL fix, which is correct and
should stay. It also carries a diagnostic change that replaces the property-list
reply with `VIX_REPLY_OK_EMPTY` ("OK 0 0 "); `VIX_REPLY_OK_PROPLIST` is still
defined but unused. That substitution is a test scaffold, not a decision, and
whether the real property list should come back depends on whether anything here
needs guest operations. The pre-change file is kept as
`vmtoolsd-sco.c.bak-proplist`.

## The TCLO contract, read from lib/rpcIn

Three faults, each hidden behind the one before it. All three come straight from
`lib/rpcIn/rpcin.c` and `services/plugins/powerOps/powerOps.c` in the 2010
source drop, which is nested inside `sco-vmtools/`.

**1. A reply must not carry its NUL.** `RpcInLoop` builds the result as
`statusLen + resultLen`, where the status is `"OK "` or `"ERROR "` and
`resultLen` is a plain `strlen`. Sending the terminator as well mis-frames the
host's next message and tears the channel down after every VIX exchange.

**2. The loop sends before it receives, every time, even when idle.** On a
cycle with no request `last_result` is NULL and `last_resultLen` 0, and the next
iteration still sends that empty result. `rpcin.c` says why in its own comment:

> This is very important: this is the only way to signal the existence of this
> guest application to VMware

A loop that sends only in response to a request works for as long as the host
keeps talking, which is why the opening burst always succeeded, and then goes
deaf the moment the channel falls quiet. A request the host raises on its own
account, such as a state change, has nowhere to land, and the host reports
`Unable to send state change 1: RPC error`.

There is also no separate kickoff send. `RpcIn_start` opens the channel, leaves
the result empty, sets `mustSend` and schedules the loop, whose first iteration
performs the 0-byte send. Sending a kickoff as well puts two sends back to back
with no receive between them; the second fails and the channel is reopened in a
tight loop.

**3. Accepting a state change is only half of it.** `PowerOpsStateChangeDone`
reports the outcome and does so **before** performing the operation:

```c
msg = g_strdup_printf("tools.os.statechange.status %d %d",
                      success, state->stateChgInProgress);
RpcChannel_Send(state->ctx->rpc, msg, strlen(msg) + 1, NULL, NULL);
/* Finally, perform the requested operation. */
```

Note the `strlen + 1`: this RPCI message does carry its NUL, unlike a TCLO
reply. States are from `lib/include/vmware/guestrpc/powerops.h`: NONE 0, HALT 1,
REBOOT 2, POWERON 3, RESUME 4, SUSPEND 5, which matches the host logging
`sending 'OS_Halt' (state = 1)`.

Without that report the host accepts the halt, waits 30 seconds, logs
`Timed out waiting for state change status` and never completes the operation.
Completing it is what powers the VM off, so this is the step that turns a guest
that merely halts into a VM that stops.

## Progress against the host log

| attempt | host says | guest |
|---|---|---|
| before the capability build | no soft power-op attempted at all | untouched |
| capability fix | `Tried to soft halt. Success = 1`, then `Unable to send state change` | never sees `OS_Halt` |
| NUL fix | same, failing in 0.8s rather than 21s | channel survives VIX |
| loop contract fix | `State change '1' progress: ... success 1` | **clean shutdown to run level 0** |
| status report | to be tested | |

The fourth row is the clean shutdown in the console screenshot: run level 0,
services stopped in order, filesystems synced, no `fsck` on the next boot. The
VM then sits at `Safe to Power Off` because the host is still waiting for the
status it never receives.


## Where this ends

Five changes, each uncovering the next, took the host from not attempting a soft
power operation at all to completing one:

| change | host log |
|---|---|
| advertise `statechange` and `softpowerop_retry` | `Tried to soft halt. Success = 1` |
| drop the NUL from the VIX reply | channel survives the VIX exchange |
| send before receiving, every cycle | `OS_Halt` delivered, guest shuts down |
| reply before the daemon exits | `State change '1' progress: ... success 1` |
| report `tools.os.statechange.status` | `TOOLS state change 1 returned status 1` |

The guest now performs a genuine clean shutdown on `Shut Down Guest`: run level
0, services stopped in order, filesystems unmounted, no `fsck` on the next boot.
`vim-cmd vmsvc/power.shutdown` returns without a fault, and the state change
runs to completion on the host.

**The VM is still not powered off.** It stops at `Safe to Power Off` with
`guestState = "shuttingDown"` and `toolsStatus = "toolsNotRunning"`.

This is not a further fault in the tools protocol. VMware does not power a VM
off at the end of a soft shutdown: it asks the guest to shut down, and the guest
powers the machine off itself as the last act of its own halt sequence, which on
a Linux guest is an ACPI transition to S5. OpenServer 5.0.7 has no ACPI support
and its APM route is closed, because VMware honours Set Power State only from
real mode and OpenServer can only issue it from 32-bit protected mode. See
`virtio-sco/docs/POWEROFF.md`.

So the tools work has delivered the clean shutdown, which is the half that
matters for filesystem integrity, and the remaining half is the same wall the
APM investigation reached, arrived at from the other side.

### The one route not yet tried

The VM is configured `guestOS = "other"` with no `acpi.present = "FALSE"`, so
the VMX does present ACPI hardware. Nothing in OpenServer touches it, but the
emulated registers are there, and an ACPI power-off is a single word written to
the PM1a control register with the S5 sleep type and the enable bit set.

That needs two things, and the first is read-only and safe to establish before
committing to anything: scan low memory through `/dev/mem` for `RSD PTR ` to
find the RSDP, follow it to the FADT for the PM1a_CNT port address, and read the
`\_S5_` object out of the DSDT for the sleep type value. The second is issuing
the `outw` itself, which needs kernel context, and the natural place is the same
`uapm` driver that already runs at exactly this moment in the shutdown: it is
invoked to make the APM call VMware ignores, so it is the right hook for a call
VMware would honour.
