/*
 * extSpeedometer.c
 *
 *  Copyright (C) 2018-2027 by Erland Hedman <erland@hedmanshome.se>
 *
 * Common helper functions for sdlSpeedometer.c
 */
#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <poll.h>
#include <libswscale/swscale.h>
#include "fplaydSpeedometer.h"
#include <libbluray/bluray.h>
#include <libbluray/meta_data.h>
#include <libbluray/log_control.h>
#include "sdlSpeedometer.h"

void draw_textc(SDL_Renderer *r, TTF_Font *font, const char *txt, int x, int y, int l, SDL_Color c)
{
    if (txt == NULL || !strlen(txt))
        return;

    SDL_Surface *s = TTF_RenderUTF8_Blended(font, txt, c);
    if (!s)
        return;

    if (c.a == 0) {
        c = (SDL_Color){255, 255, 255, 255};
    }

    SDL_Texture *t = SDL_CreateTextureFromSurface(r, s);
    if (!t) {
        SDL_FreeSurface(s);
        return;
    }

    SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);

    int dx = x;

    switch (l) {
        case 1: // Right aligned
            dx -= s->w;
            break;

        case 2: // Center aligned
            dx -= s->w / 2;
            break;

        case 0: // Left aligned
        default:
            break;
    }

    SDL_Rect d = { dx, y, s->w, s->h };

    SDL_RenderCopy(r, t, NULL, &d);

    SDL_FreeSurface(s);
    SDL_DestroyTexture(t);
}


void draw_text(SDL_Renderer *r, TTF_Font *font, const char *txt, int x, int y)
{
    draw_textc(r, font, txt, x, y, 0, (SDL_Color){0,0,0,255});
}

// Prepare for a new playlist - doMedia()
void doVaClean(sdl2_app *sdlApp)
{
    // Keep this one
    int search = sdlApp->conf->playlist.search;

    if (!sdlApp->conf->playlist.count) {
        memset(&sdlApp->conf->playlist, 0 , sizeof(Playlist));
        return;
    }

    for (size_t i = 0; i < sdlApp->conf->playlist.count; i++) {
        free(sdlApp->conf->playlist.files[i]);

    if (sdlApp->conf->playlist.track_no[i] > 0 && sdlApp->conf->playlist.titles[i] != NULL)
        {
            //printf("REMOVE=%s %ld\n", sdlApp->conf->playlist.titles[i], i);
            free(sdlApp->conf->playlist.titles[i]);
        }
    }

    free(sdlApp->conf->playlist.files);
    free(sdlApp->conf->playlist.titles);

    memset(&sdlApp->conf->playlist, 0 , sizeof(Playlist));

    sdlApp->conf->playlist.search = search;
}

// A DVD Menu System funktion - doMedia()
static void render_video_frame(PlayerState_menu *ps, AVFrame *f) {
    if (!f || f->width <= 0 || f->height <= 0) return;

    if (!ps->texture || ps->tex_w != f->width || ps->tex_h != f->height) {
        if (ps->texture) SDL_DestroyTexture(ps->texture);

        ps->tex_w = f->width;
        ps->tex_h = f->height;
        ps->dvd_w = f->width;
        ps->dvd_h = f->height;

        ps->texture = SDL_CreateTexture(ps->renderer, SDL_PIXELFORMAT_IYUV,
                                        SDL_TEXTUREACCESS_STREAMING, ps->tex_w, ps->tex_h);
        if (ps->texture  == NULL) {
            if (ps->debug) printf("Failed to crete texture: %s\n", SDL_GetError());
            return;
        }

        float target_aspect = 16.0f / 9.0f;
        int draw_h = ps->win_h;
        int draw_w = (int)(draw_h * target_aspect);
        if (draw_w > ps->win_w) {
            draw_w = ps->win_w;
            draw_h = (int)(draw_w / target_aspect);
        }
        ps->dst_rect.w = draw_w;
        ps->dst_rect.h = draw_h;
        ps->dst_rect.x = (ps->win_w - draw_w) / 2;
        ps->dst_rect.y = (ps->win_h - draw_h) / 2;
    }

    SDL_UpdateYUVTexture(ps->texture, NULL,
                         f->data[0], f->linesize[0],
                         f->data[1], f->linesize[1],
                         f->data[2], f->linesize[2]);

    SDL_RenderClear(ps->renderer);
    SDL_RenderCopy(ps->renderer, ps->texture, NULL, &ps->dst_rect);
    SDL_RenderPresent(ps->renderer);
    SDL_PumpEvents();
    SDL_Delay(40);
}

// A DVD Menu System funktion - doMedia()
static int map_touch_to_dvd(PlayerState_menu *ps, float tx, float ty, int *out_x, int *out_y) {
    int sx = (int)(tx * ps->win_w);
    int sy = (int)(ty * ps->win_h);

    if (sx < ps->dst_rect.x || sx >= ps->dst_rect.x + ps->dst_rect.w ||
        sy < ps->dst_rect.y || sy >= ps->dst_rect.y + ps->dst_rect.h) {
        return 0;
    }

    float rx = (float)(sx - ps->dst_rect.x) / (float)ps->dst_rect.w;
    float ry = (float)(sy - ps->dst_rect.y) / (float)ps->dst_rect.h;
    *out_x = (int)(rx * ps->dvd_w);
    *out_y = (int)(ry * ps->dvd_h);

    return 1;
}

// A DVD Menu System funktion - doMedia()
static void poll_sdl_events(PlayerState_menu *ps) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {

        if (e.type == SDL_QUIT || (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)) {
            ps->quit = 1;
        } else if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN) {

            double e_x = 0.0f;
            double e_y = 0.0f;

            if (e.type == SDL_FINGERDOWN) {
                e_x = e.tfinger.x;
                e_y = e.tfinger.y;
            } else if (e.type == SDL_MOUSEBUTTONDOWN) {
                e_x = (double)e.button.x / (double)ps->win_w;
                e_y = (double)e.button.y / (double)ps->win_h;
            }


            int dvd_x = 0, dvd_y = 0;
            if (map_touch_to_dvd(ps, e_x, e_y, &dvd_x, &dvd_y)) {
                pci_t *pci = dvdnav_get_current_nav_pci(ps->dvdnav);

                if (pci && pci->hli.hl_gi.btn_ns > 0) {
                    if (dvdnav_mouse_select(ps->dvdnav, pci, dvd_x, dvd_y) == DVDNAV_STATUS_OK) {
                        if (ps->debug) printf("Touch hit the menu button near the DVD (%d, %d)\n", dvd_x, dvd_y);
                        dvdnav_mouse_activate(ps->dvdnav, pci, dvd_x, dvd_y);
                        if (ps->in_still_frame) {
                            dvdnav_still_skip(ps->dvdnav);
                            ps->in_still_frame = 0;
                        }
                    }
                } else {
                    if (ps->debug) printf("Touch -> Jumps to DVD Title/Root Menu\n");
                    if (ps->in_still_frame) {
                        dvdnav_still_skip(ps->dvdnav);
                        ps->in_still_frame = 0;
                    }
                    if (dvdnav_menu_call(ps->dvdnav, DVD_MENU_Title) != DVDNAV_STATUS_OK) {
                        dvdnav_menu_call(ps->dvdnav, DVD_MENU_Root);
                    }
                }
            }
        }
    }
}

