#define DMOD_ENABLE_REGISTRATION    ON
#include "dmod.h"
#include "dmtty.h"
#include "dmdrvi.h"
#include "dmhaman.h"
#include "dmini.h"
#include "dmlist.h"
#include "dmosi.h"
#include "libsystemd.h"
#include <errno.h>
#include <string.h>

#ifdef DMDRVI_IOCTL_CUSTOM_BASE
_Static_assert(dmtty_ioctl_cmd_get_flags == DMDRVI_IOCTL_CUSTOM_BASE,
               "dmtty private ioctl commands must start at DMDRVI_IOCTL_CUSTOM_BASE");
#endif

/**
 * @brief Device class dmtty reports itself under to libsystemd
 *
 * Matches the `[class=tty]` section a device rules file (see
 * tools/console/configs/console.rules) uses to map a newly-reported tty
 * node to a service template such as console@.ini.
 */
#define DMTTY_LIBSYSTEMD_DEVICE_CLASS "tty"

/* Magic set to "DTTY" */
#define DMTTY_CONTEXT_MAGIC     0x44545459

/**
 * @brief Size of the internal line-assembly buffer used in canonical mode
 *
 * A line longer than this is handed back to the caller once full, exactly
 * like hitting a line terminator - it is a safety cap, not a hard protocol
 * limit.
 */
#define DMTTY_LINE_BUFFER_SIZE  128

/**
 * @brief How long a background (non-foreground) reader sleeps between checks
 *        of whether it has become the foreground handle
 *
 * Not a protocol constant, just a balance between wake-up latency and CPU use
 * for a handle that is quietly waiting its turn at the terminal.
 */
#define DMTTY_FOREGROUND_POLL_MS 20

#define PTY_POLL_MS 5
#define PTY_PUBLISH_TIMEOUT_MS 1000
#define PTY_INPUT_CAPACITY 512
#define PTY_OUTPUT_CAPACITY 4096

typedef struct
{
    uint8_t *bytes;
    size_t capacity, head, length;
} pty_queue_t;

typedef struct
{
    dmosi_mutex_t lock;
    dmosi_semaphore_t ready;
    bool closed;
    char path[DMTTY_MAX_PATH_LEN + 1];
    dmtty_size_t size;
    pty_queue_t input, output;
    uint8_t input_bytes[PTY_INPUT_CAPACITY];
    uint8_t output_bytes[PTY_OUTPUT_CAPACITY];
} pty_t;

/**
 * @brief A single exposed device node: a device number plus the backing
 *        file it forwards to/from and the line discipline applied to it
 */
typedef struct dmtty_slot
{
    dmdrvi_dev_num_t dev_num;                          /**< Device number this slot is exposed under */
    pty_t           *pty;
    char            *backing_path;                      /**< Path forwarded to/from (NULL = unbound), owned by this slot */
    uint32_t         flags;                             /**< Current IO flags (dmtty_flags_t bitmask) */
    bool             onlcr;                            /**< Enable LF to CRLF output processing independently of input flags */
    bool             output_cr;                        /**< Last byte successfully sent was CR (also tracks a partially sent CRLF) */
    dmosi_mutex_t     output_lock;                      /**< Serializes output and CRLF state across all handles of this node */
    int              open_count;                        /**< Number of handles currently open on this slot */
    void            *foreground_handle;                 /**< The dmtty_handle_t currently allowed to read from this slot, NULL if unclaimed (see DMTTY_FOREGROUND_POLL_MS) */
    bool             detached;                          /**< Force-detached while still open (see detach_internal()) - already removed from context->slots, freed by the last _close() instead of here */
} dmtty_slot_t;

/**
 * @brief DMDRVI context structure - one per dmtty deployment (the "/dev/tty" context)
 *
 * A single context exposes many device nodes (the main /dev/tty plus any
 * attached via dmtty_attach() or the dmhaman hot-plug event), all sharing
 * this context as documented by dmdrvi_device_available().
 */
struct dmdrvi_context
{
    uint32_t           magic;          /**< Magic number for validation */
    dmlist_context_t  *slots;          /**< List of dmtty_slot_t* exposed by this context */
    dmosi_mutex_t      lock;           /**< Guards `slots` and each slot's mutable fields */
    bool               ptmx_announced;
    uint32_t           next_auto_index; /**< Monotonic counter used to name auto-numbered nodes ("ttyN") */
};

/**
 * @brief Per-open handle
 *
 * Holds the actual open backing file plus the per-open line assembly state,
 * so that two opens of the same node keep independent read progress.
 */
typedef struct
{
    dmtty_slot_t *slot;                          /**< Slot this handle was opened from */
    void         *backing_file;                  /**< Backing file, opened via Dmod_FileOpen(). NULL means the slot is unbound - reads/writes fall back to Dmod_ReadKernel()/Dmod_WriteKernel() (see handle_read()/handle_write()) */
    char          line_buf[DMTTY_LINE_BUFFER_SIZE]; /**< Canonical-mode line assembly buffer */
    size_t        line_len;                       /**< Bytes currently assembled into line_buf */
    size_t        line_pos;                       /**< Read offset into a completed line */
    bool          have_line;                      /**< True once line_buf holds a complete line */
    bool          master;                        /**< An open of ptmx, holding the private PTY alive */
    bool          skip_next_lf;                   /**< True right after a CR was turned into the line terminator, so a following bare LF (the rest of a CRLF pair) is swallowed instead of starting an empty line */
} dmtty_handle_t;

/**
 * @brief The single dmtty context created from configuration (the "/dev/tty" one)
 *
 * dmtty_attach()/dmtty_detach() (the direct API) operate on this context so
 * callers do not need to carry a dmdrvi_context_t around themselves.
 */
static dmdrvi_context_t g_default_context = NULL;
/* Discovery has a module-level lock so it never dereferences a devfs context
 * while that context is being unmounted. */
static dmosi_mutex_t g_ptmx_path_lock;
static char g_ptmx_path[DMTTY_MAX_PATH_LEN + 1];

static const dmdrvi_dev_num_t ptmx_dev = {
    .flags = DMDRVI_NUM_ALT_NAME, .alt_name = DMTTY_PTMX_NAME
};

static bool is_valid_context(dmdrvi_context_t context);
static bool string_to_bool(const char *s, bool default_value);
static bool slot_name_matches(const dmtty_slot_t *slot, const char *name);
static dmtty_slot_t *find_slot_by_dev_num(dmdrvi_context_t context, const dmdrvi_dev_num_t *dev_num);
static dmtty_slot_t *find_slot_by_name_locked(dmdrvi_context_t context, const char *name);
static dmtty_slot_t *find_slot_by_backing_path_locked(dmdrvi_context_t context, const char *backing_path);
static int compare_slot_ptr(const void *data1, const void *data2);
static dmtty_slot_t *create_slot(void);
static void free_slot(dmtty_slot_t *slot);
static size_t handle_read(dmtty_handle_t *h, void *buffer, size_t size);
static size_t handle_write(dmtty_handle_t *h, const void *buffer, size_t size);
static int attach_internal(dmdrvi_context_t context, const char *backing_path, const char *name,
                            uint32_t flags, dmdrvi_dev_num_t *dev_num_out);
