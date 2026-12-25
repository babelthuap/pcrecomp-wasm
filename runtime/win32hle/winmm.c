/*
 * winmm.c - win32hle WINMM: multimedia timers, joystick, waveOut audio, MCI;
 * no mixer and no recording device.
 * On libc for timing; waveOut plays through dsound.c's host streams, each
 * buffer given back as it has been played (by the clock with no audio at
 * all, so a game's mixer thread keeps its pace without a sound card); no
 * joystick; MCI stubbed.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
#ifdef __EMSCRIPTEN__
#include "hle_vfs.h"
#endif

#define MMSYSERR_NOERROR  0u
#define MMSYSERR_ERROR    1u
#define JOYERR_UNPLUGGED  167u
#define WHDR_DONE         0x00000001u
#define WHDR_INQUEUE      0x00000010u

/* --- multimedia timer --- */
static void m_timeGetTime(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    RET((uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u), 0);
}
static void m_timeBeginPeriod(void) { RET(MMSYSERR_NOERROR, 1); }
static void m_timeGetDevCaps(void) {           /* (&TIMECAPS, size) */
    if (A32(0) && A32(1) >= 8) MEM32(A32(0)) = 1, MEM32(A32(0) + 4) = 1000000;
    RET(MMSYSERR_NOERROR, 2);
}

/* --- multimedia timers ---
 * One persistent worker thread multiplexes all active timers and invokes
 * guest callbacks through hle_call_guest. This avoids spawning/destroying a
 * pthread (and allocating/freeing guest + Emscripten stacks) on every
 * timeSetEvent call. timeKillEvent waits until an already-running callback
 * finishes (giving the machine up while it waits). */
#define MAX_MMTIMERS 32
static struct {
    int used, killed, inflight;
    uint32_t id, delay, due, proc, user, flags;
} g_mmt[MAX_MMTIMERS];
static pthread_mutex_t g_mmt_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_mmt_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_mmt_thread;
static int             g_mmt_thread_started;
static uint32_t        g_mmt_next = 1;
volatile unsigned hle_mmt_fired, hle_mmt_started;      /* a host's diagnostics */

static void *mmtimer_worker(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_mmt_lock);
    for (;;) {
        uint32_t now = hle_ticks_ms();
        int fire_idx = -1;
        int32_t best_rem = 0;
        uint32_t best_wait = 1000;
        int any_active = 0;

        for (int i = 0; i < MAX_MMTIMERS; i++) {
            if (!g_mmt[i].used || g_mmt[i].killed) continue;
            any_active = 1;
            int32_t rem = (int32_t)(g_mmt[i].due - now);
            if (rem <= 0) {
                if (fire_idx < 0 || rem < best_rem) {
                    fire_idx = i;
                    best_rem = rem;
                }
            } else if ((uint32_t)rem < best_wait) {
                best_wait = (uint32_t)rem;
            }
        }

        if (fire_idx >= 0) {
            uint32_t id = g_mmt[fire_idx].id;
            uint32_t proc = g_mmt[fire_idx].proc;
            uint32_t user = g_mmt[fire_idx].user;
            uint32_t flags = g_mmt[fire_idx].flags;
            uint32_t delay = g_mmt[fire_idx].delay;
            g_mmt[fire_idx].inflight++;
            if (flags & 1u) {                          /* TIME_PERIODIC */
                uint32_t step = delay ? delay : 1u;
                g_mmt[fire_idx].due += step;
                if ((int32_t)(now - g_mmt[fire_idx].due) >= (int32_t)step)
                    g_mmt[fire_idx].due = now + step;
            } else {                                   /* TIME_ONESHOT */
                g_mmt[fire_idx].killed = 1;
            }
            pthread_mutex_unlock(&g_mmt_lock);

            if (flags & 0x30u) {                       /* TIME_CALLBACK_EVENT_SET / _PULSE */
                mach_enter();
                hle_set_event(proc);
                mach_leave();
            } else {
                uint32_t a[5] = { id, 0, user, 0, 0 };
                hle_call_guest(proc, 5, a);
                __sync_fetch_and_add(&hle_mmt_fired, 1);
            }

            pthread_mutex_lock(&g_mmt_lock);
            g_mmt[fire_idx].inflight--;
            if (g_mmt[fire_idx].killed && g_mmt[fire_idx].inflight == 0)
                g_mmt[fire_idx].used = 0;
            pthread_cond_broadcast(&g_mmt_cond);
            continue;
        }

        if (!any_active) {
            pthread_cond_wait(&g_mmt_cond, &g_mmt_lock);
        } else {
            if (best_wait < 1u) best_wait = 1u;
            if (best_wait > 1000u) best_wait = 1000u;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += (long)best_wait * 1000000L;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec += ts.tv_nsec / 1000000000L;
                ts.tv_nsec %= 1000000000L;
            }
            pthread_cond_timedwait(&g_mmt_cond, &g_mmt_lock, &ts);
        }
    }
    return NULL;
}

