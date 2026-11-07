// Morse on one harpsichord key, the PHOTON Host app's easter egg. A player sends CQ on any key, and Host shows what
// they send after it until they send SK or stop for 30 seconds.
//
// Pure C with no ESP-IDF or LVGL, so it is tested on the Mac. One producer, the USB task, and one
// consumer, the UI task, joined by a lock-free queue, so neither ever waits for the other.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define HOST_CW_TEXT_MAX 64

typedef struct {
    bool active;                      // CQ was heard and nothing has ended it since.
    char text[HOST_CW_TEXT_MAX + 1];  // Decoded since CQ, newest last, oldest dropped. Empty while inactive.
    char symbol[8];                   // Marks of the letter in progress, '.' and '-'. Empty between letters.
    uint8_t wpm;                      // PARIS speed from the current dit estimate.
    uint32_t changes;                 // Rises whenever any field above changes, so the UI redraws only then. It never
                                      // goes back, not even at a reset, so comparing it with the last value drawn is enough.
} host_cw_view_t;

// USB task. A key went down or up. key = wire channel << 8 | note. t_us is a monotonic microsecond clock that wraps at
// 2^32, so take only unsigned differences. Never waits.
void host_cw_key(uint16_t key, bool down, uint32_t t_us);
// UI task, every ~33 ms tick, with the same clock. Takes the queued events, ends letters and words whose gap has run
// long enough, and fills *out.
void host_cw_poll(uint32_t now_us, host_cw_view_t *out);
// Back to the state at boot. For tests, and for when PHOTON goes. Safe from any task: the next host_cw_poll() carries it
// out, and drops whatever was queued before this call.
void host_cw_reset(void);
