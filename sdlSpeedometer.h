#ifndef SPEEDOMETER_H
#define SPEEDOMETER_H

#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_net.h>
#include <SDL2/SDL_syswm.h>

#define _POSIX_C_SOURCE 200809L

#define WATCHDOG_INTERVAL_MS 4000

#include <sqlite3.h>
#ifdef HAS_SMBUS_H
#include <i2c/smbus.h>
#endif

#include <alsa/asoundlib.h>
#include "fplaydSpeedometer.h"

#define S_TIMEOUT   4   // Invalidate current sentences after # seconds without a refresh from talker.
#define METRIC 0        // Metric units
#define US 1            // US Customary units
#define TIMEDATFMT  "%x - %H:%M %Z"

#ifdef HAS_IKONVERT_WORKAROUNDS
#define IKONVERT_RSABUG  // Fixes the rudder angle (>180 wraps around to a negative value)
#define IKONVERT_APBBUG  // Adjusts the autopilot course (>360 degrees)
#endif

// Dendent on project  https://github.com/ehedman/flowSensor
#define DIGIFLOW

#define DEF_ACOVER      "defsound.png"

// Volume slider
#define SWINDOW_WIDTH 20
#define SWINDOW_HEIGHT 300
#define SLIDER_WIDTH 20
#define SLIDER_HEIGHT 300
#define RIGHT_MARGIN 20

// Brightness slider
#define SWINDOW_WIDTH_BR 20
#define SWINDOW_HEIGHT_BR 200
#define SLIDER_WIDTH_BR 20
#define SLIDER_HEIGHT_BR 200
#define RIGHT_MARGIN_BR 13
#define BR_LOW_BR 235

// Power plot
#define PWINDOW_W 700
#define PWINDOW_H 250
#define PHISTORY 250
#define SCALE_WINDOW 50

// Depth plot
#define DWINDOW_W 800
#define DWINDOW_H 480
#define DHISTORY 300

// Video
#define VIDEO_BUFFERS 4
#define AUDIO_BUFFER_FRAMES 1024
#define FRAME_SIZE 1024

// m2ts/Blu-ray
#define M2TS_MAX_TITLES 8
#define M2TS_MIN_TIME 60
#define M2TS_MIN_SIZE 120000000

// NM2K Media
#define JL_SOURCE_MAX       10
#define JL_RD_PRESET_MAX    20
#define JL_SOURCE_AM        0x01
#define JL_SOURCE_FM        0x02
#define JL_SOURCE_WT        0x03
#define JL_SOURCE_DAB       0x04
#define JL_SOURCE_AUX       0x05
#define JL_SOURCE_USB       0x06
#define JL_SOURCE_BT        0x0B

// R/W NMEA data
#define RMAX_FILENAME 256
#define RMAX_FILES 256
#define RVISIBLE_FILES 5
#define MVISIBLE_FILES 7

// See: BerryIMU/compass_tutorial03_calibration
// Defaults if db fails
#define dmagXmax 2029
#define dmagYmax 1297
#define dmagZmax 579
#define dmagXmin -324
#define dmagYmin -1066
#define dmagZmin -1338
#define ddeclval 0.13

#define RFB_TOUCH 1

#define NMBUFF 2048

typedef struct {
    int magXmax;
    int magYmax;
    int magZmax;
    int magXmin;
    int magYmin;
    int magZmin;
    float declval;
    int coffset;
    float roffset;
    float poffset;
    float depthw;
    int rollo;
    int pitcho;
    int toledd;
    int softi;
} calibration;

typedef struct {
    int mute;
    float volume;
    int use_sw_vol;
} audUserd;

typedef struct {
    snd_mixer_t *handle;
    snd_mixer_elem_t *bands[33];
    int levels[33];
    char **e_names;
    int band_count;
    int is_present;
    int is_init;
} AlsaEqual;

