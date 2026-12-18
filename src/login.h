/*
 * login.h — modal login screen (first run and switch-account).
 */

#ifndef LR_LOGIN_H
#define LR_LOGIN_H

#include "config.h"
#include "ime.h"
#include "screen.h"

/*
 * Shows the full-screen login form. Initial values come from *cfg; pressing
 * 登录 validates the server URL, calls /api/auth/login and, on success, writes
 * the server/username/password back into *cfg and saves [server] to
 * config_path. When token_out is non-NULL the fresh token is copied there.
 *
 * allow_cancel != 0 adds a 返回 button (and enables long-press cancel).
 * Returns 1 on success, 0 when cancelled, -1 when stopped() asked to quit.
 */
int lr_login_show(lr_screen *scr, lr_config *cfg, const char *config_path,
                  const char *heading, int allow_cancel, char *token_out,
                  size_t token_cap, lr_stop_fn stopped);

#endif /* LR_LOGIN_H */
