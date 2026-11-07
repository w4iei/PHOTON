// The lock-free part of USB-C output. Plain C11 with no ESP-IDF, so a test can run it on a Mac under the
// sanitizers. usbc_midi.c is the part that knows TinyUSB and FreeRTOS.
//
// A bounded multi-producer, single-consumer ring: Vyukov's MPMC queue with one consumer. Multi-producer because there
// really are several. The USB client task sends MIDI, but Home runs host_close() on the LVGL task while the client task
// is still running, and every task that logs is a producer of the log ring. A plain single-producer ring would corrupt
// itself in exactly the moment that sends the note-offs.
//
// A producer never waits: it gets a slot or is told the ring is full. One preempted between reserve and commit holds up
// the consumer at that slot until it runs again, but holds up no other producer, and the consumer sleeps through it.
#pragma once

#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    _Atomic uint32_t head;     // Next ticket a producer takes.
    _Atomic uint32_t tail;     // Next ticket the consumer reads. Only the consumer writes this.
    _Atomic uint32_t deepest;  // Most slots ever in use, for # DIAG.
    uint32_t mask;
    uint32_t slot_size;
    _Atomic uint32_t *seq;  // Per slot: its ticket when free, ticket + 1 when committed.
    uint8_t *slots;
} usbc_ring_t;

// `capacity` must be a power of two. The caller owns the arrays; `seq` has `capacity` entries.
static inline void usbc_ring_init(usbc_ring_t *ring, _Atomic uint32_t *seq, uint8_t *slots, uint32_t capacity,
                                  uint32_t slot_size)
{
    atomic_init(&ring->head, 0);
    atomic_init(&ring->tail, 0);
    atomic_init(&ring->deepest, 0);
    ring->mask = capacity - 1;
    ring->slot_size = slot_size;
    ring->seq = seq;
    ring->slots = slots;
    for (uint32_t i = 0; i < capacity; i++) {
        atomic_init(&seq[i], i);
    }
}

static inline uint32_t usbc_ring_capacity(const usbc_ring_t *ring) { return ring->mask + 1; }

// Slots in use, including those reserved and not yet committed. Tail first: head only grows, so this cannot go negative.
static inline uint32_t usbc_ring_depth(usbc_ring_t *ring)
{
    const uint32_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
    return atomic_load_explicit(&ring->head, memory_order_relaxed) - tail;
}

static inline uint32_t usbc_ring_deepest(usbc_ring_t *ring)
{
    return atomic_load_explicit(&ring->deepest, memory_order_relaxed);
}

// NULL when the ring is full. Otherwise a slot this caller alone may write until usbc_ring_commit(). The compare and swap
// only retries when another producer has just succeeded, so it is not a wait.
static inline uint8_t *usbc_ring_reserve(usbc_ring_t *ring, uint32_t *ticket)
{
    uint32_t pos = atomic_load_explicit(&ring->head, memory_order_relaxed);
    for (;;) {
        const uint32_t seq = atomic_load_explicit(&ring->seq[pos & ring->mask], memory_order_acquire);
        const int32_t lag = (int32_t)(seq - pos);
        if (lag == 0) {
            if (atomic_compare_exchange_weak_explicit(&ring->head, &pos, pos + 1, memory_order_relaxed,
                                                      memory_order_relaxed)) {
                break;
            }
        } else if (lag < 0) {
            return NULL;
        } else {
            pos = atomic_load_explicit(&ring->head, memory_order_relaxed);
        }
    }

    const uint32_t depth = pos + 1 - atomic_load_explicit(&ring->tail, memory_order_relaxed);
    uint32_t seen = atomic_load_explicit(&ring->deepest, memory_order_relaxed);
    while (depth > seen && !atomic_compare_exchange_weak_explicit(&ring->deepest, &seen, depth, memory_order_relaxed,
                                                                  memory_order_relaxed)) {
    }

    *ticket = pos;
    return &ring->slots[(pos & ring->mask) * ring->slot_size];
}

static inline void usbc_ring_commit(usbc_ring_t *ring, uint32_t ticket)
{
    atomic_store_explicit(&ring->seq[ticket & ring->mask], ticket + 1, memory_order_release);
}