typedef struct {
    int runSer;
    int runi2c;
    int runNet;
    int runVnc;
    int runAudio;
    int runTyd;
    int runPlb;
    int runPlbAlive;
    int runTcp;
	pid_t wayvncPid;
    int numThreads;
    short port;
    char server[100];
    int useWm;
    float scale;
    char ssize[50];
    int style;
    float br_percent;
    int window_w;
    int window_h;
    int vncPort;
    int doFokusCheck;
    char tty[40];
    int baud;
    int i2cFile;
    sqlite3 *conn;
    int netStat;
    int muted;
    int subTaskPID;
    int cursor;
    int ttydPID;
    snd_mixer_t *mixer;
    snd_mixer_elem_t *elem;
    long snd_minv, snd_maxv;
    int snd_useMixer;
    int snd_showMixer;
    char snd_card[60];
    char snd_card_name[256];
    AlsaEqual aeq;
    SDL_AudioDeviceID deviceId;
    SDL_AudioSpec wanted;
    SDL_AudioSpec obtained;
    AudioProps apropps;
    SDL_Thread *audioThread;
    Playlist playlist;
    char cam_url[200];
    char vid_device[60];
    char media_path[RMAX_FILENAME];
    char *klicked_media_path;
    SDL_mutex* nm_mutex;
    SDL_mutex* tcp_mutex;
    int rwfilez;
    int jumpf;
    calibration calib;
    Uint64 last_watchdog_tick;
    void *sdlApp;
    audUserd *udata;
} configuration;

enum sdlPages {
    COGPAGE = 1,
    SOGPAGE,
    DPTPAGE,
    WNDPAGE,
    GPSPAGE,
    PWRPAGE,
    VIDPAGE,
    CALPAGE,
    TSKPAGE,
    WTRPAGE
};

typedef struct {
    SDL_Window *window;
    SDL_Renderer *renderer;
    SDL_GLContext ctx;
    char *fontPath;
    char *subAppsCmd[VIDPAGE][VIDPAGE];
    char *subAppsIco[VIDPAGE][VIDPAGE];
    int nextPage;
    int curPage;
    int plotMode;
    SDL_Texture* textFieldArr[60];
    SDL_Surface* formattedSurf;
    SDL_mutex* vnc_mutex;
    Uint32 last_reset_time;
    configuration *conf;
} sdl2_app;


typedef struct {
    int run;
    float latitude;
    float longitude;
    float declination;
    char progress[200];
    int i2cFile;
} calRunner;

typedef struct {
    float pitch;
    float roll;
    float heading;
    int useScaledMag;
} mCompass;

typedef struct {
    int run;
    int mute;
    int astat;
    char snd_card[60];
    char snd_card_dev[60];
    SDL_AudioStream *hdmi_resampler;
    configuration *conf;
} audRunner;

typedef struct {
    float depthw;
    float draftw;
    float lowvoltw;
    float highcurrw;
    int turnsb;
    int turnp;
} warnings;

extern int i2cinit(int bus);
extern float i2cReadHdm(int file, calibration *calib);
extern float i2cReadPitch(calibration *calib);
extern float i2cReadRoll(int file, int dt, calibration *calib);
extern void i2creadMAG(int  m[], int file);
extern int doCog3d(sdl2_app *sdlApp);

