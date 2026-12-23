/*
 * quickpanel.h — global Kindle-style quick settings overlay.
 *
 * Once installed on a screen, a tap in the top strip opens the panel over
 * whatever page is showing. The caller keeps its current loop; the touch
 * filter consumes the opening tap and the overlay blocks until closed, then
 * restores the screen underneath.
 */

#ifndef LR_QUICKPANEL_H
#define LR_QUICKPANEL_H

#include "config.h"
#include "screen.h"

typedef struct {
    void *ctx;
    /* Re-check the server / push pending data. Return 0 on success and fill
     * msg with a short result line (shown in the panel footer). */
    int (*sync)(void *ctx, char *msg, size_t cap);
    /* Called after the server URL / username / password changed and saved.
     * Should rebuild the connection and log in again. */
    int (*apply_account)(void *ctx, char *msg, size_t cap);
    /* Optional quit check so SIGTERM also closes the open overlay. */
    int (*stopped)(void);
    /* Open the merged offline cache manager (current-chapter-onward cache +
     * PDF downloads) from Settings -> 离线缓存. It runs on the same screen
     * while the panel stays logically open; NULL shows a notice. */
    int (*open_offline)(void *ctx);
    /* Leave the reader and hand the screen back to the Kindle system UI
     * (Settings -> 返回 Kindle). */
    void (*exit_kindle)(void *ctx);
    /* Relaunch the reader process (Settings -> 重新启动轻阅读). */
    void (*restart)(void *ctx);
} lr_quick_hooks;

void lr_quickpanel_init(lr_screen *scr, lr_config *cfg,
                        const char *config_path,
                        const lr_quick_hooks *hooks);
/* Open the panel directly (used by the reader's header tap). No-op when the
 * touch device is unavailable or the panel is already open. */
void lr_quickpanel_open(void);

#endif /* LR_QUICKPANEL_H */
