/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Audio data manager: paces the realtime (NOIRQ) streams of the primary HAL.
 *
 * These PCMs raise no period interrupts and have a ring buffer of hundreds of
 * milliseconds, so pcm_mmap_write() and pcm_mmap_read() do not block at the
 * right time on their own. The HAL brackets every transfer with
 * adm_request_focus_v2() and adm_abandon_focus():
 *
 *  - playback sleeps after the write, keeping only a small headroom queued
 *  - capture sleeps before the read, until the requested data is there
 *
 * Both follow the monotonic clock and are corrected from the hardware pointer.
 * Streams that are not realtime are paced by ALSA and are left alone.
 */

#define LOG_TAG "audio_hw_adm"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

#include <cutils/properties.h>
#include <log/log.h>
#include <sound/asound.h>
#include <system/audio.h>
#include <tinyalsa/asoundlib.h>

#define ADM_EXPORT __attribute__((visibility("default")))

#define NSEC_PER_SEC 1000000000LL
#define NSEC_PER_MSEC 1000000LL
#define NSEC_PER_USEC 1000LL

/* The hardware pointer advances in steps of up to a millisecond */
#define POINTER_SLACK_NS (2 * NSEC_PER_MSEC)
/* Playback may not run ahead of the hardware by more than this */
#define UNDERRUN_SLACK_NS (500 * NSEC_PER_USEC)

#define DEFAULT_HEADROOM_MS 1
#define MAX_HEADROOM_MS 3

/* The DSP needs a moment before its pointer starts to move */
#define START_POLL_NS (100 * NSEC_PER_USEC)
#define PLAYBACK_START_PERIODS 4
#define PLAYBACK_START_POLLS 100
#define CAPTURE_START_NS (2 * NSEC_PER_MSEC)
#define CAPTURE_START_POLLS 1000

#define DEFAULT_BURST_NS (4 * NSEC_PER_MSEC)
#define MAX_PHASE_SHIFT_NS (2 * NSEC_PER_MSEC)

struct adm_stream {
    audio_io_handle_t handle;
    struct pcm *pcm; /* only set for realtime streams */
    unsigned int rate;
    unsigned int period_size;
    int64_t boundary; /* the PCM pointers wrap here */
    bool started;
    bool rerouted;
    int64_t burst_ns;
    int64_t due_ns;
};

struct adm {
    pthread_mutex_t lock;
    pthread_cond_t playback_wakeup;
    unsigned int playback_wakeups;
    unsigned int headroom_ms;
    struct adm_stream out;
    struct adm_stream in;
};

static int64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * NSEC_PER_SEC + ts.tv_nsec;
}

static struct timespec to_timespec(int64_t ns)
{
    struct timespec ts = {
        .tv_sec = ns / NSEC_PER_SEC,
        .tv_nsec = ns % NSEC_PER_SEC,
    };

    return ts;
}

static void sleep_until(int64_t due)
{
    struct timespec ts = to_timespec(due);

    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
        ;
}

static int64_t frames_to_ns(const struct adm_stream *stream, int64_t frames)
{
    return frames * NSEC_PER_SEC / stream->rate;
}

/* Same as in the kernel, for 32-bit it is only reached after some hours */
static int64_t get_boundary(int64_t buffer_size)
{
    int64_t boundary = buffer_size;

    while (boundary <= (LONG_MAX - buffer_size) / 2)
        boundary *= 2;
    return boundary;
}

static int sync_ptr(struct pcm *pcm, struct snd_pcm_sync_ptr *sync)
{
    errno = 0;
    if (pcm_ioctl(pcm, SNDRV_PCM_IOCTL_SYNC_PTR, sync) < 0)
        return errno ? -errno : -ENODEV;
    return 0;
}

/* Frames the application is ahead of the hardware, negative when behind */
static int get_lead(const struct adm_stream *stream, int64_t *lead, int64_t *hw_ptr)
{
    struct snd_pcm_sync_ptr sync = {
        .flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL |
                 SNDRV_PCM_SYNC_PTR_AVAIL_MIN,
    };
    int ret = sync_ptr(stream->pcm, &sync);

    if (ret < 0)
        return ret;

    *lead = (int64_t)sync.c.control.appl_ptr - (int64_t)sync.s.status.hw_ptr;
    if (*lead > stream->boundary / 2)
        *lead -= stream->boundary;
    else if (*lead < -stream->boundary / 2)
        *lead += stream->boundary;
    if (hw_ptr)
        *hw_ptr = sync.s.status.hw_ptr;
    return 0;
}