static int detach_internal(dmdrvi_context_t context, const char *name, bool force);
static int on_device_available(void *parameters, void *user_ctx);
static int on_device_unavailable(void *parameters, void *user_ctx);

/* ---- Helpers ---- */

static bool is_valid_context(dmdrvi_context_t context)
{
    return context != NULL && context->magic == DMTTY_CONTEXT_MAGIC;
}

static bool string_to_bool(const char *s, bool default_value)
{
    if (s == NULL)
    {
        return default_value;
    }
    if (strcmp(s, "off") == 0 || strcmp(s, "0") == 0 || strcmp(s, "false") == 0)
    {
        return false;
    }
    if (strcmp(s, "on") == 0 || strcmp(s, "1") == 0 || strcmp(s, "true") == 0)
    {
        return true;
    }
    return default_value;
}

static bool slot_name_matches(const dmtty_slot_t *slot, const char *name)
{
    return (slot->dev_num.flags & DMDRVI_NUM_ALT_NAME) != 0 &&
           strncmp(slot->dev_num.alt_name, name, sizeof(slot->dev_num.alt_name)) == 0;
}

/* Caller must hold context->lock */
static dmtty_slot_t *find_slot_by_dev_num(dmdrvi_context_t context, const dmdrvi_dev_num_t *dev_num)
{
    size_t count = dmlist_size(context->slots);
    for (size_t i = 0; i < count; i++)
    {
        dmtty_slot_t *slot = (dmtty_slot_t *)dmlist_get(context->slots, i);
        if (slot->dev_num.flags == dev_num->flags &&
            slot->dev_num.major == dev_num->major &&
            slot->dev_num.minor == dev_num->minor &&
            strncmp(slot->dev_num.alt_name, dev_num->alt_name, sizeof(slot->dev_num.alt_name)) == 0)
        {
            return slot;
        }
    }
    return NULL;
}

/* Caller must hold context->lock */
static dmtty_slot_t *find_slot_by_name_locked(dmdrvi_context_t context, const char *name)
{
    size_t count = dmlist_size(context->slots);
    for (size_t i = 0; i < count; i++)
    {
        dmtty_slot_t *slot = (dmtty_slot_t *)dmlist_get(context->slots, i);
        if (slot_name_matches(slot, name))
        {
            return slot;
        }
    }
    return NULL;
}

/* Caller must hold context->lock */
static dmtty_slot_t *find_slot_by_backing_path_locked(dmdrvi_context_t context, const char *backing_path)
{
    size_t count = dmlist_size(context->slots);
    for (size_t i = 0; i < count; i++)
    {
        dmtty_slot_t *slot = (dmtty_slot_t *)dmlist_get(context->slots, i);
        if (slot->backing_path != NULL && strcmp(slot->backing_path, backing_path) == 0)
        {
            return slot;
        }
    }
    return NULL;
}

static int compare_slot_ptr(const void *data1, const void *data2)
{
    return (data1 == data2) ? 0 : 1;
}

/* Output state belongs to the node: stdout and input echo can use different
 * open handles while still sharing the same physical byte stream. */
static dmtty_slot_t *create_slot(void)
{
    dmtty_slot_t *slot = Dmod_Malloc(sizeof(*slot));
    if (slot == NULL) return NULL;
    memset(slot, 0, sizeof(*slot));
    slot->onlcr = true;
    slot->output_lock = dmosi_mutex_create(false);
    if (slot->output_lock == NULL)
    {
        Dmod_Free(slot);
        return NULL;
    }
    return slot;
}

static void free_slot(dmtty_slot_t *slot)
{
    if (slot->pty != NULL)
    {
        dmosi_semaphore_destroy(slot->pty->ready);
        dmosi_mutex_destroy(slot->pty->lock);
        Dmod_Free(slot->pty);
    }
    Dmod_Free(slot->backing_path);
    dmosi_mutex_destroy(slot->output_lock);
    Dmod_Free(slot);
}

/* Both queue indices are protected by the master lock. */
static size_t queue_read(pty_queue_t *queue, void *data, size_t size)
{
    size_t count = size < queue->length ? size : queue->length;
    for (size_t i = 0; i < count; ++i)
    {
        ((uint8_t *)data)[i] = queue->bytes[queue->head];
        if (++queue->head == queue->capacity)
            queue->head = 0;
    }
    queue->length -= count;
    return count;
}

static size_t queue_write(pty_queue_t *queue, const void *data, size_t size)
{
    size_t space = queue->capacity - queue->length;
    size_t count = size < space ? size : space;
    size_t tail = (queue->head + queue->length) % queue->capacity;
    for (size_t i = 0; i < count; ++i)
    {
        queue->bytes[tail] = ((const uint8_t *)data)[i];
        if (++tail == queue->capacity)
            tail = 0;
    }
    queue->length += count;
    return count;
}

static size_t pty_slave_read(pty_t *pty, void *data, size_t size)
{
    for (;;)
    {
        dmosi_mutex_lock(pty->lock);
        bool closed = pty->closed;
        size_t count = closed ? 0 : queue_read(&pty->input, data, size);
        dmosi_mutex_unlock(pty->lock);
        if (closed || count != 0)
            return count;
        dmosi_thread_sleep(PTY_POLL_MS);
    }
}

static size_t pty_slave_write(pty_t *pty, const void *data, size_t size)
{
    size_t sent = 0;
    while (sent < size)
    {
        dmosi_mutex_lock(pty->lock);
        bool closed = pty->closed;
        if (!closed)
            sent += queue_write(&pty->output, (const uint8_t *)data + sent, size - sent);
        dmosi_mutex_unlock(pty->lock);
        if (closed || sent == size)
            break;
        dmosi_thread_sleep(PTY_POLL_MS);
    }
    return sent;
}

/**
 * @brief Read through a handle, falling back to raw kernel I/O when unbound
 *
 * An unbound slot (h->backing_file == NULL, see dmtty_slot_t::backing_path)
 * has nothing to forward to/from, so /dev/tty instead reads straight from
 * the kernel's raw stdin via Dmod_ReadKernel() - the same fallback stdio
 * itself uses when nothing is bound (see dmod_sal.h).
 */
static size_t handle_read(dmtty_handle_t *h, void *buffer, size_t size)
{
    if (h->slot->pty != NULL)
        return pty_slave_read(h->slot->pty, buffer, size);
    if (h->backing_file != NULL)
    {
        return Dmod_FileRead(buffer, 1, size, h->backing_file);
    }
    return Dmod_ReadKernel(buffer, size);
}

/**
 * @brief Write through a handle, falling back to raw kernel I/O when unbound
 *
 * Counterpart of handle_read(): an unbound slot writes straight to the
 * kernel's raw stdout via Dmod_WriteKernel().
 */
static size_t backing_write(dmtty_handle_t *h, const void *buffer, size_t size)
{
    if (h->slot->pty != NULL)
        return pty_slave_write(h->slot->pty, buffer, size);
    if (h->backing_file != NULL)
    {
        return Dmod_FileWrite(buffer, 1, size, h->backing_file);
    }
    return Dmod_WriteKernel(buffer, size);
}

