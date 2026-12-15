#!/bin/sh
# showfile.sh <file> [max-lines] [head|tail] — paint part of a text file on the
# Kindle screen with the built-in `eips` tool. Used for bring-up debugging
# before the reader has its own UI.
#
# `eips` prints text at a character cell grid: `eips <col> <row> "text"`.
# On a 6" Kindle that grid is about 44 columns x 60 rows with the default font,
# so lines are clipped to 42 characters. The full text always stays in the file.
# Only printable ASCII is shown; other bytes (including Chinese) are dropped.
# `tail` mode is what the app log wants: the newest lines are the interesting
# ones, and the log file starts with the very first launch ever.

set -u

FILE=${1:-}
MAX_LINES=${2:-20}
MODE=${3:-head}
COL=${LR_TEXT_COL:-1}
ROW0=${LR_TEXT_ROW:-2}

if [ -z "$FILE" ] || [ ! -f "$FILE" ]; then
    echo "usage: $0 <file> [max-lines]" >&2
    exit 2
fi

if ! command -v eips >/dev/null 2>&1; then
    cat "$FILE"
    exit 0
fi

# Normalise: drop CR, keep printable ASCII, cap the line length, then keep the
# requested end of the file.
if [ "$MODE" = "tail" ]; then
    clean=$(tr -d '\r' < "$FILE" \
        | tr -cd '\11\12\40-\176' \
        | cut -c 1-42 \
        | tail -n "$MAX_LINES")
else
    clean=$(tr -d '\r' < "$FILE" \
        | tr -cd '\11\12\40-\176' \
        | cut -c 1-42 \
        | head -n "$MAX_LINES")
fi

if [ -z "$clean" ]; then
    # `tr` failed or the file has no printable ASCII; show something anyway.
    clean=$(cut -c 1-42 "$FILE" | head -n "$MAX_LINES")
fi

eips -c 2>/dev/null || true

row=$ROW0
printf '%s\n' "$clean" | while IFS= read -r line; do
    [ -z "$line" ] && line=" "
    eips "$COL" "$row" "$line" 2>/dev/null || true
    row=$((row + 1))
done

# One full refresh so the whole page is crisp instead of a stack of partials.
eips -f 2>/dev/null || true
