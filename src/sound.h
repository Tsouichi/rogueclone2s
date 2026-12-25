#pragma once

#include <stdbool.h>

/* 起動時に 1 回呼ぶ。sound.cfg と wav を読み込む */
extern void init_sound(void);
/* 名前の音を鳴らす。sound.cfg に無ければ何もせず false を返す */
extern bool rogue_sound(const char *name);
