// Morse on one key, the PHOTON Host app's easter egg. host_cw.h says what it promises.
//
// The USB task only queues key events. Everything else happens in host_cw_poll() on the UI task, because only a poll
// can end a letter when the key simply stays up, and because it keeps the USB task's part down to a few stores.
#include "host_cw.h"

#include <stdatomic.h>
#include <string.h>

// A lock inside an atomic would let the UI block the USB task.
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "32-bit atomics must be lock-free");
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "bool atomics must be lock-free");

#define DIT_START_US 100000u   // 12 WPM.
#define DIT_MIN_US 30000u      // 40 WPM.
#define DIT_MAX_US 400000u     // 3 WPM.
#define HELD_US 1500000u       // A mark longer than this is a held note at any speed.
#define IDLE_US 30000000u      // No key event for this long ends it.
#define WPM_TIMES_DIT_US 1200000u  // PARIS: words per minute times the dit in microseconds.

#define LETTER_MARKS 7  // What the view's symbol holds. The longest pattern in the table has six.
#define HISTORY 8
#define CHANNELS 16
#define NOTES 128

_Static_assert(sizeof(((host_cw_view_t *)0)->symbol) == LETTER_MARKS + 1, "the symbol holds a letter's marks");
_Static_assert(HOST_CW_TEXT_MAX >= 2 && HOST_CW_TEXT_MAX < 256, "the text's length is a byte");

// ITU's letters and digits and the punctuation operators send. SK is a prosign that ends it, so it has no character.
typedef struct {
    char c;
    const char *marks;
} morse_t;

static const morse_t MORSE[] = {
    {'A', ".-"},     {'B', "-..."},   {'C', "-.-."},   {'D', "-.."},    {'E', "."},      {'F', "..-."},
    {'G', "--."},    {'H', "...."},   {'I', ".."},     {'J', ".---"},   {'K', "-.-"},    {'L', ".-.."},
    {'M', "--"},     {'N', "-."},     {'O', "---"},    {'P', ".--."},   {'Q', "--.-"},   {'R', ".-."},
    {'S', "..."},    {'T', "-"},      {'U', "..-"},    {'V', "...-"},   {'W', ".--"},    {'X', "-..-"},
    {'Y', "-.--"},   {'Z', "--.."},   {'0', "-----"},  {'1', ".----"},  {'2', "..---"},  {'3', "...--"},
    {'4', "....-"},  {'5', "....."},  {'6', "-...."},  {'7', "--..."},  {'8', "---.."},  {'9', "----."},
    {'.', ".-.-.-"}, {',', "--..--"}, {'?', "..--.."}, {'/', "-..-."},  {'=', "-...-"},  {'+', ".-.-."},
    {'-', "-....-"},
};
#define SK_MARKS "...-.-"
#define UNKNOWN '*'

static char morse_lookup(const char *marks)
{
    for (size_t i = 0; i < sizeof MORSE / sizeof MORSE[0]; i++) {
        if (strcmp(MORSE[i].marks, marks) == 0) {
            return MORSE[i].c;
        }
    }
    return UNKNOWN;
}

// The queue from the USB task: one producer and one consumer on free-running indices, like host_model.c's stores, with
// every slot made of atomic words so that neither side's access is a data race.
//
// A full queue turns the newest event away and counts it. The poll compares the count, so the letter it is building is
// thrown away at the next poll. The next event that does fit also carries EVENT_LOST, which puts the loss at its exact
// place among the events: the count alone cannot say whether a loss came before or after events that arrived while a
// poll was running.
#define QUEUE_SLOTS 64
_Static_assert((QUEUE_SLOTS & (QUEUE_SLOTS - 1)) == 0, "the queue masks its indices");

#define EVENT_KEY 0xFFFFu
#define EVENT_DOWN 0x10000u
#define EVENT_LOST 0x20000u  // Events were turned away just before this one.

typedef struct {
    _Atomic uint32_t t_us;
    _Atomic uint32_t word;  // The key, EVENT_DOWN and EVENT_LOST.
} queue_slot_t;

static queue_slot_t s_queue[QUEUE_SLOTS];
static _Atomic uint32_t s_head;
static _Atomic uint32_t s_tail;
static _Atomic uint32_t s_dropped;
static atomic_bool s_lost;  // The producer turned an event away and has not yet marked the next one.

