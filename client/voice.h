/* Kodiak client: room voice chat. Opus over the room connection, ALSA for
 * sound. Built only when both libraries are present (HAVE_VOICE). */
#ifndef VOICE_H
#define VOICE_H
#include <stdint.h>

int voice_available(void);                       /* 1 when built with voice support */
void voice_init(int notify_fd);                  /* a byte is written to notify_fd for each frame ready to send */
int voice_talk(int on);                          /* open or close the microphone; -1 on failure, see voice_error() */
int voice_talking(void);
const char *voice_error(void);
int voice_next_frame(uint8_t *out, int max);     /* next encoded frame to send, 0 when there is none */
void voice_play(uint32_t user, const uint8_t *data, int len);   /* a frame heard from someone */
#endif