/**
 * Apply output discipline once, for application writes and input echo alike.
 * Return consumed input bytes, excluding inserted CRs. Remember a successful
 * CR even if the following LF cannot be sent, so retrying a short write does
 * not insert a second CR. Existing CRLF is preserved across calls/handles.
 */
static size_t handle_write(dmtty_handle_t *h, const void *buffer, size_t size)
{
    dmtty_slot_t *slot = h->slot;
    const unsigned char *bytes = buffer;
    size_t consumed = 0;
    dmosi_mutex_lock(slot->output_lock);

    /* Output processing is independent of echo/canonical input. Shell line
     * editors disable both input flags while still writing terminal text. */
    if (!slot->onlcr)
    {
        consumed = backing_write(h, buffer, size);
        slot->output_cr = false;
    }
    else while (consumed < size)
    {
        if (bytes[consumed] == '\n' && !slot->output_cr)
        {
            if (backing_write(h, "\r", 1) != 1) break;
            slot->output_cr = true;
        }

        /* Batch ordinary text, stopping before the next LF that may need CR. */
        size_t end = consumed + 1;
        while (end < size && bytes[end] != '\n') end++;
        size_t requested = end - consumed;
        size_t n = backing_write(h, bytes + consumed, requested);
        if (n > 0) slot->output_cr = bytes[consumed + n - 1] == '\r';
        consumed += n;
        if (n < requested) break;
    }

    dmosi_mutex_unlock(slot->output_lock);
    return consumed;
}

/**
 * @brief Shared implementation behind dmtty_attach() and the
 *        DMTTY_HANDLER_NAME_DEVICE_AVAILABLE dmhaman event
 */
static int attach_internal(dmdrvi_context_t context, const char *backing_path, const char *name,
                            uint32_t flags, dmdrvi_dev_num_t *dev_num_out)
{
    if (!is_valid_context(context) || backing_path == NULL || backing_path[0] == '\0')
    {
        return -EINVAL;
    }

    if (name != NULL && strcmp(name, DMTTY_PTMX_NAME) == 0)
        return -EEXIST;

    if (name != NULL && strlen(name) > DMDRVI_ALT_NAME_MAX_LEN)
    {
        return -ENAMETOOLONG;
    }

    dmosi_mutex_lock(context->lock);

    char name_buf[DMDRVI_ALT_NAME_MAX_LEN + 1];
    if (name != NULL)
    {
        if (find_slot_by_name_locked(context, name) != NULL)
        {
            dmosi_mutex_unlock(context->lock);
            return -EEXIST;
        }
        Dmod_SnPrintf(name_buf, sizeof(name_buf), "%s", name);
    }
    else
    {
        do
        {
            Dmod_SnPrintf(name_buf, sizeof(name_buf), "tty%u", context->next_auto_index++);
        } while (find_slot_by_name_locked(context, name_buf) != NULL);
    }

    dmtty_slot_t *slot = create_slot();
    if (slot == NULL)
    {
        dmosi_mutex_unlock(context->lock);
        return -ENOMEM;
    }
    slot->dev_num.flags = DMDRVI_NUM_ALT_NAME;
    Dmod_SnPrintf(slot->dev_num.alt_name, sizeof(slot->dev_num.alt_name), "%s", name_buf);
    slot->backing_path = Dmod_StrDup(backing_path);
    slot->flags = (flags != 0) ? flags : DMTTY_FLAGS_DEFAULT;

    if (slot->backing_path == NULL || !dmlist_push_back(context->slots, slot))
    {
        free_slot(slot);
        dmosi_mutex_unlock(context->lock);
        return -ENOMEM;
    }

    dmdrvi_dev_num_t new_dev_num = slot->dev_num;
    dmosi_mutex_unlock(context->lock);

    /* Notify dmdevfs outside the lock: it may call back into this driver
     * (e.g. dmtty_dmdrvi_open) from a hot-plug worker thread. */
    dmdrvi_device_available(context, &new_dev_num);

    if (dev_num_out != NULL)
    {
        *dev_num_out = new_dev_num;
    }

    DMOD_LOG_INFO("dmtty: attached '%s' -> %s\n", name_buf, backing_path);
    return 0;
}

/**
 * @brief Shared implementation behind dmtty_detach()
 *
 * @param force When the slot is still open (open_count > 0), the explicit
 *   dmtty_detach() API (force=false) refuses with -EBUSY so a caller can
 *   retry - but the hot-plug DEVICE_UNAVAILABLE path (force=true, see
 *   on_device_unavailable()) has no "later" to retry at: the backing device
 *   is already gone, and every handle still open on it (e.g. a shell
 *   blocked in read()) will see EOF on its next read and close on its own
 *   eventually. Forcing here unpublishes the slot immediately (removed from
 *   context->slots, so it can no longer be found/reopened) while leaving the
 *   struct itself alive for those handles' `h->slot` pointers - the last
 *   _close() on it does the actual free (see the `detached` check there).
 *   Without this, a backing device that goes away while still open (true for
 *   essentially every telnetd disconnect, since the shell reading it is
 *   normally mid-read at that exact moment) would leak this slot forever.
 */
static int detach_internal(dmdrvi_context_t context, const char *name, bool force)
{
    if (!is_valid_context(context) || name == NULL || name[0] == '\0')
    {
        return -EINVAL;
    }

    if (strcmp(name, "tty") == 0)
    {
        /* The main node was created from configuration by dmdevfs itself and
         * is not a dynamic (hot-plugged) node - it may only go away when the
         * whole context is freed via dmtty_dmdrvi_free(). */
        return -EPERM;
    }

    dmosi_mutex_lock(context->lock);
    dmtty_slot_t *slot = find_slot_by_name_locked(context, name);
    if (slot == NULL)
    {
        dmosi_mutex_unlock(context->lock);
        return -ENOENT;
    }
    if (!force && (slot->open_count > 0 || slot->pty != NULL))
    {
        dmosi_mutex_unlock(context->lock);
        return -EBUSY;
    }

    const bool private_pty = slot->pty != NULL;
    bool free_now = (slot->open_count == 0);
    dmdrvi_dev_num_t dev_num = slot->dev_num;
    dmlist_remove(context->slots, slot, compare_slot_ptr);
    if (!free_now)
    {
        slot->detached = true;
    }
    dmosi_mutex_unlock(context->lock);

    dmdrvi_device_unavailable(context, &dev_num);

    /* Best-effort: libsystemd is an optional integration (device rules /
     * console@.ini), not a hard dependency of dmtty - a build/deployment
     * without it loaded must keep attaching/detaching nodes normally. */
    if (!private_pty && Dmod_IsFunctionConnected((void*)libsystemd_notify_device_removed))
    {
        int notify_ret = libsystemd_notify_device_removed(DMTTY_LIBSYSTEMD_DEVICE_CLASS, name);
        if (notify_ret != 0 && notify_ret != -ENOENT)
        {
            DMOD_LOG_WARN("dmtty: libsystemd_notify_device_removed('%s') failed: %d\n", name, notify_ret);
        }
    }

    if (free_now)
    {
        free_slot(slot);
    }

    DMOD_LOG_INFO("dmtty: detached '%s'\n", name);
    return 0;
}