typedef struct {
    // Dynamic data from NMEA server
    float  sog;      	// RMC (Speed Over Ground) in knots
    char    time[20];   // UTC Time
    char    date[20];   // Date
    int     rmc_tm_set; // time isset ?
    time_t  rmc_ts;     // RMC Timestamp
    time_t  rmc_nme_ts; // Got RMC
    float   sogAcc[90]; // Accumulated speed over ground
    int     sogAccIndx; // Acc indx
    int     sogAccRdy;  // Acc indx full
    int     sogAccDur;  // Round trip duration
    float   roll;       // Vessel roll (non NMEA)
    float   pitch;      // Vessel pitch (non NMEA)
    time_t  roll_i2cts; // Roll and pitch timestamp
    float   stw;        // Speed of vessel relative to the water (Knots)
    time_t  stw_ts;     // STW Timestamp
    float   dbt;        // Depth in meters
    time_t  dbt_ts;     // DBT Timestamp
    float   mtw;        // Water temperature
    time_t  mtw_ts;     // Water temperature Timestamp
    float   hdg;        // Heading
    time_t  hdg_ts;     // HDM Timestamp (nmea)
    float   cog;        // Course  over ground
    time_t  cog_ts;     // HDM Timestamp (nmea)
    float   rsa;        // Rudder angle
    time_t  rsa_ts;     // Rudder angle Timestamp
    time_t  hdg_i2cts;  // HDG Timestamp (i2c)
    time_t  xdr_ts;     // Wessel rool Timestamp
    float   vwra;       // Relative wind angle (0-180)
    float  vwta;        // True wind angle
    time_t  vwr_ts;     // Wind data Timestamp
    time_t  vwt_ts;     // True wind data Timestamp
    float   apb;        // Course bearing from AP
    time_t  apb_ts;     // APB Timestamp
    int     vwrd;       // Right or Left Heading
    float   vwrs;       // Relative wind speed knots
    float   wsAcc[90];  // Accumulated wind speed
    int     wsAccIndx;  // Acc indx
    int     wsAccRdy;   // Acc indx full
    int     wsAccDur;   // Round trip duration
    float   vwts;       // True wind speed
    char    gll[40];    // Position Latitude
    time_t  gll_ts;     // Position Timestamp
    char    glo[40];    // Position Longitude
    char    glns[2];    // North (N) or South (S)
    char    glne[2];    // East (E) or West (W)
    time_t  net_ts;     // Data valid from network

    float   cset;       // Current angle
    float   cdrift;     // Current drift
    time_t  cset_ts;    // Data valid from network

    // Sensors $P type messages
    float   volt;       // Sensor Volt
    char    volt_bank[20];  // Batery sensor bank #
    time_t  volt_ts;    // Volt Timestamp
    float   curr;       // Sensor Current
    char    curr_bank[20];  // Current sensor bank #
    time_t  curr_ts;    // Current Timestamp
    float   temp;       // Sensor Temp
    char    temp_loc[20];   // Sensor location i.e, indoor ...
    time_t  temp_ts;    // Temp Timestamp
    float   kWhp;       // Kilowatt hour - charged
    float   kWhn;       // Kilowatt hour - consumed
    time_t  startTime;  // Server's starttime
	float	logStart;   // Log start time
	float	logDist;    // Distance M trip
    float   logDistT;   // Distance M total
    int     logtReset;  // Reset total log
    int     units;      // Metric or US Customary
    int     rwMode;     // R/W playback file mode
    FILE    *pbFile;    // The playback file
    char    tcp_buff[NMBUFF];
    configuration   *conf;
    calibration     *calib;
    mCompass        *mcomp;
    // Misc
    float   declination;    // from NOAA
#ifdef DIGIFLOW
    time_t  fdate;      // Filter date
    float  tvol;        // Total consumed volume
    float  gvol;        // Grand total consumed volume
    float  tank;        // Tank Volume
    int     tds;        // TDS value
    float  ttemp;       // Water temp
#endif
} collected_nmea;

typedef struct {
    char **paths;
    size_t count;
    size_t index;
    SDL_Texture **cover;
    SDL_Renderer *renderer;
} CoverList;

typedef struct {
    SDL_Rect circle;
    SDL_Rect text_rect;
    SDL_Texture *text;
} RadioButton;

typedef struct {
    float x;
    float y;
} Vector2D;

typedef struct {
    configuration *configParams;
    collected_nmea *cnm;
    char current_input[RMAX_FILENAME];
    char *uploadPath;
    int file_count;
    char file_list[RMAX_FILES][RMAX_FILENAME];
    SDL_ThreadFunction threadPLB;
} rFileOpts;

typedef struct {
    char **m2ts_path;
    char **m2ts_title;
    int m2ts_ntitles;
    int m2ts_mintime;
    Playlist *pl;
} M2TsData;

