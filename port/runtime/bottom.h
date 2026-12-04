#pragma once
/* Bottom screen of the release build (bottom_3ds.c). */
void bottom_clear(void);          /* black, single-buffered: at startup */
void bottom_start(void);          /* load the artwork and font; call after io_init, before the guests start */
void bottom_update(int force);    /* main loop: redraws only when the time or battery changed */
void bottom_stop(void);
