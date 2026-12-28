/*
 * Kodiak client: everything that makes sound.
 *
 * Output is one 48 kHz stereo stream. Voices (16 kHz mono Opus, 20 ms
 * frames), room music (48 kHz stereo Opus) and the server's short sounds
 * are decoded and mixed into a ring buffer that a playback thread drains.
 * The sound card is opened when there is something to play and closed two
 * seconds after the last of it, so Kodiak never sits on the device.
 *
 * The microphone is read on its own thread, only while "Talk" is on, and
 * quiet stretches are not sent.
 *
 * Music is decoded by an ffmpeg child process (so this program never
 * parses a media file itself), encoded here and handed to the UI in step
 * with the clock; the person playing hears it through the same mixer.
 *
 * Devices: ALSA "default", or $KODIAK_AUDIO_IN / $KODIAK_AUDIO_OUT.
 */
#define _GNU_SOURCE
#include "voice.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>

/* ------------------------------------------------------------ reading audio files (no sound card needed) */

static int have_ffmpeg(void)
{
    const char *path = getenv("PATH"), *p = path ? path : "/usr/local/bin:/usr/bin:/bin";
    char try[1100];
    while (*p) {
        size_t n = strcspn(p, ":");
        snprintf(try, sizeof try, "%.*s/ffmpeg", (int)n, p);
        if (access(try, X_OK) == 0)
            return 1;
        p += n + (p[n] == ':');
    }
    return 0;
}

/* Start ffmpeg turning `path` into raw 16-bit samples on a pipe. The file
 * is named with an explicit "file:" prefix so its name can never be read
 * as an option, and ffmpeg is confined to local files: a playlist or
 * stream description cannot make it fetch anything else. */
