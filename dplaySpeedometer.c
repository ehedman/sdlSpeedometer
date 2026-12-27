/*
 * dplaySpeedometer.c
 *
 *  Copyright (C) 2018-2027 by Erland Hedman <erland@hedmanshome.se>
 *
 * Common helper functions for the Media DVD Player
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libgen.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <limits.h>
#include <inttypes.h>

#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libavutil/imgutils.h>

#include <SDL2/SDL.h>

#include "fplaydSpeedometer.h"
#include "dplayer.h"

/*
 * Functional description:
 * The source code for the DVD player is divided into three functional blocks:
 * 1: When the main decoder thread detects an .iso file, the `init_dvd_nav()` function
 *   performs initial checks and collects metadata for the .iso file.
 * 2: If step 1 is successful, the main thread executes `dvd_decode_thread()`, 
 *   which carries out the remaining preparations required to play the .iso file.
 *   It then enters a waiting state, awaiting a PLAY command from the GUI.
 * 3: When a PLAY command is received, a `job->playlist` prepared by the higher-level 
 *   application is available.
 *   The playlist is used to exchange metadata between the decoder thread and the main application.
 */

static int debug = 0;

/*
 * DVD-specific cleanup.
 *
 * IMPORTANT:
 * - The application-wide SDL audio device is deliberately NOT closed here.
 * - audio_mutex is part of this DVD PlayerState in the supplied code. It is
 *   destroyed here only after the application has detached this PlayerState
 *   from the audio callback and stopped any other users of audio_mutex.
 * - The video consumer must also have stopped before this function is called.
 *
 * The caller must ensure that no thread/callback can still access these
 * resources before calling dvd_cleanup().
 */
static void dvd_cleanup(DecoderJob *job)
{
    PlayerState *ps = &job->ps;

    /* Release any frames still held by the video queue. */
    for (int i = 0; i < VIDEO_QUEUE_SIZE; i++) {
        if (ps->v_queue[i].yuv_frame) {
            av_frame_free(&ps->v_queue[i].yuv_frame);
        }
    }

    /* DVD-specific FFmpeg decoder/resampler/scaler contexts. */
    avcodec_free_context(&ps->v_ctx);
    avcodec_free_context(&ps->a_ctx);
    swr_free(&ps->swr_ctx);

    ps->v_ctx = NULL;

    if (ps->sws_ctx) {
        sws_freeContext(ps->sws_ctx);
        ps->sws_ctx = NULL;
    }

    /*
     * AVFMT_FLAG_CUSTOM_IO is set during initialization. Therefore closing
     * the format context does not own/close our custom AVIOContext.
     */
    if (ps->fmt_ctx) {
        avformat_close_input(&ps->fmt_ctx);
    }

    /*
     * For custom AVIO, free the current buffer pointer (FFmpeg may have
     * replaced the original buffer), then free the AVIOContext.
     */
    if (ps->avio_ctx) {
        av_freep(&ps->avio_ctx->buffer);
        avio_context_free(&ps->avio_ctx);
    }

    /*
     * Close the DVD source navigator.
     */
    if (ps->dvd_ctx.nav != NULL) {
        dvdnav_close(ps->dvd_ctx.nav);
        ps->dvd_ctx.nav = NULL;
    }

    /* Release DVD chapter timing array. */
    if (ps->times) {
        free(ps->times);
        ps->times = NULL;
    }

    /*
     * The playlist is still active ready for the next entry (if any)
     * so we have to clean it here.
     */
    if (job->playlist != NULL) {
        memset(job->playlist->album, 0, sizeof(job->playlist->album));
        memset(job->playlist->duration, 0, sizeof(job->playlist->duration));
        memset(job->playlist->ticks, 0, sizeof(job->playlist->ticks));
        job->playlist->num_ticks = 0;
    }

    /*
     * These synchronization objects are created by dvd_init().
     * They may only be destroyed after all DVD worker/consumer users stop.
     *
     * audio_mutex also must no longer be used by the app-wide audio callback.
     * The shared audio device itself is intentionally left open.
     */
    if (ps->audio_mutex) {
        SDL_DestroyMutex(ps->audio_mutex);
        ps->audio_mutex = NULL;
    }

    if (ps->v_mutex) {
        SDL_DestroyMutex(ps->v_mutex);
        ps->v_mutex = NULL;
    }

    if (ps->v_cond) {
        SDL_DestroyCond(ps->v_cond);
        ps->v_cond = NULL;
    }

    ps->is_open = 0;
}