// A DVD Menu System funktion - doMedia()
static int dvd_read_packet(void *opaque, uint8_t *avio_buf, int buf_size) {
    PlayerState_menu *ps = (PlayerState_menu *)opaque;
    uint8_t sector[DVD_VIDEO_LB_LEN];

    while (!ps->quit) {
        poll_sdl_events(ps);

        // Return EOF immediately for still images so that FFmpeg does not block
        if (ps->in_still_frame) {
            return AVERROR_EOF;
        }

        int event = 0, len = 0;
        if (dvdnav_get_next_block(ps->dvdnav, sector, &event, &len) != DVDNAV_STATUS_OK) {
            return AVERROR_EOF;
        }

        switch (event) {
            case DVDNAV_BLOCK_OK:
                if (!ps->jumped_to_menu) {
                    ps->jumped_to_menu = 1;
                    pci_t *pci = dvdnav_get_current_nav_pci(ps->dvdnav);
                    if (!pci || pci->hli.hl_gi.btn_ns == 0) {
                        if (ps->debug) printf("DVDNAV: Jumps directly to Title/Root Menu!\n");
                        if (dvdnav_menu_call(ps->dvdnav, DVD_MENU_Title) != DVDNAV_STATUS_OK) {
                            dvdnav_menu_call(ps->dvdnav, DVD_MENU_Root);
                        }
                        break;
                    }
                }
                if (len > buf_size) len = buf_size;
                memcpy(avio_buf, sector, len);
                return len;

            case DVDNAV_STILL_FRAME: {
                dvdnav_still_event_t *still = (dvdnav_still_event_t *)sector;
                if (ps->debug) printf("DVDNAV: Still frame (length=%d)\n", still->length);
                if (still->length == 0xFF) {
                    ps->in_still_frame = 1;
                    if (buf_size >= 20) {
                        memset(avio_buf, 0, 20);
                        avio_buf[0]  = 0x00; avio_buf[1]  = 0x00;
                        avio_buf[2]  = 0x01; avio_buf[3]  = 0xBA;
                        avio_buf[4]  = 0x44;
                        avio_buf[13] = 0xF8;
                        avio_buf[14] = 0x00; avio_buf[15] = 0x00;
                        avio_buf[16] = 0x01; avio_buf[17] = 0xB9;
                        return 20;
                    }
                } else {
                    dvdnav_still_skip(ps->dvdnav);
                }
                break;
            }

            case DVDNAV_WAIT:
                if (ps->dec_ctx != NULL && avcodec_is_open(ps->dec_ctx) && ps->frame != NULL) {
                    // Force the FFmpeg decoder to output the final menu image
                    avcodec_send_packet(ps->dec_ctx, NULL);
                    while (avcodec_receive_frame(ps->dec_ctx, ps->frame) == 0) {
                        render_video_frame(ps, ps->frame);
                    }
                    avcodec_flush_buffers(ps->dec_ctx);
                }

                dvdnav_wait_skip(ps->dvdnav);
                if (ps->failed_cnt++ > 200) {
                    ps->quit = 1;
                    return AVERROR_EOF;
                }
                break;

            case DVDNAV_HIGHLIGHT: {
                dvdnav_highlight_event_t *hl = (dvdnav_highlight_event_t *)sector;
                if (ps->debug) printf("DVDNAV: Menu active! Button %d selected (area: %d,%d -> %d,%d)\n", \
                    hl->buttonN, hl->sx, hl->sy, hl->ex, hl->ey);
                break;
            }

            case DVDNAV_HOP_CHANNEL:
            case DVDNAV_CELL_CHANGE:
            case DVDNAV_VTS_CHANGE:
                if (ps->dec_ctx) avcodec_flush_buffers(ps->dec_ctx);

                // Has the VM now left the menus and entered an actual episode/title (VTS Title domain)?
                if (ps->jumped_to_menu && dvdnav_is_domain_vts(ps->dvdnav)) {

                    dvdnav_current_title_info(ps->dvdnav, &ps->title, &ps->part);

                    ps->title_selected = 1;
                    return AVERROR_EOF; // Abort av_read_frame() immediately so that the menu loop terminates!
                }
                break;

            case DVDNAV_STOP:
                if (ps->debug) printf("DVDNAV: Stop\n");
                ps->quit = 1;
                return AVERROR_EOF;

            default:
                break;
        }
    }
    return AVERROR_EOF;
}

// Silent DVD NAV Log
static void silent_dvdnav_log(void *priv, dvdnav_logger_level_t level,
                              const char *fmt, va_list args)
{
    (void)priv;
    (void)level;
    (void)fmt;
    (void)args;
}

/* -------------------------------------------------- */
/* Functions for the DVD Menu System                  */
/* -------------------------------------------------- */
int do_dvd_menu(SDL_Renderer *renderer, DecoderJob *job, int win_w, int win_h)
{
    int rval = 1;

    char filename[PATH_MAX];
    snprintf(filename, sizeof(filename), "%s%s", job->filepath, job->filename);

    AVPacket *pkt = NULL;
    AVIOContext *avio_ctx  = NULL;
    AVFormatContext *fmt_ctx = NULL;
    uint8_t *avio_buf = NULL;

    static PlayerState_menu ps;

    memset(&ps, 0 , sizeof(ps));

    ps.debug = 0;

    ps.renderer = renderer;
    ps.win_w = win_w;
    ps.win_h = win_h;

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);
    SDL_RenderPresent(renderer);
    SDL_PumpEvents();

    dvdnav_logger_cb log_cb = { .pf_log = silent_dvdnav_log };

    if(!dvdnav_open2(&ps.dvdnav, NULL, ps.debug==1? NULL : &log_cb, job->is_ifo == 1? job->filepath : filename)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to open DVD NAV %s",
            job->is_ifo == 1? job->filepath : filename);
        goto clean;
    }

    dvdnav_set_region_mask(ps.dvdnav, 0xFF);

    const char *env_lang = getenv("LANG");
    char dvd_lang[3] = "en";

    if (env_lang != NULL && strlen(env_lang) >= 2 &&
        env_lang[0] >= 'a' && env_lang[0] <= 'z' &&
        env_lang[1] >= 'a' && env_lang[1] <= 'z') {

        dvd_lang[0] = env_lang[0];
        dvd_lang[1] = env_lang[1];
        dvd_lang[2] = '\0';
    }

    dvdnav_menu_language_select(ps.dvdnav, dvd_lang);

    const int avio_buf_size = DVD_VIDEO_LB_LEN * 16;
    avio_buf = (uint8_t *)av_malloc(avio_buf_size);
    avio_ctx = avio_alloc_context(avio_buf, avio_buf_size, 0, &ps, dvd_read_packet, NULL, NULL);

    fmt_ctx = avformat_alloc_context();
    fmt_ctx->pb = avio_ctx;
    fmt_ctx->probesize = 256 * 1024;
    fmt_ctx->max_analyze_duration = 250000;

    const AVInputFormat *fmt = av_find_input_format("mpeg");

    if (avformat_open_input(&fmt_ctx, NULL, fmt, NULL) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to open avformat_open_input");
        goto clean;
    }
    avformat_find_stream_info(fmt_ctx, NULL);

    int video_stream_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    if (video_stream_idx < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Did not find any video stream in the ISO file");
        goto clean;
    }

    AVCodecParameters *codecpar = fmt_ctx->streams[video_stream_idx]->codecpar;
    const AVCodec *codec = avcodec_find_decoder(codecpar->codec_id);
    ps.dec_ctx = avcodec_alloc_context3(codec);
    if (!ps.dec_ctx) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to avcodec_alloc_context3");
        goto clean;
    }
    avcodec_parameters_to_context(ps.dec_ctx, codecpar);
    avcodec_open2(ps.dec_ctx, codec, NULL);

    ps.frame = av_frame_alloc();

    if (!ps.frame) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to av_frame_alloc");
        goto clean;
    }
    pkt = av_packet_alloc();
    if (!pkt) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to av_packet_alloc");
        goto clean;
    }

    if (ps.in_still_frame) {
        while (av_read_frame(fmt_ctx, pkt) >= 0) {
            if (fmt_ctx->streams[pkt->stream_index]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                if (avcodec_send_packet(ps.dec_ctx, pkt) == 0) {
                    while (avcodec_receive_frame(ps.dec_ctx, ps.frame) == 0) {
                        render_video_frame(&ps, ps.frame);
                    }
                }
            }
            av_packet_unref(pkt);
            if (ps.texture) break;
        }
        avcodec_send_packet(ps.dec_ctx, NULL);
        while (avcodec_receive_frame(ps.dec_ctx, ps.frame) == 0) {
            render_video_frame(&ps, ps.frame);
        }
        avcodec_flush_buffers(ps.dec_ctx);
    }

    const AVCodec *new_codec = NULL;

    int current_video_stream = video_stream_idx;

     while (!ps.quit && !ps.title_selected) {
        if (ps.in_still_frame) {
            poll_sdl_events(&ps);
            if (!ps.in_still_frame && fmt_ctx->pb) {
                fmt_ctx->pb->eof_reached = 0;
                fmt_ctx->pb->error = 0;
            }
            if (ps.texture) {
                SDL_RenderClear(renderer);
                SDL_RenderCopy(renderer, ps.texture, NULL, &ps.dst_rect);
                SDL_RenderPresent(renderer);
            }
            SDL_Delay(20);
            continue;
        }

        int ret = av_read_frame(fmt_ctx, pkt);
        if (ret < 0) {
            if (ps.in_still_frame) continue;
            break;
        }

        AVStream *st = fmt_ctx->streams[pkt->stream_index];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (pkt->stream_index != current_video_stream) {
                current_video_stream = pkt->stream_index;
                avcodec_free_context(&ps.dec_ctx);
                ps.dec_ctx = NULL;
                new_codec = avcodec_find_decoder(st->codecpar->codec_id);
                if (!new_codec) {
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to avcodec_find_decoder");
                    goto clean;
                }

                ps.dec_ctx = avcodec_alloc_context3(new_codec);
                if (!ps.dec_ctx) {
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia) DVD MENU: Failed to avcodec_alloc_context3");
                    goto clean;
                }

                avcodec_parameters_to_context(ps.dec_ctx, st->codecpar);
                avcodec_open2(ps.dec_ctx, new_codec, NULL);
            }

            if (avcodec_send_packet(ps.dec_ctx, pkt) == 0) {
                while (avcodec_receive_frame(ps.dec_ctx, ps.frame) == 0) {
                    render_video_frame(&ps, ps.frame);
                }
                if (ps.in_still_frame) {
                    avcodec_send_packet(ps.dec_ctx, NULL);
                    while (avcodec_receive_frame(ps.dec_ctx, ps.frame) == 0) {
                        render_video_frame(&ps, ps.frame);
                    }
                    avcodec_flush_buffers(ps.dec_ctx);
                }
            }
        }
        av_packet_unref(pkt);
        poll_sdl_events(&ps);
    }

    if (ps.debug) printf("DVDNAV: Episode selected! Title %d, Chapter %d -> Handing over to the player!\n", ps.title, ps.part);

    uint64_t duration = 0;
    int angle = 1;

    // Retrieve the duration of each chapter in 90 kHz ticks and build the array of seconds for the selected title.
    job->ps.dvd_ctx.nav = ps.dvdnav;

    int count = dvdnav_describe_title_chapters(job->ps.dvd_ctx.nav, ps.title, &job->ps.times, &duration);
    if (count > 0 && job->ps.times != NULL) {
        job->ps.dvd_ctx.total_chapters = (count < MAX_CHAPTERS) ? count : MAX_CHAPTERS;
        uint64_t acc_ticks = 0;
      for (int i = 0; i < job->ps.dvd_ctx.total_chapters; i++) {
            job->ps.dvd_ctx.chapter_times[i] = (int)(acc_ticks / KHZ90);
            acc_ticks += job->ps.times[i];
        }
        job->ps.dvd_ctx.total_duration_sec = (int)(duration / KHZ90);
    } else {
        dvdnav_get_number_of_parts(job->ps.dvd_ctx.nav, ps.title, &job->ps.dvd_ctx.total_chapters);
    }

    dvdnav_angle_change(job->ps.dvd_ctx.nav, angle);
    job->ps.dvd_ctx.current_title = ps.title;
    job->ps.dvd_ctx.current_chapter = ps.part;

    rval = 0;

