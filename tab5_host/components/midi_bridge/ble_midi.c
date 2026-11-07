// See ble_midi.h. The ring is Dmitry Vyukov's bounded queue, cut down to one consumer: each slot's sequence number
// says whose turn it is, so a producer owns a slot from its compare-and-swap until it publishes, with no lock to wait on.
#include "ble_midi.h"

#include <string.h>

// Messages the receiver can do without when the link is behind. A note-off, controller or program change must arrive
// or the receiver stays in the wrong state; pressure and bend are overtaken by the next value.
static bool droppable(const ble_midi_ring_t *ring, const ble_midi_msg_t *msg)
{
    if (msg->bytes[0] < 0xF0 && (ring->state_channels >> (msg->bytes[0] & 0x0F)) & 1u) {
        return false;
    }
    switch (msg->bytes[0] & 0xF0) {
    case 0x90:
        return msg->len == 3 && msg->bytes[2] != 0;  // Velocity 0 is a note-off.
    case 0xA0:
    case 0xD0:
    case 0xE0:
        return true;
    default:
        return false;
    }
}

void ble_midi_ring_init(ble_midi_ring_t *ring, ble_midi_slot_t *slots, uint32_t capacity)
{
    ring->slots = slots;
    ring->capacity = capacity;
    for (uint32_t i = 0; i < capacity; i++) {
        atomic_init(&slots[i].seq, i);
    }
    atomic_init(&ring->head, 0);
    atomic_init(&ring->tail, 0);
    atomic_init(&ring->dropped, 0);
}

bool ble_midi_ring_push(ble_midi_ring_t *ring, const uint8_t *msg, uint8_t len, uint32_t t_ms)
{
    if (len == 0 || len > 3 || (msg[0] & 0x80) == 0) {
        return false;
    }
    ble_midi_msg_t entry = {.t_ms = t_ms, .len = len};
    memcpy(entry.bytes, msg, len);

    uint32_t pos = atomic_load_explicit(&ring->head, memory_order_relaxed);
    const uint32_t limit = ring->capacity > BLE_MIDI_RESERVED_SLOTS ? ring->capacity - BLE_MIDI_RESERVED_SLOTS : 0;
    if (droppable(ring, &entry) && pos - atomic_load_explicit(&ring->tail, memory_order_relaxed) >= limit) {
        atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
        return false;
    }

    ble_midi_slot_t *slot;
    for (;;) {
        slot = &ring->slots[pos & (ring->capacity - 1)];
        const uint32_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
        const int32_t turn = (int32_t)(seq - pos);
        if (turn == 0) {
            if (atomic_compare_exchange_weak_explicit(&ring->head, &pos, pos + 1, memory_order_relaxed,
                                                      memory_order_relaxed)) {
                break;
            }
        } else if (turn < 0) {
            atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
            return false;  // Full.
        } else {
            pos = atomic_load_explicit(&ring->head, memory_order_relaxed);
        }
    }
    slot->msg = entry;
    atomic_store_explicit(&slot->seq, pos + 1, memory_order_release);
    return true;
}

// The oldest message, left in place, or NULL if there is none yet.
static const ble_midi_msg_t *peek(const ble_midi_ring_t *ring)
{
    const uint32_t pos = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    const ble_midi_slot_t *slot = &ring->slots[pos & (ring->capacity - 1)];
    const uint32_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
    return seq == pos + 1 ? &slot->msg : NULL;
}

static void pop(ble_midi_ring_t *ring)
{
    const uint32_t pos = atomic_load_explicit(&ring->tail, memory_order_relaxed);
    ble_midi_slot_t *slot = &ring->slots[pos & (ring->capacity - 1)];
    atomic_store_explicit(&slot->seq, pos + ring->capacity, memory_order_release);
    atomic_store_explicit(&ring->tail, pos + 1, memory_order_relaxed);
}

bool ble_midi_ring_empty(const ble_midi_ring_t *ring)
{
    return peek(ring) == NULL;
}

static bool is_release(const uint8_t *bytes, uint8_t len)
{
    const uint8_t kind = bytes[0] & 0xF0;
    return len == 3 && (kind == 0x80 || (kind == 0x90 && bytes[2] == 0));
}

bool ble_midi_ring_must_keep(const ble_midi_ring_t *ring, const uint8_t *msg, uint8_t len)
{
    return len == 3 && (msg[0] & 0x80) != 0 && msg[0] < 0xF0 && ((ring->state_channels >> (msg[0] & 0x0F)) & 1u) != 0 &&
           is_release(msg, len);
}

void ble_midi_ring_discard(ble_midi_ring_t *ring, ble_midi_tx_t *tx)
{
    const ble_midi_msg_t *msg;
    while ((msg = peek(ring)) != NULL) {
        if (is_release(msg->bytes, msg->len)) {
            const uint8_t channel = msg->bytes[0] & 0x0F;
            const uint8_t word = (msg->bytes[1] & 0x7F) / 32;
            const uint32_t bit = 1u << ((msg->bytes[1] & 0x7F) % 32);
            if (tx->sounding[channel][word] & bit) {
                tx->owed[channel][word] |= bit;
                tx->owes = true;
            }
        } else if (!droppable(ring, msg) && (msg->bytes[0] & 0xF0) == 0x90) {
            atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);  // A press that never left. Say so.
        }
        pop(ring);
    }
}