static pid_t ffmpeg_open(const char *path, int rate, int channels, int *fd)
{
    int p[2];
    char src[4200], r[16], c[8];
    if (pipe(p))
        return -1;
    snprintf(src, sizeof src, "file:%s", path);
    snprintf(r, sizeof r, "%d", rate);
    snprintf(c, sizeof c, "%d", channels);
    pid_t pid = fork();
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        dup2(p[1], 1);
        if (nul >= 0) {
            dup2(nul, 0);
            dup2(nul, 2);
        }
        close(p[0]);
        close(p[1]);
        for (int i = 3; i < 1024; i++)      /* the decoder gets the file and a pipe, not our connections */
            close(i);
        execlp("ffmpeg", "ffmpeg", "-nostdin", "-v", "quiet", "-protocol_whitelist", "file,pipe",
               "-i", src, "-vn", "-f", "s16le", "-ac", c, "-ar", r, "pipe:1", (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return -1;
    }
    *fd = p[0];
    return pid;
}

static size_t read_full(int fd, void *buf, size_t want)
{
    size_t got = 0;
    while (got < want) {
        ssize_t n = read(fd, (char *)buf + got, want - got);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    return got;
}

/* A plain PCM WAV file, for machines without ffmpeg. */
static size_t wav_load(const char *path, int16_t *out, size_t max)
{
    uint8_t h[12], ck[8];
    unsigned rate = 0, chans = 0, bits = 0, fmt = 0;
    size_t n = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return 0;
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        fclose(f);
        return 0;
    }
    while (fread(ck, 1, 8, f) == 8) {
        uint32_t len = ck[4] | ck[5] << 8 | ck[6] << 16 | (uint32_t)ck[7] << 24;
        if (!memcmp(ck, "fmt ", 4) && len >= 16 && len <= 64) {
            uint8_t b[64];
            if (fread(b, 1, len, f) != len)
                break;
            fmt = b[0] | b[1] << 8;
            chans = b[2] | b[3] << 8;
            rate = b[4] | b[5] << 8 | b[6] << 16 | (unsigned)b[7] << 24;
            bits = b[14] | b[15] << 8;
        } else if (!memcmp(ck, "data", 4)) {
            if (fmt != 1 || !chans || chans > 2 || !(bits == 8 || bits == 16) || rate < 4000 || rate > 192000)
                break;
            /* nearest-sample conversion to 16 kHz mono: plenty for a beep */
            size_t frame = chans * bits / 8, frames = len / frame;
            uint8_t *raw = malloc(frame * 65536);
            double step = (double)rate / 16000.0, pos = 0;
            size_t have = 0, base = 0;
            while (n < max && raw) {
                size_t want = (size_t)pos;
                while (want >= base + have && base + have < frames) {
                    base += have;
                    size_t take = frames - base < 65536 ? frames - base : 65536;
                    have = fread(raw, frame, take, f);
                    if (!have)
                        break;
                }
                if (want < base || want >= base + have)
                    break;
                const uint8_t *s = raw + (want - base) * frame;
                long v = 0;
                for (unsigned c = 0; c < chans; c++)
                    v += bits == 8 ? ((int)s[c] - 128) * 256 : (int16_t)(s[c * 2] | s[c * 2 + 1] << 8);
                out[n++] = (int16_t)(v / (long)chans);
                pos += step;
            }
            free(raw);
            break;
        } else if (fseek(f, (long)(len + (len & 1)), SEEK_CUR))
            break;
    }
    fclose(f);
    return n;
}

size_t audio_load(const char *path, int16_t *out, size_t max_samples)
{
    struct stat sb;
    if (stat(path, &sb) || !S_ISREG(sb.st_mode))
        return 0;
    if (have_ffmpeg()) {
        int fd = -1;
        pid_t pid = ffmpeg_open(path, 16000, 1, &fd);
        if (pid > 0) {
            size_t got = read_full(fd, out, max_samples * 2) / 2;
            close(fd);
            kill(pid, SIGKILL);             /* we have what we wanted; the rest of the file does not matter */
            waitpid(pid, NULL, 0);
            if (got)
                return got;
        }
    }
    return wav_load(path, out, max_samples);
}

#ifndef HAVE_VOICE

static const char *none = "This copy of Kodiak was built without sound (it needs the Opus and ALSA libraries).";
int voice_available(void) { return 0; }
void voice_init(int notify_fd) { (void)notify_fd; }
const char *voice_error(void) { return none; }
int voice_talk(int on) { (void)on; return -1; }
int voice_talking(void) { return 0; }
int voice_can_clean(void) { return 0; }
void voice_clean(int noise, int echo) { (void)noise; (void)echo; }
int voice_next_frame(uint8_t *out, int max, int *kind) { (void)out; (void)max; (void)kind; return 0; }
void voice_play(uint32_t user, const uint8_t *data, int len, int seq) { (void)user; (void)data; (void)len; (void)seq; }
void music_play(uint32_t user, const uint8_t *data, int len) { (void)user; (void)data; (void)len; }
void music_set_muted(int muted) { (void)muted; }
void audio_set_volume(int which, int percent) { (void)which; (void)percent; }
int music_start(const char *path) { (void)path; return -1; }
void music_stop(void) {}
int music_running(void) { return 0; }
int music_take_finished(void) { return 0; }
void sound_play(const int16_t *pcm, size_t samples) { (void)pcm; (void)samples; }

#else

#include <alsa/asoundlib.h>
#include <opus/opus.h>
#include <pthread.h>
#include <time.h>
#ifdef HAVE_SPEEXDSP
#include <speex/speex_echo.h>
#include <speex/speex_preprocess.h>
#endif

#define OUT_RATE 48000
#define OUT_FRAME 960                    /* 20 ms at the output rate */
#define MIC_RATE 16000
#define MIC_FRAME 320                    /* 20 ms at the microphone rate */
#define RING (OUT_RATE * 6)              /* six seconds of mix buffer, in stereo frames */
#define VOICE_LEAD (OUT_FRAME * 3)       /* 60 ms cushion against network jitter */
#define MUSIC_LEAD (OUT_FRAME * 15)      /* music can afford 300 ms, and sounds better for it */
#define SPEAKERS 24
#define QUEUE 96

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int notify = -1;
static char err[240];

/* ---- sending */
static volatile int talking;
static pthread_t cap_thread;
static struct { int kind, len; uint8_t data[1300]; } queue[QUEUE];
static int q_head, q_count;

/* ---- receiving and mixing (all under `lock`) */
static int32_t ring[RING * 2];
static uint64_t play_pos;                /* stereo frames played so far */
static uint64_t end_pos;                 /* the furthest anything has been mixed */
static struct { uint64_t key; OpusDecoder *dec; int channels, seq; uint64_t write_pos; } speaker[SPEAKERS];
static int playing, music_muted;

/* ---- playing a file */
static volatile int music_on, music_quit, music_done;
static int music_started;                /* the thread exists and has not been joined yet */
static pthread_t music_thread;
static char music_path[4096];

int voice_available(void) { return 1; }
void voice_init(int notify_fd) { notify = notify_fd; }
int voice_talking(void) { return talking; }
const char *voice_error(void) { return err; }
void music_set_muted(int muted) { music_muted = muted; }
static int volume[3] = { 100, 100, 100 };
void audio_set_volume(int which, int percent)
{
    if (which >= 0 && which < 3)
        volume[which] = percent < 0 ? 0 : percent > 200 ? 200 : percent;
}
int music_running(void) { return music_on; }

static void poke(char c)
{
    if (notify >= 0 && write(notify, &c, 1) < 0) { /* the UI will catch up on the next frame */ }
}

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
    double ahead = start + (double)frames * 0.02 - mono();
    if (ahead > 0.1)
        usleep((useconds_t)((ahead - 0.1) * 1e6));
}

