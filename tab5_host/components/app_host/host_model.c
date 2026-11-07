// The pure logic of the PHOTON Host app: MIDI decoding, held notes, the console whitelist, console parsing and the
// trace store. No ESP-IDF here, so all of it is tested and fuzzed on a Mac.
//
// ---- What is read from PHOTON's console ---------------------------------------------------------------------
//
// Only what PHOTON states outright, in lines shared by the firmware on real instruments:
//   [EVT]         one per key event while DTR is high: the node, sensor, note and channel that just played
//   `id`'s answer for the screen
//   `chmap`'s answer, `nodes`' answer and "node N discovered": the channel of each manual and which boards exist
//   `cal compare <node>`'s table: a board's calibrated range and note-on threshold per key
//   `data <node>`'s answer: a board's latest values, polled for a chord (see host_poll.c)
//   `cal view`'s frames, for the calibration page
//   BEGIN_TRACE, s.uuuuuu,value samples and END_TRACE
//
// Nothing is worked out from the banner or from listings, whose wording changes from build to build.
//
// Lines reach the model without their line ending and otherwise untouched.
#include <stdatomic.h>
#include <string.h>

#include "host_api.h"

// A lock inside an atomic would let the UI block the USB task, which is what all this exists to prevent.
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "32-bit atomics must be lock-free");
_Static_assert(ATOMIC_CHAR_LOCK_FREE == 2, "8-bit atomics must be lock-free");
_Static_assert(ATOMIC_SHORT_LOCK_FREE == 2, "16-bit atomics must be lock-free");

#define MIDI_CHANNELS 16
#define PHOTON_ID_SIZE ((size_t)sizeof(((host_snapshot_t *)0)->photon_id))

_Static_assert((HOST_TRACE_CAPACITY & (HOST_TRACE_CAPACITY - 1)) == 0, "the ring masks its indices");

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