// host_cw_reset() may run on any task, so it cannot touch the decoder, which is the poll's alone. It publishes the
// queue index below which events no longer count, then a new generation, and the next poll carries the reset out. The
// UI sees the decoder only through the poll, so to the UI the reset is immediate.
static _Atomic uint32_t s_reset_floor;
static _Atomic uint32_t s_reset_generation;

#ifdef HOST_MODEL_TEST
// Runs where a preempted poll would stop, just after it has handed the queue back, since no amount of running threads
// reliably lands the USB task's events right there.
void (*host_cw_test_take_hook)(void);
#endif

void host_cw_key(uint16_t key, bool down, uint32_t t_us)
{
    if (key >= CHANNELS << 8 || (key & 0x80u) != 0) {
        return;  // Not a wire channel and a MIDI note.
    }
    const uint32_t head = atomic_load_explicit(&s_head, memory_order_relaxed);
    if (head - atomic_load_explicit(&s_tail, memory_order_acquire) >= QUEUE_SLOTS) {
        atomic_fetch_add_explicit(&s_dropped, 1, memory_order_relaxed);
        atomic_store_explicit(&s_lost, true, memory_order_relaxed);
        return;
    }
    uint32_t word = key | (down ? EVENT_DOWN : 0);
    if (atomic_load_explicit(&s_lost, memory_order_relaxed) &&
        atomic_exchange_explicit(&s_lost, false, memory_order_relaxed)) {
        word |= EVENT_LOST;
    }
    queue_slot_t *slot = &s_queue[head & (QUEUE_SLOTS - 1)];
    atomic_store_explicit(&slot->t_us, t_us, memory_order_relaxed);
    atomic_store_explicit(&slot->word, word, memory_order_relaxed);
    atomic_store_explicit(&s_head, head + 1, memory_order_release);
}

void host_cw_reset(void)
{
    atomic_store_explicit(&s_dropped, 0, memory_order_relaxed);
    atomic_store_explicit(&s_lost, false, memory_order_relaxed);
    atomic_store_explicit(&s_reset_floor, atomic_load_explicit(&s_head, memory_order_acquire), memory_order_relaxed);
    atomic_fetch_add_explicit(&s_reset_generation, 1, memory_order_release);
}

// The decoder, which only the poll touches.
typedef struct {
    uint32_t dit_us;

    uint8_t down[CHANNELS * NOTES / 8];  // Keys down now, a bit each.
    uint16_t down_count;
    bool chord;  // A second key went down, so nothing counts until every key is up.

    bool mark_on;    // One key is down and it is no chord: a mark is being timed.
    bool mark_held;  // A poll found it already too long to be Morse.
    uint32_t mark_start_us;

    bool gap_open;  // Every key is up, and whether the gap ends a letter or a word is still to be decided.
    uint32_t up_us;

    uint32_t marks[LETTER_MARKS];  // The letter in progress, as lengths.
    uint8_t letter_len;            // Its marks so far, counting on past LETTER_MARKS up to 255.
    uint16_t letter_key;

    bool any_event;  // Since boot, a reset or the last 30 s of silence.
    uint32_t last_event_us;

    bool active;
    char text[HOST_CW_TEXT_MAX + 1];
    uint8_t text_len;
    char history[HISTORY];  // While inactive: the last letters and word spaces, oldest first.
    uint8_t history_len;
} decoder_t;

static decoder_t s_dec = {.dit_us = DIT_START_US};
static host_cw_view_t s_view;  // As last handed out.
static uint32_t s_generation_seen;
static uint32_t s_dropped_seen;

static unsigned key_bit(uint16_t key)
{
    return (unsigned)(key >> 8) * NOTES + (key & 0x7Fu);
}

static bool is_down(uint16_t key)
{
    const unsigned bit = key_bit(key);
    return ((s_dec.down[bit / 8] >> (bit % 8)) & 1u) != 0;
}

static void set_down(uint16_t key, bool down)
{
    const unsigned bit = key_bit(key);
    if (down) {
        s_dec.down[bit / 8] |= (uint8_t)(1u << (bit % 8));
        s_dec.down_count++;
    } else {
        s_dec.down[bit / 8] &= (uint8_t)~(1u << (bit % 8));
        s_dec.down_count--;
    }
}