static void m_timeSetEvent(void) {             /* (delay, resolution, proc, user, flags) */
    uint32_t delay = A32(0), proc = A32(2), user = A32(3), flags = A32(4);
    uint32_t ret_id = 0;
    pthread_mutex_lock(&g_mmt_lock);
    for (int i = 0; i < MAX_MMTIMERS; i++) {
        if (g_mmt[i].used) continue;
        if (!g_mmt_thread_started) {
            if (pthread_create(&g_mmt_thread, NULL, mmtimer_worker, NULL) != 0) {
                pthread_mutex_unlock(&g_mmt_lock);
                RET(0, 5);
            }
            pthread_detach(g_mmt_thread);
            g_mmt_thread_started = 1;
        }
        g_mmt[i].used = 1;
        g_mmt[i].killed = 0;
        g_mmt[i].inflight = 0;
        while (g_mmt_next == 0u || g_mmt_next == 97u) g_mmt_next++;
        g_mmt[i].id = g_mmt_next++;
        g_mmt[i].delay = delay;
        g_mmt[i].due = hle_ticks_ms() + delay;
        g_mmt[i].proc = proc;
        g_mmt[i].user = user;
        g_mmt[i].flags = flags;
        ret_id = g_mmt[i].id;
        __sync_fetch_and_add(&hle_mmt_started, 1);
        pthread_cond_broadcast(&g_mmt_cond);
        break;
    }
    pthread_mutex_unlock(&g_mmt_lock);
    RET(ret_id, 5);
}

static void m_timeKillEvent(void) {
    uint32_t target_id = A32(0);
    int found_idx = -1;
    int need_wait = 0;
    int matched = 0;
    pthread_mutex_lock(&g_mmt_lock);
    for (int i = 0; i < MAX_MMTIMERS; i++) {
        if (g_mmt[i].used && g_mmt[i].id == target_id && !g_mmt[i].killed) {
            matched = 1;
            g_mmt[i].killed = 1;
            if (g_mmt[i].inflight == 0) {
                g_mmt[i].used = 0;
            } else if (!pthread_equal(g_mmt_thread, pthread_self())) {
                need_wait = 1;
                found_idx = i;
            }
            pthread_cond_broadcast(&g_mmt_cond);
            break;
        }
    }
    pthread_mutex_unlock(&g_mmt_lock);
    if (!matched && !need_wait) {
        /* Distinguish killed-and-retired vs truly unknown */
        pthread_mutex_lock(&g_mmt_lock);
        int ok = 0;
        for (int i = 0; i < MAX_MMTIMERS; i++) {
            if (!g_mmt[i].used && g_mmt[i].id == target_id) { ok = 1; break; }
        }
        pthread_mutex_unlock(&g_mmt_lock);
        RET(ok ? MMSYSERR_NOERROR : 97u /* MMSYSERR_INVALPARAM */, 1);
    }
    if (need_wait) {
        hle_block_begin();
        pthread_mutex_lock(&g_mmt_lock);
        while (g_mmt[found_idx].inflight > 0 && g_mmt[found_idx].id == target_id)
            pthread_cond_wait(&g_mmt_cond, &g_mmt_lock);
        pthread_mutex_unlock(&g_mmt_lock);
        hle_block_end();
    }
    RET(MMSYSERR_NOERROR, 1);
}
static void m_timeEndPeriod(void)   { RET(MMSYSERR_NOERROR, 1); }

/* --- joystick: none present, so the game takes its keyboard/mouse path --- */
static void m_joyGetNumDevs(void)   { RET(0, 0); }
static void m_joyGetDevCapsA(void)  { RET(JOYERR_UNPLUGGED, 3); }
static void m_joyGetPos(void)       { RET(JOYERR_UNPLUGGED, 2); }
static void m_joyGetPosEx(void)     { RET(JOYERR_UNPLUGGED, 2); }

/* --- waveOut: the wave device, on dsound.c's host streams ---
 * A game that mixes its own sound streams it here: waveOutOpen takes its
 * format, waveOutWrite a buffer of it at a time, and each buffer's header is
 * given back (WHDR_DONE, and the WOM_DONE the open asked for: a function, a
 * window's message or an event) once the device has played it. So the
 * game's mixer is paced by the sound as it plays, as by a sound card: the
 * buffers go to a host stream (hle_audio_stream_*: mixed with DirectSound's
 * buffers, at the master level), and a thread per device retires each
 * header when the stream has played past its end. With no audio at all the
 * headers are retired by the clock, at the format's rate. */
