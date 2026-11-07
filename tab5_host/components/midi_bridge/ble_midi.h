// BLE-MIDI framing and the queue in front of it. Pure C with no ESP-IDF, so the Mac tests compile this file as is.
// Packet format: MMA/AMEI RP-052, Specification for MIDI over Bluetooth Low Energy 1.0a, sections 7 and 9.
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// RP-052 section 3, and the same strings in BlueZ's profiles/midi/libmidi.h. Least significant byte first, as NimBLE wants:
// 03B80E5A-EDE8-4B33-A751-6CE34EC4C700 and 7772E5DB-3868-4112-A1A9-F2669D106BF3.
#define BLE_MIDI_SERVICE_UUID_BYTES \
    0x00, 0xC7, 0xC4, 0x4E, 0xE3, 0x6C, 0x51, 0xA7, 0x33, 0x4B, 0xE8, 0xED, 0x5A, 0x0E, 0xB8, 0x03
#define BLE_MIDI_IO_UUID_BYTES \
    0xF3, 0x6B, 0x10, 0x9D, 0x66, 0xF2, 0xA9, 0xA1, 0x12, 0x41, 0x68, 0x38, 0xDB, 0xE5, 0x72, 0x77

#define BLE_MIDI_RING_SLOTS 256u  // A power of two. About 3 s of the fastest playing, and 3 KB once started.
// Kept for messages that must arrive, so a note-on can never take the last room from a note-off.
#define BLE_MIDI_RESERVED_SLOTS 64u
// A key-down this late is dropped rather than sounded: the player has moved on and a flam is worse than a gap. About
// nine events at 11.25 ms, so ordinary retransmits never reach it. Not measured; tune on hardware.
#define BLE_MIDI_STALE_MS 100u
// RP-052 allows one wrap of the 7-bit timestamp per packet, so two messages in a packet must be under 128 ms apart.
#define BLE_MIDI_MAX_SPAN_MS 127u

#define BLE_MIDI_MIN_PAYLOAD 20u   // ATT's default MTU of 23, less 3.
#define BLE_MIDI_MAX_PAYLOAD 244u  // ATT MTU 247, less 3, which also fits one 251-byte link-layer PDU with its headers.

typedef struct {
    uint32_t t_ms;  // Milliseconds on the sender's clock. Only the low 13 bits reach the wire.
    uint8_t len;    // 1 to 3.
    uint8_t bytes[3];
} ble_midi_msg_t;

typedef struct {
    _Atomic uint32_t seq;
    ble_midi_msg_t msg;
} ble_midi_slot_t;

// Bounded and lock-free: any number of producers and one consumer. PHOTON's MIDI comes from the USB task, and the
// release-all at app close comes from whichever task called esp_restart(), so two producers can overlap.
typedef struct {
    ble_midi_slot_t *slots;
    uint32_t capacity;
    _Atomic uint32_t head;
    _Atomic uint32_t tail;
    _Atomic uint32_t dropped;
    uint16_t state_channels;  // See bridge_ble_config_t. Set before any producer starts.
} ble_midi_ring_t;

// What the consumer remembers between packets. Starts zeroed.
typedef struct {
    bool have_last;
    uint32_t last_t_ms;
    // True while `owed` is to go out as note-offs, ahead of anything queued.
    bool owes;
    // Bitmaps by channel, then note. A note-on handed to the link and not released since.
    uint32_t sounding[16][4];
    uint32_t owed[16][4];
    uint16_t state_channels;  // See bridge_ble_config_t.
    bool off_as_vel0;         // Owed note-offs go as 9n kk 00 rather than 8n kk 40.
    // A note-off handed to the link and not yet known to have arrived. A link dies silently, so for up to its supervision
    // timeout everything handed over is simply lost. That includes the release of a note the central is still sounding.
    uint32_t unconfirmed[16][4];
    // For ble_midi_tx_stalled(). A new link's empty count reads as one last step of progress, which does no harm.
    uint32_t handed_over;
    uint32_t completed;
    uint32_t stall_since_ms;
    bool stall_running;
    // For ble_midi_tx_in_flight().
    uint16_t written_off;
    uint32_t throttle_since_ms;
    bool throttle_running;
    // For ble_midi_tx_farewell_done(): outstanding when the stall fired, none of which is coming back.
    uint16_t farewell_stuck;
} ble_midi_tx_t;

// `capacity` must be a power of two. Slots belong to the caller and must outlive the ring.
void ble_midi_ring_init(ble_midi_ring_t *ring, ble_midi_slot_t *slots, uint32_t capacity);