clean:
    /*
     * Close everything and let
     * the player pick up job->ps data.
     */

    if (rval) {
        job->ps.init_failed = 1;
    }

    if (ps.dec_ctx)
        avcodec_free_context(&ps.dec_ctx);

    if (ps.dvdnav)
        dvdnav_close(ps.dvdnav);

    if (ps.texture)
        SDL_DestroyTexture(ps.texture);

    if (pkt)
        av_packet_free(&pkt);

    if (ps.frame)
        av_frame_free(&ps.frame);

    if (fmt_ctx)
        avformat_close_input(&fmt_ctx);

    if (avio_ctx) {
        av_freep(&avio_ctx->buffer);
        avio_context_free(&avio_ctx);
    }

    if (ps.debug) printf("LEAVE DVD MENU %d\n", rval);

    return rval;

}

/* -------------------------------------------------- */
/* Functions for the BDMV meta data collection        */
/* -------------------------------------------------- */

// Extract the last folder name from the path as a fallback if BDMV/META lacks a title
static void get_folder_name(const char *path, char *out, size_t out_size) {
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') len--;

    const char *slash = NULL;
    for (size_t i = 0; i < len; i++) {
        if (path[i] == '/') slash = &path[i];
    }
    const char *start = slash ? (slash + 1) : path;
    size_t name_len = (path + len) - start;
    if (name_len >= out_size) name_len = out_size - 1;
    memcpy(out, start, name_len);
    out[name_len] = '\0';
}


static void print_chapters(BLURAY *bd, Playlist *pl)
{
    // Load titles (required before bd_get_main_title or bd_get_title_info)
    // TITLES_RELEVANT filters out duplicates and short menus

    pl->num_ticks = 0;

    uint32_t title_count = bd_get_titles(bd, TITLES_RELEVANT, 0);
    if (title_count == 0) {
        return;
    }

    // Find the index for the main movie (or loop through 0..title_count-1)
    int main_title_idx = bd_get_main_title(bd);
    if (main_title_idx < 0) {
        main_title_idx = 0; // Fallback till första titeln
    }

    // Retrieve the title information (angle 0 is the default)
    BLURAY_TITLE_INFO *info = bd_get_title_info(bd, main_title_idx, 0);
    if (!info) {
        return;
    }

    //printf("Playlist: %05u.mpls | Number of chapters: %u\n", info->playlist, info->chapter_count);

    int n_ticks = 0;
    // Loop through the chapters and convert 90kHz ticks into seconds.
    for (uint32_t i = 0; i < info->chapter_count; i++) {
        BLURAY_TITLE_CHAPTER *ch = &info->chapters[i];

        double start_sec = (double)ch->start / 90000.0;
        //double duration_sec = (double)ch->duration / 90000.0;

        //printf("Chapter %2u: Start = %8.3f s (Duration: %6.3f s)\n", ch->idx + 1, start_sec, duration_sec);
        // Skip first and last chapter tick.
        if (i >0 && i < info->chapter_count-1)
            pl->ticks[n_ticks++] = (int)start_sec;
    }

    pl->num_ticks = n_ticks;

    bd_free_title_info(info);
}

// Find m2ts/Blu-ray titles from a BDMV/STREAM folder
int get_m2ts_title(const char *m2ts_root, M2TsData *m2tsd)
{
    bd_set_debug_mask(0);

    BLURAY *bd = bd_open(m2ts_root, NULL);

    if (!bd) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "(doMedia) Could not open Blu-ray: %s", m2ts_root);
        return 0;
    }

    print_chapters(bd, m2tsd->pl);

    struct stat sb;

    int found = 0;

    // Retrieve disc title from BDMV/META; otherwise, use the root folder name.
    char fallback_name[256];
    char disc_title[40];

    get_folder_name(m2ts_root, fallback_name, sizeof(fallback_name));

    const META_DL *meta = bd_get_meta(bd);

    if (meta && meta->di_name && meta->di_name[0] != '\0') {
        snprintf(disc_title, sizeof(disc_title), "%s", meta->di_name);
    } else {
        snprintf(disc_title, sizeof(disc_title), "%s", fallback_name);
    }

    // Duplicate protection for .m2ts clips that appear in multiple playlists
    char seen_clips[256][16];
    int seen_count = 0;

    // Retrieve relevant playlists (filters out short menu stubs below m2ts_mintime)
    uint32_t num_titles = bd_get_titles(bd, TITLES_RELEVANT, m2tsd->m2ts_mintime);

    for (uint32_t i = 0; i < num_titles; i++)
    {
        BLURAY_TITLE_INFO *ti = bd_get_title_info(bd, i, 0);
        if (!ti) continue;

        //int total_sec = (int)(ti->duration / 90000ULL);

        // Step through the clips in the exact order specified by the playlist
        for (uint32_t c = 0; c < ti->clip_count; c++)
        {
            const char *clip_id = ti->clips[c].clip_id;

            int already_added = 0;
            for (int s = 0; s < seen_count; s++) {
                if (strcmp(seen_clips[s], clip_id) == 0) {
                    already_added = 1;
                    break;
                }
            }
            if (already_added) continue;

            if (seen_count < 256) {
                strncpy(seen_clips[seen_count++], clip_id, 15);
                seen_clips[seen_count - 1][15] = '\0';
            }

            char tmpp[1024];
            char tmpt[1024];

            snprintf(tmpp, sizeof(tmpp), "%s/BDMV/STREAM/%s.m2ts", m2ts_root, clip_id);

            stat(tmpp, &sb);
            if (sb.st_size < M2TS_MIN_SIZE)
                continue;

            snprintf(tmpt, sizeof(tmpt), "%s", disc_title);
            m2tsd->m2ts_title[found] = strdup(tmpt);

            if (ti->clip_count > 1) {

                m2tsd->m2ts_path[found] = strdup(tmpp);
            } else {

                m2tsd->m2ts_path[found] = strdup(tmpp);
            }

            found++;

            if (found >= M2TS_MAX_TITLES)
                break;

            //printf("  [%02u] %s ->   %s  count %d\n", i + 1, m2tsd->m2ts_title[found], m2tsd->m2ts_path[0], found);
        }

        bd_free_title_info(ti);

        if (found >= M2TS_MAX_TITLES)
            break;
    }

    bd_close(bd);

    return found;
}

// Clean if there was an m2ts session
void m2ts_clean(M2TsData *m2tsd)
{
    if (m2tsd->m2ts_ntitles) {
        for(int i=0; i < m2tsd->m2ts_ntitles; i++) {
            free(m2tsd->m2ts_path[i]);
            free(m2tsd->m2ts_title[i]);
        }
    }

    if (m2tsd->m2ts_path != NULL) {
        free(m2tsd->m2ts_path);
        m2tsd->m2ts_path = NULL;
    }

    if (m2tsd->m2ts_title != NULL) {
        free(m2tsd->m2ts_title);
        m2tsd->m2ts_title = NULL;
    }

    m2tsd->m2ts_ntitles = 0;
    m2tsd->pl = NULL;
    m2tsd->m2ts_mintime = M2TS_MIN_TIME;
}

// Initialize an m2ts session
void m2ts_init(M2TsData *data, Playlist *pl)
{
    data->m2ts_path  = malloc(sizeof(char *)*M2TS_MAX_TITLES);
    data->m2ts_title = malloc(sizeof(char *)*M2TS_MAX_TITLES);
    data->m2ts_mintime = M2TS_MIN_TIME;
    data->m2ts_ntitles = 0;
    data->pl = pl;
}

// Plotting aid in doEnvironment()
float auto_scale(float maxDepth)
{
    int scale = 10;

    while (scale < maxDepth)
        scale += 10;

    return scale;
}