#define MAX_WAVEOUT   4
#define MAX_WAVEHDR   64
#define HWAVEOUT_BASE 0x5A5E0001u
#define MMSYSERR_BADDEVICEID  2u
#define MMSYSERR_ALLOCATED    4u
#define MMSYSERR_INVALHANDLE  5u
#define MMSYSERR_INVALPARAM   11u
#define WAVERR_BADFORMAT      32u
#define WAVERR_STILLPLAYING   33u
#define WAVERR_UNPREPARED     34u
#define WHDR_PREPARED         0x00000002u
#define WOM_OPEN  0x3BBu
#define WOM_CLOSE 0x3BCu
#define WOM_DONE  0x3BDu
typedef struct {
    volatile int used, closing;
    int stream;                                      /* dsound.c's, or -1: the clock */
    uint32_t rate, channels, bits, block;            /* the format; block: a frame's bytes */
    uint32_t cb, inst, cbtype;                       /* dwCallback, dwInstance and the CALLBACK_ kind */
    uint32_t hdr[MAX_WAVEHDR], frames[MAX_WAVEHDR];  /* the WAVEHDRs not yet played, oldest first */
    int n;
    uint64_t pending, played;                        /* frames in those headers; frames given back so far */
    double clock_frames;                             /* with no stream: what would still be playing, */
    uint32_t clock_at;                               /* and as of when */
    uint32_t volume;                                 /* waveOutSetVolume's: left low, right high */
    pthread_t thread;
} wout_t;
static wout_t g_wout[MAX_WAVEOUT];
static uint32_t g_wave_volume = 0xFFFFFFFFu;         /* the device's, for a handle not open */

static wout_t *WOUT(uint32_t h) {
    uint32_t i = h - HWAVEOUT_BASE;
    return i < MAX_WAVEOUT && g_wout[i].used ? &g_wout[i] : NULL;
}
static uint32_t wout_handle(const wout_t *w) { return HWAVEOUT_BASE + (uint32_t)(w - g_wout); }
static void wout_gain(wout_t *w) {
    if (w->stream >= 0) hle_audio_stream_gain(w->stream, (float)((w->volume & 0xFFFFu) + (w->volume >> 16)) / 131070.0f);
}
/* Frames written and not yet played. */
static uint64_t wout_queued(wout_t *w) {
    if (w->stream >= 0) return (uint64_t)hle_audio_stream_queued(w->stream);
    uint32_t now = hle_ticks_ms();
    w->clock_frames -= (double)(now - w->clock_at) * w->rate / 1000.0;
    if (w->clock_frames < 0) w->clock_frames = 0;
    w->clock_at = now;
    return (uint64_t)w->clock_frames;
}
static void wout_notify(wout_t *w, uint32_t msg, uint32_t hdr) {
    switch (w->cbtype) {
    case 0x00030000u: {                              /* CALLBACK_FUNCTION: (hwo, msg, instance, header, 0) */
        uint32_t a[5] = { wout_handle(w), msg, w->inst, hdr, 0 };
        hle_call_guest(w->cb, 5, a);
        break;
    }
    case 0x00010000u: hle_post_message(w->cb, msg, wout_handle(w), hdr); break;   /* CALLBACK_WINDOW: MM_WOM_* */
    case 0x00050000u: hle_set_event(w->cb); break;                                 /* CALLBACK_EVENT */
    }
}
/* Give back the headers the device has played through, or all of them (a
 * reset). The caller has the machine. */