/* Moves the application pointer to the given distance from the hardware one */
static int set_lead(const struct adm_stream *stream, unsigned int lead)
{
    struct snd_pcm_sync_ptr sync = {
        .flags = SNDRV_PCM_SYNC_PTR_HWSYNC | SNDRV_PCM_SYNC_PTR_APPL |
                 SNDRV_PCM_SYNC_PTR_AVAIL_MIN,
    };
    struct timespec ts;
    unsigned int avail;
    int ret = sync_ptr(stream->pcm, &sync);

    if (ret < 0)
        return ret;

    sync.c.control.appl_ptr = ((int64_t)sync.s.status.hw_ptr + lead) % stream->boundary;
    sync.flags = SNDRV_PCM_SYNC_PTR_AVAIL_MIN;
    ret = sync_ptr(stream->pcm, &sync);
    if (ret < 0)
        return ret;

    /* Make tinyalsa reload its copy of the pointers */
    pcm_get_htimestamp(stream->pcm, &avail, &ts);
    return 0;
}

static struct adm_stream *find_stream(struct adm *adm, audio_io_handle_t handle)
{
    if (handle == AUDIO_IO_HANDLE_NONE)
        return NULL;
    if (adm->out.handle == handle)
        return &adm->out;
    if (adm->in.handle == handle)
        return &adm->in;
    return NULL;
}

static void wait_for_playback_start(const struct adm_stream *out)
{
    int64_t lead, hw_ptr;

    for (int i = 0; i < PLAYBACK_START_POLLS; i++) {
        if (get_lead(out, &lead, &hw_ptr) < 0 ||
            hw_ptr >= (int64_t)out->period_size * PLAYBACK_START_PERIODS)
            return;
        sleep_until(now_ns() + START_POLL_NS);
    }
    ALOGW("%s: playback pointer is not moving", __func__);
}

static void wait_for_capture_start(const struct adm_stream *in)
{
    int64_t lead;

    for (int i = 0; i < CAPTURE_START_POLLS; i++) {
        if (get_lead(in, &lead, NULL) < 0 ||
            frames_to_ns(in, -lead) >= CAPTURE_START_NS)
            return;
        sleep_until(now_ns() + START_POLL_NS);
    }
    ALOGW("%s: capture pointer is not moving", __func__);
}

/*
 * Starts the capture timeline between two playback wakeups, so that the two
 * threads do not compete for the CPU at the same moment.
 */
static void align_with_playback(struct adm *adm)
{
    int64_t burst_ns, shift_ns;
    struct timespec timeout;
    unsigned int wakeups;
    int ret = 0;

    pthread_mutex_lock(&adm->lock);
    if (!adm->out.pcm || !adm->out.started) {
        pthread_mutex_unlock(&adm->lock);
        return;
    }
    burst_ns = adm->out.burst_ns > 0 ? adm->out.burst_ns : DEFAULT_BURST_NS;
    timeout = to_timespec(now_ns() + 2 * burst_ns);
    wakeups = adm->playback_wakeups;
    while (wakeups == adm->playback_wakeups && ret == 0)
        ret = pthread_cond_timedwait(&adm->playback_wakeup, &adm->lock, &timeout);
    pthread_mutex_unlock(&adm->lock);

    if (ret != 0)
        return;

    shift_ns = burst_ns / 2;
    if (shift_ns > MAX_PHASE_SHIFT_NS)
        shift_ns = MAX_PHASE_SHIFT_NS;
    sleep_until(now_ns() + shift_ns);
}

static bool take_rerouted(struct adm *adm, struct adm_stream *stream)
{
    bool rerouted;

    pthread_mutex_lock(&adm->lock);
    rerouted = stream->rerouted;
    stream->rerouted = false;
    pthread_mutex_unlock(&adm->lock);
    return rerouted;
}

static int prepare_playback(struct adm *adm, struct adm_stream *out, int64_t ns)
{
    int64_t lead = 0;
    int ret;

    if (take_rerouted(adm, out))
        out->started = false;
    else if (!out->started)
        wait_for_playback_start(out);
    else if (get_lead(out, &lead, NULL) == 0 && lead < 0)
        /* Underrun: writing there would only fill data that is never played */
        out->started = false;

    out->burst_ns = ns;
    if (out->started)
        return 0;

    ret = set_lead(out, adm->headroom_ms * out->rate / 1000);
    if (ret < 0)
        ALOGE("%s: cannot move the playback pointer: %s", __func__, strerror(-ret));
    return ret;
}