// Reads a number the way printf's %u writes it: no sign, no padding, no leading zero. Returns false, leaving the
// cursor alone, for anything else or for a value over `max`, so oversized input cannot overflow.
static bool parse_number(const char **cursor, uint32_t max, uint32_t *out)
{
    const char *p = *cursor;
    if (!is_digit(*p) || (*p == '0' && is_digit(p[1]))) {
        return false;
    }
    uint32_t value = 0;
    for (; is_digit(*p); p++) {
        const uint32_t digit = (uint32_t)(*p - '0');
        if (digit > max || value > (max - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    *cursor = p;
    *out = value;
    return true;
}

static bool skip_text(const char **cursor, const char *text)
{
    const size_t n = strlen(text);
    if (strncmp(*cursor, text, n) != 0) {
        return false;
    }
    *cursor += n;
    return true;
}

static bool has_prefix(const char *line, const char *prefix)
{
    return strncmp(line, prefix, strlen(prefix)) == 0;
}

static bool is_exactly(const char *line, size_t len, const char *text)
{
    const size_t n = strlen(text);
    return len == n && memcmp(line, text, n) == 0;
}

// ---- Held notes and the snapshot ------------------------------------------------------------------------------
//
// A seqlock, for the reason the header gives: the writer must never wait for the UI. Two details differ from the
// textbook shape.
//
// Every shared field is an atomic used with relaxed order. C11 says a plain seqlock's racing read is undefined
// behaviour whatever its fences, and TSan would report it, whereas this is well defined and compiles to ordinary
// loads and stores on the P4.
//
// Writers count in and out on two counters rather than flipping one to odd and back, because there can be more
// than one. Espressif's CDC-ACM driver delivers data on its own task, so console lines may not arrive on the same
// task as MIDI, and host_model_release_all() can run on a shutdown path. Two overlapping writers would turn a single
// sequence even while both are mid-write. With two counters neither waits for the other.
//
// The reader is bounded. On one core, a UI task of higher priority spinning on a writer it has preempted would
// wait forever. Giving up shows a frame in which one note may disagree with a counter, and the next frame is right.
#define SNAPSHOT_TRIES 32
#define LAST_NOTE_VALID 0x01000000u

static _Atomic uint32_t s_writers_in;
static _Atomic uint32_t s_writers_out;

// Every channel is tracked, not just the ones shown, because a note beyond HOST_MANUALS must still be released.
static _Atomic uint8_t s_velocity[MIDI_CHANNELS][HOST_NOTES];
static _Atomic uint32_t s_seen_channels;
static _Atomic uint32_t s_notes_on;
static _Atomic uint32_t s_notes_off;
static _Atomic uint32_t s_last_note;  // Valid bit, channel, note, velocity, in one word so they stay together.
static _Atomic char s_photon_id[PHOTON_ID_SIZE];

#ifdef HOST_MODEL_TEST
static _Atomic uint32_t s_snapshots_gave_up;
#endif

static void model_write_begin(void)
{
    atomic_fetch_add_explicit(&s_writers_in, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);  // A reader that sees what follows also sees this count.
}

static void model_write_end(void)
{
    atomic_fetch_add_explicit(&s_writers_out, 1, memory_order_release);
}

void host_model_note(const uint8_t *msg, uint8_t len)
{
    if (msg == NULL || len < 3) {
        return;
    }
    const uint8_t kind = msg[0] & 0xF0;
    const uint8_t channel = msg[0] & 0x0F;
    const uint8_t note = msg[1];
    const uint8_t velocity = msg[2];
    if ((kind != 0x80 && kind != 0x90) || note >= HOST_NOTES || velocity > 127) {
        return;
    }
    const bool on = kind == 0x90 && velocity > 0;  // A note-on with velocity 0 is a release on the wire.

    model_write_begin();
    // A repeated note-on just takes the new velocity. PHOTON already merges several sensors into one note, so one
    // note-off ends it, and counting here would leave a note stuck.
    atomic_store_explicit(&s_velocity[channel][note], on ? velocity : 0, memory_order_relaxed);
    atomic_fetch_or_explicit(&s_seen_channels, 1u << channel, memory_order_relaxed);
    if (on) {
        atomic_fetch_add_explicit(&s_notes_on, 1, memory_order_relaxed);
        // Note-ons only. A release's velocity on the screen would read as how hard the key was struck.
        atomic_store_explicit(&s_last_note,
                              LAST_NOTE_VALID | ((uint32_t)channel << 16) | ((uint32_t)note << 8) | velocity,
                              memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&s_notes_off, 1, memory_order_relaxed);
    }
    model_write_end();
}

// The reader's side, for anything written between model_write_begin() and model_write_end().
static void read_consistent(void (*copy)(void *out), void *out)
{
    for (int attempt = 0; attempt < SNAPSHOT_TRIES; attempt++) {
        // Out before in: writers count in first, so if the two match here then nobody was mid-write.
        const uint32_t writers_out = atomic_load_explicit(&s_writers_out, memory_order_acquire);
        const uint32_t writers_in = atomic_load_explicit(&s_writers_in, memory_order_acquire);
        if (writers_in != writers_out) {
            continue;
        }
        copy(out);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&s_writers_in, memory_order_relaxed) == writers_in) {
            return;
        }
    }
    copy(out);
#ifdef HOST_MODEL_TEST
    atomic_fetch_add_explicit(&s_snapshots_gave_up, 1, memory_order_relaxed);
#endif
}

static void snapshot_copy(void *dest)
{
    host_snapshot_t *out = dest;
    memset(out, 0, sizeof *out);

    // Ascending wire channel among those seen. The index of a channel can shift when a lower one first plays, so
    // the UI must go by manuals[i].channel.
    const uint32_t seen = atomic_load_explicit(&s_seen_channels, memory_order_relaxed);
    int view = 0;
    for (uint8_t channel = 0; channel < MIDI_CHANNELS && view < HOST_MANUALS; channel++) {
        if (((seen >> channel) & 1u) == 0) {
            continue;
        }
        host_manual_view_t *manual = &out->manuals[view++];
        manual->channel = channel;
        manual->seen = true;
        for (int note = 0; note < HOST_NOTES; note++) {
            manual->velocity[note] = atomic_load_explicit(&s_velocity[channel][note], memory_order_relaxed);
        }
    }

    out->notes_on = atomic_load_explicit(&s_notes_on, memory_order_relaxed);
    out->notes_off = atomic_load_explicit(&s_notes_off, memory_order_relaxed);
    const uint32_t last = atomic_load_explicit(&s_last_note, memory_order_relaxed);
    out->last_channel = (last & LAST_NOTE_VALID) ? (int16_t)((last >> 16) & 0xFF) : -1;
    out->last_note = (last & LAST_NOTE_VALID) ? (int16_t)((last >> 8) & 0xFF) : -1;
    out->last_velocity = (uint8_t)(last & 0xFF);

    for (size_t i = 0; i < PHOTON_ID_SIZE; i++) {
        out->photon_id[i] = atomic_load_explicit(&s_photon_id[i], memory_order_relaxed);
    }
    out->photon_id[PHOTON_ID_SIZE - 1] = '\0';
}

void host_model_snapshot(host_snapshot_t *out)
{
    if (out != NULL) {
        read_consistent(snapshot_copy, out);
    }
}

// Only the USB task or a shutdown path should call this. If it does race host_model_note() on another task, the
// exchange gives each held note exactly one winner: a note cleared here is released exactly once, and a note-on that
// lands just after its exchange stays held for the next release_all. Nothing is corrupted and nothing is released
// twice by this function. What the model cannot fix is the order on the wire. host_route_midi() sends before it
// records, so a note-on still in flight on the other task can reach a receiver after this note-off and sound until
// the next release. That is why it belongs on the USB task, or after MIDI has stopped.
void host_model_release_all(void (*release)(const uint8_t *msg, uint8_t len))
{
    for (uint8_t channel = 0; channel < MIDI_CHANNELS; channel++) {
        for (uint8_t note = 0; note < HOST_NOTES; note++) {
            if (atomic_load_explicit(&s_velocity[channel][note], memory_order_relaxed) == 0) {
                continue;
            }
            model_write_begin();
            const uint8_t held = atomic_exchange_explicit(&s_velocity[channel][note], 0, memory_order_relaxed);
            model_write_end();
            if (held != 0 && release != NULL) {
                // Outside the write section, because this sends MIDI. Velocity 64 is what PHOTON itself sends when
                // it releases a dropped node. The counters are left alone: they count what PHOTON sent.
                const uint8_t msg[3] = {(uint8_t)(0x80 | channel), note, 64};
                release(msg, 3);
            }
        }
    }
}

// ---- The console whitelist ------------------------------------------------------------------------------------
//
// One table, so what the Bluetooth UART may send and what its refusal says it may send cannot disagree.

typedef enum {
    ARGS_NONE,   // The command alone.
    ARGS_NODE,   // A space and a node.
    ARGS_TRACE,  // A space, a sensor, a space and a node.
} whitelist_args_t;

typedef struct {
    const char *command;
    whitelist_args_t args;
    bool uart;  // Also from the Bluetooth UART. The rest belong to the pages, and what they answer does not come back that way.
} whitelist_entry_t;

// Those the UART takes appear in its refusal in this order.
static const whitelist_entry_t WHITELIST[] = {
    {"id", ARGS_NONE, true},
    {"nodes", ARGS_NONE, true},
    {"stats", ARGS_NONE, true},
    {"disable", ARGS_NONE, true},
    {"chmap", ARGS_NONE, true},
    {"minmax", ARGS_NODE, true},
    {"cal compare", ARGS_NODE, true},
    {"trace stop", ARGS_NONE, false},
    {"data", ARGS_NODE, false},
    {"trace", ARGS_TRACE, false},
    // The calibration page's. No ids, so every board at once, which is what its Save warning says.
    {"cal view on", ARGS_NONE, false},
    {"cal view off", ARGS_NONE, false},
    {"cal reset", ARGS_NONE, false},
    {"cal save", ARGS_NONE, false},
};
#define WHITELIST_SIZE (sizeof WHITELIST / sizeof WHITELIST[0])

// Exact matches, so trailing arguments, spaces, line endings and any other byte all fail. A line ending matters most:
// "id\ncal reset" would be two commands to PHOTON.
static bool whitelist_matches(const whitelist_entry_t *entry, const char *line)
{
    const char *p = line;
    uint32_t sensor;
    uint32_t node;
    if (!skip_text(&p, entry->command)) {
        return false;
    }
    switch (entry->args) {
        case ARGS_NONE:
            return *p == '\0';
        case ARGS_NODE:
            return *p++ == ' ' && parse_number(&p, HOST_PHOTON_MAX_NODE, &node) && node >= 1 && *p == '\0';
        case ARGS_TRACE:
            return *p++ == ' ' && parse_number(&p, HOST_PHOTON_SENSORS_PER_NODE - 1, &sensor) && *p++ == ' ' &&
                   parse_number(&p, HOST_PHOTON_MAX_NODE, &node) && node >= 1 && *p == '\0';
    }
    return false;
}

static bool whitelist_allows(const char *line, bool uart)
{
    if (line == NULL) {
        return false;
    }
    for (size_t i = 0; i < WHITELIST_SIZE; i++) {
        if ((WHITELIST[i].uart || !uart) && whitelist_matches(&WHITELIST[i], line)) {
            return true;
        }
    }
    return false;
}

bool host_console_allowed(const char *line)
{
    return whitelist_allows(line, false);
}

bool host_uart_allowed(const char *line)
{
    return whitelist_allows(line, true);
}

// The table's UART entries, in its order, for the refusal to list. Change it with the table.
const char HOST_UART_COMMANDS[] = "id, nodes, stats, disable, chmap, minmax <node> and cal compare <node>";

// ---- The trace store ------------------------------------------------------------------------------------------
//
// Single producer and single consumer on free-running indices. Resetting is the hard part, because the producer may
// not write the consumer's index. So BEGIN_TRACE publishes s_trace_floor, the index below which samples no longer
// count, and each side treats the later of tail and floor as the tail.
//
// That lets the producer reuse a slot the consumer may be copying right then. Slots are therefore atomic words, and
// the consumer re-reads the floor after copying and discards the copy if it moved. Without this, a BEGIN_TRACE on a
// full ring would drop the new trace's first samples until the UI next ran.
typedef struct {
    _Atomic uint32_t t_us;
    _Atomic uint32_t value;
} trace_slot_t;

#define TRACE_TAKE_TRIES 3

// Bit 16 says the word is set; then sensor and node. One word, so the UI always reads a matching pair.
#define TRACE_ID_VALID 0x10000u
#define TRACE_ID(sensor, node) (TRACE_ID_VALID | ((uint32_t)(sensor) << 8) | (uint32_t)(node))

#ifdef HOST_MODEL_TEST
// Runs where a preempted consumer would stop, since no amount of running threads reliably lands a new trace right here.
void (*host_model_test_take_hook)(void);
#endif

// In PSRAM on the board, so the other apps do not give up 64 KB of internal RAM for it. The slots only ever see plain
// relaxed loads and stores, and the indexes that order them stay in internal RAM.
#ifdef ESP_PLATFORM
#include "esp_attr.h"
EXT_RAM_BSS_ATTR
#endif
static trace_slot_t s_trace_slots[HOST_TRACE_CAPACITY];
static _Atomic uint32_t s_trace_head;
static _Atomic uint32_t s_trace_tail;
static _Atomic uint32_t s_trace_floor;
static _Atomic uint32_t s_trace_dropped;
static _Atomic uint32_t s_trace_requested;  // What the UI asked for.
static _Atomic uint32_t s_trace_running;    // What PHOTON is sending, fixed at BEGIN_TRACE. 0 when none.

static void trace_discard_stored(void)
{
    const uint32_t head = atomic_load_explicit(&s_trace_head, memory_order_relaxed);
    atomic_store_explicit(&s_trace_floor, head, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);  // Before any slot is reused, as the consumer's check relies on.
}

static void trace_push(uint32_t t_us, uint16_t value)
{
    const uint32_t head = atomic_load_explicit(&s_trace_head, memory_order_relaxed);
    const uint32_t floor = atomic_load_explicit(&s_trace_floor, memory_order_relaxed);
    uint32_t tail = atomic_load_explicit(&s_trace_tail, memory_order_acquire);
    if ((int32_t)(floor - tail) > 0) {
        tail = floor;
    }
    if (head - tail >= HOST_TRACE_CAPACITY) {
        atomic_fetch_add_explicit(&s_trace_dropped, 1, memory_order_relaxed);
        return;
    }
    trace_slot_t *slot = &s_trace_slots[head & (HOST_TRACE_CAPACITY - 1)];
    atomic_store_explicit(&slot->t_us, t_us, memory_order_relaxed);
    atomic_store_explicit(&slot->value, value, memory_order_relaxed);
    atomic_store_explicit(&s_trace_head, head + 1, memory_order_release);
}

size_t host_trace_take(host_trace_sample_t *out, size_t max)
{
    if (out == NULL || max == 0) {
        return 0;
    }
    for (int attempt = 0; attempt < TRACE_TAKE_TRIES; attempt++) {
        // Head before floor: a head that includes a new trace's samples guarantees its floor is visible too, so a
        // batch never mixes two traces.
        const uint32_t head = atomic_load_explicit(&s_trace_head, memory_order_acquire);
        const uint32_t floor = atomic_load_explicit(&s_trace_floor, memory_order_acquire);
        uint32_t tail = atomic_load_explicit(&s_trace_tail, memory_order_relaxed);
        if ((int32_t)(floor - tail) > 0) {
            tail = floor;
        }
        const int32_t available = (int32_t)(head - tail);
        if (available <= 0) {
            atomic_store_explicit(&s_trace_tail, tail, memory_order_release);
            return 0;
        }
        const size_t count = (size_t)available < max ? (size_t)available : max;
#ifdef HOST_MODEL_TEST
        if (host_model_test_take_hook != NULL) {
            host_model_test_take_hook();
        }
#endif
        for (size_t i = 0; i < count; i++) {
            const trace_slot_t *slot = &s_trace_slots[(tail + (uint32_t)i) & (HOST_TRACE_CAPACITY - 1)];
            const uint32_t t_us = atomic_load_explicit(&slot->t_us, memory_order_relaxed);
            // Split so that the seconds keep their precision on the way to a float.
            out[i].t_s = (float)(t_us / 1000000u) + (float)(t_us % 1000000u) * 1e-6f;
            out[i].value = (uint16_t)atomic_load_explicit(&slot->value, memory_order_relaxed);
        }
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&s_trace_floor, memory_order_relaxed) != floor) {
            continue;  // A new trace began during the copy, so these slots may have been reused.
        }
        atomic_store_explicit(&s_trace_tail, tail + (uint32_t)count, memory_order_release);
        return count;
    }
    return 0;  // Traces keep restarting. The UI asks again next frame.
}