// Abstraction layer to communicate with the NMEA2K Server
int doJl2k(int action, JL2data *data)
{

    static const char *JL_IN_FIFO = "/tmp/jl_in_cmd";
    static const char *JL_OUT_FIFO = "/tmp/jl_out_data";
    char buffer[128];
    ssize_t n;
    int rval = 0;
    struct stat st;

    if (data->jL_In_PipeFd < 0) {
        if (mkfifo(JL_IN_FIFO, 0666) < 0 && errno != EEXIST) {
             SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Failed to create fifo %s: %s", JL_IN_FIFO, SDL_GetError());
            return -1;
        }

        if (stat(JL_IN_FIFO, &st) < 0 || !S_ISFIFO(st.st_mode)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Invalid fifo path %s: %s", JL_IN_FIFO, SDL_GetError());
            return -1;
        }

        // O_RDWR ensures that the FIFO does not receive an EOF when no one is writing to it.
        data->jL_In_PipeFd = open(JL_IN_FIFO, O_RDWR | O_NONBLOCK);

        if (data->jL_In_PipeFd < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Failed to open fifo %s: %s", JL_IN_FIFO, SDL_GetError());
            return -1;
        }

        SDL_Log("(doMedia2k) Command FIFO ready");

    }

    if (data->jL_Out_PipeFd < 0) {
        if (mkfifo(JL_OUT_FIFO, 0666) < 0 && errno != EEXIST) {
             SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Failed to create fifo %s: %s", JL_OUT_FIFO, SDL_GetError());
            return -1;
        }

        if (stat(JL_OUT_FIFO, &st) < 0 || !S_ISFIFO(st.st_mode)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Invalid fifo path %s: %s", JL_OUT_FIFO, SDL_GetError());
            return -1;
        }

        data->jL_Out_PipeFd = open(JL_OUT_FIFO, O_RDWR | O_NONBLOCK);

        if (data->jL_Out_PipeFd < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Failed to open fifo %s: %s", JL_OUT_FIFO, SDL_GetError());
            return -1;
        }

        SDL_Log("(doMedia2k) Data FIFO ready");
    }

    if (data->jL_In_PipeFd < 0 || data->jL_Out_PipeFd < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Failed to manage commands to fifos - not available");
        return -1;
    }

    switch (action)
    {
        case JL_GETSTATUS: {
            data->cur_src_type = data->tot_srcs = data->cur_src_no = 0;

            snprintf(buffer, sizeof(buffer), "JL_GETSTATUS\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN))
            {
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >= 10 && !strncmp(buffer, "JL_GETSTATUS=", 13)) {

                if (sscanf(buffer+13, "%x:%u:%d", &data->cur_src_type, &data->cur_src_no, &data->tot_srcs) != 3)
                    data->cur_src_type = data->tot_srcs = data->cur_src_no = 0;
                }
            }
        }
        break;

        case JL_PING: {
            snprintf(buffer, sizeof(buffer), "JL_PING\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 3000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN)) {
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >= 9 && !strncmp(buffer, "JL_PING=1", 9)) {
                    rval = 0;
                } else rval = -1;
            } else rval = -1;
        }
        break;

        case JL_PRESET_STAT: {
            snprintf(buffer, sizeof(buffer), "JL_PRESET_STAT\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN)) {
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >= 16 && !strncmp(buffer, "JL_PRESET_STAT=1", 16)) {
                    data->preset_stat = 1;
                } else data->preset_stat = 0;
            } else data->preset_stat = 0;
        }
        break;

        case JL_GET_PRESET_SRCS: {
            snprintf(buffer, sizeof(buffer), "JL_GET_PRESET_SRCS=%d\n", data->src);
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN)) {
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >= 23 && !strncmp(buffer, "JL_GET_PRESET_SRCS=ERR", 22)) {
                    data->PresetString[0] = '\0';
                } else {
                    strncpy(data->PresetString, buffer+19, sizeof(data->PresetString));
                }
            } else data->PresetString[0] = '\0';
        }
        break;

        case JL_PLAY: {
            snprintf(buffer, sizeof(buffer), "JLPLAY\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
        }
        break;

        case JL_PAUSE: {
            snprintf(buffer, sizeof(buffer), "JLPAUSE\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
        }
        break;

        case JL_STOP: {
            snprintf(buffer, sizeof(buffer), "JL_STOP\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
        }
        break;

        case JL_NEXT: {
            snprintf(buffer, sizeof(buffer), "JL_NEXT\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
        }
        break;

        case JL_PREV: {

            snprintf(buffer, sizeof(buffer), "JL_PREV\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
        }
        break;

        case JL_VOL: {
            snprintf(buffer, sizeof(buffer), "JL_VOL=%d\n", data->vol);
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
        }
        break;

        case JL_PLAYD: {
            snprintf(buffer, sizeof(buffer), "JL_PLAYD\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN)) {
                ssize_t n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >9 && !strncmp(buffer, "JL_PLAYD=", 9)) {
                    strncpy(data->buffer, buffer+9, sizeof(data->buffer));
                    rval = 0;
                } else rval = -1;
            }
        }
        break;

        case JL_NNAME: {    // Ask for node namn
            snprintf(buffer, sizeof(buffer), "JL_NNAME\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN)) {
                ssize_t n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));

                if (n > 10 && !strncmp(buffer, "JL_NNAME=", 9))
                {
                    char *ptr = strrchr(buffer, '=');
                    if (++ptr != NULL && n < sizeof(data->NodeName)-1) {
                        int i = n;
                        while ((buffer[i] == ' ' || !isprint(buffer[i])) && n>= 0)
                            buffer[i--] = '\0';
                        snprintf(data->NodeName, i, "%s", ptr);
                        if (!strcasecmp(data->NodeName, "Not ready")) {
                            data->NodeName[0] = '\0';
                        }
                        rval = 0;
                    }
                }
            } else rval = -1;
        }
        break;

        case JL_SRC_COUNT: { // Ask for # srcs

            snprintf(buffer, sizeof(buffer), "JL_SRC_COUNT\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN))
            {
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >= 10 && !strncmp(buffer, "JL_SRC_COUNT=", 13)) {
                    char *p = strrchr(buffer, '=');
                    if (p != NULL && isdigit(*++p)) {
                        data->tot_srcs = atoi(p);
                    } else data->tot_srcs = 0;
                }
            } else data->tot_srcs = 0;
        }

        case JL_GET_CUR_FREQ: {

            snprintf(buffer, sizeof(buffer), "JL_GET_CUR_FREQ\n");
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN))
            { 
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer));
                if (n >= 18 && !strncmp(buffer, "JL_GET_CUR_FREQ=", 16)) {
                    char *p = strrchr(buffer, '=');
                    if (p != NULL && isdigit(*++p)) {
                        data->fr_cur = atof(p);
                    } else data->fr_cur = 0.0f;
                }
            } else data->fr_cur = 0.0f;
        }
        break;

        case JL_SRC: {  // One srcs return

            snprintf(buffer, sizeof(buffer), "JL_SRC=%d\n", data->src);
            write(data->jL_In_PipeFd, buffer, strlen(buffer));

            struct pollfd pfd = { .fd = data->jL_Out_PipeFd, .events = POLLIN };
            int ret = poll(&pfd, 1, 1000);

            memset(buffer, 0, sizeof(buffer));
            if (ret > 0 && (pfd.revents & POLLIN))
            {
                n = read(data->jL_Out_PipeFd, buffer, sizeof(buffer) - 1);

                if (n >= 10 && !strncmp(buffer, "JL_SRC=", 7)) {
                    char *p = strrchr(buffer, '=');
                    if (p != NULL && isascii((unsigned char)*++p)) {
                        buffer[strcspn(buffer, "\r\n")] = '\0';
                        strncpy(data->src_string, buffer + 7, sizeof(data->src_string) - 1);
                        data->src_string[sizeof(data->src_string) - 1] = '\0';
                    } else {
                        data->src_string[0] = '\0';
                    }
                }
            } else {
                data->src_string[0] = '\0';
            }
        }
        break;

        case JL_SSRCS: {    // One srcs set
            int sourceType = data->dev_srcs[data->src].sourceType;
            int sourceNumber = data->dev_srcs[data->src].sourceNumber;
            snprintf(buffer, sizeof(buffer), "JL_SSRCS=%x:%x:1\n", sourceType, sourceNumber);
            rval = write(data->jL_In_PipeFd, buffer, strlen(buffer));
            data->cur_src_type = sourceType;
        }
        break;

    }

    if (rval < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) FIFO command Failed %s", SDL_GetError());
    }

    return rval;
}

// For doEnvironment()
float auto_scale_p(float maxVal)
{
    if(maxVal <= 50) return 50;
    if(maxVal <= 500) return 500;
    return 1000;
}

// Text rendering for doVideo()
SDL_Texture* renderText(SDL_Renderer *r, TTF_Font *font, const char *msg,
                        SDL_Color color, SDL_Rect *rect)
{
    SDL_Surface *surf = TTF_RenderUTF8_Blended(font, msg, color);
    SDL_Texture *tex = SDL_CreateTextureFromSurface(r, surf);

    rect->w = surf->w;
    rect->h = surf->h;

    SDL_FreeSurface(surf);
    return tex;
}

// Radio buttons for doVideo()
void drawRadio(SDL_Renderer *r, RadioButton *b, int selected)
{
    SDL_RenderDrawRect(r, &b->circle);

    if(selected)
    {
        SDL_Rect dot = {
            b->circle.x + 5,
            b->circle.y + 5,
            b->circle.w - 10,
            b->circle.h - 10
        };
        SDL_RenderFillRect(r, &dot);
    }

    SDL_RenderCopy(r, b->text, NULL, &b->text_rect);
}

//  Globael Volume controls
void set_alsa_volume(sdl2_app *sdlApp, float percent)
{
    long volume = sdlApp->conf->snd_minv + (long)((sdlApp->conf->snd_maxv - sdlApp->conf->snd_minv) * percent);

    snd_mixer_selem_set_playback_volume_all(sdlApp->conf->elem, volume);
}