static int read_dvd_nav_packet(void *opaque, uint8_t *buf, int buf_size)
{
    DvdNavCtx *ctx = (DvdNavCtx *)opaque;
    uint8_t sector[DVD_VIDEO_LB_LEN];
    int total_copied = 0;

    if (!ctx || !ctx->nav || !buf || buf_size < DVD_VIDEO_LB_LEN)
        return AVERROR_EOF;

    while (total_copied + DVD_VIDEO_LB_LEN <= buf_size) {
        int event = 0;
        int len = 0;

        dvdnav_status_t st =
            dvdnav_get_next_block(ctx->nav, sector, &event, &len);

        if (st == DVDNAV_STATUS_ERR)
            return (total_copied > 0) ? total_copied : AVERROR_EOF;

        switch (event) {

            case DVDNAV_BLOCK_OK:
                memcpy(buf + total_copied, sector, DVD_VIDEO_LB_LEN);
                total_copied += DVD_VIDEO_LB_LEN;
                break;

            case DVDNAV_NAV_PACKET: {
                pci_t *pci = dvdnav_get_current_nav_pci(ctx->nav);
                if (pci) {
                    int64_t s_ptm = (int64_t)pci->pci_gi.vobu_s_ptm;
                    int64_t e_ptm = (int64_t)pci->pci_gi.vobu_e_ptm;

                    /* If the start PTS for this VOBU does not begin where the previous one ended */
                    if (ctx->has_prev_vobu &&
                        llabs(s_ptm - ctx->prev_vobu_e_ptm) > 9000) { /* > 100 ms */
                        if (total_copied > 0) {
                            /* Do not leave a new VOBU behind in the same read call */
                            ctx->pending_discont = 1;
                            ctx->new_vobu_s_ptm = s_ptm;
                            ctx->prev_vobu_e_ptm = e_ptm;
                            return total_copied;
                        }
                        ctx->pending_discont = 1;
                        ctx->new_vobu_s_ptm = s_ptm;
                    }
                    ctx->prev_vobu_e_ptm = e_ptm;
                    ctx->has_prev_vobu = 1;
                }
                break;
            }

            case DVDNAV_AUDIO_STREAM_CHANGE:
                if (total_copied > 0)
                    return total_copied;
                break;

            case DVDNAV_VTS_CHANGE:
            case DVDNAV_HOP_CHANNEL:
                ctx->pending_discont = 1;
                ctx->has_prev_vobu = 0;
                if (total_copied > 0)
                    return total_copied;
                break;

            case DVDNAV_CELL_CHANGE: {
                int title_no = 0;
                int part = 0;
                dvdnav_cell_change_event_t *cc =
                    (dvdnav_cell_change_event_t *)sector;

                dvdnav_current_title_info(ctx->nav, &title_no, &part);
                ctx->current_chapter = part;

                /* A new cell on a music DVD often resets the VOB clock to ~0 */
                if (cc && len >= (int)sizeof(*cc)) {
                    ctx->cell_pg_start = cc->pg_start;
                }
                ctx->pending_discont = 1;
                if (total_copied > 0)
                    return total_copied;
                break;
            }

            case DVDNAV_STILL_FRAME:
                dvdnav_still_skip(ctx->nav);
                break;

            case DVDNAV_WAIT:
                dvdnav_wait_skip(ctx->nav);
                break;

            case DVDNAV_STOP:
                return (total_copied > 0) ? total_copied : AVERROR_EOF;

            default:
                break;
        }
    }

    return total_copied;
}
// Public function
double get_dvd_audio_clock(DecoderJob *job)
{
    if (!job || !job->ps.audio_mutex || job->ps.bytes_per_sec <= 0)
        return 0.0;

    SDL_LockMutex(job->ps.audio_mutex);

    double pts = job->ps.audio_clock -
                 ((double)job->ps.a_avail / job->ps.bytes_per_sec);
    Uint64 last_ticks = job->ps.last_cb_ticks;

    SDL_UnlockMutex(job->ps.audio_mutex);

    if (last_ticks > 0) {
        double elapsed =
            (double)(SDL_GetTicks64() - last_ticks) / 1000.0;

        if (elapsed > 0.0 && elapsed < 0.2) {
            pts += elapsed;
        }
    }

    return (pts > 0.0) ? pts : 0.0;
}

// Silent DVD Log
static void silent_dvdnav_log(void *priv, dvdnav_logger_level_t level,
                              const char *fmt, va_list args)
{
    (void)priv;
    (void)level;
    (void)fmt;
    (void)args;
}