enum jlActions {
    JL_PLAY = 1,
    JL_PAUSE,
    JL_STOP,
    JL_NEXT,
    JL_PREV,
    JL_VOL,
    JL_PLAYD,
    JL_NNAME,
    JL_SRC_COUNT,
    JL_SSRCS,
    JL_SRC,
    JL_GETSTATUS,
    JL_GET_CUR_FREQ,
    JL_PRESET_STAT,
    JL_GET_PRESET_SRCS,
    JL_PING
};

typedef struct {
     int index;
     int sourceType;
     int sourceNumber;
     char name[20];
} DevSrcs;

typedef struct {
    int count;
    int index;
    double freqMHz;
    char name[64];
} RDpreset;

typedef struct {
    int jL_In_PipeFd;
    int jL_Out_PipeFd;
    uint16_t cur_ptime;
    uint16_t tot_ptime;
    char TrackTitle[64];
    char TrackArtist[64];
    char TrackAlbum[64];
    char NodeName[64];
    char buffer[248];
    char src_string[64];
    char PresetString[128];
    int cur_src_type;
    double fr_start;
    double fr_cur;
    double fr_end;
    int preset_stat;
    int tot_presets;
    unsigned int cur_src_no;
    int tot_srcs;
    int src;
    int vol;
    DevSrcs *dev_srcs;
    Playlist pl;
} JL2data;

extern int scan_directory(const char *base_path, CoverList *list);
extern void coverlist_free(CoverList *list);
extern float auto_scale(float maxDepth);
extern float auto_scale_p(float maxVal);
extern void drawRadio(SDL_Renderer *r, RadioButton *b, int selected);
extern void doVaClean(sdl2_app *sdlApp);
extern void set_alsa_volume(sdl2_app *sdlApp, float percent);
extern float get_current_volume(sdl2_app *sdlApp);
extern void eq_set_band(AlsaEqual *eq, int band_index, long value);
extern int doEqalizer(sdl2_app *sdlApp, const SDL_Rect *aeqR, const SDL_Event event, TTF_Font* font);
extern void do_file(char *how, rFileOpts *df_opts);
extern void load_files(rFileOpts *df_opts);
extern float to_degrees(float radians);
extern float normalize_degrees(float deg);
extern Vector2D nav_to_vector(float course_deg, float speed);
extern char *scan_directorys(const int indx, const char *base_path);
extern int get_m2ts_title(const char *m2ts_root, M2TsData *m2tsd);
extern void m2ts_init(M2TsData *data, Playlist *pl);
extern void m2ts_clean(M2TsData *m2tsd);
extern int doJl2k(int action, JL2data *data);

extern void draw_textc(SDL_Renderer *r, TTF_Font *font, const char *txt,
    int x, int y, int l, SDL_Color c);
extern void draw_text(SDL_Renderer *r, TTF_Font *font, const char *txt,
    int x, int y);

extern void draw_text_r(SDL_Renderer* renderer, const char* text, int x, int y,
    int scale, const unsigned char font8x8[][8]);

extern void draw_progress_bar(SDL_Renderer *renderer, int x, int y, int width, int height,
    double position, const Playlist *pl);

extern void draw_progress_bar_r(SDL_Renderer *renderer, int x, int y, int width, int height,
    double position, const Playlist *pl);

extern void draw_vector_triangle(SDL_Renderer* renderer, int center_x, int center_y, int radius,
    float hdg, float stw, float cog, float sog, float set, float dft);

extern void SDL_RenderDrawLineThick(SDL_Renderer* renderer, float x1, float y1,
    float x2, float y2, float thickness);
extern void draw_vector_arrow(SDL_Renderer* renderer, int start_x, int start_y,
    int end_x, int end_y, int arrow_size);

extern SDL_Texture* renderText(SDL_Renderer *r, TTF_Font *font, const char *msg,
    SDL_Color color, SDL_Rect *rect);

#endif /* SPEEDOMETER_H */