float get_current_volume(sdl2_app *sdlApp)
{
    long volume;
    snd_mixer_selem_get_playback_volume(sdlApp->conf->elem, SND_MIXER_SCHN_FRONT_LEFT, &volume);

    return (double)(volume - sdlApp->conf->snd_minv) / (sdlApp->conf->snd_maxv - sdlApp->conf->snd_minv);
}

/* -------------------------------------------------- */
/* Functions for the ALSA Equalizer                   */
/* -------------------------------------------------- */

static float alsa_to_db_float(int alsa_val) {
    return ((float)alsa_val * 72.0f / 100.0f) - 48.0f;
}

// Writes a new value (0–100) to both the left and right channels for the selected band
static void set_alsaequal_band(AlsaEqual *eq, int band, int value)
{
    if (!eq->handle || band < 0 || band >= eq->band_count || !eq->bands[band]) return;

    if (value < 0) value = 0;
    if (value > 100) value = 100;

    snd_mixer_selem_set_playback_volume_all(eq->bands[band], (long)value);
}

// Static pre-sets for the ALSA equalizer.
static int eq_pop[2][10] = {
    { -1,  2,  4,  3,  0, -1,  1,  3,  4,  3 }, // dB
    { 65, 69, 72, 71, 67, 65, 68, 71, 72, 71 }  // alsaequal (0-100)
};

static int eq_rock[2][10] = {
    {  4,  3,  2, -1, -2, -1,  1,  3,  4,  4 }, // dB
    { 72, 71, 69, 65, 64, 65, 68, 71, 72, 72 }  // alsaequal (0-100)
};

static int eq_jazz[2][10] = {
    {  2,  2,  1,  1, -1, -1,  0,  1,  2,  3 }, // dB
    { 69, 69, 68, 68, 65, 65, 67, 68, 69, 71 }  // alsaequal (0-100)
};

static  int (*eq_presets[3])[10] = {
    eq_pop,   // Index 0: Pop
    eq_rock,  // Index 1: Rock
    eq_jazz   // Index 2: Jazz
};

// Function that applies the selected genre (0 = Pop, 1 = Rock, 2 = Jazz, 3 = Flat)
static void apply_eq_preset(sdl2_app *sdlApp, int preset_index) {
    if (preset_index < 0 || preset_index > 3) return;

    if (preset_index == 3) {    // Go flat
        for (int i=0; i < sdlApp->conf->aeq.band_count; i++) {
            eq_set_band(&sdlApp->conf->aeq, i, 50);
            sdlApp->conf->aeq.levels[i] = 50;
        }
        return;
    }

    int (*selected)[10] = eq_presets[preset_index];

    for (int band = 0; band < sdlApp->conf->aeq.band_count; band++) {
        sdlApp->conf->aeq.levels[band] = selected[1][band]-15;
        eq_set_band(&sdlApp->conf->aeq, band, selected[1][band]-15);
    }
}

// Show the ALSA audio eqalizer
int doEqalizer(sdl2_app *sdlApp, const SDL_Rect *aeqR, const SDL_Event event, TTF_Font* font)
{

    int event_hndled = 0;

    SDL_Rect aeqCanvasR = *aeqR;

    SDL_Rect preSetPopR  = { aeqCanvasR.x+aeqCanvasR.w, aeqCanvasR.y+4, 42, 34 };
    SDL_Rect preSetRockR = { preSetPopR.x,preSetPopR.y+38, preSetPopR.w, preSetPopR.h };
    SDL_Rect preSetJazzR = { preSetPopR.x,preSetRockR.y+38, preSetPopR.w, preSetPopR.h };
    SDL_Rect preSetFlatR = { preSetPopR.x,preSetJazzR.y+38, preSetPopR.w, preSetPopR.h };

    SDL_Rect preSetBoxR = { aeqCanvasR.x+aeqCanvasR.w, aeqCanvasR.y, 48, aeqCanvasR.h };

    if (!sdlApp->conf->aeq.is_init) {

        sdlApp->conf->aeq.e_names = malloc(sizeof(char*) * sdlApp->conf->aeq.band_count);
        snd_mixer_elem_t *elem = *sdlApp->conf->aeq.bands;

        int band_index = 0;

        for (elem = snd_mixer_first_elem(sdlApp->conf->aeq.handle); elem != NULL; elem = snd_mixer_elem_next(elem))
        {
            char buf[10];
            if (snd_mixer_selem_has_playback_volume(elem)) {
                const char *name = snd_mixer_selem_get_name(elem);
                // 'name' now contains exactly "00. 31 Hz", "01. 63 Hz", etc.
                int freq = 0;
                const char *dot = strchr(name, '.');

                if (dot != NULL) {
                    freq = atoi(dot + 1);
                }
                snprintf(buf, sizeof(buf), "%d", freq);
                if ((dot = strchr(name, 'k')) != NULL)
                    strncat(buf, "k", sizeof(buf)-1);

                sdlApp->conf->aeq.e_names[band_index] = strdup(buf);
                band_index++;
            }
        }

        sdlApp->conf->aeq.is_init = 1;
    }

    const SDL_Rect eq_box = *aeqR;

    int padding = 4;
    int bar_width = (eq_box.w - (padding * (sdlApp->conf->aeq.band_count + 1))) / sdlApp->conf->aeq.band_count;
    static int is_dragging = 0;
    static int active_band = -1;

    if (event.type == SDL_MOUSEBUTTONDOWN && event.button.button == SDL_BUTTON_LEFT)
    {
        SDL_Point mouse_pt = { event.button.x, event.button.y };
        if (SDL_PointInRect(&mouse_pt, &eq_box)) {
            is_dragging = 1;
            int rel_x = event.button.x - eq_box.x;
            active_band = rel_x / (eq_box.w / sdlApp->conf->aeq.band_count);
            if (active_band < 0) active_band = 0;
            if (active_band >= sdlApp->conf->aeq.band_count) active_band = sdlApp->conf->aeq.band_count - 1;

            // Convert Y-position to 0–100
            int val = (int)((1.0f - ((float)(event.button.y - eq_box.y) / eq_box.h)) * 100.0f);
            if (val < 0) val = 0;
            if (val > 100) val = 100;

            sdlApp->conf->aeq.levels[active_band] = val;
            set_alsaequal_band(&sdlApp->conf->aeq, active_band, val);
            event_hndled = 1;
        }

        if (SDL_PointInRect(&mouse_pt, &preSetPopR)) {
            apply_eq_preset(sdlApp, 0); event_hndled = 1;
        } else if (SDL_PointInRect(&mouse_pt, &preSetRockR)) {
            apply_eq_preset(sdlApp, 1); event_hndled = 1;
        } else if (SDL_PointInRect(&mouse_pt, &preSetJazzR)) {
            apply_eq_preset(sdlApp, 2); event_hndled = 1;
        } else if (SDL_PointInRect(&mouse_pt, &preSetFlatR)) {
            apply_eq_preset(sdlApp, 3); event_hndled = 1;
        }

    } else if (event.type == SDL_MOUSEBUTTONUP && event.button.button == SDL_BUTTON_LEFT)
    {
        is_dragging = 0;
        active_band = -1;
        event_hndled = 1;
    } else if (event.type == SDL_MOUSEMOTION && is_dragging && active_band != -1)
    {
        int val = (int)((1.0f - ((float)(event.motion.y - eq_box.y) / eq_box.h)) * 100.0f);
        if (val < 0) val = 0;
        if (val > 100) val = 100;

        // Only update ALSA if the integer value has actually changed
        if (sdlApp->conf->aeq.levels[active_band] != val) {
            sdlApp->conf->aeq.levels[active_band] = val;
            set_alsaequal_band(&sdlApp->conf->aeq, active_band, val);
        }
        event_hndled = 1;
    } else if (event.type == SDL_MOUSEBUTTONDOWN && event.button.button == SDL_BUTTON_RIGHT)
    {
        for (int i=0; i < sdlApp->conf->aeq.band_count; i++) {
            eq_set_band(&sdlApp->conf->aeq, i, 50);
            sdlApp->conf->aeq.levels[i] = 50;
        }
        event_hndled = 1;
    }

    SDL_SetRenderDrawColor(sdlApp->renderer, 25, 25, 30, 255);

    // Draw semi-transparent gray outer rectangle
    SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(sdlApp->renderer, 128, 128, 128, 100);
    SDL_RenderFillRect(sdlApp->renderer, &eq_box);

    // Draw the 10 bars based on levels[i] (0–100)
    for (int i = 0; i < sdlApp->conf->aeq.band_count; i++)
    {
        char tbuf[10];

        int bar_x = eq_box.x + padding + i * (bar_width + padding)+3;
        int max_bar_h = eq_box.h - (padding * 2);

        SDL_Rect bg_bar = { bar_x, eq_box.y + padding, bar_width, max_bar_h };
        SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 55, 200);
        SDL_RenderFillRect(sdlApp->renderer, &bg_bar);

        draw_textc(sdlApp->renderer, font, sdlApp->conf->aeq.e_names[i], bar_x+18, eq_box.y+4, 2, (SDL_Color){255,255,255,255});

        int fill_h = (max_bar_h * sdlApp->conf->aeq.levels[i]) / 100;
        int fill_y = (eq_box.y + eq_box.h - padding) - fill_h;

        SDL_Rect fill_bar = { bar_x, fill_y, bar_width, fill_h };
        SDL_SetRenderDrawColor(sdlApp->renderer, 40, 210, 80, 255);
        SDL_RenderFillRect(sdlApp->renderer, &fill_bar);

        snprintf(tbuf, sizeof(tbuf), "%+.0f", alsa_to_db_float(sdlApp->conf->aeq.levels[i]+16));
        draw_textc(sdlApp->renderer, font, tbuf, bar_x+18, (eq_box.y+eq_box.h)-22, 2, (SDL_Color){255,255,255,255});
    }

    // Draw semi-transparent gray outer rectangle
    SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(sdlApp->renderer, 128, 128, 128, 100);
    SDL_RenderFillRect(sdlApp->renderer, &preSetBoxR);

    SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 60, 200);
    SDL_RenderFillRect(sdlApp->renderer, &preSetPopR);
    SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 100);
    draw_textc(sdlApp->renderer, font, "Pop", preSetPopR.x+5, preSetPopR.y+12 , 0, (SDL_Color){255,255,255,255});

    SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 60, 200);
    SDL_RenderFillRect(sdlApp->renderer, &preSetRockR);
    SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 100);
    draw_textc(sdlApp->renderer, font, "Rock", preSetRockR.x+5, preSetRockR.y+12 , 0, (SDL_Color){255,255,255,255});

    SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 60, 200);
    SDL_RenderFillRect(sdlApp->renderer, &preSetJazzR);
    SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 100);
    draw_textc(sdlApp->renderer, font, "Jazz", preSetJazzR.x+5, preSetJazzR.y+12 , 0, (SDL_Color){255,255,255,255});

    SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 60, 200);
    SDL_RenderFillRect(sdlApp->renderer, &preSetFlatR);
    SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 100);
    draw_textc(sdlApp->renderer, font, "Flat", preSetFlatR.x+5, preSetFlatR.y+12 , 0, (SDL_Color){255,255,255,255});

    return event_hndled;

}

