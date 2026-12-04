/* Host platform abstraction. platform_3ds.c implements it for the New 3DS;
 * a PC implementation can be added for faster debugging. */
#pragma once
/* Development build (make DEV=1 -> invizimals_dev.3dsx): log console on the bottom screen,
 * log.txt written as it goes, and the test aids (debug.txt, autoinput.txt, camfeed.izmv,
 * audiodump.on, jpegtest.jpg). The release build has none of them. */
#ifdef RT_DEV
#define DEV 1
#else
#define DEV 0
#endif

#include <stdint.h>

/* the big lock: held by whichever host thread is currently running guest code */
void plat_lock(void);
void plat_unlock(void);

/* condition variables bound to the big lock */
typedef struct PlatCond PlatCond;
PlatCond *plat_cond_new(void);
void plat_cond_wait(PlatCond *c);                  /* releases + re-takes big lock */
void plat_cond_wait_us(PlatCond *c, int64_t us);   /* same, with timeout */
void plat_cond_signal(PlatCond *c);

/* host threads (one per guest thread) */
int plat_thread_start(void (*fn)(void *), void *arg, uint32_t stack_bytes, int prio_hint);

/* a helper thread on a spare CPU core where available (New 3DS core 2 / core 1);
 * returns the core used (>= 0), or -1 on failure */
int plat_worker_start(void (*fn)(void *), void *arg, uint32_t stack_bytes);

/* a thread on New 3DS core 2 only (the GE worker: anywhere else it would just compete
 * with the game); 0x18 (high) .. 0x3F (low) priority; returns 1 if started */
int plat_core2_start(void (*fn)(void *), void *arg, uint32_t stack_bytes, int prio);

/* auto-reset event: a signal wakes one waiter, or the next wait if nobody waits */
typedef struct PlatEvent PlatEvent;
PlatEvent *plat_event_new(void);
void plat_event_wait(PlatEvent *e);
void plat_event_signal(PlatEvent *e);

/* small mutex for host-side data shared with helper threads */
typedef struct PlatMutex PlatMutex;
PlatMutex *plat_mutex_new(void);
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);

uint64_t plat_time_us(void);                       /* monotonic */
void plat_sleep_us(uint64_t us);                   /* plain sleep, big lock untouched */
void plat_log_write(const char *s);                /* raw log sink */
const char *plat_data_root(void);                  /* writable folder: saves, log, test aids */
const char *plat_asset_root(void);                 /* game.pak, audio/, movies/: romfs if the build carries them */

/* display + input, called from guest-side HLE without blocking */
typedef struct { uint32_t addr; uint32_t stride; uint32_t format; } PlatFrame;
void plat_set_frame(const PlatFrame *f);
uint32_t plat_buttons(void);                       /* PSP button bits */
void plat_press(uint32_t buttons, uint32_t ms);    /* debug: hold PSP buttons for ms */
void plat_analog(uint8_t *x, uint8_t *y);

/* text entry with the system keyboard; returns 1 if the user confirmed.
 * Returns 0 immediately while scripted input (autoinput.txt) is active. */
int plat_text_input(const char *hint, const char *initial, char *out, int maxlen);

/* camera: continuous capture on a host thread; frames are YUYV (YUV 4:2:2) */
int plat_camera_start(uint32_t want_w, uint32_t want_h);   /* 1 on success */
void plat_camera_stop(void);
/* microphone: 16-bit mono; plat_mic_read fills n samples at `rate` Hz with the most
 * recent audio (silence when the mic is unavailable) */
int plat_mic_start(void);                                  /* 1 on success */
void plat_mic_stop(void);
void plat_mic_read(int16_t *out, int n, int rate);
int plat_camera_frame(uint8_t *yuyv_out, int *w, int *h);  /* copy latest frame; 0 if none yet */