static uint32_t clamp_dit(uint32_t dit)
{
    return dit < DIT_MIN_US ? DIT_MIN_US : dit > DIT_MAX_US ? DIT_MAX_US : dit;
}

static uint32_t held_limit(void)
{
    const uint32_t ten_dits = 10 * s_dec.dit_us;
    return ten_dits < HELD_US ? ten_dits : HELD_US;
}

// A letter keeps its marks' lengths rather than their dots and dashes, and reads them against the estimate as it is
// when the letter is shown or ends. So when the estimate jumps partway through a letter, the marks before the jump
// read right too, and the first CQ at a new speed decodes rather than the second. Returns false for more marks than
// any pattern has.
static bool letter_read(char out[LETTER_MARKS + 1])
{
    const uint8_t n = s_dec.letter_len < LETTER_MARKS ? s_dec.letter_len : LETTER_MARKS;
    for (uint8_t i = 0; i < n; i++) {
        out[i] = s_dec.marks[i] < 2 * s_dec.dit_us ? '.' : '-';
    }
    out[n] = '\0';
    return s_dec.letter_len <= LETTER_MARKS;
}

// The estimate follows the usual adaptive rules: a mark under two dits is a dit, a longer one a dah, and the estimate
// moves a quarter of the way to the dit the mark implies. Those rules cannot climb out of a bad start on their own.
// From the starting 100 ms, a 25 WPM dah of 144 ms reads as a dit and pulls the estimate back up as fast as the real
// dits pull it down, so the dahs never reach two dits and every letter comes out as dits for good. Ordinary playing
// before a CQ leaves the estimate anywhere between its limits, so a bad start is the usual case.
//
// So three things that no Morse at the current speed could produce set the estimate outright. None of them happens to
// sending at a settled speed, even with 20% timing error:
//   a mark under half a dit, which can only be a dit of faster sending;
//   a dah over five dits, which can only be a dah of slower sending;
//   a letter holding two marks 2.5 times apart that read as the same, which can only be a dit and a dah.
static void mark_learn(uint16_t key, uint32_t mark)
{
    const uint32_t dit = s_dec.dit_us;
    uint32_t next;
    if (mark < 2 * dit) {
        next = mark < dit / 2 ? mark : (3 * dit + mark) / 4;
    } else {
        next = mark > 5 * dit ? mark / 3 : (3 * dit + mark / 3) / 4;
    }
    s_dec.dit_us = clamp_dit(next);

    if (s_dec.letter_len < LETTER_MARKS) {
        s_dec.marks[s_dec.letter_len] = mark;
    }
    if (s_dec.letter_len < UINT8_MAX) {
        s_dec.letter_len++;
    }
    s_dec.letter_key = key;

    const uint8_t n = s_dec.letter_len < LETTER_MARKS ? s_dec.letter_len : LETTER_MARKS;
    uint32_t shortest = UINT32_MAX;
    uint32_t longest = 0;
    for (uint8_t i = 0; i < n; i++) {
        shortest = s_dec.marks[i] < shortest ? s_dec.marks[i] : shortest;
        longest = s_dec.marks[i] > longest ? s_dec.marks[i] : longest;
    }
    const uint32_t dah_from = 2 * s_dec.dit_us;
    if (2 * longest >= 5 * shortest && (longest < dah_from || shortest >= dah_from)) {
        s_dec.dit_us = clamp_dit((shortest + longest / 3) / 2);
    }
}

static void text_add(char c)
{
    if (s_dec.text_len == HOST_CW_TEXT_MAX) {
        // The oldest goes, and a word space it leaves at the front goes with it.
        const uint8_t drop = s_dec.text[1] == ' ' ? 2 : 1;
        memmove(s_dec.text, s_dec.text + drop, (size_t)(s_dec.text_len - drop));
        s_dec.text_len = (uint8_t)(s_dec.text_len - drop);
    }
    s_dec.text[s_dec.text_len++] = c;
    s_dec.text[s_dec.text_len] = '\0';
}

static void history_add(char c)
{
    if (s_dec.history_len == HISTORY) {
        memmove(s_dec.history, s_dec.history + 1, HISTORY - 1);
        s_dec.history_len--;
    }
    s_dec.history[s_dec.history_len++] = c;
}

