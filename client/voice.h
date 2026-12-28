/* Kodiak client: everything that makes sound. Room voice, room music and
 * the server's notification sounds, mixed into one output. Opus for the
 * network, ALSA for the sound card; built only when both libraries are
 * present (HAVE_VOICE). */
#ifndef VOICE_H
#define VOICE_H
#include <stdint.h>
#include <stddef.h>

enum { AUDIO_VOICE = 0, AUDIO_MUSIC = 1 };

int voice_available(void);                       /* 1 when built with sound support */
void voice_init(int notify_fd);                  /* a byte is written to notify_fd whenever the UI should look */
const char *voice_error(void);

/* talking */
int voice_talk(int on);                          /* open or close the microphone; -1 on failure, see voice_error() */
int voice_talking(void);
int voice_can_clean(void);                       /* built with noise suppression and echo cancellation */
void voice_clean(int noise, int echo);           /* what the next voice_talk(1) does to the microphone */

/* frames waiting to be sent: voice from the microphone, music from a file */
int voice_next_frame(uint8_t *out, int max, int *kind);

/* frames heard from other people */
void voice_play(uint32_t user, const uint8_t *data, int len, int seq);   /* seq counts frames, -1 when they always arrive in order */
void music_play(uint32_t user, const uint8_t *data, int len);
void music_set_muted(int muted);
void audio_set_volume(int which, int percent);   /* 0 voice, 1 music, 2 sound effects; 100 is as sent */

/* playing a file into a room: decoded by ffmpeg, encoded here, heard locally too */
int music_start(const char *path);               /* -1 on failure, see voice_error() */
void music_stop(void);
int music_running(void);
int music_take_finished(void);                   /* 1, once, after a track played to its end */

/* a short sound: 16 kHz mono samples */
void sound_play(const int16_t *pcm, size_t samples);

/* Decode the start of an audio file to 16 kHz mono (ffmpeg when installed,
 * otherwise plain WAV files only). Returns the number of samples, 0 on
 * failure. */
size_t audio_load(const char *path, int16_t *out, size_t max_samples);
#endif