// draw text from font matrix - doRecord()
void draw_text_r(SDL_Renderer* renderer, const char* text, int x, int y, int scale, const unsigned char font8x8[][8]) {
    SDL_Renderer *r = renderer;
    for (int i = 0; text[i] != '\0'; i++) {
        char c = text[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        for (int row = 0; row < 8; row++) {
            for (int col = 0; col < 8; col++) {
                if ((font8x8[(int)c][row] >> (7 - col)) & 1) {
                    SDL_Rect pixel = { x + (i * 8 * scale) + (col * scale), y + (row * scale), scale, scale };
                    SDL_RenderFillRect(r, &pixel);
                }
            }
        }
    }
}

// File handling for doRecord()
void load_files(rFileOpts *df_opts) {
    DIR *d = opendir(df_opts->uploadPath);
    struct dirent *dir;
    df_opts->file_count = 0;

    if (d) {
        while ((dir = readdir(d)) != NULL && df_opts->file_count < RMAX_FILES) {
            if (dir->d_name[0] != '.') {
                strncpy(df_opts->file_list[df_opts->file_count], dir->d_name, RMAX_FILENAME);
                df_opts->file_count++;
            }
        }
        closedir(d);
    }
}

// Initilize r/w file operations - doRecord()
void do_file(char *how, rFileOpts *df_opts)
{

    if (df_opts->cnm->rwMode && df_opts->cnm->pbFile != NULL) {
        return;
    }

    char filePath[RMAX_FILENAME];
    static char statusMsg[200];
    SDL_Thread *threadPLB = NULL;

    size_t len = strlen(df_opts->current_input);
    if (len > 0) {

        df_opts->cnm->rwMode = how[0] == 'r'? 1 : 2;
        snprintf(filePath, sizeof(filePath), "%s/%s", df_opts->uploadPath, df_opts->current_input);

        df_opts->cnm->pbFile = fopen(filePath, how);
        if (df_opts->cnm->pbFile != NULL) {
            if (df_opts->cnm->rwMode == 1) {    // Read
                df_opts->configParams->runPlb = 1;
                threadPLB = SDL_CreateThread(df_opts->threadPLB, "threadPLB", df_opts->configParams);
                if (NULL == threadPLB) {
                    df_opts->configParams->runPlb = 0;
                    df_opts->cnm->rwMode = 0;
                    snprintf(statusMsg, sizeof(statusMsg), "SDL_CreateThread threadPLB failed: %s", SDL_GetError());
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s", statusMsg);
                } else {
                    SDL_DetachThread(threadPLB);
                }
            }
            snprintf(statusMsg, sizeof(statusMsg), "Running NMEA file: %s(%c)", filePath, how[0]);
        } else {
            snprintf(statusMsg, sizeof(statusMsg), "Open %s (%s) failed: %s", filePath, how, SDL_GetError());
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, statusMsg);
            df_opts->cnm->rwMode = 0;
            df_opts->configParams->runPlb = 0;
        }
        load_files(df_opts);
    }
}

// Replacement for SDL_RenderDrawLine that supports arbitrary thickness - doGps()
void SDL_RenderDrawLineThick(SDL_Renderer* renderer, float x1, float y1, float x2, float y2, float thickness)
{
    // Calculate the angle and direction of the line
    float dx = x2 - x1;
    float dy = y2 - y1;
    float length = sqrtf(dx * dx + dy * dy);

    if (length == 0.0f) return; // Avoid division by zero

    // Calculate a normal vector (90 degrees to the line) with length thickness / 2
    float nx = -dy / length * (thickness / 2.0f);
    float ny = dx / length * (thickness / 2.0f);

    // Create the 4 corners for the rectangle that forms the thick line
    SDL_Vertex vertices[4];

    // Get the current color the renderer is set to
    Uint8 r, g, b, a;
    SDL_GetRenderDrawColor(renderer, &r, &g, &b, &a);
    SDL_Color color = { r, g, b, a };

    // Corners 1 & 2 (The starting point)
    vertices[0].position.x = x1 + nx; vertices[0].position.y = y1 + ny; vertices[0].color = color;
    vertices[1].position.x = x1 - nx; vertices[1].position.y = y1 - ny; vertices[1].color = color;

    // Corners 3 & 4 (The End Point)
    vertices[2].position.x = x2 + nx; vertices[2].position.y = y2 + ny; vertices[2].color = color;
    vertices[3].position.x = x2 - nx; vertices[3].position.y = y2 - ny; vertices[3].color = color;

    // Indices to connect the vertices into 2 triangles (0-1-2 and 1-2-3)
    int indices[6] = { 0, 1, 2, 1, 2, 3 };

    // Draw the thick line on the screen (hardware-accelerated)
    SDL_RenderGeometry(renderer, NULL, vertices, 4, indices, 6);
}

// Helper function for drawing a simple arrow (vector) in SDL2 - doGps()
void draw_vector_arrow(SDL_Renderer* renderer, int start_x, int start_y, int end_x, int end_y, int arrow_size)
{
    // Draw the main line of the vector yourself.
    SDL_RenderDrawLineThick(renderer, start_x, start_y, end_x, end_y, 3);

    // Calculate the angle of the line to be able to draw the arrowhead pointing backwards.
    float angle = atan2f(end_y - start_y, end_x - start_x);

    // The two rear corners of the arrowhead
    int arrow_x1 = end_x - arrow_size * cosf(angle - (float)M_PI / 6);
    int arrow_y1 = end_y - arrow_size * sinf(angle - (float)M_PI / 6);
    int arrow_x2 = end_x - arrow_size * cosf(angle + (float)M_PI / 6);
    int arrow_y2 = end_y - arrow_size * sinf(angle + (float)M_PI / 6);

    SDL_RenderDrawLineThick(renderer, end_x, end_y, arrow_x1, arrow_y1, 3);
    SDL_RenderDrawLineThick(renderer, end_x, end_y, arrow_x2, arrow_y2, 3);
}

/**
 * Renders the Vector Triangle (Current Navigation) inside the compass rose.
 *
 * This function dynamically draws a Vector Triangle (Current Triangle) to visually
 * represent the environmental forces acting on the vessel:
 *
 * - Heading Vector (Blue): Represents Heading (HDG) and Speed Through Water (STW).
 *   Shows where the bow is pointing and the boat's speed relative to the water.
 *
 * - Current Vector (Red): Represents the Set (SET) and Drift (DFT).
 *   Displays the direction the current is flowing toward and its speed.
 *
 * - Course Vector (Green): The resultant vector representing Course Over Ground (COG)
 *   and Speed Over Ground (SOG). This is the actual track and speed relative to the earth.
 *
 * - Drift Angle (CRX): Displays the angular difference between where the boat is
 *   heading and where it is actually moving (Heading vs COG) to Port (PRT) or Starboard (STB).
 */

