/*
 * touch.h — turn /dev/input/eventN into gestures.
 *
 * KPW3 reports cyttsp4_mt with MT protocol B and coordinates that already
 * match the framebuffer (0..1071 x 0..1447), so no transform is needed.
 */

#ifndef LR_TOUCH_H
#define LR_TOUCH_H

#include "lr.h"

typedef enum {
    LR_GESTURE_NONE = 0,
    LR_GESTURE_TAP,
    LR_GESTURE_SWIPE_LEFT,  /* finger moved left  → next page */
    LR_GESTURE_SWIPE_RIGHT, /* finger moved right → previous page */
    LR_GESTURE_SWIPE_UP,    /* finger moved up    → unused by reader */
    LR_GESTURE_SWIPE_DOWN,  /* finger moved down  → unused by reader */
    LR_GESTURE_LONG         /* held roughly still */
} lr_gesture;

typedef struct {
    lr_gesture kind;
    int x;    /* release point (tap) or start point (swipe/long) */
    int y;
    int dx;   /* total travel */
    int dy;
    int duration_ms;
} lr_touch_ev;

typedef int (*lr_touch_filter_fn)(void *ctx, lr_touch_ev *ev);

typedef struct {
    int fd;
    int cur_x;
    int cur_y;
    int slot;
    int down;
    int start_x;
    int start_y;
    long long start_ms;
    int pending_begin;
    int pending_release;
    lr_touch_filter_fn filter;
    void *filter_ctx;
} lr_touch;

int lr_touch_open(lr_touch *t, const char *path);
void lr_touch_close(lr_touch *t);

/* Optional global gesture filter (used by the quick-settings overlay): it
 * sees every complete gesture first and returns 1 to consume it. */
void lr_touch_set_filter(lr_touch *t, lr_touch_filter_fn fn, void *ctx);

/* Raw wait without running the filter; overlay loops use this directly. */
int lr_touch_wait_raw(lr_touch *t, int timeout_ms, lr_touch_ev *ev);

/* Blocks until a complete gesture or timeout_ms elapses. The wait is sliced
 * so the power manager can check idle/cover state even during long waits.
 * Returns 1 when ev was filled, 0 on timeout, -1 on a read error. */
int lr_touch_wait(lr_touch *t, int timeout_ms, lr_touch_ev *ev);

/* Drops queued input and any partial press, e.g. right after sleep/wake. */
void lr_touch_drain(lr_touch *t);

#endif /* LR_TOUCH_H */