void host_trace_declare(uint8_t sensor, uint8_t node)
{
    const bool valid = sensor < HOST_PHOTON_SENSORS_PER_NODE && node >= 1 && node <= HOST_PHOTON_MAX_NODE;
    atomic_store_explicit(&s_trace_requested, valid ? TRACE_ID(sensor, node) : 0, memory_order_release);
}

bool host_trace_running(uint8_t *sensor, uint8_t *node)
{
    const uint32_t running = atomic_load_explicit(&s_trace_running, memory_order_acquire);
    if (running == 0) {
        return false;
    }
    if (sensor != NULL) {
        *sensor = (uint8_t)((running >> 8) & 0xFF);
    }
    if (node != NULL) {
        *node = (uint8_t)(running & 0xFF);
    }
    return true;
}

uint32_t host_trace_dropped(void)
{
    return atomic_load_explicit(&s_trace_dropped, memory_order_relaxed);
}

// ---- Console parsing ------------------------------------------------------------------------------------------
//
// Everything strict: a line either matches what PHOTON's format string can produce or it is not that line. PHOTON
// can tear a line when the host stalls, by writing part of it and dropping the rest, line ending included, so the
// next line runs on behind it. Lenient parsing would read those as short, believable answers.

#define ID_PREFIX "PHOTON native fw "
#define BEGIN_TRACE_PREFIX "BEGIN_TRACE sensor="
#define BEGIN_TRACE_SUFFIX " midi=None note=None polarity=NOR thr_on=0 thr_off=0"
#define END_TRACE "END_TRACE"
#define EVENT_ON_PREFIX "[EVT] ON  node="
#define EVENT_OFF_PREFIX "[EVT] OFF node="
#define COMPARE_HEADER_PREFIX "== board "
#define COMPARE_HEADER_NEXT ": calibration before -> after"
#define COMPARE_END_PREFIX "END_COMPARE board="
#define COMPARE_ARROW " -> "
#define COMPARE_ARROW_AT 33  // "%3u %-4s | %5s %5s %3u%c %5s".
#define COMPARE_NAME_AT 4    // "%3u ".
#define NOTE_ON_MARGIN_KEY " | note-on margin +"
#define CHMAP_PREFIX "manual "
#define NODE_PREFIX "node "
#define NODE_LOG_PREFIX "# LOG node "
// A sensor board with `master on` says this until it has become the bus master, a second after a USB host opens it.
#define CHMAP_BRIDGE_ONLY "# NOTE chmap: bridge-only command"
#define STRIKE_PREFIX "[CFG] strike: "
#define DATA_PREFIX "[DATA "
#define DATA_ECHO_PREFIX "data "

static atomic_bool s_bridge_refused;  // CHMAP_BRIDGE_ONLY came, and host_model_bridge_refused() has not said so yet.
static _Atomic uint8_t s_manual_of_channel[MIDI_CHANNELS];  // 0 until `chmap` or an [EVT] line has shown it.
static _Atomic uint8_t s_channel_of_manual[HOST_PHOTON_MANUALS + 1];  // Wire channel plus one, 0 until `chmap` has said.
static _Atomic uint8_t s_nodes_seen;  // Bit n: PHOTON has reported node n.

// A board's table from `cal compare`, kept per key. A key whose row did not arrive whole has min and max equal, which is no range.
static _Atomic uint16_t s_cal_min[HOST_PHOTON_MAX_NODE + 1][HOST_PHOTON_SENSORS_PER_NODE];
static _Atomic uint16_t s_cal_max[HOST_PHOTON_MAX_NODE + 1][HOST_PHOTON_SENSORS_PER_NODE];
static _Atomic uint8_t s_cal_pct[HOST_PHOTON_MAX_NODE + 1][HOST_PHOTON_SENSORS_PER_NODE];
static _Atomic bool s_cal_known[HOST_PHOTON_MAX_NODE + 1];
static _Atomic uint8_t s_cal_board;     // The table now arriving, 0 for none. Its rows do not say.
static _Atomic uint8_t s_strike_margin;  // Added to every key's percentage by builds that have one. Their banner says.

// Which of a board's sensors PHOTON last said were down, and what they play: note and wire channel plus one, 0 until known. From [EVT] lines, and for
// the note from the `cal compare` table, so a key can be named before it has played.
static _Atomic uint32_t s_held[HOST_PHOTON_MAX_NODE + 1];
static _Atomic uint8_t s_key_note[HOST_PHOTON_MAX_NODE + 1][HOST_PHOTON_SENSORS_PER_NODE];
static _Atomic uint8_t s_key_channel[HOST_PHOTON_MAX_NODE + 1][HOST_PHOTON_SENSORS_PER_NODE];

// Moved on by host_model_console_reset(), so a frame of the calibration view read before it is never shown after it.
static _Atomic uint32_t s_view_generation;

static void photon_id_store(const char *text, size_t len)
{
    if (len >= PHOTON_ID_SIZE) {
        len = PHOTON_ID_SIZE - 1;
    }
    model_write_begin();
    for (size_t i = 0; i < PHOTON_ID_SIZE; i++) {
        atomic_store_explicit(&s_photon_id[i], i < len ? text[i] : '\0', memory_order_relaxed);
    }
    model_write_end();
}