// Check that the DVD Menu system has selected the main movie
static int check_chapter_lenght(DecoderJob *job, int title)
{
    int num_titles = 0;
    dvdnav_get_number_of_titles(job->ps.dvd_ctx.nav, &num_titles);

    //printf("Current title=%d/Chapter=%d\n", job->ps.dvd_ctx.current_title, job->ps.dvd_ctx.current_chapter);

    uint64_t longest_duration = 0;
    uint64_t selected_duration = -1;
    for (int t = 1; t <= num_titles; t++) {
        uint64_t t_dur = 0;

        uint64_t *t_times = NULL;

        int t_chapters = dvdnav_describe_title_chapters(job->ps.dvd_ctx.nav, t, &t_times, &t_dur);
        if (t_times) free(t_times);

        // printf("Scanning Title %d: %d chapter, %d sec\n", t, t_chapters, (int)(t_dur / KHZ90));
        if (t == job->ps.dvd_ctx.current_title && t_chapters == job->ps.dvd_ctx.current_chapter) {
            //printf("selected chapter time is %d sec\n", (int)(t_dur / KHZ90));
            selected_duration = t_dur;
        }

        if (t_dur > longest_duration) {
            longest_duration = t_dur;
        }
    }

    if (selected_duration != -1 && selected_duration < longest_duration)
        return 1;

    return 0;

}
// Public function
int init_dvd_nav(DecoderJob *job, const char *filename, int title, int angle)
{
    dvdnav_logger_cb log_cb = { .pf_log = silent_dvdnav_log };

    if(!dvdnav_open2(&job->ps.dvd_ctx.nav, NULL, &log_cb,  filename)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD NAV: Failed to open %s", filename);
        return -1;
    }

    dvdnav_set_readahead_flag(job->ps.dvd_ctx.nav, 1);
    dvdnav_set_PGC_positioning_flag(job->ps.dvd_ctx.nav, 1);

    if (!job->ps.init_failed) { // DVD Menu system failed.
        if (dvdnav_title_play(job->ps.dvd_ctx.nav, job->ps.dvd_ctx.current_title) != DVDNAV_STATUS_OK) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD NAV: Menu Failed to hanlde chapter %d", job->ps.dvd_ctx.current_title);
        } else {
            if (!check_chapter_lenght(job, title)) {
                dvdnav_part_play(job->ps.dvd_ctx.nav, job->ps.dvd_ctx.current_title, job->ps.dvd_ctx.current_chapter);
                return 0;
            }
        }
        // Fall through and take the longest chapter if the DVD Menu system failed or made a bad selection
    }

    // If title <= 0 (or if we want to find the main movie): locate the title with the longest runtime
    int num_titles = 0;
    dvdnav_get_number_of_titles(job->ps.dvd_ctx.nav, &num_titles);

    int best_title = (title > 0) ? title : 1;

    uint64_t longest_duration = 0;
    for (int t = 1; t <= num_titles; t++) {
        uint64_t t_dur = 0;

        uint64_t *t_times = NULL;

        /*int t_chapters = */dvdnav_describe_title_chapters(job->ps.dvd_ctx.nav, t, &t_times, &t_dur);
        if (t_times) free(t_times);

        //printf("Scanning Title %d: %d chapter, %d sec\n", t, t_chapters, (int)(t_dur / KHZ90));

        if (t_dur > longest_duration) {
            longest_duration = t_dur;
            best_title = t;
        }
    }

    SDL_Log("(doMedia) DVD: Automatically selected title %d (longest playing time)\n", best_title);

    if (dvdnav_title_play(job->ps.dvd_ctx.nav, best_title) != DVDNAV_STATUS_OK) {
        dvdnav_close(job->ps.dvd_ctx.nav);
        job->ps.dvd_ctx.nav = NULL;
        return -1;
    }

    dvdnav_angle_change(job->ps.dvd_ctx.nav, angle);
    job->ps.dvd_ctx.current_title = best_title;
    job->ps.dvd_ctx.current_chapter = 1;

    // Retrieve the duration of each chapter in 90 kHz ticks and build the array of seconds for the selected title.
    uint64_t duration = 0;
    int count = dvdnav_describe_title_chapters(job->ps.dvd_ctx.nav, best_title, &job->ps.times, &duration);
    if (count > 0 && job->ps.times != NULL) {
        job->ps.dvd_ctx.total_chapters = (count < MAX_CHAPTERS) ? count : MAX_CHAPTERS;
        uint64_t acc_ticks = 0;
      for (int i = 0; i < job->ps.dvd_ctx.total_chapters; i++) {
            job->ps.dvd_ctx.chapter_times[i] = (int)(acc_ticks / KHZ90);
            acc_ticks += job->ps.times[i];
        }
        job->ps.dvd_ctx.total_duration_sec = (int)(duration / KHZ90);
    } else {
        dvdnav_get_number_of_parts(job->ps.dvd_ctx.nav, best_title, &job->ps.dvd_ctx.total_chapters);
    }

    return 0;
}

