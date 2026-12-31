# K-FSW Services

Reusable services for K-FSW nodes: logging, parameters, persistence, files,
events, commands, health, firmware update and housekeeping.

| Service | Kconfig | What it does |
| --- | --- | --- |
| Boot | always | Startup markers, reset cause, image version and the note from the previous run |
| Log | always | Console output, with a level per module |
| Log history | `KFSW_LOG_HISTORY` | Recent text messages in RAM, kept across a reset, with optional remote reads |
| Parameters | `KFSW_PARAM` | Named settings in tables, local or from the ground |
| Persistence | `KFSW_PARAM_PERSISTENCE` | A saved snapshot of the persistent settings |
| Files | `KFSW_FTP` | File transfer in both directions, checked before commit |
| Events | `KFSW_EVENT` | A RAM record of events, separate from the log |
| Journal | `KFSW_JOURNAL` | Boot reports and selected events saved to storage |
| Commands | `KFSW_COMMAND` | Typed commands with typed results, local or remote |
| Health | `KFSW_HEALTH` | Component deadlines and the watchdog |
| Ground watchdog | `KFSW_GNDWDT` | CSP feed with `KFSWWSFK`; `ground_wtd_cnt` reads the countdown |
| Resource monitor | `KFSW_RESMON` | Thread stack use and alert events |
| Firmware update | `KFSW_FWU` | Receives and checks an image and hands it to the bootloader |
| Housekeeping | `KFSW_HK` | Collects a set of values together and keeps the samples |
| File based operations | `KFSW_FBO` | Runs a list of commands from a file, and a time-tagged queue |
| Limits | `KFSW_LIMITS` | Watches numeric parameters and releases a command when one crosses a bound |
| Tables | `KFSW_TABLE` | A whole table uploaded as a file, checked before any of it takes effect |
| Remote execution | `KFSW_REMEXEC` | Runs commands a composition offers, for a caller on another node |
| Boot budget | `KFSW_BOOT_BUDGET` | Refills the startup count MCUboot spends, once a run is stable |
| Golden recovery | `KFSW_GOLDEN` | Reports the recovery image and enters it on command |
| Image scrub | `KFSW_SCRUB` | Re-reads the image slots against a learned CRC32 and reports a change |

Kconfig selects each service and checks its dependencies. Local parameters,
logging, events and health can run without CSP. Remote adapters and FTP need
the communications layer; FTP also needs storage.