void host_model_console_reset(void)
{
    atomic_fetch_add_explicit(&s_view_generation, 1, memory_order_relaxed);
    atomic_store_explicit(&s_trace_requested, 0, memory_order_release);
    atomic_store_explicit(&s_trace_running, 0, memory_order_release);
    for (int channel = 0; channel < MIDI_CHANNELS; channel++) {
        atomic_store_explicit(&s_manual_of_channel[channel], 0, memory_order_relaxed);
    }
    for (int node = 0; node <= HOST_PHOTON_MAX_NODE; node++) {
        atomic_store_explicit(&s_cal_known[node], false, memory_order_relaxed);
        atomic_store_explicit(&s_held[node], 0, memory_order_relaxed);
    }
    atomic_store_explicit(&s_cal_board, 0, memory_order_relaxed);
    atomic_store_explicit(&s_bridge_refused, false, memory_order_relaxed);
    atomic_store_explicit(&s_strike_margin, 0, memory_order_relaxed);
    atomic_store_explicit(&s_nodes_seen, 0, memory_order_relaxed);
    for (int node = 0; node <= HOST_PHOTON_MAX_NODE; node++) {
        for (int sensor = 0; sensor < HOST_PHOTON_SENSORS_PER_NODE; sensor++) {
            atomic_store_explicit(&s_key_note[node][sensor], 0, memory_order_relaxed);
            atomic_store_explicit(&s_key_channel[node][sensor], 0, memory_order_relaxed);
        }
    }
    for (int manual = 0; manual <= HOST_PHOTON_MANUALS; manual++) {
        atomic_store_explicit(&s_channel_of_manual[manual], 0, memory_order_relaxed);
    }
    photon_id_store("", 0);
}

static uint8_t manual_of_node(uint32_t node)
{
    return (uint8_t)((node - 1) * HOST_PHOTON_SENSORS_PER_NODE / HOST_PHOTON_SENSORS_PER_MANUAL + 1);
}

bool host_model_bridge_refused(void)
{
    return atomic_exchange_explicit(&s_bridge_refused, false, memory_order_relaxed);
}

uint32_t host_model_nodes(void)
{
    return atomic_load_explicit(&s_nodes_seen, memory_order_relaxed);
}

bool host_model_manual_present(uint8_t manual)
{
    if (manual == 0 || manual > HOST_PHOTON_MANUALS) {
        return false;
    }
    const uint32_t nodes = atomic_load_explicit(&s_nodes_seen, memory_order_relaxed);
    const uint32_t boards_per_manual = HOST_PHOTON_SENSORS_PER_MANUAL / HOST_PHOTON_SENSORS_PER_NODE;
    for (uint32_t i = 0; i < boards_per_manual; i++) {
        if (((nodes >> ((manual - 1) * boards_per_manual + 1 + i)) & 1u) != 0) {
            return true;
        }
    }
    return false;
}

bool host_model_manual_channel(uint8_t manual, uint8_t *channel)
{
    if (manual == 0 || manual > HOST_PHOTON_MANUALS) {
        return false;
    }
    const uint8_t stored = atomic_load_explicit(&s_channel_of_manual[manual], memory_order_relaxed);
    if (stored == 0) {
        return false;
    }
    if (channel != NULL) {
        *channel = (uint8_t)(stored - 1);
    }
    return true;
}

static void node_seen(uint32_t node)
{
    atomic_fetch_or_explicit(&s_nodes_seen, (uint8_t)(1u << node), memory_order_relaxed);
}

// "manual %lu (nodes %lu-%lu): channel %u%s". The console says 1-16; the wire says 0-15.
static void on_chmap_line(const char *line, size_t len)
{
    const char *p = line + strlen(CHMAP_PREFIX);
    uint32_t manual;
    uint32_t first_node;
    uint32_t last_node;
    uint32_t channel;
    if (!parse_number(&p, HOST_PHOTON_MANUALS, &manual) || manual == 0 || !skip_text(&p, " (nodes ") ||
        !parse_number(&p, HOST_PHOTON_MAX_NODE, &first_node) || first_node != manual * 2 - 1 || !skip_text(&p, "-") ||
        !parse_number(&p, HOST_PHOTON_MAX_NODE, &last_node) || last_node != manual * 2 || !skip_text(&p, "): channel ") ||
        !parse_number(&p, MIDI_CHANNELS, &channel) || channel == 0) {
        return;
    }
    (void)skip_text(&p, " (auto)");
    if (p == line + len) {
        atomic_store_explicit(&s_channel_of_manual[manual], (uint8_t)channel, memory_order_relaxed);
        atomic_store_explicit(&s_manual_of_channel[channel - 1], (uint8_t)manual, memory_order_relaxed);
    }
}

// "node %d: alive polls=...", "node %d: SILENT polls=...", which was there and has stopped answering, and "node %u: this board (own scanner...".
static void on_node_line(const char *line)
{
    const char *p = line + strlen(NODE_PREFIX);
    uint32_t node;
    if (parse_number(&p, HOST_PHOTON_MAX_NODE, &node) && node != 0 &&
        (skip_text(&p, ": alive polls=") || skip_text(&p, ": SILENT polls=") || skip_text(&p, ": this board ("))) {
        node_seen(node);
    }
}

// "# LOG node %u discovered (sensors=%u)".
static void on_log_line(const char *line)
{
    const char *p = line + strlen(NODE_LOG_PREFIX);
    uint32_t node;
    if (parse_number(&p, HOST_PHOTON_MAX_NODE, &node) && node != 0 && skip_text(&p, " discovered (sensors=")) {
        node_seen(node);
    }
}

uint8_t host_model_manual_of_channel(uint8_t channel)
{
    return channel < MIDI_CHANNELS ? atomic_load_explicit(&s_manual_of_channel[channel], memory_order_relaxed) : 0;
}

bool host_cal_known(uint8_t node)
{
    return node <= HOST_PHOTON_MAX_NODE && atomic_load_explicit(&s_cal_known[node], memory_order_acquire);
}

