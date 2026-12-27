/*
 * Kodiak client: room voice chat.
 *
 * 16 kHz mono, 20 ms Opus frames. The microphone is read on its own
 * thread and only while "Talk" is on; quiet stretches are not sent.
 * Incoming frames are decoded per speaker and mixed into one short ring
 * buffer that a playback thread drains. The sound device is opened when
 * the first frame arrives and closed again after two seconds of silence,
 * so Kodiak never sits on the sound card.
 *
 * Devices: ALSA "default", or $KODIAK_AUDIO_IN / $KODIAK_AUDIO_OUT.
 */
#include "voice.h"

#ifndef HAVE_VOICE

int voice_available(void) { return 0; }
void voice_init(int notify_fd) { (void)notify_fd; }
int voice_talk(int on) { (void)on; return -1; }
int voice_talking(void) { return 0; }
const char *voice_error(void) { return "This copy of Kodiak was built without voice support (it needs the Opus and ALSA libraries)."; }
int voice_next_frame(uint8_t *out, int max) { (void)out; (void)max; return 0; }
void voice_play(uint32_t user, const uint8_t *data, int len) { (void)user; (void)data; (void)len; }

#else

#include <alsa/asoundlib.h>
#include <opus/opus.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RATE 16000
#define FRAME 320                 /* 20 ms */
#define RING (RATE * 2)           /* two seconds of mix buffer */
#define LEAD (FRAME * 3)          /* 60 ms cushion against network jitter */
#define SPEAKERS 16
#define QUEUE 64

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int notify = -1;
static char err[200];

/* ---- sending */
static volatile int talking;
static pthread_t cap_thread;
static struct { int len; uint8_t data[400]; } queue[QUEUE];
static int q_head, q_count;

/* ---- receiving */
static int32_t ring[RING];
static uint64_t play_pos;                         /* samples played so far */
static struct { uint32_t user; OpusDecoder *dec; uint64_t write_pos; } speaker[SPEAKERS];
static int playing;
static time_t last_heard;

int voice_available(void) { return 1; }
void voice_init(int notify_fd) { notify = notify_fd; }
int voice_talking(void) { return talking; }
const char *voice_error(void) { return err; }

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* A real sound card paces reads and writes by itself. A device that does
 * not (a file, a null sink) would let these loops spin, so they are also
 * held to the clock: never more than 100 ms ahead of real time. */
static void pace(double start, uint64_t frames)
{
    double ahead = start + (double)frames * FRAME / RATE - mono();
    if (ahead > 0.1)
        usleep((useconds_t)((ahead - 0.1) * 1e6));
}

static snd_pcm_t *open_pcm(const char *env, snd_pcm_stream_t dir)
{
    const char *dev = getenv(env);
    snd_pcm_t *h = NULL;
    if (!dev || !*dev)
        dev = "default";
    int rc = snd_pcm_open(&h, dev, dir, 0);
    if (rc >= 0)
        rc = snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1, RATE, 1, 80000);
    if (rc < 0) {
        snprintf(err, sizeof err, "Could not open the %s (%s): %s",
                 dir == SND_PCM_STREAM_CAPTURE ? "microphone" : "speakers", dev, snd_strerror(rc));
        if (h)
            snd_pcm_close(h);
        return NULL;
    }
    return h;
}

static void *capture(void *arg)
{
    snd_pcm_t *h = arg;
    int oerr = 0, quiet = 100;
    OpusEncoder *enc = opus_encoder_create(RATE, 1, OPUS_APPLICATION_VOIP, &oerr);
    int16_t pcm[FRAME];
    double start = mono();
    uint64_t frames = 0;
    if (enc) {
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(20000));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(5));
    }
    while (talking && enc) {
        snd_pcm_sframes_t n = snd_pcm_readi(h, pcm, FRAME);
        if (n < 0) {
            if (snd_pcm_recover(h, (int)n, 1) < 0)
                break;
            continue;
        }
        if (n < FRAME)
            memset(pcm + n, 0, sizeof(int16_t) * (size_t)(FRAME - n));
        pace(start, ++frames);
        /* a simple gate: nothing is sent during silence, with a short tail so words are not clipped */
        int peak = 0;
        for (int i = 0; i < FRAME; i++) {
            int v = pcm[i] < 0 ? -pcm[i] : pcm[i];
            if (v > peak)
                peak = v;
        }
        quiet = peak > 500 ? 0 : quiet + 1;
        if (quiet > 20)
            continue;
        uint8_t out[400];
        int len = opus_encode(enc, pcm, FRAME, out, sizeof out);
        if (len <= 2)
            continue;
        pthread_mutex_lock(&lock);
        if (q_count < QUEUE) {
            int at = (q_head + q_count) % QUEUE;
            queue[at].len = len;
            memcpy(queue[at].data, out, (size_t)len);
            q_count++;
        }
        pthread_mutex_unlock(&lock);
        if (notify >= 0 && write(notify, "v", 1) < 0) { /* the UI will catch up on the next frame */ }
    }
    if (enc)
        opus_encoder_destroy(enc);
    snd_pcm_close(h);
    return NULL;
}