// False when the ring is full. `len` must not exceed the slot size.
static inline bool usbc_ring_put(usbc_ring_t *ring, const void *data, uint32_t len)
{
    uint32_t ticket;
    uint8_t *slot = usbc_ring_reserve(ring, &ticket);
    if (slot == NULL) {
        return false;
    }
    memcpy(slot, data, len);
    usbc_ring_commit(ring, ticket);
    return true;
}

// Consumer only. The oldest committed slot, left in the ring until usbc_ring_pop(), or NULL if there is none yet. Order is
// by ticket, so a later commit waits for an earlier one.
static inline const uint8_t *usbc_ring_peek(usbc_ring_t *ring)
{
    const uint32_t pos = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    const uint32_t seq = atomic_load_explicit(&ring->seq[pos & ring->mask], memory_order_acquire);
    if (seq != pos + 1) {
        return NULL;
    }
    return &ring->slots[(pos & ring->mask) * ring->slot_size];
}

// Consumer only, after a usbc_ring_peek() that returned a slot. Tail before seq: a producer can only reuse the slot once seq
// says so, and by then it sees the new tail, so usbc_ring_reserve() can never count more slots than the ring has.
static inline void usbc_ring_pop(usbc_ring_t *ring)
{
    const uint32_t pos = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    atomic_store_explicit(&ring->tail, pos + 1, memory_order_release);
    atomic_store_explicit(&ring->seq[pos & ring->mask], pos + ring->mask + 1, memory_order_release);
}

// ---- MIDI -----------------------------------------------------------------------------------------------------------
//
// What happens when a computer is not taking what is sent. PHOTON only sends notes, so the whole question is stuck notes and
// late notes, and the numbers are Bluetooth's, so the two outputs behave alike.
//
// A note-on is only worth delivering soon. One older than USBC_MIDI_STALE_MS is dropped and counted: the player has moved on
// and a flam is worse than a gap. Nothing queues that long while a computer is reading, so this never touches normal playing.
//
// A release must always arrive, so it never waits on room. It has reserved ring slots, and if a computer is not listening or
// even those are gone it becomes one bit, `owed`, so any length of outage costs a fixed 256 bytes. Owed note-offs go out as
// soon as a computer is listening, ahead of anything queued, and only for notes this output did send. A key still down at that
// point owes nothing and keeps sounding, because its own release is still to come. A bus reset clears the stack, so a note-off
// the host had not yet taken is owed again.
//
// A computer that has the port and stops reading, for a moment or for hours, is treated like one that has gone: after
// USBC_MIDI_DEAF_MS the ring no longer holds anything for it. So when it comes back it hears what the stack was already holding
// (at most USBC_MIDI_STACK_HOLDS messages, from that first moment, which nothing can recall), then the note-offs owed, then
// live playing. Those held messages are the one exception to the age limit. Their releases follow within milliseconds.
//
// State channels differ: their notes wait for that computer, in order, for up to USBC_MIDI_STATE_HOLD_MS, and only one key-down at a time goes
// into the stack, so at most one press is out of reach. See usbc_midi_drain().

#define USBC_MIDI_PACKET 4
#define USBC_MIDI_SLOT (USBC_MIDI_PACKET + 4)  // The packet and the millisecond it was queued.
// Kept for messages that must arrive, so a note-on can never take the last room from a note-off.
#define USBC_MIDI_RESERVED_SLOTS 64u
#define USBC_MIDI_STALE_MS 100u
// A host that is reading takes a packet within a frame or two.
#define USBC_MIDI_DEAF_MS 100u
// How long a key-down on a state channel waits for a computer that has stopped reading. Long enough for any pause a computer that
// is still working could take. Past this the press would be firing long after whoever asked for it has moved on.
#define USBC_MIDI_STATE_HOLD_MS 1000u
// esp_tinyusb's 64-byte endpoint buffer and 64-byte FIFO, in 4-byte messages.
#define USBC_MIDI_STACK_HOLDS 32u