static snd_pcm_t *open_pcm(const char *env, snd_pcm_stream_t dir, unsigned channels, unsigned rate)
{
    const char *dev = getenv(env);
    snd_pcm_t *h = NULL;
    if (!dev || !*dev)
        dev = "default";
    int rc = snd_pcm_open(&h, dev, dir, 0);
    if (rc >= 0)
        rc = snd_pcm_set_params(h, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, channels, rate, 1, 80000);
    if (rc < 0) {
        snprintf(err, sizeof err, "Could not open the %s (%s): %s",
                 dir == SND_PCM_STREAM_CAPTURE ? "microphone" : "speakers", dev, snd_strerror(rc));
        if (h)
            snd_pcm_close(h);
        return NULL;
    }
    return h;
}

static void enqueue(int kind, const uint8_t *data, int len)
{
    pthread_mutex_lock(&lock);
    if (q_count < QUEUE && len > 0 && len <= (int)sizeof queue[0].data) {
        int at = (q_head + q_count) % QUEUE;
        queue[at].kind = kind;
        queue[at].len = len;
        memcpy(queue[at].data, data, (size_t)len);
        q_count++;
    }
    pthread_mutex_unlock(&lock);
    poke('v');
}

int voice_next_frame(uint8_t *out, int max, int *kind)
{
    int len = 0;
    pthread_mutex_lock(&lock);
    if (q_count) {
        len = queue[q_head].len <= max ? queue[q_head].len : 0;
        memcpy(out, queue[q_head].data, (size_t)len);
        if (kind)
            *kind = queue[q_head].kind;
        q_head = (q_head + 1) % QUEUE;
        q_count--;
    }
    pthread_mutex_unlock(&lock);
    return len;
}

/* ------------------------------------------------------------ cleaning up the microphone */

static int clean_noise = 1, clean_echo = 1;
void voice_clean(int noise, int echo) { clean_noise = noise; clean_echo = echo; }

#ifdef HAVE_SPEEXDSP
int voice_can_clean(void) { return 1; }

/* What went to the speakers, at the microphone's rate, for the echo
 * canceller to look for in what the microphone picks up (under `lock`). */
#define REF (MIC_RATE * 2)
static int16_t ref[REF];
static uint64_t ref_w, ref_r;

static void ref_played(const int16_t *stereo)
{
    for (int i = 0; i < MIC_FRAME; i++) {
        int v = 0;
        for (int k = 0; k < 6; k++)              /* three stereo frames become one sample */
            v += stereo[i * 6 + k];
        ref[ref_w++ % REF] = (int16_t)(v / 6);
    }
}

/* The next frame of it. The speakers' buffer fills in a burst when
 * playback starts, which leaves the reader behind by about as long as the
 * sound takes to come out; the canceller's memory covers the rest. */
static void ref_take(int16_t *out)
{
    pthread_mutex_lock(&lock);
    if (ref_w - ref_r > MIC_FRAME * 8)
        ref_r = ref_w - MIC_FRAME * 4;           /* playback restarted, or we fell behind */
    if (ref_w - ref_r >= MIC_FRAME)
        for (int i = 0; i < MIC_FRAME; i++)
            out[i] = ref[ref_r++ % REF];
    else
        memset(out, 0, sizeof(int16_t) * MIC_FRAME);
    pthread_mutex_unlock(&lock);
}

typedef struct { SpeexEchoState *echo; SpeexPreprocessState *pre; } Cleaner;

static void cleaner_open(Cleaner *c)
{
    int rate = MIC_RATE, on = 1, off = 0, db = -25;
    memset(c, 0, sizeof *c);
    if (clean_echo && (c->echo = speex_echo_state_init(MIC_FRAME, MIC_RATE / 4)))    /* a quarter second of room */
        speex_echo_ctl(c->echo, SPEEX_ECHO_SET_SAMPLING_RATE, &rate);
    if ((clean_noise || c->echo) && (c->pre = speex_preprocess_state_init(MIC_FRAME, MIC_RATE))) {
        speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_DENOISE, clean_noise ? &on : &off);
        speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &db);
        if (c->echo)
            speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_ECHO_STATE, c->echo);
    }
}