bool host_cal_key(uint8_t node, uint8_t sensor, host_cal_t *out)
{
    if (sensor >= HOST_PHOTON_SENSORS_PER_NODE || !host_cal_known(node)) {
        return false;
    }
    const uint32_t low = atomic_load_explicit(&s_cal_min[node][sensor], memory_order_relaxed);
    const uint32_t high = atomic_load_explicit(&s_cal_max[node][sensor], memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    if (!atomic_load_explicit(&s_cal_known[node], memory_order_relaxed) || low >= high) {
        return false;  // A new table began during the reads. Or: never calibrated, disabled, or a row that did not arrive whole.
    }
    if (out != NULL) {
        // As PHOTON's events.c works it out. Its sensors all read higher when pressed.
        uint32_t pct = (uint32_t)atomic_load_explicit(&s_cal_pct[node][sensor], memory_order_relaxed) +
                       atomic_load_explicit(&s_strike_margin, memory_order_relaxed);
        if (pct > 100) {
            pct = 100;
        }
        out->min = (uint16_t)low;
        out->max = (uint16_t)high;
        out->note_on = (uint16_t)(low + (high - low) * pct / 100);
    }
    return true;
}

static void skip_spaces(const char **cursor)
{
    while (**cursor == ' ') {
        (*cursor)++;
    }
}

// A number printed with %5s, or the "-" that stands for none.
static bool parse_cal_field(const char **cursor, uint32_t *value, bool *present)
{
    skip_spaces(cursor);
    *present = **cursor != '-';
    if (!*present) {
        (*cursor)++;
        return true;
    }
    return parse_number(cursor, UINT16_MAX, value);
}

// A name as PHOTON's note_name() writes it: A#1, C-1. Middle C, MIDI 60, is C4.
static bool parse_note_name(const char *p, uint32_t *note)
{
    static const uint8_t SEMITONE[7] = {9, 11, 0, 2, 4, 5, 7};  // A to G.
    if (*p < 'A' || *p > 'G') {
        return false;
    }
    uint32_t semitone = SEMITONE[*p++ - 'A'];
    if (*p == '#') {
        semitone++;
        p++;
    }
    const bool below_zero = *p == '-';
    if (below_zero) {
        p++;
    }
    if (!is_digit(*p) || (below_zero && *p != '1')) {
        return false;
    }
    const uint32_t octaves_up = below_zero ? 0 : (uint32_t)(*p - '0') + 1;
    *note = octaves_up * 12 + semitone;
    return *note < HOST_NOTES;
}

// "== board 4: calibration before -> after ==", possibly with more said before the last "==".
static void on_compare_header(const char *line)
{
    const char *p = line;
    uint32_t node;
    if (skip_text(&p, COMPARE_HEADER_PREFIX) && parse_number(&p, HOST_PHOTON_MAX_NODE, &node) && node != 0 &&
        skip_text(&p, COMPARE_HEADER_NEXT)) {
        atomic_store_explicit(&s_cal_known[node], false, memory_order_relaxed);
        atomic_thread_fence(memory_order_release);  // Before any key changes, as host_cal_key() relies on.
        for (size_t i = 0; i < HOST_PHOTON_SENSORS_PER_NODE; i++) {  // So a row lost from this table cannot leave an earlier one's.
            atomic_store_explicit(&s_cal_min[node][i], 0, memory_order_relaxed);
            atomic_store_explicit(&s_cal_max[node][i], 0, memory_order_relaxed);
        }
        atomic_store_explicit(&s_cal_board, (uint8_t)node, memory_order_relaxed);
    }
}

// "%3u %-4s | %5s %5s %3u%c %5s -> %5s %5s %3u%c %5s | %5u %6s %s", or "%3u %-4s | disabled". Only the part after the arrow is what the board
// is using now: before it is what was saved before the last calibration. All of a row or none of it, because a torn one has the next line run on behind it.
static void on_compare_row(const char *line)
{
    const uint8_t board = atomic_load_explicit(&s_cal_board, memory_order_relaxed);
    if (board == 0) {
        return;  // The help and the table's own heading start with spaces too.
    }
    const char *p = line;
    uint32_t idx;
    skip_spaces(&p);
    if (!parse_number(&p, HOST_PHOTON_SENSORS_PER_NODE - 1, &idx) || *p != ' ') {
        return;
    }
    // Every field before it has a fixed width, so a row torn before the arrow has it in the wrong place, and would otherwise take the next row's values.
    if (strnlen(line, COMPARE_ARROW_AT) != COMPARE_ARROW_AT || !has_prefix(line + COMPARE_ARROW_AT, COMPARE_ARROW)) {
        return;
    }
    p = line + COMPARE_ARROW_AT + strlen(COMPARE_ARROW);
    uint32_t low = 0;
    uint32_t high = 0;
    uint32_t pct;
    uint32_t threshold;
    bool has_low;
    bool has_high;
    bool has_threshold;
    if (!parse_cal_field(&p, &low, &has_low) || !skip_text(&p, " ") || !parse_cal_field(&p, &high, &has_high)) {
        return;
    }
    skip_spaces(&p);
    if (!parse_number(&p, 100, &pct) || (*p != ' ' && *p != 'g')) {
        return;
    }
    p++;
    if (!parse_cal_field(&p, &threshold, &has_threshold) || !skip_text(&p, " | ")) {
        return;
    }
    const bool usable = has_low && has_high && has_threshold;
    atomic_store_explicit(&s_cal_min[board][idx], usable ? (uint16_t)low : 0, memory_order_relaxed);
    atomic_store_explicit(&s_cal_max[board][idx], usable ? (uint16_t)high : 0, memory_order_relaxed);
    atomic_store_explicit(&s_cal_pct[board][idx], (uint8_t)pct, memory_order_relaxed);
    uint32_t note;
    if (parse_note_name(line + COMPARE_NAME_AT, &note)) {
        atomic_store_explicit(&s_key_note[board][idx], (uint8_t)(note + 1), memory_order_relaxed);
    }
}

static void on_compare_end(const char *line)
{
    const char *p = line + strlen(COMPARE_END_PREFIX);
    uint32_t node;
    // Only the table that is open: with its header lost, this board has no table, and the UI should go on asking.
    if (parse_number(&p, HOST_PHOTON_MAX_NODE, &node) && node != 0 && *p == '\0' &&
        node == atomic_load_explicit(&s_cal_board, memory_order_relaxed)) {
        atomic_store_explicit(&s_cal_known[node], true, memory_order_release);
    }
    atomic_store_explicit(&s_cal_board, 0, memory_order_relaxed);
}

// "[CFG] strike: knee (...) | note-on margin +1". Builds that leave the margin out have none.
static void on_strike_line(const char *line, size_t len)
{
    const char *p = strstr(line, NOTE_ON_MARGIN_KEY);
    uint32_t margin;
    if (p != NULL) {
        p += strlen(NOTE_ON_MARGIN_KEY);
        if (parse_number(&p, 100, &margin) && p == line + len) {
            atomic_store_explicit(&s_strike_margin, (uint8_t)margin, memory_order_relaxed);
        }
    }
}

uint32_t host_model_held(uint8_t node)
{
    return node <= HOST_PHOTON_MAX_NODE ? atomic_load_explicit(&s_held[node], memory_order_relaxed) : 0;
}

bool host_model_key_of(uint8_t node, uint8_t sensor, host_key_t *out)
{
    if (node == 0 || node > HOST_PHOTON_MAX_NODE || sensor >= HOST_PHOTON_SENSORS_PER_NODE) {
        return false;
    }
    const uint8_t note = atomic_load_explicit(&s_key_note[node][sensor], memory_order_relaxed);
    uint8_t channel = atomic_load_explicit(&s_key_channel[node][sensor], memory_order_relaxed);
    if (channel == 0) {
        channel = atomic_load_explicit(&s_channel_of_manual[manual_of_node(node)], memory_order_relaxed);
    }
    if (note == 0 || channel == 0) {
        return false;
    }
    if (out != NULL) {
        out->node = node;
        out->sensor = sensor;
        out->note = (uint8_t)(note - 1);
        out->channel = (uint8_t)(channel - 1);
        out->manual = manual_of_node(node);
    }
    return true;
}

// ---- Polled values ---------------------------------------------------------------------------------------------
//
// One producer and one consumer on free-running indices, as with the trace store but with nothing to reset: a row says which board it is from
// and when it came, and the UI only asks for them while it is polling. In PSRAM, like the trace's slots, with the indexes in internal RAM.
typedef struct {
    _Atomic uint32_t t_us;
    _Atomic uint32_t node;
    _Atomic uint16_t value[HOST_PHOTON_SENSORS_PER_NODE];
} row_slot_t;

#define ROW_SLOTS 64  // Every board at 100 per second, at four boards, for more than the UI should ever stall.
_Static_assert((ROW_SLOTS & (ROW_SLOTS - 1)) == 0, "the ring masks its indices");
#ifdef ESP_PLATFORM
EXT_RAM_BSS_ATTR
#endif
static row_slot_t s_rows[ROW_SLOTS];
static _Atomic uint32_t s_row_head;
static _Atomic uint32_t s_row_tail;
static _Atomic uint32_t s_rows_taken;
static _Atomic uint32_t s_rows_dropped;

bool host_model_row_take(host_row_t *out)
{
    const uint32_t tail = atomic_load_explicit(&s_row_tail, memory_order_relaxed);
    if (tail == atomic_load_explicit(&s_row_head, memory_order_acquire)) {
        return false;
    }
    const row_slot_t *slot = &s_rows[tail & (ROW_SLOTS - 1)];
    out->t_us = atomic_load_explicit(&slot->t_us, memory_order_relaxed);
    out->node = (uint8_t)atomic_load_explicit(&slot->node, memory_order_relaxed);
    for (size_t i = 0; i < HOST_PHOTON_SENSORS_PER_NODE; i++) {
        out->value[i] = atomic_load_explicit(&slot->value[i], memory_order_relaxed);
    }
    atomic_store_explicit(&s_row_tail, tail + 1, memory_order_release);
    atomic_fetch_add_explicit(&s_rows_taken, 1, memory_order_relaxed);
    return true;
}

uint32_t host_model_rows_taken(void)
{
    return atomic_load_explicit(&s_rows_taken, memory_order_relaxed);
}

uint32_t host_model_rows_dropped(void)
{
    return atomic_load_explicit(&s_rows_dropped, memory_order_relaxed);
}

// "[DATA 4]  1234   567 ...": print_values_row()'s label, then " %5u" per sensor, up to the board's last. All of a row or none of it.
static void on_data_row(const char *line, uint32_t t_us)
{
    const char *p = line + strlen(DATA_PREFIX);
    uint32_t node;
    if (!parse_number(&p, HOST_PHOTON_MAX_NODE, &node) || node == 0 || !skip_text(&p, "]")) {
        return;
    }
    uint16_t values[HOST_PHOTON_SENSORS_PER_NODE] = {0};
    size_t count = 0;
    while (*p != '\0' && *p != '\r') {
        if (count == HOST_PHOTON_SENSORS_PER_NODE) {
            return;
        }
        const char *const field = p;
        skip_spaces(&p);
        uint32_t value;
        if (p == field || !parse_number(&p, UINT16_MAX, &value) || p - field != 6) {
            return;
        }
        values[count++] = (uint16_t)value;
    }
    if (count == 0) {
        return;
    }
    const uint32_t head = atomic_load_explicit(&s_row_head, memory_order_relaxed);
    if (head - atomic_load_explicit(&s_row_tail, memory_order_acquire) >= ROW_SLOTS) {
        atomic_fetch_add_explicit(&s_rows_dropped, 1, memory_order_relaxed);
        return;
    }
    row_slot_t *slot = &s_rows[head & (ROW_SLOTS - 1)];
    atomic_store_explicit(&slot->t_us, t_us, memory_order_relaxed);
    atomic_store_explicit(&slot->node, node, memory_order_relaxed);
    for (size_t i = 0; i < HOST_PHOTON_SENSORS_PER_NODE; i++) {
        atomic_store_explicit(&slot->value[i], values[i], memory_order_relaxed);
    }
    atomic_store_explicit(&s_row_head, head + 1, memory_order_release);
}

bool host_model_data_line(const char *line, uint32_t t_us)
{
    if (line == NULL) {
        return false;
    }
    if (has_prefix(line, DATA_ECHO_PREFIX)) {
        return true;  // PHOTON echoes what it is typed.
    }
    if (!has_prefix(line, DATA_PREFIX)) {
        return false;
    }
    on_data_row(line, t_us);
    return true;
}

// A name as PHOTON's note_name() writes it: A#1, C-1.
static bool skip_note_name(const char **cursor)
{
    const char *p = *cursor;
    if (*p < 'A' || *p > 'G') {
        return false;
    }
    p++;
    if (*p == '#') {
        p++;
    }
    if (*p == '-') {
        p++;
    }
    if (!is_digit(*p)) {
        return false;
    }
    *cursor = p + 1;
    return true;
}

// PHOTON says what it just played: "[EVT] ON  node=1 s=5  A#1(34) ch=2 vel=88  dt=12.3ms". The channel is 1-16 here and
// 0-15 on the wire, and s is the sensor's physical slot on that node, which is what `trace` takes.
static void on_event_line(const char *line)
{
    const char *p = line;
    const bool on = skip_text(&p, EVENT_ON_PREFIX);
    if (!on && !skip_text(&p, EVENT_OFF_PREFIX)) {
        return;
    }
    uint32_t node;
    uint32_t sensor;
    uint32_t note;
    uint32_t channel;
    if (!parse_number(&p, HOST_PHOTON_MAX_NODE, &node) || node == 0 || !skip_text(&p, " s=") ||
        !parse_number(&p, HOST_PHOTON_SENSORS_PER_NODE - 1, &sensor)) {
        return;
    }
    // "%-2u %s(%d)". Exactly that: scanning on to any '(' would take a torn line's sensor and the next line's note.
    if (!skip_text(&p, sensor < 10 ? "  " : " ") || !skip_note_name(&p)) {
        return;
    }
    if (!skip_text(&p, "(") || !parse_number(&p, HOST_NOTES - 1, &note) || !skip_text(&p, ") ch=") ||
        !parse_number(&p, MIDI_CHANNELS, &channel) || channel == 0 || !skip_text(&p, " vel=")) {
        return;
    }
    node_seen(node);
    atomic_store_explicit(&s_manual_of_channel[channel - 1], manual_of_node(node), memory_order_relaxed);
    atomic_store_explicit(&s_key_note[node][sensor], (uint8_t)(note + 1), memory_order_relaxed);
    atomic_store_explicit(&s_key_channel[node][sensor], (uint8_t)channel, memory_order_relaxed);
    const uint32_t bit = 1u << sensor;
    if (on) {
        atomic_fetch_or_explicit(&s_held[node], bit, memory_order_relaxed);
    } else {
        atomic_fetch_and_explicit(&s_held[node], ~bit, memory_order_relaxed);
    }
}

static void on_id_line(const char *line, size_t len)
{
    // This goes on the screen, so only text that came through intact.
    for (size_t i = 0; i < len; i++) {
        if (line[i] < 0x20 || line[i] > 0x7E) {
            return;
        }
    }
    photon_id_store(line, len);
}

static void on_begin_trace(const char *line, size_t len)
{
    const char *p = line + strlen(BEGIN_TRACE_PREFIX);
    uint32_t sensor;
    if (!parse_number(&p, UINT8_MAX, &sensor) || !skip_text(&p, BEGIN_TRACE_SUFFIX) || p != line + len) {
        return;
    }
    // BEGIN_TRACE names only the sensor, so the node comes from what the UI declared. A trace of any other sensor is
    // still running, whether from an earlier request still arriving or from before this app restarted. But its node
    // is not known, so it reports node 0, which no board has, and the UI can tell these samples are not its own.
    const uint32_t requested = atomic_load_explicit(&s_trace_requested, memory_order_acquire);
    const bool matches = (requested & TRACE_ID_VALID) != 0 && ((requested >> 8) & 0xFF) == sensor;
    atomic_store_explicit(&s_trace_running, 0, memory_order_release);
    trace_discard_stored();
    atomic_store_explicit(&s_trace_dropped, 0, memory_order_relaxed);
    atomic_store_explicit(&s_trace_running, matches ? requested : TRACE_ID(sensor, 0), memory_order_release);
}

// "%lu.%06lu,%u" with rel_us counted in a uint32_t. Exactly that, so that a torn line cannot pass: it usually has the
// next line run on behind it, as in "1.234567,121.234568,1234".
static bool parse_sample(const char *p, uint32_t *t_us, uint16_t *value)
{
    uint32_t seconds;
    if (!parse_number(&p, UINT32_MAX / 1000000u, &seconds) || *p++ != '.') {
        return false;
    }
    uint32_t micros = 0;
    for (int i = 0; i < 6; i++, p++) {
        if (!is_digit(*p)) {
            return false;
        }
        micros = micros * 10 + (uint32_t)(*p - '0');
    }
    if (*p++ != ',' || micros > UINT32_MAX - seconds * 1000000u) {
        return false;
    }
    uint32_t parsed_value;
    if (!parse_number(&p, UINT16_MAX, &parsed_value)) {
        return false;
    }
    if (*p == '\r') {
        p++;
    }
    if (*p != '\0') {
        return false;
    }
    *t_us = seconds * 1000000u + micros;
    *value = (uint16_t)parsed_value;
    return true;
}

// The hot path, at up to 2000 lines per second: nothing here costs more than a walk along the line.
static void on_digit_line(const char *line)
{
    if (atomic_load_explicit(&s_trace_running, memory_order_relaxed) == 0) {
        return;
    }
    uint32_t t_us;
    uint16_t value;
    if (parse_sample(line, &t_us, &value)) {
        trace_push(t_us, value);
        return;
    }
    // A torn sample. It is a lost sample, and END_TRACE may be what ran on behind it.
    atomic_fetch_add_explicit(&s_trace_dropped, 1, memory_order_relaxed);
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\r') {
        len--;
    }
    const size_t end_len = strlen(END_TRACE);
    if (len >= end_len && memcmp(line + len - end_len, END_TRACE, end_len) == 0) {
        atomic_store_explicit(&s_trace_running, 0, memory_order_release);
    }
}