// All of this starts zeroed.
typedef struct {
    // Only the drain touches these.
    uint32_t sounding[16][4];  // By channel, then note. A note-on given to the stack and not released since.
    uint32_t owed[16][4];      // Of those, the ones whose release went by with nobody to hear it.
    uint32_t unconfirmed[16][4];  // A note-off given to the stack that the host may not have taken yet.
    bool owes;                 // Any bit in `owed`, which saves scanning for it on every pass.
    bool any_unconfirmed;
    uint32_t mounts;           // What port->mounts() said last.
    bool ep_stuck;             // The endpoint has not been seen idle since stuck_since_ms.
    uint32_t stuck_since_ms;
    uint32_t stuck_writes;

    // Any producer. Releases the ring had no slot for.
    _Atomic uint32_t refused[16][4];
    atomic_bool any_refused;

    bool off_as_vel0;  // Owed note-offs go as 9n kk 00 rather than 8n kk 40. The drain's own copy.
    uint16_t state_channels;  // See bridge_usbc_config_t. Set before any producer starts.
    atomic_bool deaf;         // A computer has the port and has stopped reading it. Published by the drain.
    _Atomic uint32_t state_lost;  // Key-downs on state channels that never reached the stack.
    atomic_bool closing;  // No new MIDI, and everything sounding gets a note-off.
    atomic_bool settled;  // Closing, and nothing is queued, owed or sounding as far as the stack.

    _Atomic uint32_t sent;       // Reached the stack, owed note-offs included.
    _Atomic uint32_t owed_sent;  // Note-offs sent late.
    _Atomic uint32_t dropped;    // A computer had the port: no room in the ring, too old, or it was not reading.
    _Atomic uint32_t rejected;   // Not a message this output can carry; see usbc_midi_packet().
    _Atomic uint32_t fifo_full;  // Passes that had to wait for room in the stack.
} usbc_midi_tx_t;

// What the drain needs from the USB stack.
typedef struct {
    bool (*connected)(void);                // A computer has the port and the bus is awake.
    bool (*busy)(void);                     // The endpoint holds a packet the host has not taken.
    bool (*write)(const uint8_t *packet);  // Into the stack's FIFO, all or nothing. False if there is no room.
    uint32_t (*mounts)(void);               // Rises with every enumeration: the stack has cleared what it held.
} usbc_midi_port_t;

// One message as a USB-MIDI 1.0 event packet on cable 0. Building the packet here, rather than through
// tud_midi_stream_write(), leaves no half-written stream state in the stack and makes a full FIFO all or nothing.
//
// False for anything but what bridge_midi_decode_packet() promises: a channel message of its proper length or a single-byte
// realtime message. Forwarding a malformed one could read as a wrong note.
static inline bool usbc_midi_packet(const uint8_t *msg, uint8_t len, uint8_t packet[USBC_MIDI_PACKET])
{
    if (len == 0 || len > 3) {
        return false;
    }
    const uint8_t status = msg[0];
    uint8_t cin;
    uint8_t expected;
    if (status >= 0xF8) {
        cin = 0x0F;
        expected = 1;
    } else if (status >= 0x80 && status < 0xF0) {
        cin = status >> 4;
        expected = (cin == 0x0C || cin == 0x0D) ? 2 : 3;
    } else {
        return false;
    }
    if (len != expected) {
        return false;
    }
    packet[0] = cin;
    packet[1] = status;
    packet[2] = len > 1 ? msg[1] : 0;
    packet[3] = len > 2 ? msg[2] : 0;
    return true;
}

static inline bool usbc_midi_is_release(const uint8_t *packet)
{
    return packet[0] == 0x8 || (packet[0] == 0x9 && packet[3] == 0);
}

// Messages a receiver can do without when the computer is behind: Bluetooth's list. Pressure and bend are overtaken by the next
// value; a controller or program change would leave it in the wrong state.
static inline bool usbc_midi_is_state(const usbc_midi_tx_t *tx, const uint8_t *packet)
{
    return (packet[0] & 0x0F) != 0x0F && ((tx->state_channels >> (packet[1] & 0x0F)) & 1u) != 0;
}

static inline bool usbc_midi_is_state_key_down(const usbc_midi_tx_t *tx, const uint8_t *packet)
{
    return packet[0] == 0x9 && packet[3] != 0 && usbc_midi_is_state(tx, packet);
}

static inline bool usbc_midi_droppable(const usbc_midi_tx_t *tx, const uint8_t *packet)
{
    if (usbc_midi_is_state(tx, packet)) {
        return false;
    }
    switch (packet[0]) {
    case 0x9:
        return packet[3] != 0;
    case 0xA:
    case 0xD:
    case 0xE:
        return true;
    default:
        return false;
    }
}