static void cleaner_run(Cleaner *c, int16_t *pcm)
{
    if (c->echo) {
        int16_t far[MIC_FRAME], out[MIC_FRAME];
        ref_take(far);
        speex_echo_cancellation(c->echo, pcm, far, out);
        memcpy(pcm, out, sizeof out);
    }
    if (c->pre)
        speex_preprocess_run(c->pre, pcm);
}

static void cleaner_close(Cleaner *c)
{
    if (c->pre)
        speex_preprocess_state_destroy(c->pre);
    if (c->echo)
        speex_echo_state_destroy(c->echo);
}
#else
int voice_can_clean(void) { return 0; }
typedef struct { int unused; } Cleaner;
static void cleaner_open(Cleaner *c) { (void)c; (void)clean_noise; (void)clean_echo; }
static void cleaner_run(Cleaner *c, int16_t *pcm) { (void)c; (void)pcm; }
static void cleaner_close(Cleaner *c) { (void)c; }
static void ref_played(const int16_t *stereo) { (void)stereo; }
#endif

/* ------------------------------------------------------------ microphone */

static void *capture(void *arg)
{
    snd_pcm_t *h = arg;
    int oerr = 0, quiet = 100;
    OpusEncoder *enc = opus_encoder_create(MIC_RATE, 1, OPUS_APPLICATION_VOIP, &oerr);
    int16_t pcm[MIC_FRAME];
    double start = mono();
    uint64_t frames = 0;
    Cleaner clean;
    cleaner_open(&clean);
    if (enc) {
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(20000));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
    }
    while (talking && enc) {
        snd_pcm_sframes_t n = snd_pcm_readi(h, pcm, MIC_FRAME);
        if (n < 0) {
            if (snd_pcm_recover(h, (int)n, 1) < 0)
                break;
            continue;
        }
        if (n < MIC_FRAME)
            memset(pcm + n, 0, sizeof(int16_t) * (size_t)(MIC_FRAME - n));
        pace(start, ++frames);
        cleaner_run(&clean, pcm);
        /* a simple gate: nothing is sent during silence, with a short tail so words are not clipped */
        int peak = 0;
        for (int i = 0; i < MIC_FRAME; i++) {
            int v = pcm[i] < 0 ? -pcm[i] : pcm[i];
            if (v > peak)
                peak = v;
        }
        quiet = peak > 500 ? 0 : quiet + 1;
        if (quiet > 20)
            continue;
        uint8_t out[400];
        int len = opus_encode(enc, pcm, MIC_FRAME, out, sizeof out);
        if (len > 2)
            enqueue(AUDIO_VOICE, out, len);
    }
    cleaner_close(&clean);
    if (enc)
        opus_encoder_destroy(enc);
    snd_pcm_close(h);
    return NULL;
}

int voice_talk(int on)
{
    if (on && !talking) {
        snd_pcm_t *h = open_pcm("KODIAK_AUDIO_IN", SND_PCM_STREAM_CAPTURE, 1, MIC_RATE);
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
    }
    return 0;
}

/* ------------------------------------------------------------ mixing and playback */

