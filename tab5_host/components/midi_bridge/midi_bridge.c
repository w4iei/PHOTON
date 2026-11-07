// What both directions share. Pure C with no ESP-IDF, so the Mac tests compile this file as is.
#include <stdatomic.h>

#include "midi_bridge.h"
#include "midi_bridge_priv.h"

uint8_t bridge_midi_decode_packet(const uint8_t packet[4], uint8_t out[3])
{
    const uint8_t cin = packet[0] & 0x0F;  // The high nibble is the cable. PHOTON only has cable 0.
    const uint8_t status = packet[1];
    uint8_t len;
    switch (cin) {
    case 0x8:  // Note off
    case 0x9:  // Note on
    case 0xA:  // Poly pressure
    case 0xB:  // Control change
    case 0xE:  // Pitch bend
        len = 3;
        break;
    case 0xC:  // Program change
    case 0xD:  // Channel pressure
        len = 2;
        break;
    case 0xF:
        // USB-MIDI allows any byte here, including pieces of a raw stream. Only realtime stands alone.
        if (status < 0xF8) {
            return 0;
        }
        out[0] = status;
        return 1;
    default:
        // 0x0 and 0x1 are reserved; 0x2 and 0x3 are system common; 0x4 to 0x7 are system exclusive, with 0x5 also
        // being single-byte system common. Forwarding part of a system exclusive would corrupt a receiver.
        return 0;
    }
    // A code index that disagrees with its own status, or a status where a data byte belongs, is a corrupt packet.
    if ((status >> 4) != cin || (packet[2] & 0x80) != 0 || (len == 3 && (packet[3] & 0x80) != 0)) {
        return 0;
    }
    out[0] = status;
    out[1] = packet[2];
    if (len == 3) {
        out[2] = packet[3];
    }
    return len;
}

static atomic_bool s_off_as_vel0;

void bridge_note_off_as_vel0(bool as_vel0)
{
    atomic_store_explicit(&s_off_as_vel0, as_vel0, memory_order_relaxed);
}

bool bridge_off_as_vel0(void)
{
    return atomic_load_explicit(&s_off_as_vel0, memory_order_relaxed);
}