static int dvd_init(DecoderJob *job)
{
    PlayerState *ps = &job->ps;

    ps->is_open = 0;

    /*
     * dvd_init() expects a fresh, zero-initialized DVD PlayerState. Refuse
     * to overwrite any existing owned resource; that would leak it.
     */
    if (ps->avio_ctx || ps->fmt_ctx || ps->v_ctx || ps->a_ctx ||
        ps->sws_ctx || ps->swr_ctx || ps->audio_mutex ||
        ps->v_mutex || ps->v_cond) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: PlayerState still owns DVD resources");
        return 1;
    }

    for (int i = 0; i < VIDEO_QUEUE_SIZE; i++) {
        if (ps->v_queue[i].yuv_frame) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: video queue is not empty");
            return 1;
        }
        ps->v_queue[i].pts = 0.0;
    }

    ps->v_idx = -1;
    ps->a_idx = -1;

    memset(ps->title, 0, sizeof(ps->title));
    memset(ps->duration, 0, sizeof(ps->duration));

    /* Copy chapter metadata, bounded by the actual destination array. */
    int s_duration = job->ps.dvd_ctx.total_duration_sec;

    if (job->ps.dvd_ctx.total_chapters < 0)
        job->ps.dvd_ctx.total_chapters = 0;
    if (job->ps.dvd_ctx.total_chapters > MAX_CHAPTERS)
        job->ps.dvd_ctx.total_chapters = MAX_CHAPTERS;


    /* Obtain the disc name using a temporary dvdnav handle. */
    dvdnav_t *dvd = NULL;
    const char *disc_name = NULL;

    if (strlen(job->filepath)+strlen(job->filename) >= PATH_MAX)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) dvd_init: DVD path is too long");
        return 1;
    }

    dvdnav_logger_cb log_cb = { .pf_log = silent_dvdnav_log };

    char fb_disc_name[PATH_MAX] = { '\0' };

    if (job->is_ifo) {
        strncpy(fb_disc_name, job->filepath, strlen(job->filepath)-1);

        char *ptr = strrchr(fb_disc_name, '/');
        if (ptr)
            *ptr = '\0';
        snprintf(fb_disc_name, 38, "%s", basename(fb_disc_name));
    }

    if(!dvdnav_open2(&dvd, NULL,  &log_cb, job->is_ifo == 1? job->filepath : job->filename)) {

        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) dvd_init: Failed to open DVD NAV for %s",
            job->is_ifo == 1? job->filepath : job->filename);
        return 1;
    } else {
        if (dvdnav_get_title_string(dvd, &disc_name) == DVDNAV_STATUS_OK && disc_name != NULL) {
            snprintf(ps->title, sizeof(ps->title), "DVD Title: %s", disc_name[0]=='\0'? fb_disc_name : disc_name);
        } else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) dvd_init: Failed obtain DVD Title");
            memset(ps->title, 0, sizeof(ps->title));
        }

        /* Always close the temporary handle, including on title lookup error. */
        dvdnav_close(dvd);
        dvd = NULL;
    }

    snprintf(ps->duration, sizeof(ps->duration),
             "%-12s: %02" PRId32 ":%02" PRId32 " ",
             "duration",
             s_duration >= 0 ? s_duration / 60 : 0,
             s_duration >= 0 ? s_duration % 60 : 0);

    /* DVD-specific synchronization objects. */
    ps->audio_mutex = SDL_CreateMutex();
    ps->v_mutex = SDL_CreateMutex();
    ps->v_cond = SDL_CreateCond();

    if (!ps->audio_mutex || !ps->v_mutex || !ps->v_cond) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: could not create SDL synchronization objects");
        return 1;
    }

    for (int i = 0; i < VIDEO_QUEUE_SIZE; i++) {
        ps->v_queue[i].yuv_frame = av_frame_alloc();
        if (!ps->v_queue[i].yuv_frame) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not allocate video queue frame");
            return 1;
        }
    }

    /* Allocate the custom AVIO buffer and context. */
    const size_t avio_buf_size = 32 * DVD_VIDEO_LB_LEN;
    uint8_t *avio_buf = av_malloc(avio_buf_size);

    if (!avio_buf) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not allocate AVIO buffer");
        return 1;
    }

    ps->avio_ctx = avio_alloc_context(
        avio_buf,
        (int)avio_buf_size,
        0,
        &ps->dvd_ctx,
        read_dvd_nav_packet,
        NULL,
        NULL
    );

    if (!ps->avio_ctx) {
        /* avio_alloc_context() did not take ownership on failure. */
        av_freep(&avio_buf);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not allocate AVIO context");
        return 1;
    }

    ps->fmt_ctx = avformat_alloc_context();
    if (!ps->fmt_ctx) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not allocate format context");
        return 1;
    }

    ps->fmt_ctx->pb = ps->avio_ctx;
    ps->fmt_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;

    if (avformat_open_input(&ps->fmt_ctx, NULL, NULL, NULL) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: FFmpeg could not read the DVD stream");
        return 1;
    }

    if (avformat_find_stream_info(ps->fmt_ctx, NULL) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not read DVD stream information");
        return 1;
    }

    const AVCodec *v_codec = NULL;
    const AVCodec *a_codec = NULL;

    ps->v_idx = av_find_best_stream(
        ps->fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, &v_codec, 0);

    ps->a_idx = av_find_best_stream(
        ps->fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, &a_codec, 0);

    /* This player path requires a video stream. */
    if (ps->v_idx < 0 || !v_codec) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: No usable DVD video stream");
        return 1;
    }

    ps->v_ctx = avcodec_alloc_context3(v_codec);
    if (!ps->v_ctx) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not allocate video codec context");
        return 1;
    }

    if (avcodec_parameters_to_context(
            ps->v_ctx, ps->fmt_ctx->streams[ps->v_idx]->codecpar) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not copy video codec parameters");
        return 1;
    }

    ps->v_ctx->thread_count = 4;

    if (avcodec_open2(ps->v_ctx, v_codec, NULL) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_init: Could not open video decoder");
        return 1;
    }

    /* This player path requires an audio stream. */
    if (ps->a_idx >= 0 && a_codec) {
        ps->a_ctx = avcodec_alloc_context3(a_codec);
        if (!ps->a_ctx) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not allocate audio codec context");
            return 1;
        }

        if (avcodec_parameters_to_context(
                ps->a_ctx, ps->fmt_ctx->streams[ps->a_idx]->codecpar) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not copy audio codec parameters");
            return 1;
        }

        if (avcodec_open2(ps->a_ctx, a_codec, NULL) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not open audio decoder");
            return 1;
        }

        AVChannelLayout out_ch_layout = AV_CHANNEL_LAYOUT_STEREO;

        if (swr_alloc_set_opts2(
                &ps->swr_ctx,
                &out_ch_layout,
                AV_SAMPLE_FMT_S16,
                AUDIO_RATE,
                &ps->a_ctx->ch_layout,
                ps->a_ctx->sample_fmt,
                ps->a_ctx->sample_rate,
                0,
                NULL) < 0 || !ps->swr_ctx) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not allocate audio resampler");
            return 1;
        }

        if (swr_init(ps->swr_ctx) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not initialize audio resampler");
            return 1;
        }
    }

    if (ps->v_ctx->pix_fmt != AV_PIX_FMT_YUV420P) {
        ps->sws_ctx = sws_getContext(
            ps->v_ctx->width,
            ps->v_ctx->height,
            ps->v_ctx->pix_fmt,
            ps->v_ctx->width,
            ps->v_ctx->height,
            AV_PIX_FMT_YUV420P,
            SWS_FAST_BILINEAR,
            NULL,
            NULL,
            NULL
        );

        if (!ps->sws_ctx) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "(doMedia) dvd_init: Could not create video scaler");
            return 1;
        }
    }

    ps->paused = 0;
    ps->out_freq = AUDIO_RATE;
    ps->out_channels = AUDIO_CHANNELS;
    ps->bytes_per_sec = AUDIO_RATE * AUDIO_CHANNELS * 2;

    ps->a_rindex = 0;
    ps->a_windex = 0;
    ps->a_avail = 0;
    ps->last_cb_ticks = 0;
    ps->audio_clock = 0.0;
    ps->audio_start_pts = 0.0;
    ps->has_audio_start = 0;

    ps->v_rindex = 0;
    ps->v_windex = 0;
    ps->v_size = 0;

    ps->video_start_pts = 0.0;
    ps->has_video_start = 0;
    ps->last_tracked_chapter = 0;

    /*
     * The application-wide audio device is not opened here. The global
     * player pointer connects its callback to this DVD PlayerState.
     */
    if (ps->a_ctx) {
        g_dvd_audio = ps;
        ps->is_open = 1;
    }

    return 0;
}