static void pace_playback(struct adm *adm, struct adm_stream *out)
{
    int64_t now = now_ns();
    int64_t hw_due, lead;

    if (out->burst_ns <= 0)
        return;

    out->due_ns = (out->started ? out->due_ns : now) + out->burst_ns;

    if (get_lead(out, &lead, NULL) == 0) {
        hw_due = now + frames_to_ns(out, lead) - adm->headroom_ms * NSEC_PER_MSEC;
        if (out->due_ns > hw_due + UNDERRUN_SLACK_NS ||
            out->due_ns < hw_due - POINTER_SLACK_NS)
            out->due_ns = hw_due;
    }

    sleep_until(out->due_ns);

    pthread_mutex_lock(&adm->lock);
    out->started = true;
    adm->playback_wakeups = (adm->playback_wakeups + 1) & INT32_MAX;
    pthread_cond_signal(&adm->playback_wakeup);
    pthread_mutex_unlock(&adm->lock);
}

static int pace_capture(struct adm *adm, struct adm_stream *in, int64_t ns)
{
    bool rerouted = take_rerouted(adm, in);
    int64_t hw_due, lead, now;
    int ret;

    if (!in->started || rerouted) {
        if (!in->started)
            wait_for_capture_start(in);
        align_with_playback(adm);

        /* Drop what piled up, it would stay as latency */
        ret = set_lead(in, 0);
        if (ret < 0) {
            ALOGE("%s: cannot move the capture pointer: %s", __func__, strerror(-ret));
            return ret;
        }
        in->due_ns = now_ns();
        in->started = true;
    }

    if (ns <= 0)
        return 0;

    in->due_ns += ns;
    if (get_lead(in, &lead, NULL) == 0) {
        now = now_ns();
        hw_due = now + ns - frames_to_ns(in, -lead);
        if (in->due_ns > hw_due + POINTER_SLACK_NS ||
            in->due_ns < hw_due - POINTER_SLACK_NS)
            in->due_ns = hw_due;
    }

    sleep_until(in->due_ns);
    return 0;
}

ADM_EXPORT void *adm_init(void)
{
    struct adm *adm = calloc(1, sizeof(*adm));
    pthread_mutexattr_t mutex_attr;
    pthread_condattr_t cond_attr;
    int headroom_ms;

    if (!adm)
        return NULL;

    /* The lock is shared by SCHED_FIFO threads and the binder threads */
    pthread_mutexattr_init(&mutex_attr);
    pthread_mutexattr_setprotocol(&mutex_attr, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&adm->lock, &mutex_attr);
    pthread_mutexattr_destroy(&mutex_attr);

    pthread_condattr_init(&cond_attr);
    pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
    pthread_cond_init(&adm->playback_wakeup, &cond_attr);
    pthread_condattr_destroy(&cond_attr);

    headroom_ms = property_get_int32("vendor.audio.adm.buffering.ms", DEFAULT_HEADROOM_MS);
    if (headroom_ms < 0)
        headroom_ms = 0;
    else if (headroom_ms > MAX_HEADROOM_MS)
        headroom_ms = MAX_HEADROOM_MS;
    adm->headroom_ms = headroom_ms;

    return adm;
}

ADM_EXPORT void adm_deinit(void *data)
{
    struct adm *adm = data;

    if (!adm)
        return;

    pthread_cond_destroy(&adm->playback_wakeup);
    pthread_mutex_destroy(&adm->lock);
    free(adm);
}

static void register_stream(struct adm *adm, struct adm_stream *stream, audio_io_handle_t handle)
{
    pthread_mutex_lock(&adm->lock);
    if (stream->handle != handle)
        *stream = (struct adm_stream){ .handle = handle };
    pthread_mutex_unlock(&adm->lock);
}

ADM_EXPORT void adm_register_output_stream(void *data, audio_io_handle_t handle,
                                           audio_output_flags_t flags)
{
    const uint32_t ull_flags = AUDIO_OUTPUT_FLAG_FAST | AUDIO_OUTPUT_FLAG_RAW;
    struct adm *adm = data;

    if (adm && (flags & ull_flags) == ull_flags)
        register_stream(adm, &adm->out, handle);
}