bool ble_midi_ring_idle(const ble_midi_ring_t *ring)
{
    return atomic_load_explicit(&ring->head, memory_order_acquire) ==
           atomic_load_explicit(&ring->tail, memory_order_acquire);
}

uint32_t ble_midi_ring_dropped(const ble_midi_ring_t *ring)
{
    return atomic_load_explicit(&ring->dropped, memory_order_relaxed);
}

static bool any_bit(const uint32_t bits[16][4])
{
    for (int channel = 0; channel < 16; channel++) {
        for (int word = 0; word < 4; word++) {
            if (bits[channel][word] != 0) {
                return true;
            }
        }
    }
    return false;
}

void ble_midi_tx_link_lost(ble_midi_tx_t *tx)
{
    for (int channel = 0; channel < 16; channel++) {
        for (int word = 0; word < 4; word++) {
            tx->owed[channel][word] |= tx->unconfirmed[channel][word];
            if (!((tx->state_channels >> channel) & 1u)) {
                tx->owed[channel][word] |= tx->sounding[channel][word];
            }
            tx->unconfirmed[channel][word] = 0;
        }
    }
    tx->owes = any_bit(tx->owed);
    tx->stall_running = false;
    tx->throttle_running = false;
    tx->written_off = 0;
}

void ble_midi_tx_confirm(ble_midi_tx_t *tx)
{
    memset(tx->unconfirmed, 0, sizeof tx->unconfirmed);
}

void ble_midi_tx_release_sounding(ble_midi_tx_t *tx)
{
    for (int channel = 0; channel < 16; channel++) {
        if ((tx->state_channels >> channel) & 1u) {
            continue;  // Meant to stay on after this app has gone.
        }
        for (int word = 0; word < 4; word++) {
            tx->owed[channel][word] |= tx->sounding[channel][word];
        }
    }
    tx->owes = any_bit(tx->owed);
}

void ble_midi_tx_handed_over(ble_midi_tx_t *tx)
{
    tx->handed_over++;
}

// Records any completions since the last look. True if there were some.
static bool note_progress(ble_midi_tx_t *tx, uint16_t outstanding)
{
    const uint32_t completed = tx->handed_over - outstanding;
    if ((int32_t)(completed - tx->completed) <= 0) {
        return false;
    }
    tx->completed = completed;
    return true;
}

bool ble_midi_tx_stalled(ble_midi_tx_t *tx, uint16_t outstanding, uint32_t now_ms, uint32_t limit_ms)
{
    if (note_progress(tx, outstanding) || outstanding == 0) {
        tx->stall_running = false;
        return false;
    }
    // The clock starts here rather than at the last call, because calls stop while nothing is outstanding.
    if (!tx->stall_running) {
        tx->stall_running = true;
        tx->stall_since_ms = now_ms;
        return false;
    }
    return (int32_t)(now_ms - tx->stall_since_ms) >= (int32_t)limit_ms;
}

uint16_t ble_midi_tx_in_flight(ble_midi_tx_t *tx, uint16_t outstanding, uint16_t throttle_at, uint32_t now_ms,
                               uint32_t limit_ms)
{
    if (outstanding < tx->written_off) {
        tx->written_off = outstanding;  // They were only late.
    }
    const uint16_t in_flight = outstanding - tx->written_off;
    if (in_flight < throttle_at) {
        tx->throttle_running = false;
        return in_flight;
    }
    if (!tx->throttle_running) {
        tx->throttle_running = true;
        tx->throttle_since_ms = now_ms;
        return in_flight;
    }
    if ((int32_t)(now_ms - tx->throttle_since_ms) < (int32_t)limit_ms) {
        return in_flight;
    }
    tx->written_off += (uint16_t)(in_flight - throttle_at + 1);
    tx->throttle_running = false;
    return (uint16_t)(throttle_at - 1);
}

void ble_midi_tx_farewell_start(ble_midi_tx_t *tx, uint16_t outstanding, uint32_t now_ms)
{
    ble_midi_tx_link_lost(tx);
    tx->farewell_stuck = outstanding;
    tx->completed = tx->handed_over - outstanding;
    tx->stall_since_ms = now_ms;
}

bool ble_midi_tx_farewell_done(ble_midi_tx_t *tx, uint16_t outstanding, bool unsent, uint32_t now_ms, uint32_t limit_ms)
{
    if (note_progress(tx, outstanding)) {
        tx->stall_since_ms = now_ms;
    }
    if (!tx->owes && !unsent && outstanding <= tx->farewell_stuck) {
        return true;
    }
    return (int32_t)(now_ms - tx->stall_since_ms) >= (int32_t)limit_ms;
}

bool ble_midi_tx_owes(const ble_midi_tx_t *tx)
{
    return tx->owes;
}