static void wout_retire(wout_t *w, int all) {
    uint64_t q = all ? 0 : wout_queued(w);
    while (w->n && (all || q + w->frames[0] <= w->pending)) {
        uint32_t hdr = w->hdr[0];
        w->pending -= w->frames[0], w->played += w->frames[0];
        w->n--;
        memmove(w->hdr, w->hdr + 1, (size_t)w->n * sizeof w->hdr[0]);
        memmove(w->frames, w->frames + 1, (size_t)w->n * sizeof w->frames[0]);
        MEM32(hdr + 16) = (MEM32(hdr + 16) | WHDR_DONE) & ~WHDR_INQUEUE;
        wout_notify(w, WOM_DONE, hdr);               /* may write the next buffer */
    }
}
static void *wout_pump(void *arg) {
    wout_t *w = (wout_t *)arg;
    while (!w->closing) {
        usleep(4000);
        mach_enter();
        if (!w->closing) wout_retire(w, 0);
        mach_leave();
    }
    return NULL;
}
static void m_waveOutOpen(void) {              /* (&hwo, devID, &WAVEFORMATEX, callback, instance, flags) */
    uint32_t ph = A32(0), f = A32(2), cb = A32(3), inst = A32(4), fl = A32(5);
    if (!f) RET(MMSYSERR_INVALPARAM, 6);
    uint32_t tag = MEM16(f), ch = MEM16(f + 2), rate = MEM32(f + 4), bits = MEM16(f + 14);
    if (tag != 1 || (ch != 1 && ch != 2) || (bits != 8 && bits != 16) || !rate) RET(WAVERR_BADFORMAT, 6);   /* PCM only */
    if (fl & 1u) RET(MMSYSERR_NOERROR, 6);     /* WAVE_FORMAT_QUERY: it could be opened */
    for (int i = 0; i < MAX_WAVEOUT; i++) {
        wout_t *w = &g_wout[i];
        if (w->used) continue;
        memset(w, 0, sizeof *w);
        w->rate = rate, w->channels = ch, w->bits = bits, w->block = ch * bits / 8;
        w->cb = cb, w->inst = inst, w->cbtype = fl & 0x00070000u;
        w->volume = g_wave_volume, w->clock_at = hle_ticks_ms();
        w->stream = hle_audio_stream_open((int)rate, (int)ch);
        wout_gain(w);
        w->used = 1;
        if (pthread_create(&w->thread, NULL, wout_pump, w) != 0) {
            if (w->stream >= 0) hle_audio_stream_close(w->stream);
            w->used = 0;
            RET(MMSYSERR_ERROR, 6);
        }
        if (ph) MEM32(ph) = wout_handle(w);
        wout_notify(w, WOM_OPEN, 0);
        RET(MMSYSERR_NOERROR, 6);
    }
    RET(MMSYSERR_ALLOCATED, 6);
}
static void m_waveOutWrite(void) {             /* (hwo, &WAVEHDR, size) */
    wout_t *w = WOUT(A32(0));
    uint32_t wh = A32(1);
    if (!w) RET(MMSYSERR_INVALHANDLE, 3);
    if (!wh) RET(MMSYSERR_INVALPARAM, 3);
    if (!(MEM32(wh + 16) & WHDR_PREPARED)) RET(WAVERR_UNPREPARED, 3);
    uint32_t data = MEM32(wh), frames = data ? MEM32(wh + 4) / w->block : 0;
    if (w->n == MAX_WAVEHDR) wout_retire(w, 1);          /* more than a device queues: the ones before are done */
    MEM32(wh + 16) = (MEM32(wh + 16) | WHDR_INQUEUE) & ~WHDR_DONE;
    for (uint32_t at = 0; w->stream >= 0 && at < frames; ) {
        int16_t pcm[2 * 1024];
        uint32_t n = frames - at < 1024 ? frames - at : 1024;
        for (uint32_t k = 0; k < n * w->channels; k++)
            pcm[k] = w->bits == 16 ? (int16_t)MEM16(data + 2 * (at * w->channels + k))
                                   : (int16_t)(((int)MEM8(data + at * w->channels + k) - 128) << 8);
        hle_audio_stream_push(w->stream, pcm, (int)n);
        at += n;
    }
    if (w->stream < 0) (void)wout_queued(w), w->clock_frames += frames;
    w->hdr[w->n] = wh, w->frames[w->n] = frames, w->n++, w->pending += frames;
    RET(MMSYSERR_NOERROR, 3);
}
static void m_waveOutPrepareHeader(void)   { uint32_t wh = A32(1); if (wh) MEM32(wh + 16) |= WHDR_PREPARED; RET(MMSYSERR_NOERROR, 3); }
static void m_waveOutUnprepareHeader(void) {
    uint32_t wh = A32(1);
    if (wh && (MEM32(wh + 16) & WHDR_INQUEUE)) RET(WAVERR_STILLPLAYING, 3);
    if (wh) MEM32(wh + 16) &= ~WHDR_PREPARED;
    RET(MMSYSERR_NOERROR, 3);
}
/* waveOutReset: what is playing stops, and every header comes back at once. */
static void m_waveOutReset(void) {
    wout_t *w = WOUT(A32(0));
    if (!w) RET(MMSYSERR_INVALHANDLE, 1);
    if (w->stream >= 0) {                                /* a stream is emptied by opening it again */
        hle_audio_stream_close(w->stream);
        w->stream = hle_audio_stream_open((int)w->rate, (int)w->channels);
        wout_gain(w);
    }
    w->clock_frames = 0;
    wout_retire(w, 1);
    RET(MMSYSERR_NOERROR, 1);
}
static void m_waveOutClose(void) {
    wout_t *w = WOUT(A32(0));
    if (!w) RET(MMSYSERR_INVALHANDLE, 1);
    if (w->n) RET(WAVERR_STILLPLAYING, 1);               /* as Windows: waveOutReset first */
    w->closing = 1;
    hle_block_begin();                                   /* its thread may be waiting for the machine */
    pthread_join(w->thread, NULL);
    hle_block_end();
    if (w->stream >= 0) hle_audio_stream_close(w->stream);
    wout_notify(w, WOM_CLOSE, 0);
    w->used = 0;
    RET(MMSYSERR_NOERROR, 1);
}
/* waveOutGetPosition(hwo, &MMTIME, size): how much has been played, in the
 * unit asked for (TIME_MS 1, TIME_SAMPLES 2, TIME_BYTES 4; else bytes). */
static void m_waveOutGetPosition(void) {
    wout_t *w = WOUT(A32(0));
    uint32_t mt = A32(1);
    if (!w) RET(MMSYSERR_INVALHANDLE, 3);
    if (!mt || A32(2) < 8) RET(MMSYSERR_INVALPARAM, 3);
    uint64_t q = wout_queued(w), at = w->played + (w->pending > q ? w->pending - q : 0);
    switch (MEM32(mt)) {
    case 1: MEM32(mt + 4) = (uint32_t)(at * 1000u / w->rate); break;
    case 2: MEM32(mt + 4) = (uint32_t)at; break;
    default: MEM32(mt) = 4, MEM32(mt + 4) = (uint32_t)(at * w->block); break;
    }
    RET(MMSYSERR_NOERROR, 3);
}
static void m_waveOutGetNumDevs(void)  { RET(1, 0); }
/* waveOutGetDevCapsA(id, &WAVEOUTCAPSA, size): the one device, or the wave
 * mapper: every PCM format, stereo, a volume for each side. */