// Drawing the power triangle in a nautical style - doGps()
void draw_vector_triangle(SDL_Renderer* renderer, int center_x, int center_y, int radius,
                        float hdg, float stw, float cog, float sog, float set, float dft)
{
    // Scaling factor: Determines how many pixels correspond to 1 knot.
    // We base this on the assumption that the maximum speed (e.g., SOG or STW) should fill approximately 80% of the radius.
    float max_speed = (stw > sog) ? stw : sog;
    if (max_speed < 1.0f) max_speed = 1.0f; // Avoid division by zero
    float scale = (radius * 0.85f) / max_speed;

    //--- PROJECT THE VECTORS ONTO SCREEN COORDINATES ---
    // Remember: 0° North is straight up (-Y in SDL), East is right (+X).

    // Water vector (HDG & STW) – Starts at the center
    float hdg_rad = hdg * ((float)M_PI / 180.0f);
    int water_end_x = center_x + (int)(stw * scale * sinf(hdg_rad));
    int water_end_y = center_y - (int)(stw * scale * cosf(hdg_rad)); // Minus pga SDL Y-axel

    // Ground Vector (COG & SOG) – Also starts at the center.
    float cog_rad = cog * ((float)M_PI / 180.0f);
    int ground_end_x = center_x + (int)(sog * scale * sinf(cog_rad));
    int ground_end_y = center_y - (int)(sog * scale * cosf(cog_rad));

    // --- 2. DRAW THE VECTORS (CURRENT TRIANGLE) ---
	SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

    // Blue Vector: WATER (Heading & Speed ​​through the water)
    SDL_SetRenderDrawColor(renderer, 52, 152, 219, 180); // Blue
    draw_vector_arrow(renderer, center_x, center_y, water_end_x, water_end_y, 20);

    // Green Vector: GROUND (COG & SOG over ground)
    SDL_SetRenderDrawColor(renderer, 46, 204, 113, 180); // Green
    draw_vector_arrow(renderer, center_x, center_y, ground_end_x, ground_end_y, 20);

    // Red vector: SET & DRIFT (Leeway/Current)
    // This vector connects the end of the water vector to the end of the ground vector.
    SDL_SetRenderDrawColor(renderer, 231, 76, 60, 180); // Red
    draw_vector_arrow(renderer, water_end_x, water_end_y, ground_end_x, ground_end_y, 12);

    // Draw a small dot in the center of the instrument
    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);
    SDL_Rect center_dot = { center_x - 2, center_y - 2, 4, 4 };
    SDL_RenderFillRect(renderer, &center_dot);
}

static float to_radians(float degrees) { return degrees * ((float)M_PI / 180.0f); }
float to_degrees(float radians) { return radians * (180.0f / (float)M_PI); }

// Function to normalize angles to 0–360 degrees - doGps()
float normalize_degrees(float deg) {
    deg = fmodf(deg, 360.0f);
    if (deg < 0.0f) deg += 360.0f;
    return deg;
}

// Vector calculation - - doGps()
Vector2D nav_to_vector(float course_deg, float speed) {
    Vector2D vec;
    float rad = to_radians(course_deg);
    vec.x = speed * sinf(rad);
    vec.y = speed * cosf(rad);
    return vec;
}

/* -------------------------------------------------- */
/* Functions for scan_directory()                     */
/* -------------------------------------------------- */

// Check file extension, case-insensitive
static int has_extension(const char *name, const char *ext)
{
    size_t name_len = strlen(name);
    size_t ext_len  = strlen(ext);

    if (name_len < ext_len)
        return 0;

    return strcasecmp(name + name_len - ext_len, ext) == 0;
}

// Check if the file is a cover image
static int is_image_file(const char *name)
{
    return has_extension(name, ".png") ||
           has_extension(name, ".jpg");
}

// Check whether the file is an av file
static int is_audio_file(const char *name)
{
    return has_extension(name, ".mp3")  ||
           has_extension(name, ".flac") ||
           has_extension(name, ".avi")  ||
           has_extension(name, ".mp4")  ||
           has_extension(name, ".m4a")  ||
           has_extension(name, ".mpg")  ||
           has_extension(name, ".mkv")  ||
           has_extension(name, ".wma")  ||
           has_extension(name, ".iso")  ||
           has_extension(name, ".m2ts") ||
           has_extension(name, ".IFO")  ||
           has_extension(name, ".wav");
}

// Create full path
static char *make_path(const char *dir, const char *name)
{
    size_t dir_len  = strlen(dir);
    size_t name_len = strlen(name);

    int add_slash = (dir_len > 0 && dir[dir_len - 1] != '/');

    char *path = malloc(dir_len + add_slash + name_len + 1);

    if (!path)
        return NULL;

    memcpy(path, dir, dir_len);

    if (add_slash)
        path[dir_len++] = '/';

    memcpy(path + dir_len, name, name_len + 1);

    return path;
}

// Add path to the results list
static int coverlist_add(CoverList *list, const char *path)
{
    char *path_copy = strdup(path);

    if (!path_copy)
        return -1;

    char **temp_paths = realloc(
        list->paths,
        (list->count + 1) * sizeof(*list->paths)
    );

    if (!temp_paths) {
        free(path_copy);
        return -1;
    }

    list->paths = temp_paths;

    SDL_Texture **temp_cover = realloc(
        list->cover,
        (list->count + 1) * sizeof(*list->cover)
    );

    if (!temp_cover) {
        free(path_copy);
        return -1;
    }

    list->cover = temp_cover;

    list->paths[list->count] = path_copy;

    list->cover[list->count] =
        IMG_LoadTexture(list->renderer, path_copy);

    // Texture may be NULL if image loading fails.
    // The path is still retained in the list.

    list->count++;

    return 0;
}

// Detach the results list
void coverlist_free(CoverList *list)
{
    if (!list)
        return;

    for (size_t i = 0; i < list->count; i++)
    {
        if (list->cover && list->cover[i]) {
            SDL_DestroyTexture(list->cover[i]);
        }

        if (list->paths && list->paths[i]) {
            free(list->paths[i]);
        }
    }

    free(list->paths);
    free(list->cover);

    list->paths = NULL;
    list->cover = NULL;
    list->count = 0;
}

// Compare directory names, ignoring "The " at the beginning
static int compare_dirs(const struct dirent **a, const struct dirent **b)
{

    const char *name_a = (*a)->d_name;
    const char *name_b = (*b)->d_name;

    // Ignore "The " prefix (case-insensitive)
    if (strncasecmp(name_a, "The ", 4) == 0)
        name_a += 4;

    if (strncasecmp(name_b, "The ", 4) == 0)
        name_b += 4;

    return strcasecmp(name_a, name_b);
}

// Filter function that selects only folders (and skips ".", ".." and $ (SMB stuff))
static int filter_dirs(const struct dirent *entry)
{

    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0 || strchr(entry->d_name, '$') != 0)
    {
        return 0;
    }

    // Quick check via d_type (works on most modern file systems, such as ext4)
    if (entry->d_type == DT_DIR) {
        return 1;
    }

    // Fallback using stat() if the file system does not support d_type (e.g., certain SMB/NFS mounts)
    if (entry->d_type == DT_UNKNOWN) {
        struct stat st;
        if (stat(entry->d_name, &st) == 0 && S_ISDIR(st.st_mode)) {
            return 1;
        }
    }

    return 0;
}

/* -------------------------------------------------- */
/* Functions for scan_directorys()                    */
/* -------------------------------------------------- */

char *scan_directorys(const int indx, const char *base_path)
{

    static char **dirs;
    static int is_init = 0;
    static int n = 0;
    static char base_pathr[PATH_MAX] = { "" };

    if (indx == -1) {   // Release all allocated dirs

        if (n <= 0) return NULL;

        for (int i = 0; i < n; i++) {
            if (dirs[i] != NULL)
                free(dirs[i]);
        }

        if (*dirs != NULL)
            free(dirs);

        is_init = n = 0;
        *base_pathr = '\0';
        return NULL;
    }

    if (indx == 1 && !is_init && base_path != NULL)
    {
        struct dirent **namelist;

        // Read in and sort the folders in the current directory (".")
        n = scandir(base_path, &namelist, filter_dirs, compare_dirs);
        if (n < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia): scandir of %s failed: %s", base_path, strerror(errno));
            return NULL;
        }

        dirs = malloc(n * sizeof(char *));
        memset(dirs, 0, (n * sizeof(char *)));
        is_init = 1;

        // Save the folders and free up allocated memory
        for (int i = 0; i < n; i++) {
            dirs[i] = strdup(namelist[i]->d_name);
            free(namelist[i]);  // Release each individual item
        }

        free(namelist); // Release the list itself
#if 0
        for (int i = 0; i < n; i++) {
            printf("%s/\n", dirs[i]);
        }
#endif
        strncpy(base_pathr, base_path, sizeof(base_pathr));
        return base_pathr;

    } else if (n != 0 || indx <= n) {
        return dirs[indx];
    }

    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia): scan_directorys - index mismatch. Expected %d, got %d", n, indx);
    return NULL;
}