/**
 * @brief dmhaman callback registered under DMTTY_HANDLER_NAME_DEVICE_AVAILABLE
 *
 * Lets a driver (e.g. dmuart, once it knows its own device path) announce
 * itself as TTY-compatible without a compile-time dependency on dmtty.
 */
static int on_device_available(void *parameters, void *user_ctx)
{
    dmdrvi_context_t context = (dmdrvi_context_t)user_ctx;
    const dmtty_device_available_params_t *params = (const dmtty_device_available_params_t *)parameters;

    if (params == NULL || params->path == NULL)
    {
        DMOD_LOG_ERROR("dmtty: invalid device_available event parameters\n");
        return -EINVAL;
    }

    uint32_t flags = (params->flags != 0) ? params->flags : DMTTY_FLAGS_DEFAULT;
    int ret = attach_internal(context, params->path, params->name, flags, NULL);
    if (ret != 0)
    {
        DMOD_LOG_ERROR("dmtty: failed to attach '%s' from device_available event: %d\n", params->path, ret);
    }
    return ret;
}

/**
 * @brief dmhaman callback registered under DMTTY_HANDLER_NAME_DEVICE_UNAVAILABLE
 *
 * Counterpart of on_device_available(): detaches the node(s) previously
 * attached for a backing device that is now going away.
 */
static int on_device_unavailable(void *parameters, void *user_ctx)
{
    dmdrvi_context_t context = (dmdrvi_context_t)user_ctx;
    const dmtty_device_unavailable_params_t *params = (const dmtty_device_unavailable_params_t *)parameters;

    if (params == NULL || params->path == NULL)
    {
        DMOD_LOG_ERROR("dmtty: invalid device_unavailable event parameters\n");
        return -EINVAL;
    }

    dmosi_mutex_lock(context->lock);
    dmtty_slot_t *slot = find_slot_by_backing_path_locked(context, params->path);
    char name_buf[DMDRVI_ALT_NAME_MAX_LEN + 1];
    if (slot != NULL)
    {
        Dmod_SnPrintf(name_buf, sizeof(name_buf), "%s", slot->dev_num.alt_name);
    }
    dmosi_mutex_unlock(context->lock);

    if (slot == NULL)
    {
        DMOD_LOG_WARN("dmtty: no node backed by '%s' to detach from device_unavailable event\n", params->path);
        return -ENOENT;
    }

    int ret = detach_internal(context, name_buf, true);
    if (ret != 0)
    {
        DMOD_LOG_ERROR("dmtty: failed to detach '%s' from device_unavailable event: %d\n", name_buf, ret);
    }
    return ret;
}

/* ---- DMOD lifecycle ---- */

int dmod_init(const Dmod_Config_t *Config)
{
    g_ptmx_path_lock = dmosi_mutex_create(false);
    if (g_ptmx_path_lock == NULL)
        return -ENOMEM;
    DMOD_LOG_INFO("DMTTY module initialized\n");
    return 0;
}

int dmod_deinit(void)
{
    dmosi_mutex_destroy(g_ptmx_path_lock);
    g_ptmx_path_lock = NULL;
    DMOD_LOG_INFO("DMTTY module deinitialized\n");
    return 0;
}

/* ---- Direct API (dmtty.h) ---- */

int dmtty_attach(const char *backing_path, const char *name, uint32_t flags)
{
    if (g_default_context == NULL)
    {
        DMOD_LOG_ERROR("dmtty_attach: dmtty has not been configured yet (no /dev/tty context)\n");
        return -ENODEV;
    }
    return attach_internal(g_default_context, backing_path, name, flags, NULL);
}

int dmtty_detach(const char *name)
{
    if (g_default_context == NULL)
    {
        return -ENODEV;
    }
    return detach_internal(g_default_context, name, false);
}

static void set_ptmx_path(const char *path)
{
    size_t length = strlen(path);
    dmosi_mutex_lock(g_ptmx_path_lock);
    if (length < sizeof(g_ptmx_path))
        memcpy(g_ptmx_path, path, length + 1);
    else
        g_ptmx_path[0] = '\0';
    dmosi_mutex_unlock(g_ptmx_path_lock);
    if (length >= sizeof(g_ptmx_path))
        DMOD_LOG_ERROR("dmtty: ptmx path is too long\n");
}

int dmtty_get_ptmx_path(char *path, size_t capacity)
{
    if (path == NULL || capacity == 0)
        return -EINVAL;
    if (g_ptmx_path_lock == NULL)
        return -ENOENT;

    dmosi_mutex_lock(g_ptmx_path_lock);
    size_t length = strlen(g_ptmx_path);
    int ret = length == 0 ? -ENOENT : length >= capacity ? -ENAMETOOLONG : 0;
    if (ret == 0)
        memcpy(path, g_ptmx_path, length + 1);
    dmosi_mutex_unlock(g_ptmx_path_lock);
    return ret;
}

/* Each open of ptmx owns a new pair. Its reference keeps the slave slot
 * alive until the master is closed, including while devfs publishes it. */
static dmtty_slot_t *create_pty(dmdrvi_context_t context)
{
    dmtty_slot_t *slot = create_slot();
    if (slot == NULL)
        return NULL;
    pty_t *pty = Dmod_Malloc(sizeof(*pty));
    if (pty == NULL)
    {
        free_slot(slot);
        return NULL;
    }
    memset(pty, 0, sizeof(*pty));
    pty->lock = dmosi_mutex_create(false);
    pty->ready = dmosi_semaphore_create(0, 1);
    if (pty->lock == NULL || pty->ready == NULL)
    {
        if (pty->ready != NULL)
            dmosi_semaphore_destroy(pty->ready);
        if (pty->lock != NULL)
            dmosi_mutex_destroy(pty->lock);
        Dmod_Free(pty);
        free_slot(slot);
        return NULL;
    }
    pty->input = (pty_queue_t){ pty->input_bytes, sizeof(pty->input_bytes), 0, 0 };
    pty->output = (pty_queue_t){ pty->output_bytes, sizeof(pty->output_bytes), 0, 0 };
    pty->size = (dmtty_size_t){80, 24};
    slot->pty = pty;
    slot->flags = DMTTY_FLAGS_DEFAULT;
    slot->dev_num.flags = DMDRVI_NUM_ALT_NAME;
    slot->open_count = 1;

    dmosi_mutex_lock(context->lock);
    do
    {
        Dmod_SnPrintf(slot->dev_num.alt_name, sizeof(slot->dev_num.alt_name),
                      "pty%u", context->next_auto_index++);
    } while (find_slot_by_name_locked(context, slot->dev_num.alt_name) != NULL);
    bool added = dmlist_push_back(context->slots, slot);
    dmosi_mutex_unlock(context->lock);
    if (!added)
    {
        free_slot(slot);
        return NULL;
    }
    dmdrvi_device_available(context, &slot->dev_num);
    return slot;
}