static void m_waveOutGetDevCapsA(void) {
    uint32_t id = A32(0), size = A32(2);
    uint8_t caps[52];
    if (id != 0 && id != 0xFFFFFFFFu && !WOUT(id)) RET(MMSYSERR_BADDEVICEID, 3);
    if (!A32(1)) RET(MMSYSERR_INVALPARAM, 3);
    memset(caps, 0, sizeof caps);
    caps[0] = 1;                                         /* wMid: MM_MICROSOFT */
    caps[5] = 4;                                         /* vDriverVersion 4.0 */
    strcpy((char *)caps + 8, "win32hle wave out");       /* szPname[32] */
    caps[40] = 0xFF, caps[41] = 0x0F;                    /* dwFormats: 11, 22 and 44 kHz, 8 and 16 bit, mono and stereo */
    caps[44] = 2;                                        /* wChannels */
    caps[48] = 0x0C;                                     /* dwSupport: WAVECAPS_VOLUME | WAVECAPS_LRVOLUME */
    memcpy(APTR(1), caps, size < sizeof caps ? size : sizeof caps);
    RET(MMSYSERR_NOERROR, 3);
}

/* The volume: a device's own while it is open (the stream's gain, the two
 * sides' mean), else the next one's. The id behind a handle: the one device. */
static void m_waveOutSetVolume(void) {
    wout_t *w = WOUT(A32(0));
    if (w) w->volume = A32(1), wout_gain(w); else g_wave_volume = A32(1);
    RET(MMSYSERR_NOERROR, 2);
}
static void m_waveOutGetVolume(void) {
    wout_t *w = WOUT(A32(0));
    if (A32(1)) MEM32(A32(1)) = w ? w->volume : g_wave_volume;
    RET(MMSYSERR_NOERROR, 2);
}
static void m_waveOutGetID(void)      { if (A32(1)) MEM32(A32(1)) = 0; RET(MMSYSERR_NOERROR, 2); }

/* --- no mixer, no recording device ---
 * What Windows answers on a PC without either: no devices, an open of device
 * 0 refused as a bad id, and anything given a handle told it is not one. A
 * program that sets its card's levels through the mixer, or enumerates
 * inputs for a record page, carries on without them. */
static void m_none0(void)       { RET(0, 0); }                        /* mixerGetNumDevs, waveInGetNumDevs */
static void m_mixerOpen(void)   { if (A32(0)) MEM32(A32(0)) = 0; RET(MMSYSERR_BADDEVICEID, 5); }
static void m_waveInOpen(void)  { if (A32(0)) MEM32(A32(0)) = 0; RET(MMSYSERR_BADDEVICEID, 6); }
static void m_badhandle1(void)  { RET(MMSYSERR_INVALHANDLE, 1); }     /* (h) */
static void m_badhandle3(void)  { RET(MMSYSERR_INVALHANDLE, 3); }     /* (h, struct, size or flags) */

/* --- MCI (CD audio / command strings): not available --- */
static void m_mciSendStringA(void)     { RET(MMSYSERR_ERROR, 4); }
static void m_mciSendCommandA(void)    { RET(MMSYSERR_ERROR, 4); }   /* (device, message, flags, params) */
static void m_mciGetErrorStringA(void) { RET(0, 3); }          /* FALSE: no string */

/* --- mmio: RIFF files (WAVs) for reading ---
 * A file is read whole into memory at mmioOpenA, or a caller's buffer is
 * used as it stands (FOURCC_MEM). The direct-buffer calls (mmioGetInfo,
 * mmioAdvance, mmioSetInfo) then hand out that one buffer, which is the
 * whole file, so an advance never has to refill it. Writing is not done:
 * opening for write fails, as with a read-only disk. */