ADM_EXPORT void adm_register_input_stream(void *data, audio_io_handle_t handle,
                                          audio_input_flags_t flags)
{
    struct adm *adm = data;

    if (adm && (flags & AUDIO_INPUT_FLAG_FAST))
        register_stream(adm, &adm->in, handle);
}

ADM_EXPORT void adm_deregister_stream(void *data, audio_io_handle_t handle)
{
    struct adm *adm = data;
    struct adm_stream *stream;

    if (!adm)
        return;

    pthread_mutex_lock(&adm->lock);
    stream = find_stream(adm, handle);
    if (stream)
        *stream = (struct adm_stream){ .handle = AUDIO_IO_HANDLE_NONE };
    pthread_mutex_unlock(&adm->lock);
}

/* Only called for realtime streams, once their PCM is prepared */
ADM_EXPORT void adm_set_config(void *data, audio_io_handle_t handle, struct pcm *pcm,
                               struct pcm_config *config)
{
    struct adm *adm = data;
    struct adm_stream *stream;

    if (!adm || !config || config->rate == 0 || config->period_size == 0 ||
        config->period_count == 0)
        return;

    pthread_mutex_lock(&adm->lock);
    stream = find_stream(adm, handle);
    if (stream)
        *stream = (struct adm_stream){
            .handle = handle,
            .pcm = pcm,
            .rate = config->rate,
            .period_size = config->period_size,
            .boundary = get_boundary((int64_t)config->period_size * config->period_count),
        };
    pthread_mutex_unlock(&adm->lock);
}

/*
 * The HAL serializes request, transfer, abandon, set_config and deregister of
 * a stream with the stream lock, so the stream found here stays valid.
 */
static struct adm_stream *get_realtime_stream(struct adm *adm, audio_io_handle_t handle)
{
    struct adm_stream *stream;

    if (!adm)
        return NULL;

    pthread_mutex_lock(&adm->lock);
    stream = find_stream(adm, handle);
    if (stream && !stream->pcm)
        stream = NULL;
    pthread_mutex_unlock(&adm->lock);
    return stream;
}

ADM_EXPORT int adm_request_focus_v2_1(void *data, audio_io_handle_t handle, long ns)
{
    struct adm *adm = data;
    struct adm_stream *stream = get_realtime_stream(adm, handle);

    if (!stream)
        return 0;
    if (stream == &adm->out)
        return prepare_playback(adm, stream, ns);
    return pace_capture(adm, stream, ns);
}

ADM_EXPORT void adm_request_focus_v2(void *data, audio_io_handle_t handle, long ns)
{
    adm_request_focus_v2_1(data, handle, ns);
}

ADM_EXPORT void adm_abandon_focus(void *data, audio_io_handle_t handle)
{
    struct adm *adm = data;
    struct adm_stream *stream = get_realtime_stream(adm, handle);

    if (stream && stream == &adm->out)
        pace_playback(adm, stream);
}

ADM_EXPORT void adm_on_routing_change(void *data, audio_io_handle_t handle)
{
    struct adm *adm = data;
    struct adm_stream *stream;

    if (!adm)
        return;

    pthread_mutex_lock(&adm->lock);
    stream = find_stream(adm, handle);
    if (stream && stream->pcm) {
        stream->rerouted = true;
        pcm_ioctl(stream->pcm, SNDRV_PCM_IOCTL_RESET);
    }
    pthread_mutex_unlock(&adm->lock);
}

/* dir is 0 for playback and 1 for capture */
ADM_EXPORT bool adm_is_noirq_avail(void *data __unused, int card, int device, int dir)
{
    const char *direction = dir ? "capture" : "playback";
    bool found = false;
    char line[256];
    FILE *fp = fopen("/proc/asound/pcm", "re");

    if (!fp) {
        ALOGE("%s: cannot open /proc/asound/pcm: %s", __func__, strerror(errno));
        return false;
    }

    /* 00-17: MM_NOIRQ (*) :  : playback 1 : capture 1 */
    while (!found && fgets(line, sizeof(line), fp)) {
        int line_card, line_device;

        if (sscanf(line, "%d-%d:", &line_card, &line_device) == 2 && line_card == card &&
            line_device == device)
            found = strstr(line, "NOIRQ") && strstr(line, direction);
    }
    fclose(fp);
    return found;
}