// Producer side: any task, several at once, and it never waits. True if the drain has something new to look at.
static inline bool usbc_midi_accept(usbc_ring_t *ring, usbc_midi_tx_t *tx, const uint8_t *msg, uint8_t len, bool connected,
                                    uint32_t now_ms)
{
    if (atomic_load_explicit(&tx->closing, memory_order_relaxed)) {
        return false;
    }
    uint8_t packet[USBC_MIDI_PACKET];
    if (!usbc_midi_packet(msg, len, packet)) {
        atomic_fetch_add_explicit(&tx->rejected, 1, memory_order_relaxed);
        return false;
    }
    const bool release = usbc_midi_is_release(packet);
    if (!connected && !release) {
        return false;  // Nobody has the port. Not a loss, so not counted. A release goes on: it may end a note already sent.
    }
    const uint32_t capacity = usbc_ring_capacity(ring);
    const uint32_t limit = capacity > USBC_MIDI_RESERVED_SLOTS ? capacity - USBC_MIDI_RESERVED_SLOTS : 0;
    if (usbc_midi_droppable(tx, packet) && usbc_ring_depth(ring) >= limit) {
        atomic_fetch_add_explicit(&tx->dropped, 1, memory_order_relaxed);
        return false;
    }
    uint32_t ticket;
    uint8_t *slot = usbc_ring_reserve(ring, &ticket);
    if (slot == NULL) {
        if (!release) {
            atomic_fetch_add_explicit(&tx->dropped, 1, memory_order_relaxed);
            return false;
        }
        const uint32_t bit = 1u << ((packet[2] & 0x7F) % 32);
        atomic_fetch_or_explicit(&tx->refused[packet[1] & 0x0F][(packet[2] & 0x7F) / 32], bit, memory_order_relaxed);
        atomic_store_explicit(&tx->any_refused, true, memory_order_release);
        return true;
    }
    memcpy(slot, packet, USBC_MIDI_PACKET);
    memcpy(slot + USBC_MIDI_PACKET, &now_ms, sizeof now_ms);
    usbc_ring_commit(ring, ticket);
    return true;
}

// Whether a computer with the port has stopped reading it. Nothing says so directly. But only this output's own writes make
// the endpoint busy, and a host that is reading clears that within a frame or two.
static inline bool usbc_midi_deaf(usbc_midi_tx_t *tx, bool ep_busy, uint32_t now_ms)
{
    if (!ep_busy) {
        tx->ep_stuck = false;
        return false;
    }
    if (!tx->ep_stuck) {
        tx->ep_stuck = true;
        tx->stuck_since_ms = now_ms;
        tx->stuck_writes = 0;
    }
    return now_ms - tx->stuck_since_ms >= USBC_MIDI_DEAF_MS;
}

// A message reached the stack.
static inline void usbc_midi_written(usbc_midi_tx_t *tx, const uint8_t *packet, uint32_t now_ms)
{
    atomic_fetch_add_explicit(&tx->sent, 1, memory_order_relaxed);
    if (packet[0] == 0x8 || packet[0] == 0x9) {
        const uint32_t bit = 1u << ((packet[2] & 0x7F) % 32);
        uint32_t *word = &tx->sounding[packet[1] & 0x0F][(packet[2] & 0x7F) / 32];
        if (usbc_midi_is_release(packet)) {
            *word &= ~bit;
            tx->unconfirmed[packet[1] & 0x0F][(packet[2] & 0x7F) / 32] |= bit;
            tx->any_unconfirmed = true;
        } else {
            *word |= bit;
            // This is now the last word on that note, so an earlier note-off must not follow it after a bus reset.
            tx->unconfirmed[packet[1] & 0x0F][(packet[2] & 0x7F) / 32] &= ~bit;
        }
    }
    // The endpoint is busy now if it was not. Fast playing can find it busy on every look with the host reading all along, but
    // more writes than the stack can hold unread proves the host is reading.
    if (!tx->ep_stuck || ++tx->stuck_writes > USBC_MIDI_STACK_HOLDS) {
        tx->ep_stuck = true;
        tx->stuck_since_ms = now_ms;
        tx->stuck_writes = 0;
    }
}