/* The semaphore acts as a latch: once signaled, all callers can read the
 * same path. Devfs calls path_ready after the slave can be opened. */
static int get_pty_path(pty_t *pty, char *path)
{
    int ret = dmosi_semaphore_wait(pty->ready, 1, PTY_PUBLISH_TIMEOUT_MS);
    if (ret != 0)
        return ret;
    dmosi_mutex_lock(pty->lock);
    size_t length = strlen(pty->path);
    if (length != 0)
        memcpy(path, pty->path, length + 1);
    dmosi_mutex_unlock(pty->lock);
    (void)dmosi_semaphore_post(pty->ready, 1);
    return length == 0 ? -ENAMETOOLONG : 0;
}

static int pty_ioctl(pty_t *pty, bool master, int command, void *arg)
{
    if (pty == NULL || (command == dmtty_ioctl_cmd_get_pty_path && !master))
        return -ENOTTY;
    if (arg == NULL)
        return -EINVAL;
    if (command == dmtty_ioctl_cmd_get_pty_path)
        return get_pty_path(pty, arg);

    dmtty_size_t *size = arg;
    if (command == dmtty_ioctl_cmd_set_size && (size->columns == 0 || size->rows == 0))
        return -EINVAL;
    dmosi_mutex_lock(pty->lock);
    if (command == dmtty_ioctl_cmd_set_size)
        pty->size = *size;
    else
        *size = pty->size;
    dmosi_mutex_unlock(pty->lock);
    return 0;
}

/* ---- DMDRVI interface ---- */

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, dmdrvi_context_t, _create, ( dmini_context_t config, dmdrvi_dev_num_t* dev_num ))
{
    if (dev_num == NULL)
    {
        DMOD_LOG_ERROR("Invalid parameters to dmtty_dmdrvi_create\n");
        return NULL;
    }

    if (g_default_context != NULL)
    {
        DMOD_LOG_ERROR("dmtty is already configured - only one /dev/tty context is supported\n");
        return NULL;
    }

    dmdrvi_context_t context = Dmod_Malloc(sizeof(struct dmdrvi_context));
    if (context == NULL)
    {
        return NULL;
    }
    memset(context, 0, sizeof(*context));
    context->magic = DMTTY_CONTEXT_MAGIC;
    context->slots = dmlist_create();
    context->lock  = dmosi_mutex_create(false);
    if (context->slots == NULL || context->lock == NULL)
    {
        DMOD_LOG_ERROR("Failed to allocate dmtty context resources\n");
        dmlist_destroy(context->slots);
        dmosi_mutex_destroy(context->lock);
        Dmod_Free(context);
        return NULL;
    }

    dmtty_slot_t *main_slot = create_slot();
    if (main_slot == NULL)
    {
        dmlist_destroy(context->slots);
        dmosi_mutex_destroy(context->lock);
        Dmod_Free(context);
        return NULL;
    }
    main_slot->dev_num.flags = DMDRVI_NUM_ALT_NAME;
    Dmod_SnPrintf(main_slot->dev_num.alt_name, sizeof(main_slot->dev_num.alt_name), "tty");

    /* [dmtty] section is optional: with no config at all dmtty still creates
     * an (unbound) /dev/tty with the usual echo+canonical defaults, ready to
     * be pointed at a backing file later via dmtty_attach()/ioctl. Until then
     * it forwards to/from the raw kernel stdin/stdout (see handle_read()/
     * handle_write()) instead of going nowhere. */
    const char *backing = (config != NULL) ? dmini_get_string(config, "dmtty", "backing", NULL) : NULL;
    if (backing != NULL)
    {
        main_slot->backing_path = Dmod_StrDup(backing);
        if (main_slot->backing_path == NULL)
        {
            DMOD_LOG_ERROR("dmtty: failed to allocate 'backing' path from configuration\n");
            free_slot(main_slot);
            dmlist_destroy(context->slots);
            dmosi_mutex_destroy(context->lock);
            Dmod_Free(context);
            return NULL;
        }
    }

    bool echo_enabled = string_to_bool((config != NULL) ? dmini_get_string(config, "dmtty", "echo", "on") : "on", true);
    bool canonical_enabled = string_to_bool((config != NULL) ? dmini_get_string(config, "dmtty", "canonical", "on") : "on", true);
    bool isig_enabled = string_to_bool((config != NULL) ? dmini_get_string(config, "dmtty", "isig", "on") : "on", true);
    main_slot->onlcr = string_to_bool((config != NULL) ? dmini_get_string(config, "dmtty", "onlcr", "on") : "on", true);
    main_slot->flags = (echo_enabled ? dmtty_flag_echo : 0) | (canonical_enabled ? dmtty_flag_canonical : 0) | (isig_enabled ? dmtty_flag_isig : 0);

    if (!dmlist_push_back(context->slots, main_slot))
    {
        DMOD_LOG_ERROR("dmtty: failed to register the main /dev/tty node\n");
        free_slot(main_slot);
        dmlist_destroy(context->slots);
        dmosi_mutex_destroy(context->lock);
        Dmod_Free(context);
        return NULL;
    }

    if (dmhaman_register_handler(DMTTY_HANDLER_NAME_DEVICE_AVAILABLE, on_device_available, context) != 0)
    {
        DMOD_LOG_WARN("dmtty: failed to register '%s' dmhaman handler - hot-plug announcements will be ignored\n",
                      DMTTY_HANDLER_NAME_DEVICE_AVAILABLE);
    }

    if (dmhaman_register_handler(DMTTY_HANDLER_NAME_DEVICE_UNAVAILABLE, on_device_unavailable, context) != 0)
    {
        DMOD_LOG_WARN("dmtty: failed to register '%s' dmhaman handler - hot-unplug announcements will be ignored\n",
                      DMTTY_HANDLER_NAME_DEVICE_UNAVAILABLE);
    }

    *dev_num = main_slot->dev_num;
    g_default_context = context;

    DMOD_LOG_INFO("dmtty configured: alt_name='%s'%s%s (echo=%s, canonical=%s, isig=%s)\n",
        main_slot->dev_num.alt_name,
        main_slot->backing_path != NULL ? " backed by " : "",
        main_slot->backing_path != NULL ? main_slot->backing_path : "",
        echo_enabled ? "on" : "off",
        canonical_enabled ? "on" : "off",
        isig_enabled ? "on" : "off");

    return context;
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, void, _free, ( dmdrvi_context_t context ))
{
    if (!is_valid_context(context))
    {
        return;
    }

    set_ptmx_path("");
    dmhaman_unregister_handler(DMTTY_HANDLER_NAME_DEVICE_AVAILABLE, on_device_available);
    dmhaman_unregister_handler(DMTTY_HANDLER_NAME_DEVICE_UNAVAILABLE, on_device_unavailable);

    size_t count = dmlist_size(context->slots);
    for (size_t i = 0; i < count; i++)
    {
        dmtty_slot_t *slot = dmlist_get(context->slots, i);
        free_slot(slot);
    }
    dmlist_destroy(context->slots);
    dmosi_mutex_destroy(context->lock);

    if (g_default_context == context)
    {
        g_default_context = NULL;
    }

    context->magic = 0;
    Dmod_Free(context);
}