static void nav_seek_seconds(DvdNavCtx *ctx, int target_sec)
{
    if (!ctx || !ctx->nav)
        return;

    if (target_sec < 0)
        target_sec = 0;

    if (ctx->total_duration_sec > 0 &&
        target_sec > ctx->total_duration_sec) {
        target_sec = ctx->total_duration_sec;
    }

    uint64_t target_pts = (uint64_t)target_sec * KHZ90;

    dvdnav_time_search(ctx->nav, target_pts);
}

// Public function
void nav_set_angle(DvdNavCtx *ctx, int angle)
{
    if (ctx && ctx->nav)
        dvdnav_angle_change(ctx->nav, angle);
}


/* Empty the video queue (for chapter/time seeking). */
static void flush_video_queue(PlayerState *ps)
{
    if (!ps->v_mutex || !ps->v_cond)
        return;

    SDL_LockMutex(ps->v_mutex);

    while (ps->v_size > 0) {
        AVFrame *queued = ps->v_queue[ps->v_rindex].yuv_frame;
        if (queued)
            av_frame_unref(queued);

        ps->v_rindex = (ps->v_rindex + 1) % VIDEO_QUEUE_SIZE;
        ps->v_size--;
    }

    SDL_CondSignal(ps->v_cond);
    SDL_UnlockMutex(ps->v_mutex);
}

/*
 * Public function
 * This is an extension (function call) made from the main decoder thread.
 */
