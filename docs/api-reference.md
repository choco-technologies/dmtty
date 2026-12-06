# DMTTY API Reference

## DMDRVI Interface Functions

### dmtty_dmdrvi_create

```c
dmdrvi_context_t dmtty_dmdrvi_create(dmini_context_t config, dmdrvi_dev_num_t* dev_num);
```

Creates the main `/dev/tty` context from INI configuration. Only one context
may exist at a time - a second call fails and returns `NULL`. `config` may be
`NULL`, in which case `/dev/tty` is created unbound with echo and canonical
mode both enabled.

**Parameters:**
- `config` - DMINI context with the `[dmtty]` section (see [configuration.md](configuration.md)), or `NULL` for defaults
- `dev_num` - Output pointer for the main node's device numbering (always `DMDRVI_NUM_ALT_NAME` with `alt_name = "tty"`)

**Returns:** DMDRVI context on success, `NULL` on failure.

---

### dmtty_dmdrvi_free

```c
void dmtty_dmdrvi_free(dmdrvi_context_t context);
```

Frees the context and every node still attached to it (any node that was
never explicitly detached).

---

### dmtty_dmdrvi_open

```c
void* dmtty_dmdrvi_open(dmdrvi_context_t context, int flags, const dmdrvi_dev_num_t* dev_num);
```

Opens a handle to one of the context's nodes, identified by `dev_num`
(the main node's, or one returned by a prior `dmtty_attach()` call /
`DMTTY_HANDLER_NAME_DEVICE_AVAILABLE` event). Fails only if the backing file
cannot be opened; a node with no backing file configured yet opens fine and
forwards to/from the raw kernel stdin/stdout (`Dmod_ReadKernel`/
`Dmod_WriteKernel`) instead.

The backing file is always opened read-write regardless of `flags`, since
echo needs to write back to it even on a read-only open.

**Returns:** Device handle on success, `NULL` on failure.

---

### dmtty_dmdrvi_close

```c
void dmtty_dmdrvi_close(dmdrvi_context_t context, void* handle);
```

Closes the backing file and releases the handle.

---

### dmtty_dmdrvi_read

```c
size_t dmtty_dmdrvi_read(dmdrvi_context_t context, void* handle, void* buffer, size_t size, uint32_t offset);
```

Reads from the backing file through the node's line discipline:

- In raw mode (`dmtty_flag_canonical` not set), forwards whatever is
  available from the backing file directly, echoing it back if
  `dmtty_flag_echo` is set.
- In canonical mode, buffers bytes internally (echoing each one back if
  enabled) until a complete line (`\n`-terminated, or capped at an internal
  128-byte buffer) is assembled, then hands it back to the caller - possibly
  across multiple calls if `size` is smaller than the line.
- With signal mode on (`dmtty_flag_isig`), the interrupt character
  (`DMTTY_VINTR`, Ctrl+C) is never data: in canonical mode it discards the
  partially assembled line with it, in raw mode it ends the read after the
  bytes preceding it in the same batch, and `DMOSI_SIGNAL_INT` is delivered
  to the process the read runs in (the node's foreground process).

`offset` is ignored: dmtty nodes are streams, not seekable files.

**Returns:** Number of bytes copied into `buffer` (`0` if nothing is available
yet - which also covers a read whose `DMTTY_VINTR` interception left no byte
to deliver; the `DMOSI_SIGNAL_INT` it put on the foreground process, not the
return value, is how that interruption is reported).

---

### dmtty_dmdrvi_write

```c
size_t dmtty_dmdrvi_write(dmdrvi_context_t context, void* handle, const void* buffer, size_t size, uint32_t offset);
```

Writes through the node's output discipline to its backing file (or raw
kernel stdout while unbound). With `onlcr` enabled (the default), LF becomes
CRLF; an existing CRLF stays unchanged, including across calls and open handles.
Input echo/canonical flags do not affect output processing. `offset` is ignored.

**Returns:** Number of caller bytes consumed, excluding inserted CR bytes.
A short write can be retried from that offset, including when the backend
accepted the inserted CR but could not yet accept its LF.

---

### dmtty_dmdrvi_ioctl

```c
int dmtty_dmdrvi_ioctl(dmdrvi_context_t context, void* handle, int command, void* arg);
```