static void *playback(void *arg)
{
    snd_pcm_t *h = arg;
    int16_t pcm[OUT_FRAME * 2];
    double start = mono();
    uint64_t frames = 0;
    for (;;) {
        pace(start, frames++);
        pthread_mutex_lock(&lock);
        if (play_pos > end_pos + OUT_RATE * 2) {
            playing = 0;                          /* two seconds of nothing: let go of the sound card */
            pthread_mutex_unlock(&lock);
            break;
        }
        for (int i = 0; i < OUT_FRAME * 2; i++) {
            int32_t *s = &ring[((play_pos % RING) * 2 + (uint64_t)i) % (RING * 2)];
            pcm[i] = *s > 32767 ? 32767 : *s < -32768 ? -32768 : (int16_t)*s;
            *s = 0;
        }
        play_pos += OUT_FRAME;
        ref_played(pcm);
        pthread_mutex_unlock(&lock);
        snd_pcm_sframes_t n = snd_pcm_writei(h, pcm, OUT_FRAME);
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

/* Call with the lock held, after mixing something. Returns 1 if the
 * caller should start the playback thread (once the lock is released). */
static int mixed_until(uint64_t pos)
{
    if (pos > end_pos)
        end_pos = pos;
    if (playing)
        return 0;
    playing = 1;
    return 1;
}

static void start_playback(void)
{
    pthread_t t;
    pthread_attr_t at;
    snd_pcm_t *h = open_pcm("KODIAK_AUDIO_OUT", SND_PCM_STREAM_PLAYBACK, 2, OUT_RATE);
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

/* Mix interleaved samples (`channels` 1 or 2, at the output rate) for one
 * stream. Each stream keeps its own place in the ring, a little ahead of
 * the playhead; if it has fallen behind or run too far ahead it starts
 * again at `lead`. Call with the lock held. */
static int mix(uint64_t *w, const int16_t *pcm, int frames, int channels, uint64_t lead, int gain_pct)
{
    if (*w < play_pos + OUT_FRAME || *w > play_pos + lead + OUT_RATE)
        *w = play_pos + lead;
    for (int i = 0; i < frames; i++) {
        uint64_t at = ((*w + (uint64_t)i) % RING) * 2;
        int l = pcm[i * channels], r = pcm[i * channels + (channels - 1)];
        ring[at] += l * gain_pct / 100;
        ring[at + 1] += r * gain_pct / 100;
    }
    *w += (uint64_t)frames;
    return mixed_until(*w);
}

/* seq is a frame counter for frames that can get lost or overtake each
 * other, or -1. Late ones are left out; for a short gap the decoder makes
 * up what is missing, partly from the spare copy in the frame after it. */
static void heard(uint64_t key, int channels, uint64_t lead, int gain, const uint8_t *data, int len, int seq)
{
    static int16_t pcm[5760 * 2];
    int slot = -1, spare = -1, oerr = 0, start = 0;
    if (len <= 0 || len > 1500)
        return;
    pthread_mutex_lock(&lock);
    for (int i = 0; i < SPEAKERS; i++) {
        if (speaker[i].dec && speaker[i].key == key)
            slot = i;
        else if (spare < 0 && (!speaker[i].dec || speaker[i].write_pos + OUT_RATE * 5 < play_pos))
            spare = i;                            /* empty, or silent for five seconds */
    }
    if (slot < 0 && spare >= 0) {
        slot = spare;
        if (speaker[slot].dec)
            opus_decoder_destroy(speaker[slot].dec);
        speaker[slot].dec = opus_decoder_create(OUT_RATE, channels, &oerr);
        speaker[slot].channels = channels;
        speaker[slot].key = key;
        speaker[slot].write_pos = 0;
        speaker[slot].seq = -1;
    }
    if (slot >= 0 && speaker[slot].dec) {
        int gap = seq >= 0 && speaker[slot].seq >= 0 ? (int16_t)(seq - speaker[slot].seq) : 1;
        if (gap <= 0 && gap > -100) {
            pthread_mutex_unlock(&lock);
            return;
        }
        speaker[slot].seq = seq;
        /* (after a pause the stream is behind the playhead and starts afresh: nothing to fill) */
        if (gap > 1 && gap <= 5 && speaker[slot].write_pos > play_pos)
            for (int i = 1; i < gap; i++) {
                int last = i == gap - 1;
                int n = opus_decode(speaker[slot].dec, last ? data : NULL, last ? len : 0, pcm, OUT_FRAME, last);
                if (n > 0)
                    start |= mix(&speaker[slot].write_pos, pcm, n, speaker[slot].channels, lead, gain);
            }
        int n = opus_decode(speaker[slot].dec, data, len, pcm, 5760, 0);
        if (n > 0)
            start |= mix(&speaker[slot].write_pos, pcm, n, speaker[slot].channels, lead, gain);
    }
    pthread_mutex_unlock(&lock);
    if (start)
        start_playback();
}

void voice_play(uint32_t user, const uint8_t *data, int len, int seq)
{
    heard(user, 1, VOICE_LEAD, volume[0], data, len, seq);
}

void music_play(uint32_t user, const uint8_t *data, int len)
{
    if (!music_muted)
        heard((uint64_t)user | 1ull << 40, 2, MUSIC_LEAD, 60 * volume[1] / 100, data, len, -1);
}

void sound_play(const int16_t *in, size_t samples)
{
    static uint64_t w;
    int start = 0;
    int16_t out[OUT_FRAME];
    if (!samples || samples > MIC_RATE * 4)
        return;
    pthread_mutex_lock(&lock);
    w = 0;                                        /* each sound starts now, over whatever else is playing */
    for (size_t done = 0; done < samples;) {
        int n = 0;
        while (n < OUT_FRAME && done < samples) { /* 16 kHz to 48 kHz: each sample three times, gliding to the next */
            int a = in[done], b = done + 1 < samples ? in[done + 1] : a;
            out[n++] = (int16_t)a;
            out[n++] = (int16_t)((2 * a + b) / 3);
            out[n++] = (int16_t)((a + 2 * b) / 3);
            done++;
        }
        start |= mix(&w, out, n, 1, VOICE_LEAD, 80 * volume[2] / 100);
    }
    pthread_mutex_unlock(&lock);
    if (start)
        start_playback();
}

/* ------------------------------------------------------------ playing a file into a room */

static void *music_run(void *arg)
{
    (void)arg;
    int fd = -1, oerr = 0, ended = 0;
    static uint64_t w;
    int16_t pcm[OUT_FRAME * 2];
    uint8_t out[1300];
    pid_t pid = ffmpeg_open(music_path, OUT_RATE, 2, &fd);
    OpusEncoder *enc = opus_encoder_create(OUT_RATE, 2, OPUS_APPLICATION_AUDIO, &oerr);
    double start = mono();
    uint64_t frames = 0;
    if (enc)
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(96000));
    w = 0;
    while (pid > 0 && enc && !music_quit) {
        size_t got = read_full(fd, pcm, sizeof pcm);
        if (got < sizeof pcm) {
            if (!got) {
                ended = 1;
                break;
            }
            memset((char *)pcm + got, 0, sizeof pcm - got);     /* pad the last frame with silence */
        }
        int len = opus_encode(enc, pcm, OUT_FRAME, out, sizeof out);
        if (len > 0)
            enqueue(AUDIO_MUSIC, out, len);
        /* the person playing hears it through the same mixer as everyone else */
        pthread_mutex_lock(&lock);
        int begin = music_muted ? 0 : mix(&w, pcm, OUT_FRAME, 2, MUSIC_LEAD, 60 * volume[1] / 100);
        pthread_mutex_unlock(&lock);
        if (begin)
            start_playback();
        /* exactly one frame every 20 ms: this is what keeps the room in step */
        double due = start + (double)(++frames) * 0.02, now = mono();
        if (due > now)
            usleep((useconds_t)((due - now) * 1e6));
        else if (now - due > 1.0) {                             /* fell badly behind (machine was asleep?): start the clock again */
            start = now;
            frames = 0;
        }
    }
    if (fd >= 0)
        close(fd);
    if (pid > 0) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    if (enc)
        opus_encoder_destroy(enc);
    music_done = ended && !music_quit && frames > 0;
    if (ended && !frames)
        music_done = 2;                                         /* nothing came out: not something ffmpeg could play */
    music_on = 0;
    poke('m');
    return NULL;
}

int music_start(const char *path)
{
    struct stat sb;
    music_stop();
    if (!have_ffmpeg()) {
        snprintf(err, sizeof err, "Playing music needs the program ffmpeg, which was not found. Install it and try again.");
        return -1;
    }
    if (stat(path, &sb) || !S_ISREG(sb.st_mode) || strlen(path) >= sizeof music_path) {
        snprintf(err, sizeof err, "That file could not be opened.");
        return -1;
    }
    snprintf(music_path, sizeof music_path, "%s", path);
    music_quit = music_done = 0;
    music_on = 1;
    music_started = 1;
    if (pthread_create(&music_thread, NULL, music_run, NULL)) {
        music_on = music_started = 0;
        snprintf(err, sizeof err, "Could not start playing.");
        return -1;
    }
    return 0;
}

void music_stop(void)
{
    if (music_started) {
        music_quit = 1;
        pthread_join(music_thread, NULL);
    }
    music_started = 0;
    music_on = 0;
    music_done = 0;
    /* frames already queued for sending belong to the track that was stopped */
    pthread_mutex_lock(&lock);
    int keep = 0;
    for (int i = 0; i < q_count; i++) {
        int at = (q_head + i) % QUEUE;
        if (queue[at].kind != AUDIO_MUSIC)
            queue[(q_head + keep++) % QUEUE] = queue[at];
    }
    q_count = keep;
    pthread_mutex_unlock(&lock);
}

int music_take_finished(void)
{
    int d = music_done;
    if (d && music_started) {
        pthread_join(music_thread, NULL);       /* it has ended; collect it */
        music_started = 0;
    }
    music_done = 0;
    return d;
}

#endif