bool host_console_line_is_sample(const char *line)
{
    uint32_t t_us;
    uint16_t value;
    return line != NULL && is_digit(line[0]) && parse_sample(line, &t_us, &value);
}

// ---- The calibration view ---------------------------------------------------------------------------------------
//
// `cal view` redraws the whole view every 250 ms (cal_view.c, draw()): a title, the instructions and a legend, then for each
// manual with a board calibrating a heading, its octave labels and a row of black keys over a row of white keys, a character
// per note, then a line for each kind of key to redo. With no such manual, a line saying so. A line about saving ends it.
// Colour codes come between the characters and end every line. The prompt PHOTON leaves after a frame has no line ending,
// so the next frame's title arrives behind it.
//
// A frame is published only at its last line, so the page never shows half of one, and a line that is not what comes next
// drops it. Lines come from one task at a time. The flag makes a line from a second task at once, which the USB side never
// sends, miss the frame rather than race it, and orders the parser's state between tasks that take turns.

#define VIEW_TITLE "PHOTON calibration:"
#define VIEW_HEADING "Manual "
#define VIEW_GLOBAL ", strike global (any full press is done)"
#define VIEW_IDLE_PREFIX "  (board "
#define VIEW_IDLE_SUFFIX " not calibrating)"
#define VIEW_WAITING "Waiting for a board in calibration"
#define VIEW_END "'cal save [id ...]' stores it"
#define VIEW_LINE_MAX 1024  // cal_view.c's line buffer, colour codes and all.
#define VIEW_INTRO_MAX 6    // Lines between the title and the first blank one: the instructions and the legend, three today.
#define VIEW_WORDS (sizeof(host_calview_t) / sizeof(uint32_t))
_Static_assert(sizeof(host_calview_t) % sizeof(uint32_t) == 0, "the view is published a word at a time");