Full documentation is on the [K-FSW site](https://dgonzalez97.github.io/k-fsw/).

## Finding a setting

Open **K-FSW services** in `menuconfig`. Press `/` and search for the
symbol without `CONFIG_` to see its dependencies and the file that owns it.
For example, the table service is under Parameters in [Kconfig.param](Kconfig.param).
Update and recovery settings live in [Kconfig.fwu](Kconfig.fwu) and
[Kconfig.boot](Kconfig.boot). Limits, resource monitoring, image scrub and
the ground watchdog share [Kconfig.monitors](Kconfig.monitors).

[Kconfig](Kconfig) lists the fragments in evaluation order. Keep the order
when moving a definition. Kconfig uses the first applicable default.

## Parameters

Parameters are defined by the code that uses them; the parameter service
handles lookup, addressing and type checks.

Settings are addressed by table and offset, and the table number shows what
kind of component defines it:

```text
  table   0 ---- reserved, so an uninitialised field addresses nothing
        1-24 ---- core: identity, platform, links
       25-49 ---- services
       50-99 ---- modules
```

The wire ID uses the table as its high byte and the offset as its low byte.

Scalars, strings and byte arrays are supported. An array is always written and
validated as a whole.

Float and double parameters need `CONFIG_KFSW_PARAM_FLOAT`, on by default.
Their formatting costs about 3.2 KB of flash, and 6.7 KB once the shell's own
conversions go with it, so a composition with no float parameter can turn it
off. Registering one with the option off is refused with `-ENOTSUP`.

### From the ground

`CONFIG_KFSW_PARAM_CSP` adds remote access with the MIT-licensed
[Space Inventor libparam](https://github.com/spaceinventor/libparam) wire
codec. The composition pins the K-FSW fork as a separate west project. CSP
itself is in `kfsw-comms`.

A write from a ground node to two flight nodes, read back afterwards:

![Parameters read and written across a link](https://raw.githubusercontent.com/dgonzalez97/k-fsw/main/docs/media/param-over-a-link.gif)

A named read asks the node for that one descriptor. Listing a node downloads
its descriptors one at a time and checks them with a table CRC, so a lost
packet fails the download instead of leaving a parameter out.

### Persistence

`param_persistent` counts parameters marked persistent. The shared snapshot
includes the read-only `boot_count` and uses a CRC to detect corruption.
The boot attempt budget also counts as persistent, but its owner saves it
in the platform boot store.

With `param_autosave` enabled, an accepted change to a snapshot value
triggers a save. If the save fails, the new value remains in RAM. Check
`param_save_failures` and the log. To save explicitly, use `param save`
or call `kfsw_param_persist_save()`.

## Boot

Prints the startup markers, keeps the reset cause and reports the image
version.

It also reads the last words note the previous run left in `kfsw-platform`,
logs it and records it as an event. A missing note means no valid record was
retained; use the reset-cause flags to distinguish power loss from other resets.

## Boot budget

The MCUboot hook in `kfsw-platform` spends one attempt on every start of the
application image, commanded reboots included. This service only reads and
refills the count. It lives in the platform boot store, not in the parameter
snapshot, so restoring an old snapshot cannot hand back attempts already spent.

At zero, MCUboot starts the recovery image in place and leaves the application
image where it is. With `CONFIG_KFSW_BOOT_BUDGET`, a run that stays healthy for
`CONFIG_KFSW_BOOT_BUDGET_STABLE_S` refills the count, so only startups that
never became stable accumulate. After a ground watchdog reset the refill also
waits for a ground feed, so silent restarts accumulate and end in Golden. The
reset note carries this: another kind of reset in between lets the run refill.

The option depends on `!KFSW_GOLDEN_IMAGE`: recovery neither spends attempts
nor runs the stable check. A node stays in recovery until the ground refills
the count or activates a new image.

A damaged record, meaning a maximum that is not 3, 5 or 10 or a remaining count
above the maximum, restarts from the compiled maximum and is reported.

## Log

One console stream with a global level and a level per module, so raising one
module to debug doesn't flood the console. A file sets its module with a define
before the include.

`CONFIG_KFSW_LOG_SHELL` mirrors messages and markers to active shell sessions
as well as the console. It defaults off. With PARAM composed, table 25 offset
`0x0d` (`log_shell`, u8, live, not persistent) controls mirroring: 0 off, 1 on.
A build with mirroring enabled starts with `log_shell = 1`. Early boot and
interrupt-context messages go to the console only.

## Events

A RAM ring of numeric records: ID, timestamp, sequence number, severity and a
small payload.

Sequence gaps show missed records. The ring counts overwritten records and
is cleared at reset.

The optional journal saves boot reports and events at or above a configured
severity. Its worker drains a bounded queue to a checksummed file. Queued
records can be lost on power failure; full queues and write failures are
counted. `journal_stats`, `journal_tail` and `journal_time` expose the stored
records through the command service.

## Commands

A command has a name, up to four typed arguments and a typed result. Handlers
run to completion, and commands that change something are marked as mutating.

`kfsw_command_init()` validates all definitions before publishing the registry.
Exceeding `CONFIG_KFSW_COMMAND_MAX_COMMANDS` returns `-ENOSPC`. A failed
initialization can be retried. Another caller gets `-EBUSY` while registration
is in progress and `-EALREADY` after publication.

CSP requests identify commands by ID. File procedures and limits use names.
The Zephyr shell has its own list. A shell group can invoke a registered
command by name or call a service API directly.

Legacy calls send one request and wait for one result. Resending is a new
operation, so inspect the node after a timeout before trying again.

`KFSW_COMMAND_RETRY` adds ticket reservations and cached results. A ticketed call
reuses one ticket within an invocation; a new invocation is a new operation.
Tickets expire and are lost on reset. A lost reply can still leave the outcome
unknown.

Tickets do not authenticate commands. Protected actions need the four-digit
`CONFIG_KFSW_NODE_PIN` of the target, from any node: reboot, Golden entry,
firmware upload and activation, protected parameters and the clock. The PIN
travels in clear text; optional radio encryption protects that link separately.

## Health

Components register with the health service and report periodically. The
service feeds the watchdog, so if a component stops reporting, the board resets.

When the service stops feeding it leaves a last words note, and removes it if
the component recovers before the reset.

## Firmware update

An image is written into the secondary slot, checked against a whole-image
CRC32 and handed to the bootloader. It can arrive through the file transfer
service, or through FWU lite, which sends blocks with their own checksum and
resends failed ones for poor links.

FWU lite separates upload from activation: a verified image waits for
`fwu_lite flash`. A successful FTP upload to the reserved firmware path schedules
the trial boot immediately. Both paths expose the slots for readback.

MCUboot checks the signature and reverts an image that isn't confirmed.
Signing an image and authorizing its upload are separate checks.

## File transfer

Client and server over CSP, with RDP and CRC32 on every connection. RDP handles
flow control, retransmission and ordering, so the protocol has no retry layer
of its own. It is not TFTP.

A file uploaded, checked on the node, downloaded again and compared, with the
same CRC32 at every step:

![A file sent and fetched back](https://raw.githubusercontent.com/dgonzalez97/k-fsw/main/docs/media/file-transfer.gif)

### Code layout

The service has request handling, a transfer engine and a transport interface:

```text
  ftp_client   ftp_server   ftp_transfer   ftp_protocol   ftp_store
                              |
                       only the ftp_link API
                              v
                        ftp_link_csp        CSP + RDP
```

> No `#include <csp/...>` and no `kfsw_csp_*()` outside `ftp_link_csp.c`.

The transport is only used through `ftp_link.h`, so a different backend doesn't
change the protocol, the engine or the storage code. A received message points
into the transport's buffer until it is released.

### Transfer rules

Ordinary paths resolve inside `/kfsw/ftp`. Read-only `/hk` and `/boot` paths
expose sample files and firmware slots when enabled. Path traversal, empty
components, backslashes, control characters and embedded NULs are rejected.

A receiver writes a `.part` file, syncs it, checks it and then renames it over
the final name. An existing file is left alone until the rename. The server
handles one request at a time and answers `busy` to the rest.

An interrupted upload resumes by itself: the server keeps the partial, records
the intended size and CRC32 in `<path>.part.map`, and tells the next upload of
the same path where to start. A note that does not match the new request is
ignored. The final check still covers the whole file.

Version 1 has no recursion, globbing, compression or encryption. The protocol is
K-FSW's own and is not compatible with other FTP or TFTP implementations.

## Housekeeping

A housekeeping report collects a set of parameters and returns them in one
request.

A report stores parameter IDs, the same table and offset pair the wire uses,
instead of names. It is checked when it is defined: every parameter must exist
and the values must fit in one packet.

Widths come from the declarations, so every sample of a report has the same
layout. A value that can't be read is zero-filled and flagged instead of left
out.

Each sample fits one CSP packet. Sequence gaps show missed samples.

The timestamp is when the collection started. Local values are read in one
loop, and remote values arrive over the link.

Report definitions survive a reset. Samples are kept in RAM unless `hk store`
writes them to a file. A report can also be sent periodically as a beacon with
`hk beacon`, with a minimum interval.

## Limits

- Commands that do not take the PIN are accepted from any node.
- No general event rate limiting or coalescing.
- File procedures have bounded waits, but no persistent flight planner.

## License

Licensed under [Apache 2.0](LICENSE). Third-party dependencies retain their
own licences.
