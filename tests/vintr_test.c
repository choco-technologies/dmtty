/* Exercise the VINTR line discipline: Ctrl+C interception, SIGINT delivery
 * and the partial-line discard, against the actual driver code. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/dmtty.c"

/* dmosi.h only forward-declares struct dmosi_process; the test needs a real
 * address to hand around as a process handle. */
struct dmosi_process { int marker; };
static struct dmosi_process fake_process = { 42 };
#define FAKE_PROCESS ((dmosi_process_t)&fake_process)

static unsigned char sent[4096];
static size_t sent_size;
static size_t input_pos, input_size;
static const unsigned char *input;
static int locked;

/* --- stubs for the signal API deliver_vintr() calls --- */
static dmosi_process_t g_current_process;
static dmosi_process_t g_signaled_process;
static dmosi_signal_t  g_last_signal;
static int             g_signal_calls;
static int             g_signal_result;

static dmosi_process_t stub_process_current(void)
{
    return g_current_process;
}

static int stub_process_signal(dmosi_process_t process, dmosi_signal_t signal)
{
    g_signaled_process = process;
    g_last_signal = signal;
    g_signal_calls++;
    return g_signal_result;
}

static size_t send_bytes(const void *buffer, size_t size)
{
    assert(locked);
    assert(sent_size + size <= sizeof(sent));
    memcpy(sent + sent_size, buffer, size);
    sent_size += size;
    return size;
}

static size_t file_write(const void *buffer, size_t size, size_t count, void *file)
{
    assert(file != NULL && size == 1);
    return send_bytes(buffer, count);
}

static size_t file_read(void *buffer, size_t size, size_t count, void *file)
{
    (void)file;
    assert(size == 1);
    if (count > input_size - input_pos) count = input_size - input_pos;
    memcpy(buffer, input + input_pos, count);
    input_pos += count;
    return count;
}

static int lock(dmosi_mutex_t mutex) { (void)mutex; ++locked; return 0; }
static int unlock(dmosi_mutex_t mutex) { (void)mutex; assert(locked); --locked; return 0; }

static void feed(const char *bytes)
{
    input = (const unsigned char *)bytes;
    input_size = strlen(bytes);
    input_pos = 0;
}

static void reset_recording(void)
{
    g_signaled_process = NULL;
    g_last_signal = DMOSI_SIGNAL_NONE;
    g_signal_calls = 0;
    g_signal_result = 0;
    sent_size = 0;
}

int main(void)
{
    Dmod_FileWrite = file_write;
    Dmod_WriteKernel = send_bytes;
    Dmod_FileRead = file_read;
    dmosi_mutex_lock = lock;
    dmosi_mutex_unlock = unlock;
    dmosi_process_current = stub_process_current;
    dmosi_process_signal = stub_process_signal;

    struct dmdrvi_context context = { .magic = DMTTY_CONTEXT_MAGIC };
    dmtty_slot_t slot = { .flags = DMTTY_FLAGS_DEFAULT, .onlcr = true };
    dmtty_handle_t h = { .slot = &slot, .backing_file = sent };
    slot.foreground_handle = &h;
    g_current_process = FAKE_PROCESS;
    char buf[16];

    /* Raw mode, isig on: a lone VINTR is never data - it is discarded, never
     * echoed, and reported as SIGINT for the process the read runs in. The
     * read itself answers 0 ("nothing available"), the same as an empty
     * backing file: the signal is how the interruption travels. */
    slot.flags = dmtty_flag_isig;
    feed("\003");
    reset_recording();
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 0);
    assert(g_signal_calls == 1 && g_last_signal == DMOSI_SIGNAL_INT);
    assert(g_signaled_process == FAKE_PROCESS);
    assert(sent_size == 0);
    /* The interrupt character was consumed, not parked: the next read finds
     * nothing and reports no second signal. */
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 0);
    assert(g_signal_calls == 1);

    /* Raw mode with echo on: the bytes before VINTR in the same batch are
     * still delivered (and echoed); VINTR and everything after it are not. */
    slot.flags = dmtty_flag_isig | dmtty_flag_echo;
    feed("ab\003cd");
    reset_recording();
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 2);
    assert(memcmp(buf, "ab", 2) == 0);
    assert(g_signal_calls == 1 && g_last_signal == DMOSI_SIGNAL_INT);
    assert(sent_size == 2 && memcmp(sent, "ab", 2) == 0);
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 0); /* the batch was consumed */

    /* Canonical mode, isig on: VINTR discards the partially assembled line
     * (echoed as typed) and the signal goes to the foreground process; the
     * read answers 0, "no line assembled yet". */
    slot.flags = dmtty_flag_canonical | dmtty_flag_isig | dmtty_flag_echo;
    feed("abc\003");
    reset_recording();
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 0);
    assert(g_signal_calls == 1 && g_last_signal == DMOSI_SIGNAL_INT);
    assert(sent_size == 3 && memcmp(sent, "abc", 3) == 0); /* "abc" echoed, VINTR not */
    feed("xyz\n");
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 4);
    assert(memcmp(buf, "xyz\n", 4) == 0); /* the discarded "abc" is gone for good */
    assert(sent_size == 8 && memcmp(sent, "abcxyz\r\n", 8) == 0);

    /* isig off: VINTR is ordinary data again - no signal, no discard. */
    slot.flags = dmtty_flag_canonical | dmtty_flag_echo;
    feed("\003\n");
    reset_recording();
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 2);
    assert(memcmp(buf, "\003\n", 2) == 0);
    assert(g_signal_calls == 0);

    slot.flags = 0; /* fully raw, isig off */
    feed("\003");
    reset_recording();
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 1);
    assert(buf[0] == '\003');
    assert(g_signal_calls == 0);

    /* Before dmosi is up (or for a read bound to no process) there is no one
     * to signal, but VINTR is still consumed as the control character it is. */
    g_current_process = NULL;
    slot.flags = dmtty_flag_isig;
    feed("\003");
    reset_recording();
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 0);
    assert(g_signal_calls == 0);
    assert(sent_size == 0);
    g_current_process = FAKE_PROCESS;

    /* A signal delivery the process layer refuses does not change what the
     * reader sees: the byte stays intercepted, the read still answers 0. */
    slot.flags = dmtty_flag_isig;
    feed("\003");
    reset_recording();
    g_signal_result = -EINVAL;
    assert(dmdrvi_dmtty_read(&context, &h, buf, sizeof(buf), 0) == 0);
    assert(g_signal_calls == 1);

    assert(locked == 0);
    puts("PASS: VINTR interception, SIGINT delivery, partial-line discard, isig-off passthrough");
    return 0;
}