/* Balances the open reservation, including when a private slave is
 * unpublished while its handle is still being opened. */
static void unpin_slot(dmdrvi_context_t context, dmtty_slot_t *slot, dmtty_handle_t *handle)
{
    dmosi_mutex_lock(context->lock);
    if (slot->foreground_handle == handle)
        slot->foreground_handle = NULL;
    --slot->open_count;
    bool release = slot->detached && slot->open_count == 0;
    dmosi_mutex_unlock(context->lock);
    if (release)
        free_slot(slot);
}

/*
 * NOTE on the `_open` signature: dmdrvi.h documents dmdrvi_open() as taking a
 * trailing `const dmdrvi_dev_num_t*` so dmdevfs can tell the driver which of
 * a context's devices is being opened. dmtty relies on that: unlike a driver
 * with one device per context (e.g. dmuart, dmfmc), a single dmtty context
 * exposes the main /dev/tty node plus every node created via dmtty_attach()
 * or a dmhaman hot-plug event, so dev_num is required to pick the right one.
 */
dmod_dmdrvi_dif_api_declaration(2.0, dmtty, void*, _open, ( dmdrvi_context_t context, int flags, const dmdrvi_dev_num_t* dev_num ))
{
    if (!is_valid_context(context) || dev_num == NULL)
    {
        DMOD_LOG_ERROR("Invalid parameters in dmtty_dmdrvi_open\n");
        return NULL;
    }

    bool master = dev_num->flags == ptmx_dev.flags &&
                  strcmp(dev_num->alt_name, ptmx_dev.alt_name) == 0;
    /* Devfs probes nodes with a read-only open. Only a read-write open
     * of the multiplexer should allocate a new pseudoterminal. */
    if (master && (flags & DMDRVI_O_RDWR) == 0)
        return NULL;

    dmtty_handle_t *handle = Dmod_Malloc(sizeof(*handle));
    if (handle == NULL)
        return NULL;

    dmtty_slot_t *slot;
    if (master)
    {
        slot = create_pty(context);
    }
    else
    {
        dmosi_mutex_lock(context->lock);
        slot = find_slot_by_dev_num(context, dev_num);
        if (slot != NULL)
            slot->open_count++;
        dmosi_mutex_unlock(context->lock);
    }

    if (slot == NULL)
    {
        Dmod_Free(handle);
        if (!master)
            DMOD_LOG_ERROR("dmtty: no device node matches the requested dev_num\n");
        return NULL;
    }

    /* For conventional TTYs, always open the backend read-write so echo
     * can write back even when the caller opened only for reading. */
    void *backing_file = NULL;
    if (slot->backing_path != NULL)
    {
        backing_file = Dmod_FileOpen(slot->backing_path, "r+");
        if (backing_file == NULL)
        {
            DMOD_LOG_ERROR("dmtty: failed to open backing file '%s'\n", slot->backing_path);
            unpin_slot(context, slot, NULL);
            Dmod_Free(handle);
            return NULL;
        }
    }

    memset(handle, 0, sizeof(*handle));
    handle->slot = slot;
    handle->backing_file = backing_file;
    handle->master = master;

    /* Opening a node does not make the handle its foreground reader: the first handle that reads an unclaimed node does (_read()). A
     * process has a handle for each of its streams, opened one after another, and only the one bound to stdin ever reads - claiming on
     * open would hand the node to whichever happened to be opened while it was unclaimed (stdout of a child whose stdin is re-bound,
     * for one), and the reader would then wait for its turn forever. */
    return handle;
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, void, _close, ( dmdrvi_context_t context, void* handle ))
{
    if (!is_valid_context(context) || handle == NULL)
    {
        return;
    }

    dmtty_handle_t *h = (dmtty_handle_t *)handle;
    if (h->backing_file != NULL)
    {
        Dmod_FileClose(h->backing_file);
    }

    if (h->master)
    {
        pty_t *pty = h->slot->pty;
        dmosi_mutex_lock(pty->lock);
        pty->closed = true;
        dmosi_mutex_unlock(pty->lock);
        (void)detach_internal(context, h->slot->dev_num.alt_name, true);
    }
    unpin_slot(context, h->slot, h);
    Dmod_Free(handle);
}

/**
 * @brief Deliver SIGINT to the process the interrupt character stands for
 *
 * Called from _read() when the line discipline intercepts DMTTY_VINTR and
 * isig is on. Only the foreground handle's read gets that far - the
 * arbitration in _read() lets no other handle pull bytes - and a read runs
 * on the foreground reader's own thread, so dmosi_process_current() is
 * exactly the process Ctrl+C means: the shell at its prompt, or the child a
 * shell started in the foreground. Before dmosi is up (or for a read not
 * bound to any process) there is no one to signal, and the byte is still
 * discarded as the line discipline's control character.
 *
 * Must be called without holding any dmtty lock: with the default signal
 * disposition this kills the foreground process - for a child reading its
 * own stdin that is the very thread calling us, and a thread being killed
 * from inside a read must not be behind a mutex that never gets released.
 */