// A message came out of the ring with nobody to hear it.
static inline void usbc_midi_unheard(usbc_midi_tx_t *tx, const uint8_t *packet, bool connected)
{
    if (usbc_midi_is_release(packet)) {
        const uint8_t channel = packet[1] & 0x0F;
        const uint8_t word = (packet[2] & 0x7F) / 32;
        const uint32_t bit = 1u << ((packet[2] & 0x7F) % 32);
        if (tx->sounding[channel][word] & bit) {
            tx->owed[channel][word] |= bit;
            tx->owes = true;
        }
    } else if (connected) {
        atomic_fetch_add_explicit(&tx->dropped, 1, memory_order_relaxed);
    }
}

// False if the stack filled first; the rest stay owed.
static inline bool usbc_midi_send_owed(usbc_midi_tx_t *tx, const usbc_midi_port_t *port, uint32_t now_ms)
{
    for (int channel = 0; channel < 16; channel++) {
        for (int word = 0; word < 4; word++) {
            while (tx->owed[channel][word] != 0) {
                const int index = __builtin_ctz(tx->owed[channel][word]);
                // Velocity 64, as PHOTON sends when it releases a dropped node, and 0 on a state channel, as a console remote's own are.
                const uint8_t off_velocity = ((tx->state_channels >> channel) & 1u) != 0 ? 0 : 64;
                const uint8_t off[USBC_MIDI_PACKET] = {0x8, (uint8_t)(0x80 | channel), (uint8_t)(word * 32 + index), off_velocity};
                const uint8_t vel0[USBC_MIDI_PACKET] = {0x9, (uint8_t)(0x90 | channel), (uint8_t)(word * 32 + index), 0};
                const uint8_t *packet = tx->off_as_vel0 ? vel0 : off;
                if (!port->write(packet)) {
                    return false;
                }
                usbc_midi_written(tx, packet, now_ms);
                tx->owed[channel][word] &= ~(1u << index);
                atomic_fetch_add_explicit(&tx->owed_sent, 1, memory_order_relaxed);
            }
        }
    }
    tx->owes = false;
    return true;
}

// Only once the ring has run empty. A refused release is newer than everything that was in the ring, which may include the note-on
// it ends, and that must go first or it would never be released. A note-on that got in behind it may be cut short instead,
// which only happens with hundreds of messages queued, and is the safe way round.
static inline void usbc_midi_take_refused(usbc_midi_tx_t *tx)
{
    if (!atomic_exchange_explicit(&tx->any_refused, false, memory_order_acquire)) {
        return;
    }
    for (int channel = 0; channel < 16; channel++) {
        for (int word = 0; word < 4; word++) {
            const uint32_t refused = atomic_exchange_explicit(&tx->refused[channel][word], 0, memory_order_relaxed);
            tx->owed[channel][word] |= refused & tx->sounding[channel][word];
            tx->owes = tx->owes || tx->owed[channel][word] != 0;
        }
    }
}

typedef enum {
    USBC_DRAIN_IDLE,       // Nothing to do until the next message.
    USBC_DRAIN_FIFO_FULL,  // Let the USB task run and call again.
    USBC_DRAIN_OWING,      // Note-offs are owed and nobody is listening. Call again soon: nothing announces their return.
    USBC_DRAIN_WATCHING,   // A computer has the port, and whether it is reading or has taken the last note-off can only be seen by looking.
} usbc_drain_t;