static void set_active(bool active)
{
    s_dec.active = active;
    s_dec.history_len = 0;
    s_dec.text_len = 0;
    s_dec.text[0] = '\0';
    if (active) {
        text_add('C');
        text_add('Q');
    }
}

static void word_space(void)
{
    if (s_dec.active) {
        if (s_dec.text_len > 0 && s_dec.text[s_dec.text_len - 1] != ' ') {
            text_add(' ');
        }
    } else if (s_dec.history_len > 0 && s_dec.history[s_dec.history_len - 1] != ' ') {
        history_add(' ');
    }
}

static void letter_end(void)
{
    char marks[LETTER_MARKS + 1];
    const bool whole = letter_read(marks);
    s_dec.letter_len = 0;
    if (whole && strcmp(marks, SK_MARKS) == 0) {
        if (s_dec.active) {
            set_active(false);
        } else {
            history_add(UNKNOWN);  // So a C before it and a Q after it are not a CQ.
        }
        return;
    }
    const char c = whole ? morse_lookup(marks) : UNKNOWN;
    if (s_dec.active) {
        text_add(c);
        return;
    }
    history_add(c);
    if (s_dec.history_len >= 2 && s_dec.history[s_dec.history_len - 2] == 'C' &&
        s_dec.history[s_dec.history_len - 1] == 'Q') {
        set_active(true);
    }
}

// Decides what the gap so far ends. Once it has run long enough for a word, there is nothing left to decide, so the
// gap closes and no later poll compares a time that may since have wrapped.
static void gap_check(uint32_t now_us)
{
    const uint32_t gap = now_us - s_dec.up_us;
    if (s_dec.letter_len > 0 && gap > 2 * s_dec.dit_us) {
        letter_end();
    }
    if (gap > 5 * s_dec.dit_us) {
        word_space();
        s_dec.gap_open = false;
    }
}

// Events were lost, so the keys' state and the letter cannot be trusted. A gap already open stays open, timed from a
// release that did arrive, so a long silence after the loss still ends the word.
static void lose_track(void)
{
    s_dec.letter_len = 0;
    memset(s_dec.down, 0, sizeof s_dec.down);
    s_dec.down_count = 0;
    s_dec.chord = false;
    s_dec.mark_on = false;
}

static void mark_start(uint32_t t_us)
{
    s_dec.mark_on = true;
    s_dec.mark_held = false;
    s_dec.mark_start_us = t_us;
}

static void key_down(uint16_t key, uint32_t t_us)
{
    if (is_down(key)) {
        // Its release never arrived, so what was being timed cannot be trusted. Timing starts again from here.
        s_dec.letter_len = 0;
        if (!s_dec.chord) {
            mark_start(t_us);
        }
        return;
    }
    set_down(key, true);
    if (s_dec.down_count > 1) {
        if (!s_dec.chord) {
            s_dec.chord = true;
            s_dec.mark_on = false;
            s_dec.letter_len = 0;
        }
        return;
    }
    if (s_dec.gap_open) {
        gap_check(t_us);
        s_dec.gap_open = false;
    }
    if (s_dec.letter_len > 0 && key != s_dec.letter_key) {
        s_dec.letter_len = 0;
    }
    mark_start(t_us);
}

static void key_up(uint16_t key, uint32_t t_us)
{
    if (!is_down(key)) {
        return;  // Its press came before a reset or a loss.
    }
    set_down(key, false);
    if (s_dec.chord) {
        if (s_dec.down_count == 0) {
            s_dec.chord = false;
            s_dec.gap_open = true;
            s_dec.up_us = t_us;
        }
        return;
    }
    // No chord, so this was the only key down, and its mark ends here.
    const bool timed = s_dec.mark_on && !s_dec.mark_held;
    const uint32_t mark = t_us - s_dec.mark_start_us;
    s_dec.mark_on = false;
    s_dec.gap_open = true;
    s_dec.up_us = t_us;
    if (!timed || mark > held_limit()) {
        s_dec.letter_len = 0;  // A held note, which leaves the estimate alone.
        return;
    }
    mark_learn(key, mark);
}

