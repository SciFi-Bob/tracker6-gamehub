/* t6feed: greyscale Tracker 6 frames shared between a Linux helper and the
 * MediaCaptureClientLib stand-in running under Wine.
 *
 * A file in /dev/shm (Z:\dev\shm\... from Wine) mapped by both sides: a 4 KiB
 * header, then T6FEED_SLOTS frames. The helper writes frame n into slot
 * n % SLOTS: it zeroes the slot's seq, writes pixels and time, sets the slot's
 * seq to n, then sets latest = n. A reader takes `latest`, copies that slot,
 * and keeps the copy only if the slot's seq still equals n afterwards.
 *
 * The reader bumps consumer_beat about every 500 ms while it uses the feed;
 * the helper can exit (and release the camera) when it stops changing.
 */
#pragma once
#include <stdint.h>

#define T6FEED_PATH_LINUX "/dev/shm/tobii-t6-feed"
#define T6FEED_PATH_WINE L"Z:\\dev\\shm\\tobii-t6-feed"
#define T6FEED_LOCK_LINUX "/dev/shm/tobii-t6-feed.lock"
#define T6FEED_MAGIC 0x3164656566367454ULL /* "Tt6feed1" */
#define T6FEED_VERSION 2
#define T6FEED_SLOTS 4
#define T6FEED_WIDTH 960
#define T6FEED_HEIGHT 536
#define T6FEED_STRIDE 960
#define T6FEED_SLOT_BYTES (T6FEED_STRIDE * T6FEED_HEIGHT)
#define T6FEED_DATA_OFFSET 4096
#define T6FEED_FILE_BYTES (T6FEED_DATA_OFFSET + T6FEED_SLOTS * T6FEED_SLOT_BYTES)

struct t6feed_slot {
    uint64_t seq;           /* frame number held, 0 while being written */
    uint64_t timestamp_us;  /* capture time, CLOCK_MONOTONIC microseconds */
};

struct t6feed_header {
    uint64_t magic;
    uint32_t version, width, height, stride, slots, slot_bytes;
    uint64_t latest;        /* newest complete frame number, 0 = none yet */
    uint64_t heartbeat_us;  /* helper's clock at its last frame */
    uint32_t helper_pid;
    uint32_t roll_request;  /* written by t6camctl: requested roll + 1, 0 = none */
    uint32_t consumer_beat; /* bumped by the reader while it uses the feed */
    uint32_t reserved;
    struct t6feed_slot slot[T6FEED_SLOTS];
};

static inline uint8_t *t6feed_pixels(void *base, unsigned slot) {
    return (uint8_t *)base + T6FEED_DATA_OFFSET + (uint64_t)slot * T6FEED_SLOT_BYTES;
}