// Producer side. Never waits. Returns false if the message was not queued, and counts it unless it was malformed.
bool ble_midi_ring_push(ble_midi_ring_t *ring, const uint8_t *msg, uint8_t len, uint32_t t_ms);

// Whether a message must reach the ring even with nobody listening, because it is a release of a note on a state channel. Such a note
// stays down across a lost link, so nothing else would ever release it. Any thread.
bool ble_midi_ring_must_keep(const ble_midi_ring_t *ring, const uint8_t *msg, uint8_t len);

// Consumer side, one thread only.
bool ble_midi_ring_empty(const ble_midi_ring_t *ring);
// Throws away what is queued. A release among it still owes its note-off if the note is sounding.
void ble_midi_ring_discard(ble_midi_ring_t *ring, ble_midi_tx_t *tx);

// Any thread: nothing is queued, and no producer is part way through queueing.
bool ble_midi_ring_idle(const ble_midi_ring_t *ring);

// Any thread. Everything counted since init: refused when the queue was full, and key-downs that went stale.
uint32_t ble_midi_ring_dropped(const ble_midi_ring_t *ring);

// Consumer side. Takes what is queued into one packet at `out`, in order, up to `max_len` bytes and until two messages
// would be more than `max_span_ms` apart. Any note-offs owed go first. Returns the packet's length, 0 if nothing was
// left to send.
size_t ble_midi_next_packet(ble_midi_ring_t *ring, ble_midi_tx_t *tx, uint32_t now_ms, size_t max_len,
                            uint32_t max_span_ms, uint8_t *out);

// Consumer side. The central has gone or stopped listening. Whatever it may still be sounding is owed a note-off, ahead
// of anything queued, the next time one is listening. That may be another central, which is why this tracks no identity:
// a note-off for a note it never heard does nothing. A key still down gets one too, and its own release later, as normal.
// Not on a state channel: there a note still down stays down, and only a release that was made and not confirmed is owed.
void ble_midi_tx_link_lost(ble_midi_tx_t *tx);
// Consumer side. Everything handed to the link so far has arrived, so its note-offs need no repeating.
void ble_midi_tx_confirm(ble_midi_tx_t *tx);
// Consumer side, as the app closes. Owes a note-off for anything sounding, to catch a note-on that overtook a release-all. Not on a
// state channel, where a note still on is meant to stay on.
void ble_midi_tx_release_sounding(ble_midi_tx_t *tx);
// Consumer side. A packet has been accepted for the link.
void ble_midi_tx_handed_over(ble_midi_tx_t *tx);
// Consumer side, given how many packets the controller has not reported done. Call it often, and it says when something
// has been outstanding with nothing completing for `limit_ms`. Packets completing keep this false, so a lost packet is
// not acted on until the first quiet spell rather than mid-phrase. The count cannot be compared with itself to see
// progress, because on a healthy busy link one packet completes as the next is handed over and it never moves.
bool ble_midi_tx_stalled(ble_midi_tx_t *tx, uint16_t outstanding, uint32_t now_ms, uint32_t limit_ms);
// Consumer side. How many of `outstanding` to hold the sender back for. Normally all of them, but if that has not fallen
// below `throttle_at` for `limit_ms`, the excess are taken to be lost and stop counting, so that lost packets cannot
// slow playing while the link waits for its quiet spell. If they complete after all, nothing worse has happened than
// a little more in flight than intended.
uint16_t ble_midi_tx_in_flight(ble_midi_tx_t *tx, uint16_t outstanding, uint16_t throttle_at, uint32_t now_ms,
                               uint32_t limit_ms);
// Consumer side, once stalled and with nothing new being queued. The link may be alive with only its count wrong, so
// what is owed goes out over it before it ends, for a central that may never come back. Those note-offs may be lost too,
// so they stay owed to the next subscriber, as any others do. True once they have all been acknowledged, or nothing
// has completed for `limit_ms`, which is what a dead link looks like. Completions keep it going: what is owed only
// shrinks, so this ends either way.
void ble_midi_tx_farewell_start(ble_midi_tx_t *tx, uint16_t outstanding, uint32_t now_ms);
bool ble_midi_tx_farewell_done(ble_midi_tx_t *tx, uint16_t outstanding, bool unsent, uint32_t now_ms, uint32_t limit_ms);
bool ble_midi_tx_owes(const ble_midi_tx_t *tx);
bool ble_midi_tx_sounding(const ble_midi_tx_t *tx);