static void deliver_vintr(void)
{
    dmosi_process_t process = dmosi_process_current();
    if (process != NULL)
    {
        (void)dmosi_process_signal(process, DMOSI_SIGNAL_INT);
    }
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, dmdrvi_ssize_t, _read, ( dmdrvi_context_t context, void* handle, void* buffer, size_t size, dmdrvi_offset_t offset ))
{
    /* dmtty is a stream device (terminal), not seekable - offset has no
     * meaning here beyond being validated, same as dmclk's non-seekable
     * contract. */
    if (offset < 0)
    {
        return -EINVAL;
    }
    if (size > (size_t)INT64_MAX)
    {
        return -EOVERFLOW;
    }
    if (!is_valid_context(context) || handle == NULL || buffer == NULL || size == 0)
    {
        return 0;
    }

    dmtty_handle_t *h = (dmtty_handle_t *)handle;
    dmtty_slot_t *slot = h->slot;

    if (h->master)
    {
        dmosi_mutex_lock(slot->pty->lock);
        size_t count = queue_read(&slot->pty->output, buffer, size);
        dmosi_mutex_unlock(slot->pty->lock);
        return (dmdrvi_ssize_t)count;
    }

    /* Foreground arbitration: only the slot's foreground handle actually
     * pulls bytes off the backing file. A background handle (e.g. a job
     * started with `&` that inherited the same tty as its stdin) quietly
     * waits its turn here instead of racing the foreground handle for
     * incoming bytes - see DMTTY_FOREGROUND_POLL_MS. If the previous
     * foreground handle has since closed (slot unclaimed), this handle
     * claims it and proceeds immediately. */
    for (;;)
    {
        bool is_foreground;
        dmosi_mutex_lock(context->lock);
        if (slot->detached)
        {
            dmosi_mutex_unlock(context->lock);
            return 0;
        }
        if (slot->foreground_handle == NULL)
        {
            slot->foreground_handle = h;
        }
        is_foreground = (slot->foreground_handle == h);
        dmosi_mutex_unlock(context->lock);

        if (is_foreground)
        {
            break;
        }
        dmosi_thread_sleep(DMTTY_FOREGROUND_POLL_MS);
    }

    uint32_t flags = slot->flags;
    bool echo = (flags & dmtty_flag_echo) != 0;
    bool canonical = (flags & dmtty_flag_canonical) != 0;
    bool isig = (flags & dmtty_flag_isig) != 0;
    uint8_t *out = (uint8_t *)buffer;

    if (!canonical)
    {
        size_t n = handle_read(h, out, size);
        bool interrupted = false;
        if (isig)
        {
            /* The interrupt character is never data: it ends the read here,
             * taking everything that followed it in the same batch with it -
             * the bytes before it are still delivered. */
            for (size_t i = 0; i < n; i++)
            {
                if (out[i] == DMTTY_VINTR)
                {
                    n = i;
                    interrupted = true;
                    break;
                }
            }
        }
        if (echo && n > 0)
        {
            handle_write(h, out, n);
        }
        if (interrupted)
        {
            /* The signal is how the interruption is reported - the read
             * itself just returns whatever preceded the interrupt character
             * (0 when there was none), the same "nothing available" answer
             * an empty backing file gives. This stack has no EINTR plumbing
             * above the driver (dmdevfs maps any negative to a generic
             * error, dmvfs logs it as a failed read), so a negative here
             * would surface as a misleading [ERROR] on every Ctrl+C. */
            deliver_vintr();
        }
        return (dmdrvi_ssize_t)n;
    }

    /* Canonical mode: assemble a full line into h->line_buf before handing
     * any of it to the caller, so a caller buffer smaller than the line can
     * still drain it across multiple _read() calls. */
    while (!h->have_line)
    {
        uint8_t byte;
        size_t n = handle_read(h, &byte, 1);
        if (n == 0)
        {
            break; /* No more data available right now */
        }

        if (isig && byte == DMTTY_VINTR)
        {
            /* The interrupt character is never data and never echoed: the
             * partially assembled line is discarded with it, and the signal
             * goes to whoever owns the terminal (see deliver_vintr()). The
             * read reports "no line available yet" - the same answer as
             * before any byte arrived - because the signal, not the read's
             * return value, is how the interruption travels (see the raw
             * path's comment for why not -EINTR). */
            h->line_len = 0;
            h->line_pos = 0;
            h->have_line = false;
            h->skip_next_lf = false;
            deliver_vintr();
            return 0;
        }

        /* Many serial terminals (e.g. minicom) send a bare CR ('\r') for
         * the Enter key, not LF - and some send CRLF. Normalize CR to LF
         * (like canonical-mode ICRNL) so Enter reliably terminates the
         * line either way, and swallow the LF half of a CRLF pair so it
         * doesn't start a spurious empty second line. */
        if (byte == '\n' && h->skip_next_lf)
        {
            h->skip_next_lf = false;
            continue;
        }
        h->skip_next_lf = false;

        if (echo)
        {
            handle_write(h, &byte, 1);
            if (byte == '\r')
            {
                /* Echo the LF half too so the terminal actually advances
                 * to a new line instead of just returning to column 0. */
                uint8_t lf = '\n';
                handle_write(h, &lf, 1);
            }
        }

        if (byte == '\r')
        {
            byte = '\n';
            h->skip_next_lf = true;
        }

        h->line_buf[h->line_len++] = (char)byte;
        if (byte == '\n' || h->line_len >= sizeof(h->line_buf))
        {
            h->have_line = true;
        }
    }

    if (!h->have_line)
    {
        return 0; /* No complete line available yet */
    }

    size_t available = h->line_len - h->line_pos;
    size_t to_copy = (size < available) ? size : available;
    memcpy(out, h->line_buf + h->line_pos, to_copy);
    h->line_pos += to_copy;

    if (h->line_pos >= h->line_len)
    {
        h->line_len = 0;
        h->line_pos = 0;
        h->have_line = false;
    }

    return (dmdrvi_ssize_t)to_copy;
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, dmdrvi_ssize_t, _write, ( dmdrvi_context_t context, void* handle, const void* buffer, size_t size, dmdrvi_offset_t offset ))
{
    /* dmtty is a stream device (terminal), not seekable - offset has no
     * meaning here beyond being validated, same as dmclk's non-seekable
     * contract. */
    if (offset < 0)
    {
        return -EINVAL;
    }
    if (size > (size_t)INT64_MAX)
    {
        return -EOVERFLOW;
    }
    if (!is_valid_context(context) || handle == NULL || buffer == NULL || size == 0)
    {
        return 0;
    }

    dmtty_handle_t *h = (dmtty_handle_t *)handle;
    if (h->master)
    {
        pty_t *pty = h->slot->pty;
        dmosi_mutex_lock(pty->lock);
        size_t count = queue_write(&pty->input, buffer, size);
        dmosi_mutex_unlock(pty->lock);
        return (dmdrvi_ssize_t)count;
    }
    return (dmdrvi_ssize_t)handle_write(h, buffer, size);
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, int, _ioctl, ( dmdrvi_context_t context, void* handle, int command, void* arg ))
{
    if (!is_valid_context(context) || handle == NULL)
    {
        DMOD_LOG_ERROR("Invalid parameters in dmtty_dmdrvi_ioctl\n");
        return -EINVAL;
    }

    /* Not an error: generic clients (e.g. dmdevfs probing every node for the
     * block/monitor classes) send standard DMDRVI_IOCTL_* commands a tty does
     * not implement - answer -ENOTTY quietly, as dmdrvi expects. */
    if (command < dmtty_ioctl_cmd_get_flags || command >= dmtty_ioctl_cmd_max)
    {
        return -ENOTTY;
    }

    dmtty_handle_t *h = (dmtty_handle_t *)handle;
    dmtty_slot_t *slot = h->slot;

    if (command == dmtty_ioctl_cmd_get_size || command == dmtty_ioctl_cmd_set_size ||
        command == dmtty_ioctl_cmd_get_pty_path)
        return pty_ioctl(slot->pty, h->master, command, arg);
    if (h->master)
        return -ENOTTY;

    switch (command)
    {
        case dmtty_ioctl_cmd_get_onlcr:
            if (arg == NULL) return -EINVAL;
            dmosi_mutex_lock(slot->output_lock);
            *(bool *)arg = slot->onlcr;
            dmosi_mutex_unlock(slot->output_lock);
            return 0;

        case dmtty_ioctl_cmd_set_onlcr:
            if (arg == NULL) return -EINVAL;
            dmosi_mutex_lock(slot->output_lock);
            slot->onlcr = *(bool *)arg;
            slot->output_cr = false;
            dmosi_mutex_unlock(slot->output_lock);
            return 0;

        case dmtty_ioctl_cmd_get_flags:
            if (arg == NULL) return -EINVAL;
            *(uint32_t *)arg = slot->flags;
            return 0;

        case dmtty_ioctl_cmd_set_flags:
        {
            if (arg == NULL) return -EINVAL;
            slot->flags = *(uint32_t *)arg;

            /* An unbound handle (no backing file) has handle_read()/handle_write()
             * fall back to Dmod_ReadKernel()/Dmod_WriteKernel() - the raw kernel
             * console path, whose own echo/canonical behavior is controlled
             * separately (see Dmod_SetKernelInputFlags() in dmod_sal.h), entirely
             * independent of slot->flags above. Forward there too, exactly as
             * handle_read()/handle_write() forward reads/writes in that same case. */
            if (h->backing_file == NULL && slot->pty == NULL)
            {
                uint32_t kernel_flags = 0;
                if (slot->flags & dmtty_flag_echo)      kernel_flags |= DMOD_STDIN_FLAG_ECHO;
                if (slot->flags & dmtty_flag_canonical) kernel_flags |= DMOD_STDIN_FLAG_CANONICAL;
                Dmod_SetKernelInputFlags(kernel_flags);
            }
            return 0;
        }

        case dmtty_ioctl_cmd_get_backing_path:
            if (arg == NULL) return -EINVAL;
            Dmod_SnPrintf((char *)arg, DMTTY_MAX_PATH_LEN + 1, "%s",
                          slot->backing_path != NULL ? slot->backing_path : "");
            return 0;

        case dmtty_ioctl_cmd_set_backing_path:
        {
            if (slot->pty != NULL) return -ENOTTY;
            if (arg == NULL) return -EINVAL;
            const char *new_path = (const char *)arg;

            void *new_file = Dmod_FileOpen(new_path, "r+");
            if (new_file == NULL) return -ENODEV;

            char *new_backing_path = Dmod_StrDup(new_path);
            if (new_backing_path == NULL)
            {
                Dmod_FileClose(new_file);
                return -ENOMEM;
            }

            if (h->backing_file != NULL)
            {
                Dmod_FileClose(h->backing_file);
            }
            h->backing_file = new_file;
            h->line_len = 0;
            h->line_pos = 0;
            h->have_line = false;
            h->skip_next_lf = false;

            dmosi_mutex_lock(slot->output_lock);
            slot->output_cr = false;
            dmosi_mutex_unlock(slot->output_lock);
            Dmod_Free(slot->backing_path);
            slot->backing_path = new_backing_path;
            return 0;
        }

        case dmtty_ioctl_cmd_claim_foreground:
            dmosi_mutex_lock(context->lock);
            slot->foreground_handle = h;
            dmosi_mutex_unlock(context->lock);
            return 0;

        case dmtty_ioctl_cmd_release_foreground:
            dmosi_mutex_lock(context->lock);
            if (slot->foreground_handle == h)
            {
                slot->foreground_handle = NULL;
            }
            dmosi_mutex_unlock(context->lock);
            return 0;

        case dmtty_ioctl_cmd_is_foreground:
            if (arg == NULL) return -EINVAL;
            dmosi_mutex_lock(context->lock);
            *(bool *)arg = (slot->foreground_handle == h);
            dmosi_mutex_unlock(context->lock);
            return 0;

        default:
            return -ENOTTY;
    }
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, int, _flush, ( dmdrvi_context_t context, void* handle ))
{
    if (!is_valid_context(context) || handle == NULL)
    {
        return -EINVAL;
    }
    /* Pure forwarding, no internal output buffering to flush. */
    return 0;
}