int voice_talk(int on)
{
    if (on && !talking) {
        snd_pcm_t *h = open_pcm("KODIAK_AUDIO_IN", SND_PCM_STREAM_CAPTURE);
        if (!h)
            return -1;
        talking = 1;
        if (pthread_create(&cap_thread, NULL, capture, h)) {
            talking = 0;
            snd_pcm_close(h);
            snprintf(err, sizeof err, "Could not start listening to the microphone.");
            return -1;
        }
    } else if (!on && talking) {
        talking = 0;
        pthread_join(cap_thread, NULL);
        pthread_mutex_lock(&lock);
        q_count = 0;
        pthread_mutex_unlock(&lock);
    }
    return 0;
}

int voice_next_frame(uint8_t *out, int max)
{
    int len = 0;
    pthread_mutex_lock(&lock);
    if (q_count) {
        len = queue[q_head].len <= max ? queue[q_head].len : 0;
        memcpy(out, queue[q_head].data, (size_t)len);
        q_head = (q_head + 1) % QUEUE;
        q_count--;
    }
    pthread_mutex_unlock(&lock);
    return len;
}

static void *playback(void *arg)
{
    snd_pcm_t *h = arg;
    int16_t pcm[FRAME];
    double start = mono();
    uint64_t frames = 0;
    for (;;) {
        pace(start, frames++);
        pthread_mutex_lock(&lock);
        if (time(NULL) - last_heard > 2) {
            playing = 0;                          /* let go of the sound card until someone speaks again */
            pthread_mutex_unlock(&lock);
            break;
        }
        for (int i = 0; i < FRAME; i++) {
            int32_t *s = &ring[(play_pos + (uint64_t)i) % RING];
            pcm[i] = *s > 32767 ? 32767 : *s < -32768 ? -32768 : (int16_t)*s;
            *s = 0;
        }
        play_pos += FRAME;
        pthread_mutex_unlock(&lock);
        snd_pcm_sframes_t n = snd_pcm_writei(h, pcm, FRAME);
        if (n < 0 && snd_pcm_recover(h, (int)n, 1) < 0) {
            pthread_mutex_lock(&lock);
            playing = 0;
            pthread_mutex_unlock(&lock);
            break;
        }
    }
    snd_pcm_drain(h);
    snd_pcm_close(h);
    return NULL;
}

void voice_play(uint32_t user, const uint8_t *data, int len)
{
    int16_t pcm[FRAME * 6];
    int slot = -1, spare = -1, oerr = 0;
    if (len <= 0 || len > 1500)
        return;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < SPEAKERS; i++) {
        if (speaker[i].dec && speaker[i].user == user)
            slot = i;
        else if (spare < 0 && (!speaker[i].dec || speaker[i].write_pos + RATE * 5 < play_pos))
            spare = i;                            /* empty, or silent for five seconds */
    }
    if (slot < 0 && spare >= 0) {
        slot = spare;
        if (speaker[slot].dec)
            opus_decoder_destroy(speaker[slot].dec);
        speaker[slot].dec = opus_decoder_create(RATE, 1, &oerr);
        speaker[slot].user = user;
        speaker[slot].write_pos = 0;
    }
    if (slot < 0 || !speaker[slot].dec) {
        pthread_mutex_unlock(&lock);
        return;
    }
    int n = opus_decode(speaker[slot].dec, data, len, pcm, FRAME * 6, 0);
    if (n > 0) {
        uint64_t *w = &speaker[slot].write_pos;
        if (*w < play_pos + FRAME || *w > play_pos + RATE)
            *w = play_pos + LEAD;                 /* (re)start this speaker a little ahead of the playhead */
        for (int i = 0; i < n; i++)
            ring[(*w + (uint64_t)i) % RING] += pcm[i];
        *w += (uint64_t)n;
        last_heard = time(NULL);
    }
    int start = n > 0 && !playing;
    if (start)
        playing = 1;
    pthread_mutex_unlock(&lock);
    if (start) {
        pthread_t t;
        pthread_attr_t at;
        snd_pcm_t *h = open_pcm("KODIAK_AUDIO_OUT", SND_PCM_STREAM_PLAYBACK);
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (!h || pthread_create(&t, &at, playback, h)) {
            if (h)
                snd_pcm_close(h);
            pthread_mutex_lock(&lock);
            playing = 0;
            pthread_mutex_unlock(&lock);
        }
        pthread_attr_destroy(&at);
    }
}

#endif