#define MMIOERR_CANNOTOPEN    257u
#define MMIOERR_CHUNKNOTFOUND 265u
#define FOURCC_MEM  0x204D454Du
#define FOURCC_RIFF 0x46464952u
#define FOURCC_LIST 0x5453494Cu
typedef struct {
    uint8_t *data;      /* underlying file bytes (disk) or memory buffer (FOURCC_MEM) */
    uint32_t len, pos;  /* file length; logical file position */
    int owns;           /* free data via hle_free on close */
    int is_mem;         /* 1 if opened with FOURCC_MEM */
    /* Buffered I/O window (active when buf != NULL, set by mmioSetBuffer): */
    uint8_t *buf;       /* guest-visible I/O buffer (size == cch) */
    uint32_t cch;       /* buffer capacity */
    uint32_t buf_off;   /* file offset of buf[0] (MMIOINFO.lBufOffset) */
    uint32_t buf_pos;   /* cursor inside buf (pchNext - pchBuffer) */
    uint32_t buf_end;   /* valid bytes in buf (pchEndRead - pchBuffer) */
    uint32_t disk_off;  /* MMIOINFO.lDiskOffset */
    int owns_buf;       /* free buf via hle_free on close/resize */
    int seeked;         /* 1 if mmioSeek/Read/Descend/Ascend moved pos since last GetInfo/Advance */
} hmmio;
static hmmio *MMIO(uint32_t h) { return (hmmio *)hle_handle_obj(h, HLE_H_MMIO); }
static void mmio_sync_unbuf(hmmio *m) {
    if (m->buf) {
        m->buf_off = m->pos;
        m->buf_pos = 0;
        m->buf_end = 0;
        m->disk_off = m->pos;
        m->seeked = 1;
    }
}
static void mmio_info(const hmmio *m, uint32_t info, uint32_t h) {
    if (m->buf) {
        uint32_t base = hle_va(m->buf);
        MEM32(info + 20) = m->cch;
        MEM32(info + 24) = base;
        MEM32(info + 28) = base + m->buf_pos;
        MEM32(info + 32) = base + m->buf_end;
        MEM32(info + 36) = base + m->cch;
        MEM32(info + 40) = m->buf_off;
        MEM32(info + 44) = m->disk_off;
        MEM32(info + 68) = h;
    } else {
        MEM32(info + 20) = m->len, MEM32(info + 24) = hle_va(m->data);
        MEM32(info + 28) = hle_va(m->data) + m->pos, MEM32(info + 32) = hle_va(m->data) + m->len;
        MEM32(info + 36) = MEM32(info + 32), MEM32(info + 40) = 0, MEM32(info + 44) = m->len, MEM32(info + 68) = h;
    }
}
static void m_mmioOpenA(void) {                          /* (name, MMIOINFO*, flags) */
    const char *name = ASTR(0);
    uint32_t info = A32(1), flags = A32(2);
    hmmio *m = (hmmio *)calloc(1, sizeof *m);
    if (info && MEM32(info + 4) == FOURCC_MEM && (MEM32(info + 24) || (!name && MEM32(info + 20)))) {
        m->is_mem = 1;
        m->len = MEM32(info + 20);
        if (MEM32(info + 24)) {
            m->data = (uint8_t *)hle_ptr(MEM32(info + 24));
            m->owns = 0;
        } else {
            m->data = (uint8_t *)hle_alloc(m->len ? m->len : 4u);
            if (m->data && m->len) memset(m->data, 0, m->len);
            m->owns = 1;
        }
        if (!m->data) {
            free(m);
            if (info) MEM32(info + 12) = MMIOERR_CANNOTOPEN;
            RET(0, 3);
        }
    } else {
#ifdef __EMSCRIPTEN__
        hle_vfs_music_info_t minfo;
        if (!(flags & 0x1003u) && name && hle_vfs_lookup_music(name, &minfo) && minfo.url[0]) {
            m->data = NULL;
            m->len = 0;
            m->owns = 0;
        } else
#endif
        {
            char host[1024];
            FILE *f = !(flags & 0x1003u) && name && hle_host_path(name, host, sizeof host) ? fopen(host, "rb") : NULL;   /* not WRITE, READWRITE, CREATE */
            long n = -1;
            if (f && fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0) rewind(f);
            m->data = f && n >= 0 ? (uint8_t *)hle_alloc((uint32_t)n + 1) : NULL, m->len = (uint32_t)n, m->owns = 1;
            if (!m->data || fread(m->data, 1, (size_t)n, f) != (size_t)n) {
                if (f) fclose(f);
                hle_free(m->data), free(m);
                if (info) MEM32(info + 12) = MMIOERR_CANNOTOPEN;
                RET(0, 3);
            }
            fclose(f);
        }
    }
    uint32_t h = hle_handle_alloc(HLE_H_MMIO, m);
    if (info) MEM32(info + 12) = 0;
    RET(h, 3);
}
static void m_mmioClose(void) {
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 2);
    if (m->owns_buf && m->buf) hle_free(m->buf);
    if (m->owns && m->data) hle_free(m->data);
    free(m);
    hle_handle_close(A32(0));
    RET(0, 2);
}
static void m_mmioRead(void) {                           /* (h, buf, n) */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(0xFFFFFFFFu, 3);
    uint32_t n = A32(2) < m->len - m->pos ? A32(2) : m->len - m->pos;
    memcpy(APTR(1), m->data + m->pos, n);
    m->pos += n;
    mmio_sync_unbuf(m);
    RET(n, 3);
}
static void m_mmioWrite(void) { RET(0xFFFFFFFFu, 3); }
static void m_mmioSeek(void) {                           /* (h, offset, origin) */
    hmmio *m = MMIO(A32(0));
    int64_t to = (int32_t)A32(1) + (int64_t)(A32(2) == 1 ? m ? m->pos : 0 : A32(2) == 2 ? m ? m->len : 0 : 0);
    if (!m || to < 0 || to > m->len) RET(0xFFFFFFFFu, 3);
    m->pos = (uint32_t)to;
    mmio_sync_unbuf(m);
    RET(m->pos, 3);
}
static void m_mmioDescend(void) {                        /* (h, MMCKINFO*, parent, flags) */
    hmmio *m = MMIO(A32(0));
    uint32_t ck = A32(1), parent = A32(2), flags = A32(3);
    uint32_t end = parent ? MEM32(parent + 12) + MEM32(parent + 4) : m ? m->len : 0;
    if (!m) RET(MMSYSERR_ERROR, 4);
    if (end > m->len) end = m->len;
    for (;;) {
        if (m->pos + 8 > end) RET(MMIOERR_CHUNKNOTFOUND, 4);
        uint32_t id, size, type = 0;
        memcpy(&id, m->data + m->pos, 4), memcpy(&size, m->data + m->pos + 4, 4);
        uint32_t data = m->pos + 8;
        int list = id == FOURCC_RIFF || id == FOURCC_LIST;
        if (list && data + 4 <= end) memcpy(&type, m->data + data, 4);
        int found = flags & 0x10 ? id == MEM32(ck)                                     /* FINDCHUNK */
                  : flags & 0x20 ? id == FOURCC_RIFF && type == MEM32(ck + 8)          /* FINDRIFF */
                  : flags & 0x40 ? id == FOURCC_LIST && type == MEM32(ck + 8) : 1;     /* FINDLIST */
        if (found) {
            MEM32(ck) = id, MEM32(ck + 4) = size, MEM32(ck + 8) = type, MEM32(ck + 12) = data, MEM32(ck + 16) = 0;
            m->pos = data + (list ? 4 : 0);
            mmio_sync_unbuf(m);
            RET(0, 4);
        }
        m->pos = data + size + (size & 1);
    }
}
static void m_mmioAscend(void) {                         /* (h, MMCKINFO*, flags) */
    hmmio *m = MMIO(A32(0));
    uint32_t ck = A32(1), to = MEM32(ck + 12) + MEM32(ck + 4);
    if (!m) RET(MMSYSERR_ERROR, 3);
    to += to & 1;
    m->pos = to < m->len ? to : m->len;
    mmio_sync_unbuf(m);
    RET(0, 3);
}
static void m_mmioGetInfo(void) {                        /* (h, MMIOINFO*, flags) */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 3);
    memset(APTR(1), 0, 72);
    mmio_info(m, A32(1), A32(0));
    m->seeked = 0;
    RET(0, 3);
}
static void m_mmioSetInfo(void) {                        /* (h, MMIOINFO*, flags): where pchNext got to */
    hmmio *m = MMIO(A32(0));
    if (!m) RET(MMSYSERR_ERROR, 3);
    if (m->buf) {
        uint32_t base = hle_va(m->buf), pnext = MEM32(A32(1) + 28);
        uint32_t next = pnext >= base ? pnext - base : 0;
        if (next > m->cch) next = m->cch;
        m->buf_pos = next;
        m->pos = m->buf_off + next;
        if (m->pos > m->len) m->pos = m->len;
        m->seeked = 0;
    } else if (m->data) {
        uint32_t next = MEM32(A32(1) + 28) - hle_va(m->data);
        m->pos = next < m->len ? next : m->len;
    }
    RET(0, 3);
}
static void m_mmioAdvance(void) {                        /* (h, MMIOINFO*, flags) */
    hmmio *m = MMIO(A32(0));
    uint32_t info = A32(1);
    if (!m) RET(MMSYSERR_ERROR, 3);
    if (m->buf) {
        uint32_t off;
        if (m->seeked || !info) {
            off = m->pos;
        } else {
            uint32_t base = hle_va(m->buf), pnext = MEM32(info + 28);
            uint32_t adv = pnext >= base ? pnext - base : 0;
            if (adv > m->cch) adv = m->cch;
            off = m->buf_off + adv;
        }
        if (off > m->len) off = m->len;
        uint32_t avail = m->len - off;
        uint32_t nread = avail < m->cch ? avail : m->cch;
        if (nread > 0) memcpy(m->buf, m->data + off, nread);
        m->buf_off = off;
        m->buf_pos = 0;
        m->buf_end = nread;
        m->disk_off = off + nread;
        m->pos = off;
        m->seeked = 0;
        if (info) mmio_info(m, info, A32(0));
    } else if (info) {
        if (m->data) {
            uint32_t next = MEM32(info + 28) - hle_va(m->data);
            m->pos = next < m->len ? next : m->len;
        }
        mmio_info(m, info, A32(0));
    }
    RET(0, 3);
}
static void m_mmioSetBuffer(void) {                      /* (h, pchBuffer, cchBuffer, flags) */
    hmmio *m = MMIO(A32(0));
    uint32_t pch = A32(1), cch = A32(2);
    if (!m) RET(MMSYSERR_ERROR, 4);
    if (m->is_mem) RET(0, 4);
    uint32_t cur = m->buf ? (m->buf_off + m->buf_pos) : m->pos;
    if (cur > m->len) cur = m->len;
    if (m->owns_buf && m->buf) hle_free(m->buf);
    m->buf = NULL;
    m->cch = 0;
    m->owns_buf = 0;
    if (cch > 0) {
        if (pch) {
            m->buf = (uint8_t *)hle_ptr(pch);
            m->owns_buf = 0;
        } else {
            m->buf = (uint8_t *)hle_alloc(cch);
            if (!m->buf) RET(258u /* MMIOERR_OUTOFMEMORY */, 4);
            memset(m->buf, 0, cch);
            m->owns_buf = 1;
        }
        m->cch = cch;
    }
    m->pos = cur;
    m->buf_off = cur;
    m->buf_pos = 0;
    m->buf_end = 0;
    m->disk_off = cur;
    m->seeked = 1;
    RET(0, 4);
}

