#ifndef PLAYER_H
#define PLAYER_H

#include <SDL2/SDL.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <dvdnav/dvdnav.h>
#include <dvdread/nav_read.h>

#define VIDEO_QUEUE_SIZE 24
//#define VIDEO_QUEUE_SIZE 60

#define AUDIO_RING_SIZE (192000 * 3) // 3-second buffer so the audio never hits the ceiling

#define MAX_CHAPTERS 256

#define KHZ90   90000ULL            // Duration of each chapter in 90 kHz ticks

typedef struct {
    dvdnav_t *nav;
    int current_title;
    int current_chapter;
    int total_chapters;

    // Array containing the start time (in seconds) for each chapter [0 .. total_chapters-1]
    int chapter_times[MAX_CHAPTERS];
    int total_duration_sec;

    int     has_prev_vobu;
    int     pending_discont;
    int64_t new_vobu_s_ptm;
    int64_t prev_vobu_e_ptm;
    int64_t cell_pg_start;
    uint8_t *out_buf;
    unsigned int out_buf_size;

} DvdNavCtx;

typedef struct {
    AVFrame *yuv_frame;
    double pts;
} VideoPicture;

typedef struct {
    // DVD & FFmpeg
    DvdNavCtx dvd_ctx;
    AVIOContext *avio_ctx;
    AVFormatContext *fmt_ctx;
    int v_idx;
    int a_idx;
    AVCodecContext *v_ctx;
    AVCodecContext *a_ctx;
    struct SwsContext *sws_ctx;
    SwrContext *swr_ctx;

    // SDL Audio
    SDL_AudioDeviceID audio_dev;
    double audio_clock;
    SDL_mutex *audio_mutex;

    // Thread-safe video queue (ring buffer)
    VideoPicture v_queue[VIDEO_QUEUE_SIZE];
    int v_rindex;
    int v_windex;
    int v_size;
    SDL_mutex *v_mutex;
    SDL_cond *v_cond;

    int out_freq;               // Assigned to configParams->obtained.freq
    int out_channels;           // Assigned to configParams->obtained.channels
    int bytes_per_sec;          // out_freq * out_channels * 2 (for S16)

    uint8_t audio_ring[AUDIO_RING_SIZE];
    int a_rindex;
    int a_windex;
    int a_avail;                // Number of bytes ready for playback
    int is_open;
    SDL_atomic_t is_in_menu;
    Uint64 last_cb_ticks;       // Timestamp of when audio_callback last retrieved audio

    char title[80];
    char duration[80];

    int last_tracked_chapter;

    double video_start_pts;
    int has_video_start;
    double audio_start_pts;
    int has_audio_start;
    int first_frame_drawn;

    uint64_t *times;

    double video_sync_offset;   // Calculated video delay in seconds

    // Steering flags and time position
    volatile int run;
    volatile int paused;
    volatile int init_failed;
    volatile int seek_req;
    volatile int seek_direction;
    volatile int seek_time_req;         // Set to 1 to seek to seek_target_sec
    volatile double seek_target_sec;    // Target time in seconds
    volatile int angle_req;             // Handle camera angle change
    volatile int current_pos_sec;       // Updated every second (for progress bar)

    int    has_last_vpts;
    double last_raw_vpts;
    double last_out_vpts;
    double video_pts_offset;

} PlayerState;

typedef struct {
    dvdnav_t *dvdnav;
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    AVCodecContext *dec_ctx;
    AVFrame *frame;
    int tex_w;
    int tex_h;
    int dvd_w;
    int dvd_h;
    SDL_Rect dst_rect;
    int win_w;
    int win_h;
    int in_still_frame;
    int jumped_to_menu;
    int title_selected;
    int title;
    int part;
    int quit;
    int failed_cnt;
    int debug;
} PlayerState_menu;

#endif