bool ble_midi_tx_sounding(const ble_midi_tx_t *tx)
{
    for (int channel = 0; channel < 16; channel++) {
        if ((tx->state_channels >> channel) & 1u) {
            continue;
        }
        for (int word = 0; word < 4; word++) {
            if (tx->sounding[channel][word] != 0) {
                return true;
            }
        }
    }
    return any_bit(tx->owed);
}

static void remember(ble_midi_tx_t *tx, const uint8_t *bytes, uint8_t len)
{
    const uint8_t kind = bytes[0] & 0xF0;
    if (len != 3 || (kind != 0x80 && kind != 0x90)) {
        return;
    }
    const uint8_t channel = bytes[0] & 0x0F;
    const uint8_t word = (bytes[1] & 0x7F) / 32;
    const uint32_t bit = 1u << ((bytes[1] & 0x7F) % 32);
    if (kind == 0x90 && bytes[2] != 0) {
        tx->sounding[channel][word] |= bit;
        tx->unconfirmed[channel][word] &= ~bit;  // This is now the last word on that note, so an earlier note-off must not follow it.
    } else {
        tx->sounding[channel][word] &= ~bit;
        tx->unconfirmed[channel][word] |= bit;
    }
}

typedef struct {
    uint8_t *out;
    size_t used;
    size_t max_len;
    uint32_t max_span_ms;
    uint32_t first_t;
} packet_t;

// False if the message belongs in the next packet.
static bool add_message(packet_t *packet, ble_midi_tx_t *tx, uint32_t t_ms, const uint8_t *bytes, uint8_t len)
{
    // RP-052 section 9 wants timestamps never to fall. Two producers can take a slot in the other order from the one
    // they read the clock in, by a millisecond or so, and owed note-offs are stamped later than what waited behind them.
    uint32_t t = t_ms;
    if (tx->have_last && (int32_t)(t - tx->last_t_ms) < 0) {
        t = tx->last_t_ms;
    }
    if (packet->used == 0) {
        if (1u + 1u + len > packet->max_len) {
            return false;
        }
        packet->first_t = t;
        packet->out[packet->used++] = (uint8_t)(0x80 | ((t >> 7) & 0x3F));
    } else if (t - packet->first_t > packet->max_span_ms || packet->used + 1u + len > packet->max_len) {
        return false;
    }
    // Every message gets its own timestamp and status byte. Running status would save a byte or two, and is the part of
    // the format receivers are likeliest to get wrong.
    packet->out[packet->used++] = (uint8_t)(0x80 | (t & 0x7F));
    memcpy(&packet->out[packet->used], bytes, len);
    packet->used += len;
    tx->have_last = true;
    tx->last_t_ms = t;
    remember(tx, bytes, len);
    return true;
}

// False if the packet filled first; the rest stay owed.
static bool add_owed_note_offs(packet_t *packet, ble_midi_tx_t *tx, uint32_t now_ms)
{
    for (int channel = 0; channel < 16; channel++) {
        for (int word = 0; word < 4; word++) {
            while (tx->owed[channel][word] != 0) {
                const int index = __builtin_ctz(tx->owed[channel][word]);
                const uint8_t note = (uint8_t)(word * 32 + index);
                // Velocity 64, as PHOTON sends when it releases a dropped node, and 0 on a state channel, as a console remote's own
                // are. remember() clears the sounding bit, and keeps the note unconfirmed in case this link goes too.
                const bool state = ((tx->state_channels >> channel) & 1u) != 0;
                const uint8_t off[3] = {(uint8_t)((tx->off_as_vel0 ? 0x90 : 0x80) | channel), note,
                                        (uint8_t)(tx->off_as_vel0 || state ? 0 : 64)};
                if (!add_message(packet, tx, now_ms, off, sizeof off)) {
                    return false;
                }
                tx->owed[channel][word] &= ~(1u << index);
            }
        }
    }
    tx->owes = false;
    return true;
}

size_t ble_midi_next_packet(ble_midi_ring_t *ring, ble_midi_tx_t *tx, uint32_t now_ms, size_t max_len,
                            uint32_t max_span_ms, uint8_t *out)
{
    packet_t packet = {
        .out = out,
        .max_len = max_len,
        .max_span_ms = max_span_ms > BLE_MIDI_MAX_SPAN_MS ? BLE_MIDI_MAX_SPAN_MS : max_span_ms,
    };
    if (tx->owes && !add_owed_note_offs(&packet, tx, now_ms)) {
        return packet.used;
    }
    const ble_midi_msg_t *msg;
    while ((msg = peek(ring)) != NULL) {
        // Signed: a producer can read the clock just after the caller did.
        if (droppable(ring, msg) && (int32_t)(now_ms - msg->t_ms) > (int32_t)BLE_MIDI_STALE_MS) {
            atomic_fetch_add_explicit(&ring->dropped, 1, memory_order_relaxed);
            pop(ring);
            continue;
        }
        if (!add_message(&packet, tx, msg->t_ms, msg->bytes, msg->len)) {
            break;
        }
        pop(ring);
    }
    return packet.used;
}