// Consumer side, one task only. A slot leaves the ring only once dealt with, so the ring reads non-empty until everything has
// reached the stack, which the shutdown flush relies on.
static inline usbc_drain_t usbc_midi_drain(usbc_ring_t *ring, usbc_midi_tx_t *tx, const usbc_midi_port_t *port, uint32_t now_ms)
{
    const bool closing = atomic_load_explicit(&tx->closing, memory_order_acquire);
    if (closing) {
        atomic_store_explicit(&tx->settled, false, memory_order_release);
    }
    // A new mount means a bus reset, which took whatever the stack held with it. An idle endpoint on a live link means the
    // opposite, that the host has everything so far. That second test needs the link up, because a reset also leaves it idle.
    const uint32_t mounts = port->mounts();
    if (mounts != tx->mounts) {
        tx->mounts = mounts;
        if (tx->any_unconfirmed) {
            for (int channel = 0; channel < 16; channel++) {
                for (int word = 0; word < 4; word++) {
                    tx->owed[channel][word] |= tx->unconfirmed[channel][word];
                }
            }
            memset(tx->unconfirmed, 0, sizeof tx->unconfirmed);
            tx->any_unconfirmed = false;
            tx->owes = true;
        }
    }
    const bool connected = port->connected();
    const bool busy = port->busy();
    if (connected && !busy && tx->any_unconfirmed) {
        memset(tx->unconfirmed, 0, sizeof tx->unconfirmed);
        tx->any_unconfirmed = false;
    }
    const bool listening = connected && !usbc_midi_deaf(tx, busy, now_ms);
    atomic_store_explicit(&tx->deaf, connected && !listening, memory_order_relaxed);

    // Ahead of anything queued: they are older, and sent later they would cut a new note on the same key.
    if (listening && tx->owes && !usbc_midi_send_owed(tx, port, now_ms)) {
        atomic_fetch_add_explicit(&tx->fifo_full, 1, memory_order_relaxed);
        return USBC_DRAIN_FIFO_FULL;
    }

    bool state_flushing = false;
    const uint8_t *slot;
    while ((slot = usbc_ring_peek(ring)) != NULL) {
        uint32_t queued_ms;
        memcpy(&queued_ms, slot + USBC_MIDI_PACKET, sizeof queued_ms);
        if (!listening) {
            if (usbc_midi_is_state(tx, slot) && (slot[0] == 0x8 || slot[0] == 0x9)) {
                // In order or not at all. A sequence with its first press missing can mean something else entirely: the position press
                // of a Store without its S is a Recall. So everything behind this waits too, and if the wait runs out, or the computer
                // goes, everything queued goes with it rather than a later press being delivered alone.
                if (connected && !state_flushing && (int32_t)(now_ms - queued_ms) <= (int32_t)USBC_MIDI_STATE_HOLD_MS) {
                    return USBC_DRAIN_WATCHING;
                }
                state_flushing = true;
                // A note-off for what this output sent stays owed. Any other is lost too: after a Recall this output did not turn that stop on.
                const uint32_t bit = 1u << ((slot[2] & 0x7F) % 32);
                if (!usbc_midi_is_release(slot) || !(tx->sounding[slot[1] & 0x0F][(slot[2] & 0x7F) / 32] & bit)) {
                    atomic_fetch_add_explicit(&tx->state_lost, 1, memory_order_relaxed);
                }
            }
            usbc_midi_unheard(tx, slot, connected);
        } else if (usbc_midi_droppable(tx, slot) && (int32_t)(now_ms - queued_ms) > (int32_t)USBC_MIDI_STALE_MS) {
            // Signed: a producer can read the clock just after this pass did.
            atomic_fetch_add_explicit(&tx->dropped, 1, memory_order_relaxed);
        } else if (usbc_midi_is_state(tx, slot) && port->busy()) {
            // One at a time, each only once the last has been taken. Nothing can call back what is in the stack, so a whole Store written
            // there just before the computer stopped reading could fire any time later, past every limit here, and stops turned off
            // there would arrive as a burst, which the console's manual warns about. This way at most one message is out of reach. With a
            // computer that is reading it costs a millisecond or so.
            return USBC_DRAIN_FIFO_FULL;
        } else if (port->write(slot)) {
            usbc_midi_written(tx, slot, now_ms);
        } else {
            atomic_fetch_add_explicit(&tx->fifo_full, 1, memory_order_relaxed);
            return USBC_DRAIN_FIFO_FULL;
        }
        usbc_ring_pop(ring);
    }

    const bool empty = usbc_ring_depth(ring) == 0;
    if (empty) {
        usbc_midi_take_refused(tx);
        if (closing) {
            // Every pass, not once: a note-on can overtake the release-all, or be in a producer's hands as closing is set.
            for (int channel = 0; channel < 16; channel++) {
                // Not on a state channel. A note still on there is meant to stay on after this app has gone, such as a latched stop.
                if ((tx->state_channels >> channel) & 1u) {
                    continue;
                }
                for (int word = 0; word < 4; word++) {
                    tx->owed[channel][word] |= tx->sounding[channel][word];
                    tx->owes = tx->owes || tx->owed[channel][word] != 0;
                }
            }
        }
    }
    if (tx->owes) {
        if (!listening) {
            return USBC_DRAIN_OWING;
        }
        if (!usbc_midi_send_owed(tx, port, now_ms)) {
            atomic_fetch_add_explicit(&tx->fifo_full, 1, memory_order_relaxed);
            return USBC_DRAIN_FIFO_FULL;
        }
    }
    if (closing && empty) {
        atomic_store_explicit(&tx->settled, true, memory_order_release);
    }
    // A note-off the host has taken must stop counting as unconfirmed soon after, or a bus reset long afterwards would send it again, and by
    // then someone may have turned that stop back on at the console. And a host that stops reading, or starts again, sends no word, so
    // while a packet waits to be taken the only way to know is to look.
    return connected && (!listening || tx->any_unconfirmed || port->busy()) ? USBC_DRAIN_WATCHING : USBC_DRAIN_IDLE;
}