typedef enum {
    VIEW_OUT,     // Between frames.
    VIEW_INTRO,   // After the title, to a blank line.
    VIEW_BODY,    // A manual's heading, the line saying there is none, or the last line.
    VIEW_WAITED,  // The blank line after the one saying there is none.
    VIEW_LABELS,
    VIEW_BLACK,
    VIEW_WHITE,
    VIEW_LISTS,   // What to redo, to a blank line.
} view_step_t;

static atomic_flag s_view_busy = ATOMIC_FLAG_INIT;
static _Atomic uint32_t s_view_words[VIEW_WORDS];  // The published frame, a host_calview_t.
static _Atomic uint32_t s_view_stamp;              // The generation it was read in.

// The parser's own, behind s_view_busy. Static because the console's task has a small stack.
static struct {
    view_step_t step;
    uint32_t generation;
    int intro;
    uint8_t last;                   // The manual read last in this frame, 0 for none. PHOTON draws them in order.
    host_calview_manual_t *manual;  // The one being read.
    uint32_t frames;
    union {
        host_calview_t frame;
        uint32_t words[VIEW_WORDS];
    };
    size_t len;
    char text[VIEW_LINE_MAX + 1];  // The line without its colour codes.
} s_view;

static bool note_is_black(uint32_t note)
{
    return (0x54A >> (note % 12)) & 1;  // C#, D#, F#, G#, A#.
}

// Drops the CSI sequences, ESC '[' then parameter bytes, intermediate bytes and a final byte, which is all the view puts
// between its characters. Anything else stays, so a torn sequence fails what follows. False if the rest does not fit.
static bool view_strip(const char *line, size_t len)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        if (line[i] == '\x1b' && i + 1 < len && line[i + 1] == '[') {
            size_t j = i + 2;
            while (j < len && line[j] >= 0x30 && line[j] <= 0x3F) {
                j++;
            }
            while (j < len && line[j] >= 0x20 && line[j] <= 0x2F) {
                j++;
            }
            if (j < len && line[j] >= 0x40 && line[j] <= 0x7E) {
                i = j;
                continue;
            }
        }
        if (n == VIEW_LINE_MAX) {
            return false;
        }
        s_view.text[n++] = line[i];
    }
    s_view.text[n] = '\0';
    s_view.len = n;
    return true;
}

// "Manual %lu: boards %u-%u, MIDI ch %u%s   ", " %d/%d done ", then "  (board %u not calibrating)" for each board with no data.
static bool view_heading(const char *p)
{
    uint32_t number;
    uint32_t low;
    uint32_t high;
    uint32_t channel;
    uint32_t done;
    uint32_t total;
    if (!skip_text(&p, VIEW_HEADING) || !parse_number(&p, HOST_PHOTON_MANUALS, &number) || number <= s_view.last ||
        !skip_text(&p, ": boards ") || !parse_number(&p, HOST_PHOTON_MAX_NODE, &low) || low != number * 2 - 1 ||
        !skip_text(&p, "-") || !parse_number(&p, HOST_PHOTON_MAX_NODE, &high) || high != number * 2 ||
        !skip_text(&p, ", MIDI ch ") || !parse_number(&p, MIDI_CHANNELS, &channel) || channel == 0) {
        return false;
    }
    (void)skip_text(&p, VIEW_GLOBAL);
    if (!skip_text(&p, "    ") || !parse_number(&p, HOST_NOTES, &done) || !skip_text(&p, "/") ||
        !parse_number(&p, HOST_NOTES, &total) || done > total || !skip_text(&p, " done ")) {
        return false;
    }
    host_calview_manual_t *m = &s_view.frame.manuals[number - 1];
    while (*p != '\0') {
        uint32_t board;
        if (!skip_text(&p, VIEW_IDLE_PREFIX) || !parse_number(&p, HOST_PHOTON_MAX_NODE, &board) || (board != low && board != high) ||
            !skip_text(&p, VIEW_IDLE_SUFFIX)) {
            return false;
        }
        m->board_idle[board - low] = true;
    }
    m->manual = (uint8_t)number;
    m->board_low = (uint8_t)low;
    m->board_high = (uint8_t)high;
    m->channel = (uint8_t)(channel - 1);
    m->done = (uint16_t)done;
    m->total = (uint16_t)total;
    s_view.last = (uint8_t)number;
    s_view.manual = m;
    return true;
}

// The octave labels: "  ", then a column per note from low to high, with "C<octave>" from each C's column, cut off at the end.
// The first C's label says which note its column is, and the whole line must then be what PHOTON writes for that range.
static bool view_labels(const char *t, size_t n)
{
    if (n <= 2 || n - 2 > HOST_NOTES || !has_prefix(t, "  ")) {
        return false;
    }
    const char *const columns = t + 2;
    const uint32_t width = (uint32_t)(n - 2);
    const char *c = memchr(columns, 'C', width);
    uint32_t note;
    if (c == NULL || !parse_note_name(c, &note) || note % 12 != 0 || note < (uint32_t)(c - columns)) {
        return false;
    }
    const uint32_t low = note - (uint32_t)(c - columns);
    if (low + width > HOST_NOTES) {
        return false;
    }
    for (uint32_t col = 0; col < width; col++) {
        const uint32_t from_c = (low + col) % 12;  // Columns from the C at or before this one.
        const uint32_t c_note = low + col - from_c;
        char want = ' ';
        if (c_note >= low && from_c < 3) {
            const char name[3] = {'C', c_note < 12 ? '-' : (char)('0' + c_note / 12 - 1), c_note < 12 ? '1' : ' '};
            want = name[from_c];
        }
        if (columns[col] != want) {
            return false;
        }
    }
    s_view.manual->low = (uint8_t)low;
    s_view.manual->high = (uint8_t)(low + width - 1);
    return true;
}

// "  ", then a character per note from low to high: a key of this row, or a space for a key of the other row or with no data.
static bool view_row(const char *t, size_t n, bool black)
{
    host_calview_manual_t *const m = s_view.manual;
    if (n != (size_t)(m->high - m->low) + 3 || !has_prefix(t, "  ")) {
        return false;
    }
    for (uint32_t note = m->low; note <= m->high; note++) {
        uint8_t status;
        switch (t[2 + note - m->low]) {
        case ' ': status = HOST_CAL_NONE; break;
        case '.': status = HOST_CAL_UNSEEN; break;
        case '+': status = HOST_CAL_OK; break;
        case '?': status = HOST_CAL_NO_KNEE; break;
        case 'A': status = HOST_CAL_ADJACENT; break;
        case 'C': status = HOST_CAL_COUPLED; break;
        default: return false;
        }
        if (note_is_black(note) == black) {
            m->status[note] = status;
        } else if (status != HOST_CAL_NONE) {
            return false;
        }
    }
    return true;
}