See [`dmtty_ioctl_cmd_t`](#ioctl-commands) below.

**Returns:** `0` on success, negative errno on failure.

---

### dmtty_dmdrvi_flush

```c
int dmtty_dmdrvi_flush(dmdrvi_context_t context, void* handle);
```

No-op: dmtty forwards synchronously and keeps no internal output buffer.
Always returns `0` for a valid handle.

---

### dmtty_dmdrvi_stat

```c
int dmtty_dmdrvi_stat(dmdrvi_context_t context, const char* path, dmdrvi_stat_t* stat);
```

Reports a generic stream device (`size = 0`, `mode = 0666`) regardless of
`path`.

---

## IOCTL Commands

All commands operate on the node the given `handle` was opened from.

| Command | `arg` type | Description |
|---|---|---|
| `dmtty_ioctl_cmd_get_flags` | `uint32_t*` | Reads the current IO flags (`dmtty_flags_t` bitmask) |
| `dmtty_ioctl_cmd_set_flags` | `uint32_t*` | Replaces the current IO flags |
| `dmtty_ioctl_cmd_get_backing_path` | `char[DMTTY_MAX_PATH_LEN + 1]` | Copies the backing file path into the buffer |
| `dmtty_ioctl_cmd_set_backing_path` | `const char*` | Re-points *this handle* (and future opens of the same node) at a different backing file, closing the old one |

```c
uint32_t flags;
dmtty_dmdrvi_ioctl(ctx, handle, dmtty_ioctl_cmd_get_flags, &flags);
flags &= ~dmtty_flag_echo;   /* disable local echo */
dmtty_dmdrvi_ioctl(ctx, handle, dmtty_ioctl_cmd_set_flags, &flags);
```

## Direct API (`dmtty.h`)

### dmtty_attach

```c
int dmtty_attach(const char *backing_path, const char *name, uint32_t flags);
```

Attaches `backing_path` as a new `/dev` node without going through the
`dmhaman` event. Requires `/dev/tty` to already be configured (see
`dmtty_dmdrvi_create`).

**Parameters:**
- `backing_path` - full path to forward to/from, e.g. `"/dev/dmuart1"` (required)
- `name` - node name under `/dev`, e.g. `"ttyUSB0"`; `NULL` auto-numbers it as `"ttyN"`
- `flags` - initial `dmtty_flags_t` bitmask; `0` = `DMTTY_FLAGS_DEFAULT` (echo + canonical)

**Returns:** `0` on success. `-ENODEV` if dmtty is not configured yet,
`-EEXIST` if `name` is taken, `-ENAMETOOLONG` if a path/name is too long.

---

### dmtty_detach

```c
int dmtty_detach(const char *name);
```

Removes a node previously created with `dmtty_attach()` or the dmhaman event.
The main `/dev/tty` node (`name == "tty"`) cannot be detached this way.

**Returns:** `0` on success. `-ENOENT` if not found, `-EBUSY` if currently
open, `-EPERM` for `"tty"`.

## dmhaman Event

### DMTTY_HANDLER_NAME_DEVICE_AVAILABLE

```c
#define DMTTY_HANDLER_NAME_DEVICE_AVAILABLE   "dmtty_device_available"

typedef struct
{
    const char *path;   /* full path to the backing device, e.g. "/dev/dmuart1" - required */
    const char *name;   /* suggested node name under /dev; NULL = auto-numbered "ttyN" */
    uint32_t    flags;  /* initial IO flags; 0 = DMTTY_FLAGS_DEFAULT */
} dmtty_device_available_params_t;
```

Any driver that knows its own device path can announce itself as
TTY-compatible without depending on `dmtty` at compile time:

```c
dmtty_device_available_params_t params = {
    .path  = self_device_path,   /* e.g. "/dev/dmuart1" */
    .name  = NULL,
    .flags = 0,
};
dmhaman_call_handler(DMTTY_HANDLER_NAME_DEVICE_AVAILABLE, &params);
```

`dmtty` reacts exactly as `dmtty_attach(params.path, params.name, params.flags)`
would.

## Local pseudoterminals

Use `dmtty_get_ptmx_path()` to get the multiplexer path supplied by devfs.
The name is `ptmx` under the actual devfs mount. Each read-write open creates a
master handle and a distinct `ptyN` slave device in the same mount. The slave can serve as standard input, output, error
and log for a child process. Its TTY settings use the existing slave ioctls.

| Operation | Argument and behavior |
|-----------|-----------------------|
| `dmtty_ioctl_cmd_get_pty_path` | On the master, copies the slave's absolute path into a `char[DMTTY_MAX_PATH_LEN + 1]` buffer. Waits up to one second for publication. |
| `dmtty_ioctl_cmd_set_size` | Takes a pointer to a `dmtty_size_t` containing nonzero columns and rows. |
| `dmtty_ioctl_cmd_get_size` | Copies the shared dimensions into a `dmtty_size_t` on either end. |

Read the master to drain slave output without blocking. Write it to queue
input for the slave. A full input queue can cause a short write. The master
owner can retry the unwritten bytes after the slave has read more input.
Closing the master unpublishes the slave and existing slave readers see EOF.
