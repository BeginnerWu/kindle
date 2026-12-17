/*
 * pinyin.h — compact pinyin -> candidate character table for the on-screen
 * keyboard. Table entries are sorted by syllable so lookups can binary search.
 */

#ifndef LR_PINYIN_H
#define LR_PINYIN_H

#include "lr.h"

int lr_pinyin_count(void);
const char *lr_pinyin_syllable(int index);
const char *lr_pinyin_chars(int index);

#endif /* LR_PINYIN_H */