// The heading counts the same keys, so a row that lost or gained a character on the way, and still fits, shows here.
static bool view_counts_agree(const host_calview_manual_t *m)
{
    uint32_t done = 0;
    uint32_t total = 0;
    for (uint32_t note = m->low; note <= m->high; note++) {
        done += m->status[note] == HOST_CAL_OK;
        total += m->status[note] != HOST_CAL_NONE;
    }
    return done == m->done && total == m->total;
}

static void view_publish(void)
{
    if (atomic_load_explicit(&s_view_generation, memory_order_relaxed) != s_view.generation) {
        return;  // The console was reset while it arrived.
    }
    s_view.frame.frames = ++s_view.frames;
    model_write_begin();
    for (size_t i = 0; i < VIEW_WORDS; i++) {
        atomic_store_explicit(&s_view_words[i], s_view.words[i], memory_order_relaxed);
    }
    atomic_store_explicit(&s_view_stamp, s_view.generation, memory_order_relaxed);
    model_write_end();
}

// Whether the line is the one that can come next in the frame, taking what it says if so.
static bool view_next(const char *t, size_t n)
{
    switch (s_view.step) {
    case VIEW_INTRO:
        if (n == 0) {
            s_view.step = VIEW_BODY;
        }
        return n == 0 || ++s_view.intro <= VIEW_INTRO_MAX;
    case VIEW_BODY:
        if (!s_view.frame.waiting && has_prefix(t, VIEW_HEADING) && view_heading(t)) {
            s_view.step = VIEW_LABELS;
        } else if (!s_view.frame.waiting && s_view.last == 0 && has_prefix(t, VIEW_WAITING)) {
            s_view.frame.waiting = true;
            s_view.step = VIEW_WAITED;
        } else if ((s_view.frame.waiting || s_view.last != 0) && has_prefix(t, VIEW_END)) {
            view_publish();
            s_view.step = VIEW_OUT;
        } else {
            return false;
        }
        return true;
    case VIEW_LABELS:
        s_view.step = VIEW_BLACK;
        return view_labels(t, n);
    case VIEW_BLACK:
        s_view.step = VIEW_WHITE;
        return view_row(t, n, true);
    case VIEW_WHITE:
        s_view.step = VIEW_LISTS;
        s_view.manual->present = view_row(t, n, false) && view_counts_agree(s_view.manual);
        return s_view.manual->present;
    case VIEW_WAITED:
    case VIEW_LISTS:
        if (n == 0) {
            s_view.step = VIEW_BODY;
            return true;
        }
        return s_view.step == VIEW_LISTS && (has_prefix(t, " ? ") || has_prefix(t, " A ") || has_prefix(t, " C "));
    case VIEW_OUT:
        break;
    }
    return false;
}

// True if the line was the view's, in which case it goes nowhere else.
static bool view_line(const char *line, size_t len)
{
    if (!view_strip(line, len)) {
        s_view.step = VIEW_OUT;
        return false;
    }
    if (strstr(s_view.text, VIEW_TITLE) != NULL) {
        memset(&s_view.frame, 0, sizeof s_view.frame);
        s_view.step = VIEW_INTRO;
        s_view.generation = atomic_load_explicit(&s_view_generation, memory_order_relaxed);
        s_view.intro = 0;
        s_view.last = 0;
        s_view.manual = NULL;
        return true;
    }
    if (s_view.step == VIEW_OUT) {
        return false;
    }
    if (!view_next(s_view.text, s_view.len)) {
        s_view.step = VIEW_OUT;
        return false;
    }
    return true;
}

static bool view_take(const char *line, size_t len)
{
    // Every line of a frame ends in colour codes, so a line with no escape in it is not one, and costs only this look.
    if (memchr(line, '\x1b', len) == NULL || atomic_flag_test_and_set_explicit(&s_view_busy, memory_order_acquire)) {
        return false;
    }
    const bool taken = view_line(line, len);
    atomic_flag_clear_explicit(&s_view_busy, memory_order_release);
    return taken;
}

typedef struct {
    host_calview_t *view;
    uint32_t stamp;
} view_copy_t;

static void view_copy(void *dest)
{
    view_copy_t *const copy = dest;
    for (size_t i = 0; i < VIEW_WORDS; i++) {
        const uint32_t word = atomic_load_explicit(&s_view_words[i], memory_order_relaxed);
        memcpy((char *)copy->view + i * sizeof word, &word, sizeof word);
    }
    copy->stamp = atomic_load_explicit(&s_view_stamp, memory_order_relaxed);
}

void host_model_calview(host_calview_t *out)
{
    if (out == NULL) {
        return;
    }
    view_copy_t copy = {out, 0};
    read_consistent(view_copy, &copy);
    if (copy.stamp != atomic_load_explicit(&s_view_generation, memory_order_relaxed)) {
        memset(out, 0, sizeof *out);  // Read before the last reset, from a console that has gone.
    }
}

void host_model_console_line(const char *line)
{
    if (line == NULL) {
        return;
    }
    if (is_digit(line[0])) {
        on_digit_line(line);
        return;
    }
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\r') {
        len--;
    }
    if (len == 0) {
        return;  // What a splitter leaves between lines if it breaks on CR and LF separately.
    }
    if (view_take(line, len)) {
        return;
    }

    switch (line[0]) {
    case '[':
        if (has_prefix(line, "[EVT] ")) {
            on_event_line(line);
        } else if (has_prefix(line, STRIKE_PREFIX)) {
            on_strike_line(line, len);
        }
        break;
    case '=':
        on_compare_header(line);
        break;
    case 'm':
        if (has_prefix(line, CHMAP_PREFIX)) {
            on_chmap_line(line, len);
        }
        break;
    case 'n':
        if (has_prefix(line, NODE_PREFIX)) {
            on_node_line(line);
        }
        break;
    case '#':
        if (has_prefix(line, NODE_LOG_PREFIX)) {
            on_log_line(line);
        } else if (is_exactly(line, len, CHMAP_BRIDGE_ONLY)) {
            atomic_store_explicit(&s_bridge_refused, true, memory_order_relaxed);
        }
        break;
    case ' ':
        on_compare_row(line);
        break;
    case 'P':
        if (has_prefix(line, ID_PREFIX)) {
            on_id_line(line, len);
        }
        break;
    case 'B':
        if (has_prefix(line, BEGIN_TRACE_PREFIX)) {
            on_begin_trace(line, len);
        }
        break;
    case 'E':
        if (is_exactly(line, len, END_TRACE)) {
            atomic_store_explicit(&s_trace_running, 0, memory_order_release);
        } else if (has_prefix(line, COMPARE_END_PREFIX)) {
            on_compare_end(line);
        }
        break;
    default:
        break;
    }
}

// ---- Test hooks ---------------------------------------------------------------------------------------------

#ifdef HOST_MODEL_TEST
// Back to the state at boot, so each test case starts clean.
void host_model_test_wipe(void)
{
    for (int channel = 0; channel < MIDI_CHANNELS; channel++) {
        for (int note = 0; note < HOST_NOTES; note++) {
            atomic_store(&s_velocity[channel][note], 0);
        }
    }
    atomic_store(&s_seen_channels, 0);
    atomic_store(&s_notes_on, 0);
    atomic_store(&s_notes_off, 0);
    atomic_store(&s_last_note, 0);
    atomic_store(&s_trace_head, 0);
    atomic_store(&s_trace_tail, 0);
    atomic_store(&s_trace_floor, 0);
    atomic_store(&s_trace_dropped, 0);
    atomic_store(&s_trace_requested, 0);
    atomic_store(&s_trace_running, 0);
    atomic_store(&s_snapshots_gave_up, 0);
    atomic_store(&s_row_head, 0);
    atomic_store(&s_row_tail, 0);
    atomic_store(&s_rows_taken, 0);
    atomic_store(&s_rows_dropped, 0);
    s_view.step = VIEW_OUT;
    s_view.frames = 0;
    host_model_console_reset();
}

uint32_t host_model_test_snapshots_gave_up(void)
{
    return atomic_load(&s_snapshots_gave_up);
}
#endif
