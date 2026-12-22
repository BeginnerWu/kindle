/*
 * lightreader — a native reader for the Kindle Paperwhite 3.
 *
 * The only supported entry point is the normal launch (no arguments):
 * open the shelf and read from the configured server, or fall back to the
 * local text file when no server is configured.
 */

#include <stddef.h>
#include <stdlib.h>

#include "app.h"
#include "config.h"
#include "diag.h"
#include "lr.h"
#include "reader.h"

static void init_env(void)
{
    lr_paths_init(getenv("LR_DATA"), getenv("LR_ROOT"));
    lr_mkdir_p(lr_data_dir());
    lr_mkdir_p(lr_data_path("cache"));
    lr_mkdir_p(lr_data_path("tmp"));
}

int main(int argc, char **argv)
{
    lr_config cfg;

    (void)argc;
    (void)argv;

    init_env();
    lr_config_load(&cfg, lr_data_path("config.ini"));

    if (argc >= 2 && strcmp(argv[1], "--diag") == 0) {
        return lr_diag_run(&cfg, argc >= 3 ? argv[2] : lr_data_path("diag.txt"));
    }

    /* With a configured server this is the shelf; without one the local text
     * file still works. */
    if (cfg.server[0] != '\0') {
        return lr_app_run(&cfg);
    }
    return lr_reader_run(&cfg);
}