static void timers(uint32_t now_us)
{
    // The UI may read its clock just before the USB task stamps an event, and time cannot run backwards from that event.
    if (s_dec.any_event && (int32_t)(now_us - s_dec.last_event_us) < 0) {
        now_us = s_dec.last_event_us;
    }
    // Decided here as well as at the release, so the letter it ruined leaves the screen while the note still sounds.
    if (s_dec.mark_on && !s_dec.mark_held && now_us - s_dec.mark_start_us > held_limit()) {
        s_dec.mark_held = true;
        s_dec.letter_len = 0;
    }
    if (s_dec.gap_open) {
        gap_check(now_us);
    }
    if (s_dec.any_event && now_us - s_dec.last_event_us > IDLE_US) {
        s_dec.any_event = false;  // Nothing more to time, so no comparison outlives the clock's wrap.
        set_active(false);
    }
}

static void view_update(void)
{
    host_cw_view_t next = {.active = s_dec.active, .changes = s_view.changes};
    memcpy(next.text, s_dec.text, sizeof next.text);
    letter_read(next.symbol);
    next.wpm = (uint8_t)((WPM_TIMES_DIT_US + s_dec.dit_us / 2) / s_dec.dit_us);
    if (next.active != s_view.active || next.wpm != s_view.wpm || strcmp(next.text, s_view.text) != 0 ||
        strcmp(next.symbol, s_view.symbol) != 0) {
        next.changes++;
        s_view = next;
    }
}

void host_cw_poll(uint32_t now_us, host_cw_view_t *out)
{
    uint32_t tail = atomic_load_explicit(&s_tail, memory_order_relaxed);
    const uint32_t generation = atomic_load_explicit(&s_reset_generation, memory_order_acquire);
    if (generation != s_generation_seen) {
        s_generation_seen = generation;
        s_dropped_seen = 0;
        s_dec = (decoder_t){.dit_us = DIT_START_US};
        const uint32_t reset_floor = atomic_load_explicit(&s_reset_floor, memory_order_relaxed);
        if ((int32_t)(reset_floor - tail) > 0) {
            tail = reset_floor;
        }
    }

    // Copied out and handed back before decoding, so the USB task has the room again as soon as possible. More than
    // the queue holds cannot happen, and could not be read if it did.
    const uint32_t head = atomic_load_explicit(&s_head, memory_order_acquire);
    const uint32_t count = head - tail <= QUEUE_SLOTS ? head - tail : 0;
    struct {
        uint32_t t_us;
        uint32_t word;
    } events[QUEUE_SLOTS];
    for (uint32_t i = 0; i < count; i++) {
        const queue_slot_t *slot = &s_queue[(tail + i) & (QUEUE_SLOTS - 1)];
        events[i].t_us = atomic_load_explicit(&slot->t_us, memory_order_relaxed);
        events[i].word = atomic_load_explicit(&slot->word, memory_order_relaxed);
    }
    atomic_store_explicit(&s_tail, head, memory_order_release);
#ifdef HOST_MODEL_TEST
    if (host_cw_test_take_hook != NULL) {
        host_cw_test_take_hook();
    }
#endif

    for (uint32_t i = 0; i < count; i++) {
        if ((events[i].word & EVENT_LOST) != 0) {
            lose_track();
        }
        s_dec.any_event = true;
        s_dec.last_event_us = events[i].t_us;
        const uint16_t key = (uint16_t)(events[i].word & EVENT_KEY);
        if ((events[i].word & EVENT_DOWN) != 0) {
            key_down(key, events[i].t_us);
        } else {
            key_up(key, events[i].t_us);
        }
    }
    const uint32_t dropped = atomic_load_explicit(&s_dropped, memory_order_relaxed);
    if (dropped != s_dropped_seen) {
        s_dropped_seen = dropped;
        lose_track();
    }

    timers(now_us);
    view_update();
    if (out != NULL) {
        *out = s_view;
    }
}

#ifdef HOST_MODEL_TEST
// For the tests. The estimate is the poll's, so read it on the polling thread.
uint32_t host_cw_test_dropped(void);
uint32_t host_cw_test_dit_us(void);

uint32_t host_cw_test_dropped(void)
{
    return atomic_load_explicit(&s_dropped, memory_order_relaxed);
}

uint32_t host_cw_test_dit_us(void)
{
    return s_dec.dit_us;
}
#endif