int dvd_decode_thread(DecoderJob *job)
{
    AVPacket *pkt = NULL;
    AVFrame *frame = NULL;
    int thread_result = 0;

    if (dvd_init(job)) {
        thread_result = -1;
        goto cleanup;
    }

    pkt = av_packet_alloc();
    frame = av_frame_alloc();

    if (!pkt || !frame) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "(doMedia) dvd_decode_thread: could not allocate packet/frame");
        thread_result = -1;
        goto cleanup;
    }

    double v_tb =
        av_q2d(job->ps.fmt_ctx->streams[job->ps.v_idx]->time_base);

    double a_tb =
        av_q2d(job->ps.fmt_ctx->streams[job->ps.a_idx]->time_base);

    /* Wait for CMD_PLAY or abort. */
    while (!job->ps.run) {
        SDL_Delay(1000);
    }

    if (job->ps.run == 2) {  // Abort
        goto cleanup;
    }

    if (job->ps.title[0]) {
        /*
         * Assumes album and duration are fixed-size arrays in the
         * playlist structure. Verify their declarations in dplayer.h.
         */
        snprintf(job->playlist->album, sizeof(job->playlist->album), "%s", job->ps.title);
    }

    if (job->ps.duration[0]) {
        snprintf(job->playlist->duration,
                 sizeof(job->playlist->duration), "%s", job->ps.duration);
    }

    // Skip chapter ticks too close to start/end
    int rn_ticks = 0;

    if (job->ps.times != NULL)
    {
        long a_time;
        int chapter_skip_s = 60;

        for (int i = 0; i < job->ps.dvd_ctx.total_chapters; i++) {
            a_time = job->ps.times[i] / KHZ90;
            if (a_time+chapter_skip_s > job->ps.dvd_ctx.total_duration_sec || a_time <chapter_skip_s) {
                continue;
            }
            job->playlist->ticks[rn_ticks] = a_time;

            if (debug) printf("CHAPTER=%d   %d\n", rn_ticks, job->playlist->ticks[rn_ticks]);
            rn_ticks++;
        }
        free(job->ps.times);
        job->ps.times = NULL;
    }

    job->playlist->num_ticks = rn_ticks;
    job->playlist->s_duration = job->ps.dvd_ctx.total_duration_sec;
    job->playlist->tick_indx = 0;
    Uint64 last_time_check = 0;

    int64_t pts_time = dvdnav_get_current_time(job->ps.dvd_ctx.nav);
    if (pts_time > 0) { // Set current time for this initial chapter
        job->ps.current_pos_sec = pts_time / KHZ90;
    }

    while (job->ps.run)
    {
        /* Update current playback position approximately once per second. */
        Uint64 now_ms = SDL_GetTicks64();

        if (now_ms - last_time_check >= 1000) {
            last_time_check = now_ms;
            if(!job->ps.paused)
                player_update_cur_pos_sec(job->ps.current_pos_sec++);
        }

        /* Handle seek to an absolute time. */
        if (job->ps.seek_time_req) {
            int target_sec = (int)job->ps.seek_target_sec;
            job->ps.seek_time_req = 0;

            nav_seek_seconds(&job->ps.dvd_ctx, target_sec);
            avio_flush(job->ps.avio_ctx);
            job->ps.avio_ctx->eof_reached = 0;
            job->ps.avio_ctx->error = 0;
            avformat_flush(job->ps.fmt_ctx);
            avcodec_flush_buffers(job->ps.v_ctx);
            if (job->ps.a_ctx) {
                avcodec_flush_buffers(job->ps.a_ctx);
             }

            if (job->ps.swr_ctx)
                swr_init(job->ps.swr_ctx);

            flush_video_queue(&job->ps);

            // Clear the audio ring buffer and reset ALL clock references
            SDL_LockMutex(job->ps.audio_mutex);
            job->ps.a_rindex = 0;
            job->ps.a_windex = 0;
            job->ps.a_avail = 0;
            job->ps.last_cb_ticks = 0;
            job->ps.audio_clock = 0.0;
            job->ps.audio_start_pts = 0.0;
            job->ps.has_audio_start = 0;
            job->ps.video_sync_offset = 0.0;
            job->ps.video_start_pts = 0.0;
            job->ps.has_video_start = 0;
            job->ps.last_tracked_chapter = job->ps.dvd_ctx.current_chapter;
            SDL_UnlockMutex(job->ps.audio_mutex);
            job->ps.current_pos_sec = target_sec;
        }

        /* Handle chapter jump by jumping through the tick (chapter) list. */
        if (job->ps.seek_req)
        {
            job->ps.seek_req = 0;

            int f_tick_indx = -1;

            // Seek next chapter from current position sec.
            if (g_current_job->ps.seek_direction > 0)
            {
                for (int i = 0; i < job->playlist->num_ticks; i++)
                {
                    if (job->ps.current_pos_sec < job->playlist->ticks[i]) {
                        f_tick_indx = i;
                        break;
                    }
                }
            }

            // Seek previous chapter with a 2-second grace window.
            if (g_current_job->ps.seek_direction < 0)
            {
                const double grace_sec = 2.0;

                for (int i = job->playlist->num_ticks - 1; i >= 0; i--)
                {
                    if (job->playlist->ticks[i] < job->ps.current_pos_sec - grace_sec) {
                        f_tick_indx = i;
                        break;
                    }
                }

                // Fall back to the first chapter if already near the start.
                if (f_tick_indx < 0 && job->playlist->num_ticks > 0) {
                    f_tick_indx = 0;
                }
            }

            if (f_tick_indx >= 0 && f_tick_indx < job->playlist->num_ticks) {
                job->ps.seek_target_sec = job->playlist->ticks[f_tick_indx];
                job->playlist->tick_indx = f_tick_indx;
                job->ps.seek_time_req = 1;
            }

            if (debug && f_tick_indx >=0) printf("SEEK TO %0.f TICK=%d\n", job->ps.seek_target_sec, job->playlist->tick_indx);
        }

        /* Handle camera angle change. */
        if (job->ps.angle_req > 0) {
            int ang = job->ps.angle_req;
            job->ps.angle_req = 0;

            nav_set_angle(&job->ps.dvd_ctx, ang);
            SDL_Log("(doMedia) DVD: Camera angle %d\n", ang);
        }

        if (job->ps.paused) {
            SDL_Delay(15);
            continue;
        }

        /* Throttle only when the video queue is full. */
        SDL_LockMutex(job->ps.v_mutex);
        int q_full = (job->ps.v_size >= VIDEO_QUEUE_SIZE - 1);
        SDL_UnlockMutex(job->ps.v_mutex);

        if (q_full) {
            SDL_Delay(2);
            continue;
        }

        if (av_read_frame(job->ps.fmt_ctx, pkt) < 0) {
            job->ps.run = 0;
            break;
        }

        /* AUDIO DECODING */
        if (pkt->stream_index == job->ps.a_idx && job->ps.a_ctx)
        {
            int send_ret = avcodec_send_packet(job->ps.a_ctx, pkt);
            if (send_ret == 0 || send_ret == AVERROR(EAGAIN))
            {
                while (avcodec_receive_frame(job->ps.a_ctx, frame) == 0)
                {
                    int64_t audio_ts = (frame->pts != AV_NOPTS_VALUE)
                                     ? frame->pts
                                     : frame->best_effort_timestamp;

                    if (audio_ts != AV_NOPTS_VALUE) {
                        SDL_LockMutex(job->ps.audio_mutex);

                        if (!job->ps.has_audio_start) {
                            job->ps.audio_start_pts = audio_ts * a_tb;
                            job->ps.has_audio_start = 1;

                            if (job->ps.has_video_start) {
                                job->ps.video_sync_offset =
                                    job->ps.video_start_pts - job->ps.audio_start_pts;
                            }
                        }

                        SDL_UnlockMutex(job->ps.audio_mutex);
                    }

                    int out_samples = av_rescale_rnd(
                        swr_get_delay(job->ps.swr_ctx,
                                      job->ps.a_ctx->sample_rate) +
                            frame->nb_samples,
                        job->ps.out_freq,
                        job->ps.a_ctx->sample_rate,
                        AV_ROUND_UP
                    );

                    if (out_samples <= 0) {
                        av_frame_unref(frame);
                        continue;
                    }

                    int req_bytes = av_samples_get_buffer_size(
                        NULL,
                        job->ps.out_channels,
                        out_samples,
                        AV_SAMPLE_FMT_S16,
                        1
                    );

                    if (req_bytes < 0) {
                        av_frame_unref(frame);
                        continue;
                    }

                    av_fast_malloc(&job->ps.dvd_ctx.out_buf, &job->ps.dvd_ctx.out_buf_size, (size_t)req_bytes);
                    if (!job->ps.dvd_ctx.out_buf) {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                     "(doMedia) dvd_decode_thread: audio buffer allocation failed");
                        av_frame_unref(frame);
                        continue;
                    }

                    uint8_t *out_planes[1] = { job->ps.dvd_ctx.out_buf };
                    int converted = swr_convert(
                        job->ps.swr_ctx,
                        out_planes,
                        out_samples,
                        (const uint8_t **)frame->data,
                        frame->nb_samples
                    );

                    if (converted > 0) {
                        int total_bytes =
                            converted * job->ps.out_channels * 2;
                        int offset = 0;

                        while (offset < total_bytes &&
                               job->ps.run &&
                               !job->ps.seek_req &&
                               !job->ps.seek_time_req)
                        {
                            SDL_LockMutex(job->ps.audio_mutex);

                            int space = AUDIO_RING_SIZE - job->ps.a_avail;
                            int chunk = total_bytes - offset;
                            if (chunk > space)
                                chunk = space;

                            if (chunk > 0) {
                                int first = AUDIO_RING_SIZE - job->ps.a_windex;
                                if (first > chunk)
                                    first = chunk;

                                memcpy(job->ps.audio_ring + job->ps.a_windex,
                                       job->ps.dvd_ctx.out_buf + offset, first);

                                if (chunk > first) {
                                    memcpy(job->ps.audio_ring,
                                           job->ps.dvd_ctx.out_buf + offset + first,
                                           chunk - first);
                                }

                                job->ps.a_windex =
                                    (job->ps.a_windex + chunk) % AUDIO_RING_SIZE;
                                job->ps.a_avail += chunk;
                                job->ps.audio_clock +=
                                    (double)chunk / job->ps.bytes_per_sec;
                                offset += chunk;

                                SDL_UnlockMutex(job->ps.audio_mutex);
                            } else {
                                SDL_UnlockMutex(job->ps.audio_mutex);
                                SDL_Delay(2);
                            }
                        }
                    }

                    av_frame_unref(frame);
                }
            }
        }
        /* VIDEO DECODING */
        else if (pkt->stream_index == job->ps.v_idx && job->ps.v_ctx)
        {
            int send_ret = avcodec_send_packet(job->ps.v_ctx, pkt);
            if (send_ret == 0 || send_ret == AVERROR(EAGAIN))
            {
                while (avcodec_receive_frame(job->ps.v_ctx, frame) == 0)
                {
                    double vpts = job->ps.last_out_vpts;

                    if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                    {
                        double raw_vpts =
                            frame->best_effort_timestamp * v_tb;
                        double frame_dur = (frame->duration > 0)
                            ? (frame->duration * v_tb)
                            : 0.04;

                        SDL_LockMutex(job->ps.audio_mutex);

                        if (!job->ps.has_video_start) {
                            job->ps.video_start_pts  = raw_vpts;
                            job->ps.video_pts_offset = -raw_vpts;
                            job->ps.last_raw_vpts    = raw_vpts;
                            job->ps.last_out_vpts    = 0.0;
                            job->ps.has_last_vpts    = 1;
                            job->ps.has_video_start  = 1;

                            if (job->ps.has_audio_start) {
                                job->ps.video_sync_offset =
                                    job->ps.video_start_pts - job->ps.audio_start_pts;

                                if (debug)
                                    printf("A/V OFFSET: %.3f sec\n",
                                           job->ps.video_sync_offset);
                            }
                        } else if (job->ps.has_last_vpts) {
                            double delta = raw_vpts - job->ps.last_raw_vpts;

                            if (fabs(delta) > 0.5 || job->ps.dvd_ctx.pending_discont) {
                                double expected_out =
                                    job->ps.last_out_vpts + frame_dur;
                                job->ps.video_pts_offset =
                                    expected_out - raw_vpts;
                                    job->ps.dvd_ctx.pending_discont = 0;

                                if (debug) {
                                    printf("VIDEO PTS DISCONT: raw %.3f -> %.3f, new offset %.3f\n",
                                           job->ps.last_raw_vpts,
                                           raw_vpts,
                                           job->ps.video_pts_offset);
                                }
                            }

                            job->ps.last_raw_vpts = raw_vpts;
                        }

                        vpts = raw_vpts + job->ps.video_pts_offset;
                        if (vpts > job->ps.last_out_vpts)
                            job->ps.last_out_vpts = vpts;

                        SDL_UnlockMutex(job->ps.audio_mutex);
                    }

                    SDL_LockMutex(job->ps.v_mutex);

                    while (job->ps.v_size >= VIDEO_QUEUE_SIZE - 1 &&
                           job->ps.run && !job->ps.seek_req &&
                           !job->ps.seek_time_req)
                    {
                        SDL_CondWaitTimeout(job->ps.v_cond, job->ps.v_mutex, 20);
                    }

                    if (job->ps.run &&
                        !job->ps.seek_req &&
                        !job->ps.seek_time_req) {

                        AVFrame *dst =
                            job->ps.v_queue[job->ps.v_windex].yuv_frame;
                        int frame_ok = 0;

                        if (job->ps.sws_ctx) {
                            int need_alloc =
                                !dst->buf[0] ||
                                dst->format != AV_PIX_FMT_YUV420P ||
                                dst->width != job->ps.v_ctx->width ||
                                dst->height != job->ps.v_ctx->height;

                            if (need_alloc) {
                                av_frame_unref(dst);
                                dst->format = AV_PIX_FMT_YUV420P;
                                dst->width = job->ps.v_ctx->width;
                                dst->height = job->ps.v_ctx->height;

                                if (av_frame_get_buffer(dst, 32) >= 0)
                                    frame_ok = 1;
                            } else if (av_frame_make_writable(dst) >= 0) {
                                frame_ok = 1;
                            }

                            if (frame_ok) {
                                int scaled = sws_scale(
                                    job->ps.sws_ctx,
                                    (const uint8_t * const *)frame->data,
                                    frame->linesize,
                                    0,
                                    frame->height,
                                    dst->data,
                                    dst->linesize
                                );

                                if (scaled <= 0)
                                    frame_ok = 0;
                            }
                        } else {
                            av_frame_unref(dst);

                            if (av_frame_ref(dst, frame) >= 0)
                                frame_ok = 1;
                        }

                        if (frame_ok) {
                            job->ps.v_queue[job->ps.v_windex].pts = vpts;
                            job->ps.v_windex =
                                (job->ps.v_windex + 1) % VIDEO_QUEUE_SIZE;
                            job->ps.v_size++;
                            SDL_CondSignal(job->ps.v_cond);
                        }
                    }

                    SDL_UnlockMutex(job->ps.v_mutex);
                    av_frame_unref(frame);
                }
            }
        }

        av_packet_unref(pkt);

        if (job->ps.current_pos_sec >= job->ps.dvd_ctx.total_duration_sec)
            break;
    }

    // Flush the video decoder (v_ctx)
    if (job->ps.v_ctx != NULL && job->ps.v_idx >= 0) {
        avcodec_send_packet(job->ps.v_ctx, NULL);
        while (avcodec_receive_frame(job->ps.v_ctx, frame) == 0) {
            av_frame_unref(frame);
        }
    }

    // Flush the audio decoder (a_ctx)
    if (job->ps.a_ctx != NULL && job->ps.a_idx >= 0) {
        avcodec_send_packet(job->ps.a_ctx, NULL);
        while (avcodec_receive_frame(job->ps.a_ctx, frame) == 0) {
            av_frame_unref(frame);
        }
    }

cleanup:

    /*
     * Do not destroy audio_mutex or the video queue synchronization objects
     * until the application has stopped the audio callback's use of this
     * PlayerState and stopped the video consumer. The shared SDL audio device
     * itself remains open for the lifetime of the application.
     *
     * If g_dvd_audio is read by the audio callback, the application should
     * detach it under SDL_LockAudioDevice()/SDL_UnlockAudioDevice() before
     * destroying audio_mutex. That device-level coordination belongs at the
     * point where the application ends this DVD session.
     */
    /*
     * The SDL audio device belongs to the application and stays open.
     * Locking it waits for an in-progress callback and prevents the callback
     * from reading g_dvd_audio while we detach this DVD PlayerState.
     */

    av_freep(&job->ps.dvd_ctx.out_buf);
    job->ps.dvd_ctx.out_buf_size = 0;

    if (job->ps.audio_dev)
        SDL_LockAudioDevice(job->ps.audio_dev);

    if (g_dvd_audio == &job->ps)
        g_dvd_audio = NULL;

    if (job->ps.audio_dev)
        SDL_UnlockAudioDevice(job->ps.audio_dev);

    dvd_cleanup(job);

    av_frame_free(&frame);
    av_packet_free(&pkt);

    return thread_result;
}