/* mmioStringToFOURCCA(str, flags): the first four characters, padded with
 * spaces; MMIO_TOUPPER (0x10) upper-cases them. */
static void m_mmioStringToFOURCCA(void) {
    const char *s = ASTR(0);
    uint32_t fcc = 0;
    for (int i = 0, end = 0; i < 4; i++) {
        char c = !end && s && s[i] ? s[i] : (end = 1, ' ');
        if ((A32(1) & 0x10) && c >= 'a' && c <= 'z') c = (char)(c - 32);
        fcc |= (uint32_t)(uint8_t)c << (8 * i);
    }
    RET(fcc, 2);
}

const win32hle_shim win32hle_winmm[] = {
    { "mmioStringToFOURCCA",    m_mmioStringToFOURCCA },
    { "mmioOpenA", m_mmioOpenA }, { "mmioClose", m_mmioClose }, { "mmioRead", m_mmioRead }, { "mmioWrite", m_mmioWrite },
    { "mmioSeek", m_mmioSeek }, { "mmioDescend", m_mmioDescend }, { "mmioAscend", m_mmioAscend },
    { "mmioGetInfo", m_mmioGetInfo }, { "mmioSetInfo", m_mmioSetInfo }, { "mmioAdvance", m_mmioAdvance },
    { "mmioSetBuffer", m_mmioSetBuffer },
    { "timeGetTime",            m_timeGetTime },
    { "timeBeginPeriod",        m_timeBeginPeriod },
    { "timeEndPeriod",          m_timeEndPeriod },
    { "timeGetDevCaps",         m_timeGetDevCaps },
    { "timeSetEvent",           m_timeSetEvent },
    { "timeKillEvent",          m_timeKillEvent },
    { "joyGetNumDevs",          m_joyGetNumDevs },
    { "joyGetDevCapsA",         m_joyGetDevCapsA },
    { "joyGetPos",              m_joyGetPos },
    { "joyGetPosEx",            m_joyGetPosEx },
    { "waveOutOpen",            m_waveOutOpen },
    { "waveOutWrite",           m_waveOutWrite },
    { "waveOutPrepareHeader",   m_waveOutPrepareHeader },
    { "waveOutUnprepareHeader", m_waveOutUnprepareHeader },
    { "waveOutReset",           m_waveOutReset },
    { "waveOutClose",           m_waveOutClose },
    { "waveOutGetNumDevs",      m_waveOutGetNumDevs },
    { "waveOutGetDevCapsA",     m_waveOutGetDevCapsA },
    { "waveOutSetVolume",       m_waveOutSetVolume },
    { "waveOutGetVolume",       m_waveOutGetVolume },
    { "waveOutGetID",           m_waveOutGetID },
    { "waveOutGetPosition",     m_waveOutGetPosition },
    { "mixerGetNumDevs",        m_none0 },
    { "mixerOpen",              m_mixerOpen },
    { "mixerClose",             m_badhandle1 },
    { "mixerGetLineInfoA",      m_badhandle3 },
    { "mixerGetLineControlsA",  m_badhandle3 },
    { "mixerGetControlDetailsA", m_badhandle3 },
    { "mixerSetControlDetails", m_badhandle3 },
    { "waveInGetNumDevs",       m_none0 },
    { "waveInOpen",             m_waveInOpen },
    { "waveInClose",            m_badhandle1 },
    { "waveInReset",            m_badhandle1 },
    { "waveInStart",            m_badhandle1 },
    { "waveInStop",             m_badhandle1 },
    { "waveInPrepareHeader",    m_badhandle3 },
    { "waveInUnprepareHeader",  m_badhandle3 },
    { "waveInAddBuffer",        m_badhandle3 },
    { "waveInGetPosition",      m_badhandle3 },
    { "mciSendStringA",         m_mciSendStringA },
    { "mciSendCommandA",        m_mciSendCommandA },
    { "mciGetErrorStringA",     m_mciGetErrorStringA },
    { 0, 0 }
};