// Recursive directory (function) scanning - scan for cover art
int scan_directory(const char *base_path_next, CoverList *list)
{

    static int level = 1;

    char base_path[PATH_MAX] = { "" };
    static char start_base_path[PATH_MAX] = { "" };
    DIR *dir;

    if (level == 2) {   // We only sort root folders
        snprintf(base_path, sizeof(base_path), "%s%s/", start_base_path, scan_directorys(list->index++, NULL));
        dir = opendir(base_path);
    } else {
        if (!strlen(start_base_path)) {
            strncpy(start_base_path, base_path_next, sizeof(start_base_path));
        }
        if (scan_directorys(level, base_path_next) == NULL) {
            return -1;
        }
        snprintf(base_path, sizeof(base_path), "%s", base_path_next);
        dir = opendir(base_path);
    }

    if (!dir) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia): opendir of %s failed: %s", base_path, strerror(errno));
        return 1;
    }

    struct dirent *entry;

    char **images = NULL;
    size_t image_count = 0;

    int audio_found = 0;
    int result = 0;

    while ((entry = readdir(dir)) != NULL)
    {

        if (entry->d_type == DT_UNKNOWN) {
            struct stat st;
            if (!stat(entry->d_name, &st) == 0 && S_ISDIR(st.st_mode)) {
                continue;
            }
        }

        // Skip "." and ".."
        if (strcmp(entry->d_name, ".")  == 0 ||
            strcmp(entry->d_name, "..") == 0 ||
            strchr(entry->d_name, '$') /* windows/smb */ ) {
            continue;
        }

        char *full_path = make_path(base_path, entry->d_name);

        if (!full_path) {
            result = -1;
            break;
        }

        struct stat st;

        // lstat ensures that we do not follow symbolic links
        if (lstat(full_path, &st) != 0) {
            free(full_path);
            continue;
        }

        // Recursion into subdirectories
        if (S_ISDIR(st.st_mode)) {

            level++;

            if (scan_directory(full_path, list) != 0)
                result = -1;

            free(full_path);

            if (result != 0)
                break;

            level--;

            continue;
        }

        // Ignore everything that is not a regular file
        if (!S_ISREG(st.st_mode)) {
            free(full_path);
            continue;
        }

        // Find audio files in the current directory
        if (is_audio_file(entry->d_name)) {
            audio_found = 1;
        }

        // Collect image files in the current directory
        if (is_image_file(entry->d_name) && image_count < 1) {

            char **temp = realloc(images,(image_count + 1) * sizeof(*images));

            if (!temp) {
                free(full_path);
                result = -1;
                break;
            }

            images = temp;
            images[image_count++] = full_path;

        } else {
            free(full_path);
        }
    }

    closedir(dir);

    // Add the images only if the catalog contains audio
    if (result == 0 && audio_found) {

        for (size_t i = 0; i < image_count; i++) {

            if (coverlist_add(list, images[i]) != 0) {
                result = -1;
                break;
            }
        }
    }

    // Release local image paths
    for (size_t i = 0; i < image_count; i++)
        free(images[i]);

    free(images);

    return result;
}

// Media progress bar - doMedia()
void draw_progress_bar(SDL_Renderer *renderer,
                       int x, int y, int width, int height,
                       double position, const Playlist *pl)
{
    if (pl->s_duration <= 0.0)
        return;

    // Restrict the position to a valid range
    if (position < 0.0)
        position = 0.0;

    if (position > pl->s_duration )
        position = pl->s_duration ;

    double ratio = position / pl->s_duration ;
    int progress_width = (int)(width * ratio);

    SDL_Rect background = { x, y, width, height };
    SDL_Rect progress   = { x, y, progress_width, height };

    // Background
    SDL_SetRenderDrawColor(renderer, 35, 35, 35, 255);
    SDL_RenderFillRect(renderer, &background);

    // Time played
    SDL_SetRenderDrawColor(renderer, 235, 235, 235, 255);

    if (progress_width > 0)
        SDL_RenderFillRect(renderer, &progress);

    // Marker at current position
    SDL_Rect marker = {
        x + progress_width - 2,
        y - 3,
        4,
        height + 6
    };

    SDL_SetRenderDrawColor(renderer, 255, 255, 255, 255);

    if (progress_width > 0)
        SDL_RenderFillRect(renderer, &marker);

    for (int i = 0; i < pl->num_ticks; i++)
    {
        double ratio_t = (double)pl->ticks[i] / pl->s_duration ;
        int progress_width_t = (int)(width * ratio_t);

        if ((double)pl->ticks[i] < 0.0)
            continue;

        if ((double)pl->ticks[i] > pl->s_duration )
           continue;

        SDL_Rect tick_marker = {
            x+ progress_width_t - 2,
            y - 3,
            4,
            height + 6
            };

            SDL_SetRenderDrawColor(renderer, 10, 255, 10, 255);
            SDL_RenderFillRect(renderer, &tick_marker);
    }

    // Thin frame
    SDL_SetRenderDrawColor(renderer, 20, 50, 75, 255);
    SDL_RenderDrawRect(renderer, &background);
}

static Uint64 video_start_ticks = 0;

// get_video_clock time stamps - doMedia();
double get_video_clock(void)
{
    double aclock = get_audio_clock();
    if (aclock > 0.001) {
        video_start_ticks = 0;
        return aclock; // The sound clock is ticking – use it!
    }


    // Fallback timer for cases where audio has not started or lacks `played_bytes`:
    if (video_start_ticks == 0) {
        video_start_ticks = SDL_GetTicks64();
    }
    return (double)(SDL_GetTicks64() - video_start_ticks) / 1000.0;
}

// clean up for doMedia()
void video_renderer_cleanup(VideoRenderer *vr)
{
    if (vr->yuv_frame) {
        av_frame_free(&vr->yuv_frame);
    }
    if (vr->sws_ctx) {
        sws_freeContext(vr->sws_ctx);
        vr->sws_ctx = NULL;
    }
    if (vr->texture) {
        SDL_DestroyTexture(vr->texture);
        vr->texture = NULL;
    }
}

// Aspect calculation for doMedia()
SDL_Rect calculate_aspect_rect(SDL_Rect box, int video_w, int video_h)
{
    SDL_Rect dst = box;

    if (video_w <= 0 || video_h <= 0) {
        return dst;
    }

    float box_aspect   = (float)box.w / (float)box.h;
    float video_aspect = (float)video_w / (float)video_h;

    if (video_aspect > box_aspect) {
        // The video is wider than the frame (black bars at the top/bottom)
        dst.w = box.w;
        dst.h = (int)(box.w / video_aspect);
        dst.x = box.x;
        dst.y = box.y + (box.h - dst.h) / 2;
    } /*else {
        // The video is narrower/taller than the frame (black bars on the left/right)
        dst.h = box.h;
        dst.w = (int)(box.h * video_aspect);
        dst.x = box.x + (box.w - dst.w) / 2;
        dst.y = box.y;
    } */

    return dst;
}

// Update a video frame - doMedia()
void update_video_texture(SDL_Renderer *renderer, VideoRenderer *vr,
                          VideoQueue *q, AVRational time_base, double audio_clock)
{
    AVFrame *vframe = NULL;
    double pts;

    // Skip invalid boxes and all late boxes except for the very latest one
    while ((vframe = video_queue_peek(q)) != NULL) {
        if (vframe->width <= 0 || vframe->height <= 0 || vframe->data[0] == NULL || vframe->linesize[0] <= 0) {
            video_queue_pop(q);
            continue;
        }

        pts = (vframe->pts != AV_NOPTS_VALUE) ? vframe->pts * av_q2d(time_base) : 0.0;
        if (pts > audio_clock) {
            return; //The next frame lies in the future; keep the current image.
        }

        // Check if there is already YET ANOTHER box in the queue that is also ready to be displayed
        // (This requires the queue to have at least 2 boxes remaining)
        if (q->count > 1) {
            int next_idx = (q->head + 1) % VIDEO_QUEUE_SIZE;
            AVFrame *next_frame = q->frames[next_idx];
            if (next_frame && next_frame->pts != AV_NOPTS_VALUE) {
                double next_pts = next_frame->pts * av_q2d(time_base);
                if (next_pts <= audio_clock) {
                    // The next frame should already be displayed! Discard the current one without drawing it.
                    video_queue_pop(q);
                    continue;
                }
            }
        }

        // Otherwise, vframe is the exact frame that should be displayed right now!
        break;
    }

    if (!vframe) return;

    // Create/update texture and sws_ctx as needed
    if (!vr->texture || !vr->yuv_frame ||
        vr->yuv_frame->width != vframe->width ||
        vr->yuv_frame->height != vframe->height)
    {
        video_renderer_cleanup(vr);

        int w = vframe->width;
        int h = vframe->height;
        vr->texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV,
                                        SDL_TEXTUREACCESS_STREAMING, w, h);
        vr->sws_ctx = sws_getContext(w, h, (enum AVPixelFormat)vframe->format,
                                     w, h, AV_PIX_FMT_YUV420P,
                                     SWS_BILINEAR, NULL, NULL, NULL);
        vr->yuv_frame = av_frame_alloc();
        vr->yuv_frame->format = AV_PIX_FMT_YUV420P;
        vr->yuv_frame->width  = w;
        vr->yuv_frame->height = h;
        av_frame_get_buffer(vr->yuv_frame, 32);
    }

    // Fast track if the video is already YUV420P (saves a lot of CPU)
    if (vframe->format == AV_PIX_FMT_YUV420P || vframe->format == AV_PIX_FMT_YUVJ420P) {
        SDL_UpdateYUVTexture(
            vr->texture,
            NULL,
            vframe->data[0], vframe->linesize[0],
            vframe->data[1], vframe->linesize[1],
            vframe->data[2], vframe->linesize[2]
        );
    } else {
        av_frame_make_writable(vr->yuv_frame);
        if (sws_scale(vr->sws_ctx, (const uint8_t * const *)vframe->data, vframe->linesize,
                      0, vframe->height, vr->yuv_frame->data, vr->yuv_frame->linesize) > 0)
        {
            SDL_UpdateYUVTexture(
                vr->texture,
                NULL,
                vr->yuv_frame->data[0], vr->yuv_frame->linesize[0],
                vr->yuv_frame->data[1], vr->yuv_frame->linesize[1],
                vr->yuv_frame->data[2], vr->yuv_frame->linesize[2]
            );
        }
    }

    video_queue_pop(q);
}