// ---- Log ------------------------------------------------------------------------------------------------------------

// A log slot is one length byte and then the text, so a slot is at most 256 bytes. Whole lines, because a slot per line
// keeps one task's line from interleaving with another's, and a byte ring would need a lock to promise that.
#define USBC_LOG_HEADER 1

// Finishes what vsnprintf() left in `text`, which is `cap` bytes, and returns its length. `n` is vsnprintf's result. A cut
// line says so with ~, and a final \n becomes \r\n because a terminal in raw mode would otherwise staircase.
static inline uint8_t usbc_log_finish(char *text, size_t cap, int n)
{
    if (n < 0 || cap < 4) {
        return 0;
    }
    size_t len = (size_t)n;
    if (len >= cap) {
        len = cap - 1;
        memcpy(&text[len - 3], "~\r\n", 3);
    } else if (len > 0 && text[len - 1] == '\n' && (len == 1 || text[len - 2] != '\r')) {
        if (len < cap - 1) {
            len++;
        }
        memcpy(&text[len - 2], "\r\n", 2);
    }
    return (uint8_t)len;
}

// Formats straight into the slot, so a logging task needs no line buffer on its own stack: this costs it what vsnprintf
// costs, which is no more than the stock vprintf it replaces. False when the ring is full.
static inline bool usbc_log_vput(usbc_ring_t *ring, const char *fmt, va_list ap)
{
    uint32_t ticket;
    uint8_t *slot = usbc_ring_reserve(ring, &ticket);
    if (slot == NULL) {
        return false;
    }
    char *text = (char *)slot + USBC_LOG_HEADER;
    const size_t cap = ring->slot_size - USBC_LOG_HEADER;
    const int n = vsnprintf(text, cap, fmt, ap);
    slot[0] = usbc_log_finish(text, cap, n);
    usbc_ring_commit(ring, ticket);
    return true;
}

static inline bool usbc_log_put(usbc_ring_t *ring, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline bool usbc_log_put(usbc_ring_t *ring, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const bool put = usbc_log_vput(ring, fmt, ap);
    va_end(ap);
    return put;
}

// Hands lines to `write`, which takes what it has room for and says how much. A line it could not finish stays in the ring
// with `offset` marking the place, so a full CDC FIFO costs nothing but time.
static inline void usbc_log_drain(usbc_ring_t *ring, uint32_t *offset, uint32_t (*write)(const void *data, uint32_t len))
{
    const uint8_t *slot;
    while ((slot = usbc_ring_peek(ring)) != NULL) {
        const uint32_t len = slot[0];
        *offset += write(slot + USBC_LOG_HEADER + *offset, len - *offset);
        if (*offset < len) {
            return;
        }
        *offset = 0;
        usbc_ring_pop(ring);
    }
}

// The terminal has gone. Returns how many lines were thrown away, and leaves the next line to start from its beginning.
static inline uint32_t usbc_log_discard(usbc_ring_t *ring, uint32_t *offset)
{
    uint32_t lines = 0;
    while (usbc_ring_peek(ring) != NULL) {
        usbc_ring_pop(ring);
        lines++;
    }
    *offset = 0;
    return lines;
}

// Nobody is reading yet and the newest lines are the ones wanted, which a producer cannot arrange because only the consumer may pop. Drops the
// oldest until at most `keep` slots are in use, and returns how many. Stops early at a slot a producer has not finished.
static inline uint32_t usbc_log_trim(usbc_ring_t *ring, uint32_t *offset, uint32_t keep)
{
    uint32_t lines = 0;
    while (usbc_ring_depth(ring) > keep && usbc_ring_peek(ring) != NULL) {
        usbc_ring_pop(ring);
        *offset = 0;
        lines++;
    }
    return lines;
}