dmod_dmdrvi_dif_api_declaration(2.0, dmtty, int, _stat, ( dmdrvi_context_t context, const char* path, dmdrvi_stat_t* stat ))
{
    (void)path;
    if (!is_valid_context(context) || stat == NULL)
    {
        DMOD_LOG_ERROR("Invalid parameters in dmtty_dmdrvi_stat\n");
        return -EINVAL;
    }

    stat->size = (dmdrvi_size_t)0; /* Stream device, no fixed size */
    stat->mode = 0666;             /* Read-write permissions */
    return 0;
}

/**
 * @brief dmdrvi_path_ready DIF - reports the newly-known absolute path of
 *        one of this context's device nodes to libsystemd
 *
 * Called by dmdevfs once a node's absolute path is resolvable (see
 * dmdrvi.h) - for the main /dev/tty node that is shortly after dmdevfs
 * itself mounts; for a node created via dmtty_attach()/the dmhaman
 * hot-plug event (see attach_internal()) it fires right away, since
 * dmdevfs is already mounted by then. Forwards (class="tty", node name,
 * absolute path) to libsystemd_notify_device_added() so a device rules
 * file (see tools/console/configs/console.rules) can start a console@<name>
 * instance with the path available as %v/user_parameter - see
 * docs/configuration.md.
 */
dmod_dmdrvi_dif_api_declaration(2.0, dmtty, void, _path_ready, ( dmdrvi_context_t context, const dmdrvi_dev_num_t* dev_num, const char* path ))
{
    if (!is_valid_context(context) || dev_num == NULL || path == NULL)
    {
        return;
    }
    if (dev_num->flags == ptmx_dev.flags && strcmp(dev_num->alt_name, ptmx_dev.alt_name) == 0)
    {
        set_ptmx_path(path);
        return;
    }

    dmosi_mutex_lock(context->lock);
    dmtty_slot_t *slot = find_slot_by_dev_num(context, dev_num);
    char name_buf[DMDRVI_ALT_NAME_MAX_LEN + 1];
    bool announce_ptmx = false;
    if (slot != NULL)
    {
        if (slot->pty != NULL)
        {
            pty_t *pty = slot->pty;
            dmosi_mutex_lock(pty->lock);
            size_t length = strlen(path);
            if (length < sizeof(pty->path))
                memcpy(pty->path, path, length + 1);
            dmosi_mutex_unlock(pty->lock);
            (void)dmosi_semaphore_post(pty->ready, 1);
            dmosi_mutex_unlock(context->lock);
            return;
        }
        Dmod_SnPrintf(name_buf, sizeof(name_buf), "%s", slot->dev_num.alt_name);
        if (strcmp(name_buf, "tty") == 0 && !context->ptmx_announced)
        {
            context->ptmx_announced = true;
            announce_ptmx = true;
        }
    }
    dmosi_mutex_unlock(context->lock);

    if (slot == NULL)
    {
        DMOD_LOG_WARN("dmtty: path_ready for an unknown device number, ignoring\n");
        return;
    }
    if (announce_ptmx)
        dmdrvi_device_available(context, &ptmx_dev);

    /* Best-effort: libsystemd is an optional integration (device rules /
     * console@.ini), not a hard dependency of dmtty - a build/deployment
     * without it loaded must keep exposing device nodes normally. */
    if (!Dmod_IsFunctionConnected((void*)libsystemd_notify_device_added))
    {
        return;
    }

    int notify_ret = libsystemd_notify_device_added(DMTTY_LIBSYSTEMD_DEVICE_CLASS, name_buf, path);
    if (notify_ret != 0)
    {
        DMOD_LOG_WARN("dmtty: libsystemd_notify_device_added('%s', '%s') failed: %d\n", name_buf, path, notify_ret);
    }
}
