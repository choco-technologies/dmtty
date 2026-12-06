# DMTTY Configuration Guide

## Configuration File Format

DMTTY uses INI-format configuration files parsed by the DMINI module, like
every other DMOD driver configured through `dmdevfs`. Unlike `dmuart`/`dmfmc`
there is no board- or MCU-specific configuration: a single `[dmtty]` section
configures the one context dmtty creates (the main `/dev/tty` node).

## Configuration Parameters

All parameters are in the `[dmtty]` section:

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `backing` | string | (unset) | Full path of the file to forward `/dev/tty` to/from at boot, e.g. `/dev/dmuart1`. Left unset, `/dev/tty` exists but is unbound until something attaches a backing file to it - reads/writes fall back to the raw kernel stdin/stdout (`Dmod_ReadKernel`/`Dmod_WriteKernel`) in the meantime. |
| `echo` | bool (`on`/`off`/`1`/`0`/`true`/`false`) | `on` | Echo bytes read back to the backing file (or to raw kernel stdout, while unbound) |
| `onlcr` | bool (`on`/`off`/`1`/`0`/`true`/`false`) | `on` | Convert output LF to CRLF, preserving existing CRLF; independent of echo/canonical input flags |
| `canonical` | bool (`on`/`off`/`1`/`0`/`true`/`false`) | `on` | Assemble input into complete lines before a read returns any of it |
| `isig` | bool (`on`/`off`/`1`/`0`/`true`/`false`) | `on` | Signal mode: intercept the interrupt character (Ctrl+C, `DMTTY_VINTR`) and deliver SIGINT to the foreground process instead of reading it as data (see [Signal processing](#signal-processing-isig)) |

Since `config` may also be `NULL` (dmtty is not given a config file at all),
the same defaults (`echo=on`, `canonical=on`, `isig=on`, `onlcr=on`, unbound) apply in that case
too.

## Examples

### Minimal - just create /dev/tty, bind it later

```ini
[dmtty]
```

### Bind /dev/tty to a UART at boot

```ini
[dmtty]
backing=/dev/dmuart1
echo=on
canonical=on
```

### Raw mode (no echo, byte-at-a-time reads) - e.g. for a binary protocol

```ini
[dmtty]
backing=/dev/dmuart2
echo=off
canonical=off
onlcr=off
isig=off
```

`isig=off` matters here: a binary protocol can legitimately carry `0x03` as
data, and with signal mode on the line discipline would swallow it as Ctrl+C.

## Signal processing (`isig`)

With signal mode on (the default), the interrupt character - `DMTTY_VINTR`,
`0x03`, Ctrl+C on a serial console - belongs to the line discipline, not to
the data:

- it is never echoed and never returned to a reader;
- in canonical mode it discards the partially assembled line with it;
- in raw mode it ends the current read (bytes read before it in the same
  batch are still delivered) and the read reports no data - the signal,
  not the read's return value, is how the interruption travels;
- dmtty delivers `DMOSI_SIGNAL_INT` to the process that owns the node's
  foreground (see below), via `dmosi_process_signal()`.

Who receives the signal: only the foreground handle's read reaches the
interception, and a read runs on the foreground reader's own thread - so the
signal goes to exactly the process Ctrl+C means: the shell at its prompt, or
the child a shell started in the foreground. Before dmosi is up, or for a
read not bound to any process, the byte is still consumed but there is no one
to signal.

What the receiving process does with it is dmosi's Signal API
(`dmosi_process_set_signal_disposition()` / `dmosi_process_take_signal()`):
a process with the default disposition is terminated (exit status
`DMOSI_SIGNAL_EXIT_STATUS(DMOSI_SIGNAL_INT)`), a process that catches SIGINT
- like a shell does at its prompt - retrieves it and reacts itself.

The flag is also runtime-settable per node with `dmtty_ioctl_cmd_set_flags`
(`dmtty_flag_isig`), like `echo` and `canonical`. A shell line editor that
turns echo and canonical off for its own line editing keeps signal mode on -
that is precisely where Ctrl+C has to keep working.

## Additional Nodes

Only the main `/dev/tty` node is created from this configuration file. Every
other node - e.g. `/dev/tty1` for a second UART, or `/dev/ttyUSB0` for some
USB-serial adapter - is created at *runtime*, either by calling
`dmtty_attach()` directly or by another driver broadcasting the
`DMTTY_HANDLER_NAME_DEVICE_AVAILABLE` dmhaman event once it knows its own
device path. See [api-reference.md](api-reference.md) for both.

```c
#include "dmtty.h"

/* Turn /dev/dmuart1 into a new terminal node, e.g. for dmell to redirect to */
int ret = dmtty_attach("/dev/dmuart1", NULL, DMTTY_FLAGS_DEFAULT);
/* -> creates /dev/tty1 (first auto-numbered node) */
```

## Using in dmell

Once a node exists and is bound to a backing file, redirect `dmell`'s
`stdin`/`stdout` to it exactly like any other device file to get a fully
interactive terminal - including echo and line editing - over that backing
device:

```
dmell < /dev/tty1 > /dev/tty1
```

## Output processing

LF to CRLF conversion belongs to the TTY line discipline, so applications can
write ordinary `\n` and backing drivers remain byte streams. It applies both
to application writes and echo, including the unbound kernel-output fallback.
Newly attached nodes enable it by default. Set `onlcr=off` for the main node,
or use `dmtty_ioctl_cmd_set_onlcr` with a `bool*` on any open node to disable it.
The matching `dmtty_ioctl_cmd_get_onlcr` reads the preference.

Input flags and output processing are independent, as in a TTY: a shell line
editor can turn off echo and canonical input while still writing normal text.
For a binary byte stream in both directions, disable echo, canonical input
**and** `onlcr`. Use the backing device directly when no TTY processing is
needed. The YMODEM receiver continues to receive unmodified binary input;
its outgoing protocol control bytes contain no LF and remain unchanged.
