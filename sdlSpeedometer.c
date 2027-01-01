/*
 * sdlSpeedometer.c
 *
 *  Copyright (C) 2018-2026 by Erland Hedman <erland@hedmanshome.se>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version
 * 2 of the License, or (at your option) any later version.
 *
 * Desription:
 * This application collect nautical NMEA-0183 sentences from an NMEA network server
 * or an serial USB dongle and also from a NMEA-2K to an NMEA-0183 USB device.
 * Optionally use the BerryGPS-IMUv2 to collect GPS and compass data.
 * This app can use both interfaces simultaneously and if the network goes away the BerryGPS takes over.
 *
 * BerryGPS-IMUv2 presentation:
 *   http://ozzmaker.com/new-products-berrygps-berrygps-imu/
 *
 */
#include <X11/Xlib.h>
#include <SDL2/SDL_syswm.h>
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_net.h>
#include <SDL2/SDL2_gfxPrimitives.h>
#include <systemd/sd-daemon.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
#include <linux/videodev2.h>
#include <libavutil/log.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/types.h>
#include <dirent.h>
#include <inttypes.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <curl/curl.h>
#include <termios.h>
#include <libgen.h>
#include <sys/prctl.h>
#include <time.h>
#include <math.h>
#include <syslog.h>
#include <errno.h>

#include "sdlSpeedometer.h"
#include "fplaydSpeedometer.h"

#define DEF_NMEA_SERVER "http://rpi3.hedmanshome.se"   // A test site running 24/7
#define DEF_NMEA_PORT   10110
#define DEF_VNC_PORT    5903

#define TRGPS       1.5f    // Min speed to be trusted as real movement from GPS RMC
#define NMPARSE(str, nsent) (!strncmp((nsent), &(str)[3], strlen(nsent)))

#define DEFAULT_SCREEN_SIZE     "800x480"   // Default screen size
#define DEFAULT_SCREEN_SCALE    1.0

#define DEFAULT_FONT        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf";

#define TTY_SERIAL          "/dev/ttyAMA0"    // RPI 4/5

#ifdef REV
#define SWREV REV
#else
#define SWREV __DATE__
#endif

#define SQLCONFIG "/tmp/sqlConfig.txt"  // Internal or External inject into config db.

#ifndef PATH_INSTALL
#define SOUND_PATH  "./sounds/"
#define IMAGE_PATH  "./img/"
#define SQLDBPATH   "speedometer.db"
#define SPAWNCMD    "./spawnSubtask"
#define CONFICMD    "./sdlSpeedometer-config"
#else
#define SOUND_PATH  "/usr/local/share/sounds/"
#define IMAGE_PATH  "/usr/local/share/images/"
#define SQLDBPATH   "/usr/local/etc/speedometer/speedometer.db"
#define SPAWNCMD    "/usr/local/bin/spawnSubtask"
#define CONFICMD    "/usr/local/bin/sdlSpeedometer-config"
#endif

#define DEFAULT_BACKGROUND IMAGE_PATH "Default-bg.bmp"

#define BLACK   1
#define WHITE   2
#define RED     3
#define GREEN   4
#define BLUE    5

static int useSyslog = 0;

static SDL_Texture* Background_Tx;

collected_nmea cnmea;

warnings warn;

// Forward declaration
static int openSDL2(configuration *configParams, sdl2_app *sdlApp, int doInit);

static void logCallBack(char *userdata, int category, SDL_LogPriority priority, const char *message)
{
    FILE *out = priority == SDL_LOG_PRIORITY_ERROR? stderr : stdout;
    category = 0;

    if (useSyslog+category)
        syslog (LOG_NOTICE, message, getuid ());
    else
        fprintf(out, "[%s] %s\n", basename(userdata), message);
}

// The configuration database
static int configureDb(configuration *configParams)
{
    sqlite3 *conn;
    sqlite3_stmt *res;
    const char *tail;
    int rval = 0;
    int bval = 0;
    struct stat sb;

    /*
      If the config database file is missing, create a template
      so that we keep the system going.
    */

    memset(&sb, 0, sizeof(struct stat));

    (void)stat(SQLDBPATH, &sb);
    rval = errno;

    if (sqlite3_open_v2(SQLDBPATH, &conn, SQLITE_OPEN_READONLY, 0) || sb.st_size == 0) {
        (void)sqlite3_close(conn);

        if (sb.st_size == 0) rval = ENOENT;

        if (!sb.st_size) {

            switch (rval) {
                case EACCES:
                    SDL_Log("Configuration database %s: ", strerror(rval));
                    return 1;
                case ENOENT:
                    SDL_Log("Configuration database does not exist. A new default database will be created");
                    (void)sqlite3_open_v2(SQLDBPATH, &conn, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE , 0);
                    if (conn == NULL) {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to create a new database %s: ", (char*)sqlite3_errmsg(conn));
                            return 1;
                    }

                    // =========================================================================
                    // 1. CONFIG TABLE
                    // =========================================================================
                    sqlite3_prepare_v2(conn, 
                        "CREATE TABLE IF NOT EXISTS config ("
                        "Id INTEGER PRIMARY KEY, "
                        "rev TEXT, "
                        "tty TEXT, "
                        "baud INTEGER, "
                        "server TEXT, "
                        "port INTEGER, "
                        "vncport INTEGER, "
                        "style INTEGER, "
                        "audiodev TEXT, "
                        "camurl TEXT, "
                        "nmtot REAL, "
                        "units INTEGER, "
                        "rwfilez INTEGER, "
                        "mpath TEXT)",
                        -1, &res, &tail);
                    sqlite3_step(res);
                    sqlite3_finalize(res);

                    // Prepare INSERT with placeholders (?)
                    sqlite3_prepare_v2(conn, 
                        "INSERT INTO config (rev, tty, baud, server, port, vncport, style, audiodev, camurl, nmtot, units, rwfilez, mpath) "
                        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)", 
                        -1, &res, &tail);

                    // Bind the values ​​to the correct index (1–13)
                    sqlite3_bind_text(res, 1, SWREV, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(res, 2, TTY_SERIAL, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int(res, 3, 9600);
                    sqlite3_bind_text(res, 4, DEF_NMEA_SERVER, -1, SQLITE_TRANSIENT);
                    sqlite3_bind_int(res, 5, DEF_NMEA_PORT);
                    sqlite3_bind_int(res, 6, DEF_VNC_PORT);
                    sqlite3_bind_int(res, 7, 0);
                    sqlite3_bind_text(res, 8, "hw:0,0", -1, SQLITE_STATIC);
                    sqlite3_bind_text(res, 9, "rtsp://cam:campw@cam-ip/stream", -1, SQLITE_STATIC);
                    sqlite3_bind_double(res, 10, 0.0);
                    sqlite3_bind_int(res, 11, 0);
                    sqlite3_bind_int(res, 12, 10000);
                    sqlite3_bind_text(res, 13, "/media/Music", -1, SQLITE_STATIC);

                    sqlite3_step(res);
                    sqlite3_finalize(res);

                    // =========================================================================
                    // 2. CALIB TABLE
                    // =========================================================================
                    sqlite3_prepare_v2(conn, 
                        "CREATE TABLE IF NOT EXISTS calib ("
                        "Id INTEGER PRIMARY KEY, "
                        "magXmax INTEGER, "
                        "magYmax INTEGER, "
                        "magZmax INTEGER, "
                        "magXmin INTEGER, "
                        "magYmin INTEGER, "
                        "magZmin INTEGER, "
                        "declval REAL, "
                        "cOffset INTEGER, "
                        "rOffset REAL, "
                        "pOffset REAL, "
                        "rollo INTEGER, "
                        "pitcho INTEGER, "
                        "toledd INTEGER, "
                        "softi INTEGER)",
                        -1, &res, &tail);
                    sqlite3_step(res);
                    sqlite3_finalize(res);

                    // Prepare INSERT (14 placeholders)
                    sqlite3_prepare_v2(conn, 
                        "INSERT INTO calib (magXmax, magYmax, magZmax, magXmin, magYmin, magZmin, declval, cOffset, rOffset, pOffset, rollo, pitcho, toledd, softi) "
                        "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
                        -1, &res, &tail);

                    sqlite3_bind_int(res, 1, dmagXmax);
                    sqlite3_bind_int(res, 2, dmagYmax);
                    sqlite3_bind_int(res, 3, dmagZmax);
                    sqlite3_bind_int(res, 4, dmagXmin);
                    sqlite3_bind_int(res, 5, dmagYmin);
                    sqlite3_bind_int(res, 6, dmagZmin);
                    sqlite3_bind_double(res, 7, ddeclval);
                    sqlite3_bind_int(res, 8, 0);
                    sqlite3_bind_double(res, 9, 0.0);
                    sqlite3_bind_double(res, 10, 0.0);
                    sqlite3_bind_int(res, 11, 0);
                    sqlite3_bind_int(res, 12, 0);
                    sqlite3_bind_int(res, 13, 6);
                    sqlite3_bind_int(res, 14, 0);

                    sqlite3_step(res);
                    sqlite3_finalize(res);


                    // =========================================================================
                    // 3. WARNINGS TABLE
                    // =========================================================================
                    sqlite3_prepare_v2(conn, 
                        "CREATE TABLE IF NOT EXISTS warnings ("
                        "Id INTEGER PRIMARY KEY, "
                        "depthw REAL, "
                        "draftw REAL, "
                        "lowvoltw REAL, "
                        "highcurrw REAL)", 
                        -1, &res, &tail);
                    sqlite3_step(res);
                    sqlite3_finalize(res);

                    sqlite3_prepare_v2(conn, 
                        "INSERT INTO warnings (depthw, draftw, lowvoltw, highcurrw) VALUES (?, ?, ?, ?)", 
                        -1, &res, &tail);

                    sqlite3_bind_double(res, 1, 5.0);
                    sqlite3_bind_double(res, 2, 2.1);
                    sqlite3_bind_double(res, 3, 11.7);
                    sqlite3_bind_double(res, 4, 9.0);

                    sqlite3_step(res);
                    sqlite3_finalize(res);


                    // =========================================================================
                    // 4. SUBTASKS TABLE (With loops and statement reuse)
                    // =========================================================================
                    sqlite3_prepare_v2(conn, 
                        "CREATE TABLE IF NOT EXISTS subtasks ("
                        "Id INTEGER PRIMARY KEY, "
                        "task TEXT, "
                        "args TEXT, "
                        "icon TEXT)", 
                        -1, &res, &tail);
                    sqlite3_step(res);
                    sqlite3_finalize(res);

                    // A structure for gathering all subtask data in one place
                    struct SubtaskInit {
                        const char *task;
                        const char *args;
                        const char *icon;
                    };

                    struct SubtaskInit initial_subtasks[] = {
                        {"opencpn", "-f", "opencpn"},
                        {"sdlSpeedometer-stat", "", "sdlSpeedometer-stat"},
                        {"sdlSpeedometer-browser", "", "sdlSpeedometer-browser"},
                        {"XyGrib", "", "XyGrib"},
                        {"kodi-standalone", "", "kodi-standalone"},
                        {"sdlSpeedometer-venus", "", "sdlSpeedometer-venus"}
                    };
                    int num_subtasks = sizeof(initial_subtasks) / sizeof(initial_subtasks[0]);

                    // Prepare the question ONCE
                    sqlite3_prepare_v2(conn, "INSERT INTO subtasks (task, args, icon) VALUES (?, ?, ?)", -1, &res, &tail);

                    // Loop through all subtasks
                    for (int i = 0; i < num_subtasks; i++) {
                        sqlite3_bind_text(res, 1, initial_subtasks[i].task, -1, SQLITE_STATIC);
                        sqlite3_bind_text(res, 2, initial_subtasks[i].args, -1, SQLITE_STATIC);
                        sqlite3_bind_text(res, 3, initial_subtasks[i].icon, -1, SQLITE_STATIC);
                        
                        sqlite3_step(res);
                        sqlite3_reset(res); // Clears the values ​​and prepares 'res' for the next iteration of the loop
                    }

                    // Finally, close down the statement completely.
                    sqlite3_finalize(res);
                    break;
                default:
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Configuration database initialization failed: %s", strerror(rval));
                    return 1;
            }
        } else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to handle configuration database %s: ", (char*)sqlite3_errmsg(conn));
            (void)sqlite3_close(conn);
            return 1;
        }
    }

    // Check revision of database
    rval = sqlite3_prepare_v2(conn, "select rev from config", -1, &res, &tail);
    if (rval == SQLITE_OK && sqlite3_step(res) == SQLITE_ROW) {
        char *ptr;
        if(strcmp((ptr=(char*)sqlite3_column_text(res, 0)), SWREV)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Warning: Database version missmatch in %s", SQLDBPATH);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Expected %s but current revision is %s", SWREV, ptr);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "You may have to remove %s and restart this program to get it rebuilt!", SQLDBPATH);
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "A new database will require a re-calibration of the compass");
        }
    }

    // Fetch configuration
    rval = sqlite3_prepare_v2(conn, "select tty,baud,server,port,vncport,style, audiodev, camurl, nmtot, units, rwfilez, mpath from config", -1, &res, &tail);
    if (rval == SQLITE_OK && sqlite3_step(res) == SQLITE_ROW) {
        strcpy(configParams->tty,       (char*)sqlite3_column_text(res, 0));
        configParams->baud =            sqlite3_column_int(res, 1);
        strcpy(configParams->server,    (char*)sqlite3_column_text(res, 2));
        configParams->port =            sqlite3_column_int(res, 3);
        configParams->vncPort =         sqlite3_column_int(res, 4);
        configParams->style =         	sqlite3_column_int(res, 5);
        strcpy(configParams->snd_card,  (char*)sqlite3_column_text(res, 6));
        strcpy(configParams->cam_url,   (char*)sqlite3_column_text(res, 7));
		cnmea.logDistT =         		sqlite3_column_double(res, 8);
        cnmea.units =         		    sqlite3_column_int(res, 9);
        configParams->rwfilez =         sqlite3_column_int(res, 10);
        strcpy(configParams->media_path, (char*)sqlite3_column_text(res, 11));
    } else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to fetch configutation from database: %s", (char*)sqlite3_errmsg(conn));
    }

    // Fetch warnings
    rval = sqlite3_prepare_v2(conn, "select depthw, draftw, lowvoltw,highcurrw from warnings", -1, &res, &tail);
    if (rval == SQLITE_OK && sqlite3_step(res) == SQLITE_ROW) {
        warn.depthw    = sqlite3_column_double(res, 0);
        warn.draftw    = sqlite3_column_double(res, 1);
        warn.lowvoltw  = sqlite3_column_double(res, 2);
        warn.highcurrw = sqlite3_column_double(res, 3);
    } else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to fetch warning values from database: %s", (char*)sqlite3_errmsg(conn));
    }

    bval = SQLITE_BUSY;
    
    while(bval == SQLITE_BUSY) { // make sure ! busy ! db locked
        bval = SQLITE_OK;
        sqlite3_stmt * res = sqlite3_next_stmt(conn, NULL);
        if (res != NULL) {
            bval = sqlite3_finalize(res);
            if (bval == SQLITE_OK) {
                bval = sqlite3_close(conn);
            }
        }
    }
    (void)sqlite3_close(conn);

    return rval;
}

// Extract an item from an NMEA sentence
static char *getf(int pos, const char *str)
{
    int len=strnlen(str, NMBUFF);
    int i,j,k;
    int npos=0;
    static char out[200];

    memset(out,0,sizeof(out));
    pos--;

    for (i=0; i<len;i++) {
        if (str[i]==',') {
            if (npos++ == pos) {
                strncat(out, &str[++i], sizeof(out)-1);
                j=strlen(out);
                for (k=0; k<j; k++) {
                    if (out[k] == ',') {
                        out[k] = '\0';
                        i=len;
                        break;
                    }
                }
            }
        }
    }

    return (out);
}

// Configure the Serial port
static int portConfigure(int fd, configuration *configParams)
{

    struct termios oldtio,newtio;
    short baud;

    tcgetattr(fd,&oldtio);    // save current serial port settings
    bzero(&newtio, sizeof(newtio));    // clear struct for new port settings

    /*
      BAUDRATE: Set bps rate. You could also use cfsetispeed and cfsetospeed.
      CRTSCTS : output hardware flow control (only used if the cable has
                all necessary lines. See sect. 7 of Serial-HOWTO)
      CS8     : 8n1 (8bit,no parity,1 stopbit)
      CLOCAL  : local connection, no modem contol
      CREAD   : enable receiving characters
    */
    switch (configParams->baud) {
        case 4800:      baud = B4800; break;
        case 9600:      baud = B9600; break;
        case 38400:     baud = B38400; break;
        case 115200:    baud = B115200; break;
        default:        baud = B9600; break;
    }

    newtio.c_cflag = baud | CRTSCTS | CS8 | CLOCAL |  CREAD;

    /*
      IGNPAR  : ignore bytes with parity errors
      ICRNL   : map CR to NL (otherwise a CR input on the other computer
                will not terminate input)
       otherwise make device raw (no other input processing)
    */
    newtio.c_iflag = IGNPAR | ICRNL;

    newtio.c_oflag = 0;    // Raw output.

    /*
      ICANON  : enable canonical input
      disable all echo functionality, and don't send signals to calling program
    */
    newtio.c_lflag = ICANON;

    /*
      initialize all control characters
      default values can be found in /usr/include/termios.h, and are given
      in the comments, but we don't need them here
    */                               
    newtio.c_cc[VTIME]    = 0;     // inter-character timer unused 
    newtio.c_cc[VMIN]     = 6;     // blocking read until 6 character arrives                                   

    (void)tcflush(fd, TCIOFLUSH);   // now clean the modem line and activate the settings for the port

    if((tcsetattr(fd,TCSANOW, &newtio)) != 0) { // Set the attributes to the termios structure
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Error in setting serial attributes!");
        return -1;
    } else {
        SDL_Log("NMEA@%s: BaudRate = %d, StopBits = 1,  Parity = none", configParams->tty, configParams->baud);
    }
  
    return 0;
}

// Validate an NMEA sentence
static int nmeaChecksum(char * str_p1, char * str_p2, int cnt)
{
    uint8_t checksum;
    int i, cs;
    int debug = 0;

    cs = checksum = 0;

    for (i = 0; i < cnt; i++) {
        if (str_p1[i] == '*') cs=i+1;
        if (str_p1[i] == '\r' || str_p1[i] == '\n') {
            str_p1[i] = '\0';
            if (str_p2 !=NULL && strnlen(&str_p1[i+2], cnt-i)) {
                // There is more sentence(s) in the buffer.
                memcpy(str_p2, &str_p1[i+2], cnt-i);
            }
            break;
        }
    }

    if (cs > 0) {
        for (i=0; i < cs-1; i++) {
            if (str_p1[i] == '$' || str_p1[i] == '!') continue;
            checksum ^= (uint8_t)str_p1[i];
        }
    }  

    if ( !cs || (checksum != (uint8_t)strtol(&str_p1[cs], NULL, 16))) {
        if (debug) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Checksum error in nmea sentence: 0x%02x/0x%02x - '%s'/'%s', pos %d", \
                checksum, (uint8_t)strtol(&str_p1[cs], NULL, 16), str_p1, &str_p1[cs], cs);
        }
        return 1;
    }
    return 0;
}

/**
 * Calculate true wind angle and true wind speed from
 * apparent wind, boat speed and roll angle.
 *
 * Coordinate system:
 *
 *              0° Bow
 *                |
 *                |
 *       270° ---+--- 90°
 *       Port         Starboard
 *                |
 *                |
 *             180° Stern
 *
 * Roll convention:
 *   positive = roll to port
 *   negative = roll to starboard
 *
 * Apparent wind angle is the value from NMEA 0183 MWV,
 * where 'R' means relative/apparent wind.
 *
 * @param boatSpeed              Speed through water, knots
 * @param apparentWindSpeed      AWS, knots
 * @param apparentWindDirection  AWA, degrees, 0..360
 * @param rollAngle              Roll, degrees
 * @param[out] trueWindSpeed     TWS, knots
 *
 * @return True wind angle, degrees, 0..360
 */
static float trueWindAngle(float boatSpeed,
                            float apparentWindSpeed,
                            float apparentWindDirection,
							float rollAngle,
                            float *trueWindSpeed)
{
    const float DEG_TO_RAD = (float)M_PI / 180.0f;
    const float RAD_TO_DEG = 180.0f / (float)M_PI;
    const float awaRad = apparentWindDirection * DEG_TO_RAD;
    rollAngle *= -1.0f;  // To match this system
    const float rollRad = rollAngle * DEG_TO_RAD;

    /*
     * Apparent wind vector measured by the rolled wind sensor.
     *
     * X = forward/backward
     * Y = starboard/port
     *
     * The longitudinal component is unaffected by roll.
     *
     * The transverse component measured by the sensor is
     * reduced by cosf(roll), because the sensor is tilted.
     */
    float awsX = apparentWindSpeed * cosf(awaRad);

    float awsY = apparentWindSpeed * sinf(awaRad);

    /*
     * Transform the transverse component back into the
     * horizontal boat plane.
     */
    float cosRoll = cosf(rollRad);

    // Prevent division by zero at unrealistic roll angles.
    if (fabsf(cosRoll) < 0.01f) {
        cosRoll = 0.01f;
    }

    awsY /= cosRoll;

    /*
     * Remove the boat's forward velocity.
     */
    float trueX = awsX - boatSpeed;
    float trueY = awsY;

    /*
     * True wind speed.
     */
    float tws = sqrt(trueX * trueX + trueY * trueY);

    if (trueWindSpeed != NULL) {
        *trueWindSpeed = tws;
    }

    /*
     * True wind angle.
     */
    float twa = atan2f(trueY, trueX) * RAD_TO_DEG;

    /*
     * Normalize to 0..360°.
     */
    if (twa < 0.0f) {
        twa += 360.0f;
    }

    return twa;
}

#define MAX_LONGITUDE 180.0f
#define MAX_LATITUDE   90.0f
/*
* Converts NMEA format (DDMM.MMMM) to decimal degrees
* Coordinates: The NMEA string (e.g., "5920.1234")
* Direction: The direction string ("N", "S", "E", or "W")
* Type: 'L' for Latitude, 'O' for Longitude
* Return Decimal degrees (negative for S/W), or NaN on error
*/
static float nmea2dd(const char *coordinates, const char *direction, char type)
{
    if (!coordinates || strlen(coordinates) == 0) return NAN;
    
    float raw_val = strtof(coordinates, NULL);

    // Split NMEA DDMM.MMMM into Degrees and Minutes
    int degrees = (int)(raw_val / 100.0f);
    float minutes = raw_val - (degrees * 100.0f);

    // Calculate decimal degrees
    float dd = degrees + (minutes / 60.0f);

    // Apply Southern/Western hemisphere (becomes minus)
    if (direction != NULL && (*direction == 'S' || *direction == 'W')) {
        dd = -dd;
    }

    // Validation based on type ('L' = Latitude, 'O' = Longitude)
    if (type == 'L') {
        if (fabsf(dd) > MAX_LATITUDE) return NAN;
    } else if (type == 'O') {
        if (fabsf(dd) > MAX_LONGITUDE) return NAN;
    }

    return dd;
}

#ifdef IKONVERT_APBBUG
static float lastCog;
static float lastCogturns;
static Uint32 cogTicks;
#endif

static void doNmea(char *nmeastr_p1, char *nmeastr_p2, int cnt, int src)
{  
    time_t ts = time(NULL);    // Get a timestamp for this turn
    static time_t wlastTs, wlastDur, slastTs, slastDur;
    static int hasGPENV;
    static size_t nwritten;
    static Uint32 ticks, start_ticks;

    if (nmeaChecksum(nmeastr_p1, nmeastr_p2, cnt)) {
        SDL_Log("Checksum error in %s", nmeastr_p1);
        return;
    }

    if (ticks==0) {
        start_ticks = (SDL_GetTicks()/100)-10;
    }

    if (cnmea.pbFile != NULL && cnmea.rwMode == 2) {

        ticks = (SDL_GetTicks()/100)-start_ticks;

        char tsStr[80];
        cnt+=sprintf(tsStr, "#%d\r\n", ticks)-2;
        strncat(nmeastr_p1, tsStr, sizeof(nmeastr_p1)-strlen(nmeastr_p1)-cnt);
        nwritten += fwrite(nmeastr_p1, sizeof(char), cnt,  cnmea.pbFile);
        if (nwritten >= cnmea.conf->rwfilez) {
            fclose(cnmea.pbFile);
            cnmea.rwMode=3;
            cnmea.pbFile = NULL;
            nwritten = 0;
            ticks = 0;
            SDL_Log("Save nmea data has been stopped due to max size of %d bytes has been written", cnmea.conf->rwfilez);
        }
    }

    if(cnmea.conf->runTcp != 0) {
        SDL_LockMutex(cnmea.conf->tcp_mutex);
        memcpy(cnmea.tcp_buff, nmeastr_p1, cnt);
        cnmea.tcp_buff[cnt] = '\0';
        SDL_UnlockMutex(cnmea.conf->tcp_mutex);
    }

    if (nmeastr_p1[0] == '$' && nmeastr_p1[1] == 'P') {
        // It is a proprietary sentence (eg $PDGY, $PSRT, $PGRM)
        return;
    }

    if (!wlastDur) wlastDur=ts;
    if (!slastDur) slastDur=ts;

    // RMC - Recommended minimum specific GPS/Transit data
    if (NMPARSE(nmeastr_p1, "RMC")) {
        float cog;
        struct timespec ct;
        static time_t lastCt;

        cnmea.rmc_nme_ts = ts;
        if ((cnmea.sog=strtof(getf(7, nmeastr_p1), NULL)) >= TRGPS) {   // SOG
            cnmea.rmc_ts = ts;
            if ((cog=strtof(getf(8, nmeastr_p1), NULL)) != 0)  {   // Track made good
                cnmea.cog=cog;
                cnmea.cog_ts = ts;
#ifdef IKONVERT_APBBUG
                lastCogturns++;
                lastCog+=cnmea.cog;
#endif
            }

            if (cnmea.sogAccIndx < sizeof(cnmea.sogAcc)/sizeof(float) && slastTs+2 < ts) {
                cnmea.sogAcc[cnmea.sogAccIndx++] = cnmea.sog;
                slastTs = ts;
                if (cnmea.sogAccIndx >= sizeof(cnmea.sogAcc)/sizeof(float)) {
                    cnmea.sogAccRdy = 1;
                    cnmea.sogAccIndx = 0;
                    cnmea.sogAccDur=ts-slastDur;
                    slastDur=0;
                }
            }

            // Calculate the trip log
            clock_gettime(CLOCK_MONOTONIC, &ct);

            // Calculate the time difference (delta t) in seconds since the last loop.
            float current_time = ct.tv_sec + (ct.tv_nsec / 1000000000.0);
            float delta_time_seconds = current_time - cnmea.logStart;
            cnmea.logStart = current_time;

            // Convert seconds to hours (since knots are nautical miles per hour)
            float delta_time_hours = delta_time_seconds / 3600.0;

            // Calculate distance for this range and add to total 
            // Distance = Speed * Time
            float interval_distance = cnmea.sog * delta_time_hours;
            cnmea.logDist += interval_distance;
            cnmea.logDistT += interval_distance;

            // Update total nmtot in config row periodically
            if (difftime(ts, lastCt) > 10) {
				configuration configParams;
				const char *tail;
                char sql[200];
                sqlite3_stmt *res;
				lastCt = ts;

		        if (sqlite3_open_v2(SQLDBPATH, &configParams.conn, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, 0)) {
#ifdef PATH_INSTALL
					SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to open configuration databas : %s", (char*)sqlite3_errmsg(configParams.conn));
#endif
					(void)sqlite3_close(configParams.conn);
					configParams.conn = NULL;
				} else {

					if (cnmea.logtReset) {
						cnmea.logDistT = 0.0f;
						cnmea.logtReset = 0;
					}

					sprintf(sql, "UPDATE config SET nmtot = %.1f WHERE Id = 1", cnmea.logDistT);

					if (sqlite3_prepare_v2(configParams.conn, sql, -1, &res, &tail) == SQLITE_OK) {

					    int step_res = sqlite3_step(res);

                        if (step_res != SQLITE_DONE) {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SQL update failed for TOT-NM: %s", sqlite3_errmsg(configParams.conn));
                        }

					    (void)sqlite3_finalize(res);

					    int bval = SQLITE_BUSY;

					    while(bval == SQLITE_BUSY) { // make sure ! busy ! db locked
						    bval = SQLITE_OK;
						    sqlite3_stmt * res = sqlite3_next_stmt(configParams.conn, NULL);
						    if (res != NULL) {
							    bval = sqlite3_finalize(res);
							    if (bval == SQLITE_OK) {
								    bval = sqlite3_close(configParams.conn);
							    }
						    }
					    }
					}
                    (void)sqlite3_close(configParams.conn);
				}
			}
        }

        strcpy(cnmea.gll, getf(3, nmeastr_p1));
        strcpy(cnmea.glo, getf(5, nmeastr_p1));
        strcpy(cnmea.glns, getf(4, nmeastr_p1));
        strcpy(cnmea.glne, getf(6, nmeastr_p1));
        if (cnmea.rmc_tm_set == 0) {
            strcpy(cnmea.time, getf(1, nmeastr_p1));
            strcpy(cnmea.date, getf(9, nmeastr_p1));
            cnmea.rmc_tm_set = 1;
        }

        if(strlen(cnmea.gll)) {
            if (src == 1)
                cnmea.net_ts = cnmea.gll_ts = ts;
            else
                cnmea.gll_ts = ts;
        }
        return;
    }

    // GLL - Geographic Position, Latitude / Longitude
    if (ts - cnmea.gll_ts > S_TIMEOUT/2) { // If not from RMC
        if (NMPARSE(nmeastr_p1, "GLL")) {
            strcpy(cnmea.gll, getf(1, nmeastr_p1));
            strcpy(cnmea.glo, getf(3, nmeastr_p1));
            strcpy(cnmea.glns, getf(2, nmeastr_p1));
            strcpy(cnmea.glne, getf(4, nmeastr_p1));

            if(strlen(cnmea.gll)) {
                if (src == 1)
                    cnmea.net_ts = cnmea.gll_ts = ts;
                else
                    cnmea.gll_ts = ts;
            }
            return;
        }
    }

    // HDG - Heading - Deviation and Variation
    if (NMPARSE(nmeastr_p1, "HDG")) {
        float raw_hdg = strtof(getf(1, nmeastr_p1), NULL);
        float variation = strtof(getf(4, nmeastr_p1), NULL);
        const char* var_dir = getf(5, nmeastr_p1); // E or W

        // Correct for magnetic variation (add East, subtract West)
        if (var_dir != NULL && *var_dir == 'W') {
            raw_hdg -= variation;
        } else {
            raw_hdg += variation; // Default East or no variation
        }

        // Handle 360-degree wrap-around (so the heading stays within 0.0 – 359.9)
        if (raw_hdg >= 360.0f) raw_hdg -= 360.0f;
        if (raw_hdg < 0.0f)    raw_hdg += 360.0f;

        cnmea.hdg = raw_hdg;
        cnmea.hdg_ts = ts;
        return;
    }

    // HDT - Heading - True (obsoleted)
    if (ts - cnmea.hdg_ts > S_TIMEOUT/2) { // If not from HDG
        if (NMPARSE(nmeastr_p1, "HDT")) {
            cnmea.hdg=strtof(getf(1, nmeastr_p1), NULL);
            cnmea.hdg_ts = ts;
            return;
        }
    }

    // HDM Heading - Heading Magnetic (obsoleted)
    if (ts - cnmea.hdg_ts > S_TIMEOUT/2) { // If not from HDG or HDT
        if (NMPARSE(nmeastr_p1, "HDM")) {
            cnmea.hdg=strtof(getf(1, nmeastr_p1), NULL);
            cnmea.hdg_ts = ts;
            return;
        }
    }

    // VTG - Track made good and ground speed (obsoleted)
    if (ts - cnmea.rmc_ts > S_TIMEOUT/2) { // If not from RMC
        float hdg;
        if (NMPARSE(nmeastr_p1, "VTG")) {
            if ((cnmea.sog=strtof(getf(5, nmeastr_p1), NULL)) >= TRGPS) { // SOG
                if (src == 1)
                    cnmea.net_ts = cnmea.rmc_ts = ts;
                else
                    cnmea.rmc_ts = ts;

                if (ts - cnmea.hdg_ts > S_TIMEOUT/2) { // If not from HDG, HDM or HDT
                    if ((hdg=strtof(getf(1, nmeastr_p1), NULL)) != 0) { // Track made good
                        cnmea.hdg=hdg;
                        cnmea.hdg_ts = ts;
                    }
                }
            }
            return;
        }
    }

    // VHW - Water speed
    if(NMPARSE(nmeastr_p1, "VHW")) {
        if ((cnmea.stw=strtof(getf(5, nmeastr_p1), NULL)) != 0)
            cnmea.stw_ts = ts;
        return;
    }

    // DPT - Depth (Depth of transponder added)
    if (NMPARSE(nmeastr_p1, "DPT")) {
        cnmea.dbt=strtof(getf(1, nmeastr_p1), NULL)+strtof(getf(2, nmeastr_p1), NULL);
        //cnmea.dbt = cnmea.units==METRIC? cnmea.dbt : cnmea.dbt * 3.280839;
        cnmea.dbt_ts = ts;
        return;
    }

    // DBT - Depth Below Transponder (aged standard)
    if (ts - cnmea.dbt_ts > S_TIMEOUT/2) { // If not from DPT
        if (NMPARSE(nmeastr_p1, "DBT")) {
            float dbt = strtof(getf(3, nmeastr_p1), NULL);
            if (dbt >= 80.0f)
                dbt = round(dbt);
            cnmea.dbt=dbt;
            cnmea.dbt_ts = ts;
            return;
        }
    }

    // MTW - Water temperature in C
    if (NMPARSE(nmeastr_p1, "MTW")) {
        cnmea.mtw=strtof(getf(1, nmeastr_p1), NULL);
        cnmea.mtw=cnmea.units==US? (cnmea.mtw * 1.8f) + 32.0f : cnmea.mtw;
        cnmea.mtw_ts = ts;
        return;
    }

    // MWV - Wind Speed and Angle (report VWR style)
    if (NMPARSE(nmeastr_p1, "MWV")) {
        int isKnots = 0;    // Default is metric m/s

        if (!strncmp(getf(4, nmeastr_p1),"N",1)) {
            isKnots = 1;
        }

        float roll = 0.0f;
        if (!(ts - cnmea.roll_i2cts > S_TIMEOUT) || (!(ts - cnmea.xdr_ts > S_TIMEOUT)))
            roll = cnmea.roll;

          
        if (!strncmp(getf(2, nmeastr_p1),"R",1) && isKnots) {
            cnmea.vwra=strtof(getf(1, nmeastr_p1), NULL);
            cnmea.vwrs=strtof(getf(3, nmeastr_p1), NULL); 

            if (cnmea.wsAccIndx < sizeof(cnmea.wsAcc)/sizeof(float) && wlastTs+2 < ts) {
                cnmea.wsAcc[cnmea.wsAccIndx++] = cnmea.vwrs;
                wlastTs = ts;
                if (cnmea.wsAccIndx >= sizeof(cnmea.wsAcc)/sizeof(float)) {
                    cnmea.wsAccRdy = 1;
                    cnmea.wsAccIndx = 0;
                    cnmea.wsAccDur=ts-wlastDur;
                    wlastDur=0;
                }
            }

            if (cnmea.vwra > 180) {
                cnmea.vwrd = 1;
                cnmea.vwra = 360 - cnmea.vwra;
            } else cnmea.vwrd = 0;
            cnmea.vwr_ts = ts;
        }

        if (!strncmp(getf(2, nmeastr_p1),"T",1) && isKnots) {
            cnmea.vwta=strtof(getf(1, nmeastr_p1), NULL);
            cnmea.vwts=strtof(getf(3, nmeastr_p1), NULL);
            cnmea.vwt_ts = ts;
        } else if (ts - cnmea.stw_ts < S_TIMEOUT && cnmea.stw > 0.9f) {
            float vwrsKnots = 0;
            if (isKnots && cnmea.units==METRIC) {
                vwrsKnots = cnmea.vwrs;
                cnmea.vwrs *= 0.5144f;

            } else if (isKnots && cnmea.units==US) {
                vwrsKnots = cnmea.vwrs;
            } else if (!isKnots && cnmea.units==METRIC) {
                vwrsKnots = cnmea.vwrs *1.943844f;
            }
            float vwts = 0.0f;
            cnmea.vwta=trueWindAngle(cnmea.stw, vwrsKnots, cnmea.vwra, roll, &cnmea.vwts);
            vwts = cnmea.units==METRIC? cnmea.vwts*=0.5144f : cnmea.vwts;
            cnmea.vwts = vwts;
            cnmea.vwt_ts = ts;
        }
       return;
    }

    // VWR - Apparent Wind Speed and Angle (obsolete)
    if (ts - cnmea.vwr_ts > S_TIMEOUT/2) { // If not from MWV
        int isKnots = 0;    // Default is metric m/s

        float roll = 0.0f;
        if (!(ts - cnmea.roll_i2cts > S_TIMEOUT) || (!(ts - cnmea.xdr_ts > S_TIMEOUT))) {
            roll = cnmea.roll;
        }

        if (NMPARSE(nmeastr_p1, "VWR")) {
            cnmea.vwra=strtof(getf(1, nmeastr_p1), NULL);
            cnmea.vwrs=strtof(getf(3, nmeastr_p1), NULL);
            cnmea.vwrd=strncmp(getf(2, nmeastr_p1),"R",1)==0? 0:1;
            cnmea.vwr_ts = ts;

           if (!strncmp(getf(4, nmeastr_p1),"N",1)) {
                isKnots = 1;
            }

            if (cnmea.wsAccIndx < sizeof(cnmea.wsAcc)/sizeof(float) && wlastTs+2 < ts) {
                cnmea.wsAcc[cnmea.wsAccIndx++] = cnmea.vwrs;
                wlastTs = ts;
                if (cnmea.wsAccIndx >= sizeof(cnmea.wsAcc)/sizeof(float)) {
                    cnmea.wsAccRdy = 1;
                    cnmea.wsAccIndx = 0;
                    cnmea.wsAccDur=ts-wlastDur;
                    wlastDur=0;
                }
            }

            if (ts - cnmea.stw_ts < S_TIMEOUT && cnmea.stw > 0.9f) {
                float vwrsKnots = 0.0f;
                if (isKnots && cnmea.units==METRIC) {
                    vwrsKnots = cnmea.vwrs;
                    cnmea.vwrs *= 0.5144f;

                } else if (isKnots && cnmea.units==US) {
                    vwrsKnots = cnmea.vwrs;
                } else if (!isKnots && cnmea.units==METRIC) {
                    vwrsKnots = cnmea.vwrs *1.943844f;
                }
                float vwts = 0.0f;
                cnmea.vwta=trueWindAngle(cnmea.stw, vwrsKnots, cnmea.vwra, roll, &cnmea.vwts);
                vwts = cnmea.units==METRIC? cnmea.vwts*=0.5144f : cnmea.vwts;
                cnmea.vwts = vwts;
                cnmea.vwt_ts = ts;
                }
            return;
        }
    }

    // RSA - Rudder angle
    if (NMPARSE(nmeastr_p1, "RSA")) {
        cnmea.rsa=round(strtof(getf(1, nmeastr_p1), NULL));

#ifdef IKONVERT_RSABUG
        // --- PATCH FOR DIGITAL YACHT IKONVERT SIGNED UNDERFLOW BUG ---
        // Since physical rudders cannot rotate past ~45 degrees, any value
        // significantly high indicates the rolled-over negative firmware bug.
        // Update firmware to v2.62 or newer. Until then:
        if (cnmea.rsa > 180.0f) {
             cnmea.rsa-= 375.3f;
        }
#endif
        cnmea.rsa_ts = ts;
        return;
    }

#ifdef IKONVERT_APBBUG
    if(cogTicks == 0)
        cogTicks = (SDL_GetTicks()/100)-start_ticks;

    cogTicks += (SDL_GetTicks()/100)-start_ticks;
    if (cogTicks/100 >= 20) {
        cogTicks = 0;
        lastCog /=lastCogturns;
        lastCogturns = 1;
    }
#endif

    // APB
    if (NMPARSE(nmeastr_p1, "APB")) {
        char *a2 = getf(2, nmeastr_p1);
        char *a3 = getf(2, nmeastr_p1);

        if (*a2 == 'A' && *a3 == 'A') {
            cnmea.apb=strtof(getf(8, nmeastr_p1), NULL);
#ifdef IKONVERT_APBBUG
            static float dummyCourse;
            // --- PATCH FOR DIGITAL YACHT IKONVERT SIGNED UNDERFLOW BUG ---
            // Since course cannot rotate past ~360 degrees, any value
            // significantly high indicates the rolled-over negative firmware bug.
            // Update firmware to v2.62 or newer. Until then fake:
            if (cnmea.apb >= 360.0f)
            {
                float ll=lastCog/lastCogturns;

                if (dummyCourse == 0.0f) {   // Assume AP is ON to Auto. ON and OFF is the only thing we know
                    dummyCourse = cnmea.cog;
                } else {
                    if (ll < dummyCourse-cnmea.calib->toledd) {  // AP is assumed adjusted +/- toledd
                        dummyCourse=ll+cnmea.calib->toledd;
                    } else if (ll > dummyCourse+cnmea.calib->toledd) {
                        dummyCourse=ll-cnmea.calib->toledd;
                    }
                    cnmea.apb=dummyCourse;
                }
            }
#endif
            cnmea.apb_ts = ts;
        }
        return;
    }

    // Format: $GPENV,volt,bank,current,bank,temp,where,kWhp,kWhn,startTime*cs
    // "$P". These extended messages are not standardized.
    if (NMPARSE(nmeastr_p1, "ENV")) {
        hasGPENV = 1;
        cnmea.volt=         strtof(getf(1, nmeastr_p1), NULL);
        strcpy(cnmea.volt_bank, getf(2, nmeastr_p1));
        if(cnmea.volt >=8)  cnmea.volt_ts = ts;

        cnmea.curr=         strtof(getf(3, nmeastr_p1), NULL);
        strcpy(cnmea.curr_bank, getf(4, nmeastr_p1));
        cnmea.curr_ts = ts;

        cnmea.temp=         strtof(getf(5, nmeastr_p1), NULL);
        cnmea.temp=cnmea.units==US? (cnmea.temp*1.8f)+32.0f : cnmea.temp;
        strcpy(cnmea.temp_loc, getf(6, nmeastr_p1));
        if(cnmea.temp < 125) cnmea.temp_ts = ts;

        cnmea.kWhp=         strtof(getf(7, nmeastr_p1), NULL);
        cnmea.kWhn=         strtof(getf(8, nmeastr_p1), NULL);
        cnmea.startTime=    atol(getf(9, nmeastr_p1));

        return;
    }

    // BATT - Battery status:  $IIXDR,U,13.2,V,BATT1,I,-2.4,A,BATT1,C,21.0,C,BATT1*54
    if (NMPARSE(nmeastr_p1, "XDR")) {
        if (hasGPENV==1) return;

        if (*getf(1, nmeastr_p1) == 'U') {
            char *ptr;
            if ((ptr=memchr(nmeastr_p1,'*', NMBUFF)) !=NULL)
                *ptr = '\0';

            cnmea.volt = strtof(getf(2, nmeastr_p1), NULL);
            if(cnmea.volt >=8.0f) cnmea.volt_ts = ts;
            strcpy(cnmea.volt_bank, getf(4, nmeastr_p1));
            if (*getf(5, nmeastr_p1) == 'I') {
                cnmea.curr = strtof(getf(6, nmeastr_p1), NULL);
                cnmea.curr_ts = ts;
                strcpy(cnmea.curr_bank, getf(8, nmeastr_p1));
            }
            if (*getf(9, nmeastr_p1) == 'C') {
                cnmea.temp = strtof(getf(10, nmeastr_p1), NULL);
                cnmea.temp=cnmea.units==US? (cnmea.temp*1.8f)+32.0f : cnmea.temp;
                strcpy(cnmea.temp_loc, getf(12, nmeastr_p1));
                if(cnmea.temp < 125.0f) cnmea.temp_ts = ts;
            }
            cnmea.kWhp=cnmea.kWhn=0;
            cnmea.startTime=1;

            return;
        }
    }

    // ROLL - Wessel roll and pitch:  $IIXDR,A,10.5,D,ROLL,A,-1.2,D,PTCH*hh or  $IIXDR,A,-001.5,D,PITCH,A,003.2,D,ROLL*hh
    if (NMPARSE(nmeastr_p1, "XDR")) {
        int i = 1;
        char *measure_type;
        char *id_str;
        float value = 0;

        // Loop through the sentence as long as there are quadruplets (4 fields per sensor)
        while (1) {

            measure_type = getf(i,     nmeastr_p1); // E.g. "A" for angle
            value = strtof(getf(i + 1, nmeastr_p1), NULL);  // E.g. "10.5");

            // Field i+2 is the unit, e.g., "D" for degrees (can be omitted here)
           id_str       = getf(i + 3, nmeastr_p1); // T.ex. "ROLL" eller "PTCH"

            // If we have reached the end of the sentence or the fields are empty, break the loop.
            if (!id_str || *id_str == '\0' || !measure_type || *measure_type == '\0') {
                break;
            }

            // Check whether it is ROLL / ROLL
            if (strcmp(id_str, "ROLL") == 0 || strcmp(id_str, "ROLL") == 0) {
                cnmea.roll = value;
                cnmea.roll += cnmea.calib->roffset;
                if (cnmea.calib->rollo == 0) {
                    cnmea.roll *= -1.0f;
                }
                cnmea.xdr_ts = ts;
            }
            // Check if it is PITCH / PITCH
            else if (strcmp(id_str, "PITCH") == 0 || strcmp(id_str, "PTCH") == 0) {
                cnmea.pitch = value;
                cnmea.pitch += cnmea.calib->poffset;
                if (cnmea.calib->pitcho == 0)
                    cnmea.pitch *= -1.0f;
                cnmea.xdr_ts = ts;
            }

            // Move on to the next quadruple (the next 4 fields)
            i += 4;
        }
        return;
    }
}

// Collect serial NMEA sentences
static int threadSerial(void *conf)
{
    char buffer[NMBUFF];
    configuration *configParams = conf;
    int fd;

    SDL_Log("Starting up NMEA serial collector");

    if ((fd = open(configParams->tty, O_RDONLY | O_NOCTTY)) <0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not open NMEA serial device %s", configParams->tty);
        return 0;
    }

    if (portConfigure(fd, configParams) <0) {
        close(fd);
        return 0;
    }

    tcflush(fd, TCIOFLUSH);

    configParams->numThreads++;

    while(configParams->runSer)
    {
        int cnt;
  
        // The vessels network has precedence
        if (!(time(NULL) - cnmea.net_ts > S_TIMEOUT)) {
            SDL_Delay(1000);
            continue;
        }            

        memset(buffer, 0, NMBUFF);

        if ((cnt=read(fd, buffer, NMBUFF-1)) <0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not read serial device %s %s %d", configParams->tty, strerror(errno), errno);
            SDL_Delay(40);
            continue;
        }

        if (cnt <= 0) continue;

        buffer[strlen(buffer)-1] = '\0';
        if (!strlen(buffer)) continue;

        SDL_LockMutex(configParams->nm_mutex);
        doNmea(buffer, NULL, strlen(buffer), 0);
        SDL_UnlockMutex(configParams->nm_mutex);
    }

    close(fd);

    SDL_Log("nmeaSerialCollector stopped");

    configParams->numThreads--;

    return 0;
}

// Collect Gyroscope and Magnetometer (Compass) data
static int i2cCollector(void *conf)
{
    configuration *configParams = conf;

    int retry = 0;
    int bus = 1;
    const int dt=20;     // Loop period. 0.02  = 20ms for the LSM9DS*
    int rval;
    int connOk = 1;
    int update = dt;
    int doUpdate = 1;
    const char *tail;
    sqlite3_stmt *res;
    static calibration calib;
    
    struct stat sb;
    FILE *fd;

    if( (configParams->i2cFile = i2cinit(bus)) < 0) {
	    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Unable to run the i2c system!");
        configParams->i2cFile = 0;
        return 0;
    }

    SDL_Log("Starting up i2c collector");

    configParams->numThreads++;

    while(configParams->runi2c)
    {
        time_t ct;
        float hdg;

        SDL_Delay(dt);

        if (configParams->conn && connOk) {
            if (update++ > dt+2000 / 10) {
                if (!stat(SQLCONFIG, &sb)) {    // If the file is hit, then the calibrator thread has some news
                    SDL_Delay(600);
                    char sqlbuf[150];
                    memset(sqlbuf, 0, sizeof(sqlbuf));
                    SDL_Log("Got new calibration:");
                    if ((fd = fopen(SQLCONFIG, "r")) != NULL) {
                        if (fread(sqlbuf, 1, sizeof(sqlbuf), fd) > 0) {
                            SDL_Log("  %s", &sqlbuf[12]);
                            if (sqlite3_prepare_v2(configParams->conn, sqlbuf, -1,  &res, &tail)  == SQLITE_OK) {
                                if (sqlite3_step(res) != SQLITE_DONE) {
                                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to step calibration data : %s", (char*)sqlite3_errmsg(configParams->conn)); 
                                }
                                sqlite3_finalize(res);
                            } else { SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to update calibration data : %s", (char*)sqlite3_errmsg(configParams->conn)); }
                        } else {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to read calibration data : %s", strerror(errno));
                        }                      
                    } else {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to open calibration data file : %s", strerror(errno));
                    }
                    unlink(SQLCONFIG);
                    doUpdate = 1;
                }

                if (doUpdate) {
                    rval = sqlite3_prepare_v2(configParams->conn, "select magXmax,magYmax,magZmax,magXmin,\
                        magYmin,magZmin,declval,cOffset,rOffset,pOffset,rollo,pitcho,toledd,softi from calib", -1, &res, &tail);
                    if (rval == SQLITE_OK && sqlite3_step(res) == SQLITE_ROW) {
                        // See: BerryIMU/compass_tutorial03_calibration
                        calib.magXmax = sqlite3_column_int(res, 0);
                        calib.magYmax = sqlite3_column_int(res, 1);
                        calib.magZmax = sqlite3_column_int(res, 2);
                        calib.magXmin = sqlite3_column_int(res, 3);
                        calib.magYmin = sqlite3_column_int(res, 4);
                        calib.magZmin = sqlite3_column_int(res, 5);
                        calib.declval = sqlite3_column_double(res, 6);
                        calib.coffset = sqlite3_column_int(res, 7);
                        calib.roffset = sqlite3_column_double(res, 8);
                        calib.poffset = sqlite3_column_double(res, 9);
                        calib.rollo = sqlite3_column_int(res, 10);
                        calib.pitcho = sqlite3_column_int(res, 11);
                        calib.toledd = sqlite3_column_int(res, 12);
                        calib.softi = sqlite3_column_int(res, 13);
                    } else {
                        if (connOk) {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to look up calibration data - using defults : %s", \
                                (char*)sqlite3_errmsg(configParams->conn));
                        }
                        connOk = 0;
                        calib.magXmax = dmagXmax;
                        calib.magYmax = dmagYmax;
                        calib.magZmax = dmagZmax;
                        calib.magXmin = dmagXmin;
                        calib.magYmin = dmagYmin;
                        calib.magZmin = dmagZmin;
                        calib.declval = ddeclval;
                        calib.coffset = calib.roffset = calib.poffset = calib.softi = 0;
                    }
                    sqlite3_finalize(res);
                    memcpy(&configParams->calib, &calib, sizeof(calibration));
                    doUpdate = 0;
                }
                update = 0;
            }
        }

        ct = time(NULL);    // Get a timestamp for this turn

        if ((hdg = i2cReadHdm(configParams->i2cFile, &calib)) < 0) {
            if (retry++ > 3) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Too many read errors, giving up i2c now!");
                break;
            } else continue;
        }

        cnmea.roll_i2cts = ct;
        cnmea.roll  = cnmea.mcomp->roll;
        cnmea.pitch = cnmea.mcomp->pitch;

        // Take over if no NMEA
        if (ct - cnmea.hdg_ts > S_TIMEOUT) {
            cnmea.hdg = hdg;
            cnmea.hdg_i2cts = ct;
        }
    }

    if (configParams->conn) {
        rval = SQLITE_BUSY;
        while(rval == SQLITE_BUSY) { // make sure ! busy ! db locked 
            rval = SQLITE_OK;
            sqlite3_stmt * res = sqlite3_next_stmt(configParams->conn, NULL);
            if (res != NULL) {
                rval = sqlite3_finalize(res);
                if (rval == SQLITE_OK) {
                    rval = sqlite3_close(configParams->conn);
                }
            }
        }
        (void)sqlite3_close(configParams->conn);
    }

    close(configParams->i2cFile);
    configParams->i2cFile = 0;
    configParams->conn = NULL;

    SDL_Log("i2cCollector stopped");

    configParams->numThreads--;

    return 0;
}

// Collect data fron NMEA network server
static int nmeaNetCollector(void* conf)
{
    configuration *configParams = conf;
    int hostResolved = 0;
    IPaddress serverIP;                     // The IP we will connect to
    TCPsocket clientSocket = NULL;          // The socket to use
    SDLNet_SocketSet socketSet = NULL;

    SDL_Log("Starting up NMEA net collector");

    cnmea.net_ts = time(NULL);

    configParams->netStat = 0;
  
     // Initialise SDL_net
    if (SDLNet_Init() < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Cannot  Initialise SDL_net!");
        return 0;
    }

    if ((hostResolved = SDLNet_ResolveHost(&serverIP, configParams->server, configParams->port)) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to resolve the NMEA TCP Server @ %s:%d!", configParams->server, configParams->port);
        return 0;
    }
    Uint8 * dotQuad = (Uint8*)&serverIP.host;
    SDL_Log("Successfully resolved host %s to IP: %d.%d.%d.%d : port %d\n",configParams->server, dotQuad[0],dotQuad[1],dotQuad[2],dotQuad[3], configParams->port);

    int sretry = 0;

    configParams->numThreads++;

    while(1)
    {
        int retry = 0;
        int rretry = 0;
        int activeSockets;

        // Join a socket server whenever found.
        while (!(clientSocket = SDLNet_TCP_Open(&serverIP))) {
            if (retry ++ < 3) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Try to open socket to server %s %s!", configParams->server, SDLNet_GetError());
            } else if (retry == 4) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Supressing message 'Try to open socket to ...' for now");
            }
            if (!configParams->runNet)
                break;
            SDL_Delay(10000);
        }

        // Create the socket set with enough space to store our desired number of connections (i.e. sockets)
        socketSet = SDLNet_AllocSocketSet(1);
        if (socketSet == NULL) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to allocate the socket set!");
            break;
        }

        if (!configParams->runNet)
            break;

        // Add our socket to the socket set for polling
        SDLNet_TCP_AddSocket(socketSet, clientSocket);
        activeSockets = SDLNet_CheckSockets(socketSet, 5000);

        if (activeSockets <1) {
            SDLNet_TCP_DelSocket(socketSet, clientSocket);
            SDLNet_TCP_Close(clientSocket);
            SDLNet_FreeSocketSet(socketSet);
            if (sretry ++ < 3) {
                SDL_Log("There is no socket with data at the moment");
            } else if (sretry == 4) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Supressing message 'There is no socket ...' for now");
            } 
            SDL_Delay(5000);
            continue;
        }

        SDL_Log("There are %d socket(s) with data at the moment", activeSockets);

        retry = sretry = rretry = 0;

        // Now start collect data
        while (configParams->runNet)
        {
            static char nmeastr_p1[NMBUFF];
            static char nmeastr_p2[NMBUFF];
            int cnt = 0;

            if (++retry > 10) break;

            // Check if we got an NMEA response from the server
            if (SDLNet_CheckSockets(socketSet, 3000) > 0)
            {
                memset(nmeastr_p1, 0, sizeof(nmeastr_p1));

                if ((cnt=strnlen(nmeastr_p2, NMBUFF))) { // There is p2 sentence(s) to take care of.
                    memcpy(nmeastr_p1, nmeastr_p2, NMBUFF);
                    memset(nmeastr_p2, 0, sizeof(nmeastr_p2));
                } else {
                    if ((cnt = SDLNet_TCP_Recv(clientSocket, nmeastr_p1, NMBUFF-1)) <= 0) {
                        SDL_Delay(30);
                        continue;
                    }
                }

                retry = 0;
                configParams->netStat = 1;

                SDL_LockMutex(configParams->nm_mutex);
                doNmea(nmeastr_p1, nmeastr_p2, cnt, 1);
                SDL_UnlockMutex(configParams->nm_mutex);

            } else {
                configParams->netStat = 0;
                if (rretry++ > 10)
                    break;
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Retry to read socket from server %s %s!", configParams->server, SDLNet_GetError());
                SDL_Delay(1000);
            }
        }
        // Server possibly gone, try to redo all this
        SDLNet_TCP_DelSocket(socketSet, clientSocket);
        SDLNet_TCP_Close(clientSocket);
        SDLNet_FreeSocketSet(socketSet);
        configParams->netStat = 0;

        if (configParams->runNet != 0)
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Server %s possibly gone, awaiting its return", configParams->server);
    }

    if (clientSocket && socketSet) {
        SDLNet_TCP_DelSocket(socketSet, clientSocket);
        SDLNet_TCP_Close(clientSocket);
        SDLNet_FreeSocketSet(socketSet);
    }

    configParams->netStat = 0;

    SDL_Log("nmeaNetCollector stopped");
    configParams->numThreads--;

    return 0;
}

static int pageSelect(sdl2_app *sdlApp, SDL_Event *event)
{
    // A simple event handler for touch screen buttons at fixed menu bar localtions
    
    int x, y;
    int win_w, win_h;

    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    // Upside down screen
    //x = WINDOW_W -(event->tfinger.x* win_w);
    //y = WINDOW_H -(event->tfinger.y* win_h);

    if (event->type == SDL_FINGERDOWN) {
        x = event->tfinger.x* win_w;
        y = event->tfinger.y* win_h; 
    } else if (event->type == SDL_MOUSEBUTTONDOWN) {
        x = event->button.x;
        y = event->button.y;
    } else return 0;

    x /= sdlApp->conf->scale;
    y /= sdlApp->conf->scale;

    SDL_Point p = (SDL_Point){x, y};

    SDL_Rect MutedR = {65,15,35,35};
    if (sdlApp->conf->runAudio && SDL_PointInRect(&p, &MutedR))
    {
        if (event->type == SDL_MOUSEBUTTONDOWN) {
            sdlApp->conf->muted = !sdlApp->conf->muted;
        }
        return 0;
    }

    SDL_Rect CalibR = {20,60,30,30};
    if (event->user.code != RFB_TOUCH /* not for RFB */) {
        if (sdlApp->curPage == COGPAGE && sdlApp->conf->i2cFile != 0 && SDL_PointInRect(&p, &CalibR)) {
            return CALPAGE;
        }
    }

    if (sdlApp->curPage != DPTPAGE)
        sdlApp->plotMode = 1;

    x = 403;    // Start x here and go left to right
    SDL_Rect MenuItemR = {x,400,50,50};
    if (SDL_PointInRect(&p, &MenuItemR)) { // COG
        return COGPAGE;
    }
    
    MenuItemR.x +=57;
    if (SDL_PointInRect(&p, &MenuItemR)) {  // SOG
        return SOGPAGE;
    }

    MenuItemR.x +=57;
    if (SDL_PointInRect(&p, &MenuItemR)) { // DPT
        sdlApp->plotMode = !sdlApp->plotMode;
        return DPTPAGE;
    }

    MenuItemR.x +=57;
    if (SDL_PointInRect(&p, &MenuItemR)) { // WND
        return WNDPAGE;
    }

    MenuItemR.x +=57;
    if (SDL_PointInRect(&p, &MenuItemR)) { // GPS
        return GPSPAGE;
    }

    MenuItemR.x +=57;
    if (SDL_PointInRect(&p, &MenuItemR)) { // PWR
#ifdef DIGIFLOW
        if (sdlApp->curPage == PWRPAGE)
            return WTRPAGE;
#endif
         return PWRPAGE;
    }

    MenuItemR.x +=57;
    if (SDL_PointInRect(&p, &MenuItemR)) {
        return VIDPAGE;
    }

    SDL_Rect TskPageR = {30,400,50,50};
    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        if (SDL_PointInRect(&p, &TskPageR)) {
            return TSKPAGE;
        }
    }

    return 0;
}

void checkFocus(sdl2_app *sdlApp)
{
    static FILE *fd;
    char line[256];
    char port_hex[10];
    int connected = 0;

    /*
     * Delay rendering loop if we have no VNC client fokus in order to lower the CPU load.
     * This is only relevant if we are running in a VNC client context and that the -v opion is in use.
     * The -v [port#] should reflect the VNC port that the external VNC server was started with.
     * This has nothing to do with the -V option of this program that enables an external VNC serer
     * within this application.
     */

    if (!sdlApp->conf->doFokusCheck) return;

    if (fd == NULL) {
        if ((fd = fopen("/proc/net/tcp", "r")) == NULL) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,  "Couldn't open /proc/net/tcp %s!", SDL_GetError());
            sdlApp->conf->doFokusCheck = 0; // Give up this check and burn some more CPU load
            return;
        }
    }

    snprintf(port_hex, sizeof(port_hex), ":%04X",  sdlApp->conf->doFokusCheck);

    // Skip the first line (the header)
    fgets(line, sizeof(line), fd);

    while (fgets(line, sizeof(line), fd)) {
        char local_addr[128], remote_addr[128];
        unsigned int state;
        // The format in /proc/net/tcp:
        // sl local_address rem_address st tx_queue rx_queue tr tm->when retr
        // We are looking for local address/port and state 01 (ESTABLISHED)
        if (sscanf(line, "%*d: %[^ ] %[^ ] %X", local_addr, remote_addr, &state) == 3) {
            // Check if the local port matches and if the state is 01 (Established)
            if (strstr(local_addr, port_hex) != NULL && state == 1) {
                connected = 1;
                break;
            }
        }
    }

    rewind(fd);

    if (!connected) {
        SDL_Delay(4000);
        if (sdlApp->conf->runAudio)
            sdlApp->conf->muted = 1;    // Prevent warnings sounds when no one watching
    }
}

static void addMenuItems(sdl2_app *sdlApp, TTF_Font *font)
{  
    // Add text on top of a simple menu bar
    char *dpt = "DPT";
    
    int x = 414;    // Start x here and go left to right

    draw_text(sdlApp->renderer, font, "COG", x, 416);   x+=57;

    draw_text(sdlApp->renderer, font, "SOG", x, 416);   x+=57;

    if (sdlApp->curPage == DPTPAGE) {
        if (sdlApp->plotMode) dpt="DPT"; else dpt="PLT";
    }
    draw_text(sdlApp->renderer, font, dpt, x, 416);     x+=57;

    draw_text(sdlApp->renderer, font, "WND", x, 416);   x+=57;

    draw_text(sdlApp->renderer, font, "GPS", x, 416);   x+=57;

#ifdef DIGIFLOW
    if (sdlApp->curPage == PWRPAGE) {
        draw_text(sdlApp->renderer, font, "WTR", x, 416);   x+=57;
    } else {
        draw_text(sdlApp->renderer, font, "PWR", x, 416);   x+=57;
    }
#else
    draw_text(sdlApp->renderer, font, "PWR", x, 416);   x+=57;
#endif

    draw_text(sdlApp->renderer, font, "CAM", x, 416);   x+=57;

    checkFocus(sdlApp);
}

static void setUTCtime(void)
{
    struct tm *settm = NULL;
    struct timeval tv;
    time_t rawtime, sys_rawtime;
    char buf[40];
    static int fails;

    tv.tv_sec = 0;
    tv.tv_usec = 0;

    if (++fails > 20) {
        // No luck - give up this
        cnmea.rmc_tm_set = 2;
        return;
    }
    // UTC of position in hhmmss.sss format + UTC date of position fix, ddmmyy format 
    if (strlen(cnmea.time) + strlen(cnmea.date) < 15) {
        cnmea.rmc_tm_set = 0;  // Try again
        return;
    }

    cnmea.rmc_tm_set = 2;      // One time only

    if (getuid()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Only root can set System UTC time from GPS. Time and date left unchanged!");
        return;
    }

    sys_rawtime = time(&rawtime);
    settm = gmtime(&rawtime);

    setenv("TZ","UTC",1);   // Temporarily set UTC

    buf[2] = '\0';

    strncpy(buf,    cnmea.time,2);
    settm->tm_hour  = atoi(buf);
    strncpy(buf,    &cnmea.time[2],2);
    settm->tm_min   = atoi(buf);
    strncpy(buf,    &cnmea.time[4],2);
    settm->tm_sec   = atoi(buf);

    strncpy(buf,    cnmea.date,2);
    settm->tm_mday  = atoi(buf);
    strncpy(buf,    &cnmea.date[2],2);
    settm->tm_mon   = atoi(buf)-1;
    strncpy(buf,    &cnmea.date[4],2);   
    settm->tm_year  = atoi(buf) +100;
    settm->tm_isdst = 0;

    // This make sense only if net (ntp) time is disabled
    if ((rawtime = mktime(settm)) != (time_t) -1) {
        if (rawtime >= sys_rawtime-10) {    // sys_rawtime-x skew tolerance
            tv.tv_sec = rawtime;
            if (settimeofday(&tv, NULL) < 0) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to set UTC system time from GPS: %s", strerror(errno));
            } else {             
                    rawtime = time(NULL);
                    strftime(buf, sizeof(buf),TIMEDATFMT, localtime(&rawtime));
                    SDL_Log("Got system time from GPS: %s", buf);
            }
        } else { // Could happen if historical data is replayed in the system
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to set UTC system time from GPS as time is moving backwards %jd seconds!", sys_rawtime-rawtime);
        }
    }
    unsetenv("TZ"); // Restore whatever zone we are in
}

// Make sure instruments take shortest route over the 0 - 360 scale
static float rotate(float angle, int res)
{
    float nR = angle;
    static float rot;
    float aR;
    if (res) rot = 0;

    aR = fmodf(rot, 360);
    if ( aR < 0 ) { aR += 360; }
    if ( aR < 180 && (nR > (aR + 180)) ) { rot -= 360; }
    if ( aR >= 180 && (nR <= (aR - 180)) ) { rot += 360; }
    rot += (nR - aR);

    return(rot);
}

static float rotate_a(float angle, int res)
{
    float nR = angle;
    static float rot;
    float aR;
    if (res) rot = 0;

    aR = fmodf(rot, 360);
    if ( aR < 0 ) { aR += 360; }
    if ( aR < 180 && (nR > (aR + 180)) ) { rot -= 360; }
    if ( aR >= 180 && (nR <= (aR - 180)) ) { rot += 360; }
    rot += (nR - aR);

    return(rot);
}

// Use the media player interface for this
static void playWarnSound(const char* soundPath, configuration  *conf)
{
    memset(&conf->playlist, 0 , sizeof(conf->playlist));

    conf->playlist.path = SOUND_PATH;
    conf-> playlist.count = 1;
    conf->playlist.index = 0;

    char **temp = realloc(conf->playlist.files, (conf->playlist.count + 1) * sizeof(*conf->playlist.files));

    conf->playlist.files=temp;

    conf->playlist.files[conf->playlist.count-1] = strdup(soundPath);

    /* Start control thread */
    if (conf->audioThread == NULL)
        conf->audioThread = SDL_CreateThread(control_thread, "audio-control", &conf->playlist);

    if (!conf->audioThread)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "playWarnSound: Control thread error %s", SDL_GetError());
        free(conf->playlist.files[conf->playlist.count-1]);
        free(temp);
        return;
    }

    command_push(CMD_PLAY);

    SDL_Delay(4000);
    free(conf->playlist.files[conf->playlist.count-1]);
    free(temp);
}

// Check for warnings and play sound files periodically
static int threadWarn(void *conf)
{
    configuration *configParams = conf;
    time_t ct;

    configParams->numThreads++; 

    while(configParams->runAudio) {

        if (configParams->muted == 1) {
            SDL_Delay(1000);
            continue;
        }

        ct = time(NULL);    // Get a timestamp for this turn

        if (!(ct - cnmea.dbt_ts > S_TIMEOUT) && cnmea.dbt <= warn.depthw) {
            playWarnSound(SOUND_PATH "shallow-water.wav", configParams);
        }

        if (!(ct - cnmea.curr_ts > S_TIMEOUT) && cnmea.curr <= -warn.highcurrw && configParams->runAudio) {
            playWarnSound(SOUND_PATH "current-high.wav", configParams);
        }

        if (!(ct - cnmea.volt_ts > S_TIMEOUT) && cnmea.volt <= warn.lowvoltw && configParams->runAudio) {
            playWarnSound(SOUND_PATH "low-voltage.wav", configParams);
        }

        if (warn.turnsb && configParams->runAudio) {
            playWarnSound(SOUND_PATH "steer-starboard.wav", configParams);
        }

        if (warn.turnp && configParams->runAudio) {
            playWarnSound(SOUND_PATH "steer-port.wav", configParams);
        }

        if (configParams->runAudio) SDL_Delay(2000);
    }

    SDL_Log("Sound Server stopped");

    configParams->numThreads--;

    return 0;
}

// Check re-emerging power on console event
static int checkConsole(SDL_Event e, sdl2_app *sdlApp)
{
    char cmd[80] = {'\0'};

    if (e.type == SDL_WINDOWEVENT && sdlApp->conf->cursor == 0) {
        if (e.window.event == SDL_WINDOWEVENT_EXPOSED) {
            sprintf(cmd, "wlr-randr --output HDMI-A-1 --mode %dx%d", sdlApp->conf->window_w, sdlApp->conf->window_h);
            Uint32 current_time = SDL_GetTicks();
            // Only reset if more than 1000 ms have passed since the last time
            if (current_time - sdlApp->last_reset_time > 2000) {
                system(cmd);
                SDL_HideWindow(sdlApp->window);
                SDL_SetWindowPosition(sdlApp->window, 0, 0);
                SDL_ShowWindow(sdlApp->window);
                sdlApp->last_reset_time = current_time;
                SDL_PumpEvents();
                SDL_FlushEvent(SDL_WINDOWEVENT);
                SDL_Log("SDL_WINDOWEVENT_EXPOSED handled");
                return 1;
            }
        }
    }
    return 0;
}

// Thread to feed NMEA data from recorded file
static int threadRunPlb(void *conf)
{
    configuration *configParams = conf;
    char buffer[NMBUFF];
    Uint32 ticks_src = 0;
    Uint32 ticks_ref, ticks_start;
    int csErrors = 0;
    int lineCnt = 0;
    int runners[3];

    configParams->numThreads++;

    configParams->runPlbAlive=1;

    // Take down threads
    runners[0] = configParams->runSer;
    runners[1] = configParams->runNet;
    runners[2] = configParams->runAudio;

    configParams->runSer = configParams->runNet = configParams->runAudio = 0;
    SDL_Delay(2000);

    SDL_Log("Starting up NMEA playback");

    ticks_start = SDL_GetTicks()/100;

    while(configParams->runPlb)
    {

        if (configParams->jumpf == 1) { // FF: Fast forward
            for (int i=0; i < 10000; i++) {
                if (fgets(buffer, sizeof(buffer), cnmea.pbFile) == NULL) {
                    break;
                }
            }
            configParams->jumpf = 0;
            ticks_ref=20; ticks_src=0;
            continue;
        }

        if (configParams->jumpf == -1) { // FB: Fast rewind
            if (fseek( cnmea.pbFile, -400000, SEEK_CUR) != 0) {
                fseek( cnmea.pbFile, 0, SEEK_SET);
            } else {
                int ch;
                while ((ch = fgetc( cnmea.pbFile)) != EOF) {
                    if (ch == '\n') {
                        break;
                    }
                }
            }
            configParams->jumpf = 0;
            ticks_ref=20; ticks_src=0;
            continue;
        }

        if (fgets(buffer, sizeof(buffer), cnmea.pbFile) != NULL) {

            lineCnt++;

            if (nmeaChecksum(buffer, NULL, strlen(buffer))) {
                if (csErrors++ > 10 && lineCnt < 20) {
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Repeated checksum errors in playback file. It does not appear to be a genuine NMEA-0183 file.");
                    break;
                }
                continue;
            }

            SDL_LockMutex(configParams->nm_mutex);

            doNmea(buffer, NULL, strlen(buffer), 0);

            char *sc_ptr = strchr(buffer, '#'); // Recorded NMEA with a ms timesamp added after the '#'
            if (sc_ptr != NULL) {
                ticks_ref = (SDL_GetTicks()/100) - ticks_start;
                char *n_ptr = sc_ptr + 1;
                ticks_src=atoi(n_ptr);
            }

            SDL_UnlockMutex(configParams->nm_mutex);
            if (ticks_src) {
                SDL_Delay(abs(ticks_ref-ticks_src));    // Sync to source time stamp
                //printf("del=%d tiks_ref=%d, ticks=%d\n", abs(ticks_ref-ticks_src),ticks_ref, ticks_src );
            } else SDL_Delay(20);
        }
        if (feof(cnmea.pbFile)) {
            rewind(cnmea.pbFile);
            ticks_start = SDL_GetTicks()/100;
        }
    }

    SDL_Log("Stopping NMEA playback");

    // Restore runner's original run status
    configParams->runSer = runners[0];
    configParams->runNet = runners[1];
    configParams->runAudio = runners[2];

    // Re-initialize the system
    openSDL2(configParams, configParams->sdlApp, 0);

    SDL_Delay(2000);

    configParams->numThreads--;

    configParams->runPlbAlive=0;

    return 0;
}

// R/W NMEA files
static int doRecord(sdl2_app *sdlApp, configuration *configParams)
{

    char uploadPath[RMAX_FILENAME];
    char filePath[RMAX_FILENAME];
    static char statusMsg[200];
    int eType = 0;

    rFileOpts df_opts;

    df_opts.uploadPath = uploadPath;
    df_opts.threadPLB = threadRunPlb;
    df_opts.configParams = configParams;
    df_opts.cnm = &cnmea;


    if (!cnmea.rwMode) {
        memset(df_opts.current_input, 0, sizeof(df_opts.current_input));
        strcpy(statusMsg, "EXISTING FILES (CLICK TO SELECT):");
    }

    // Embedded 8x8 bitmap font for A-Z, 0-9, period, underscore, hyphen
    const unsigned char font8x8[256][8] = {
        ['A']={0x18,0x24,0x42,0x42,0x7E,0x42,0x42,0x42}, ['B']={0x7C,0x42,0x42,0x7C,0x42,0x42,0x42,0x7C},
        ['C']={0x3C,0x42,0x40,0x40,0x40,0x40,0x42,0x3C}, ['D']={0x78,0x44,0x42,0x42,0x42,0x42,0x44,0x78},
        ['E']={0x7E,0x40,0x40,0x78,0x40,0x40,0x40,0x7E}, ['F']={0x7E,0x40,0x40,0x78,0x40,0x40,0x40,0x40},
        ['G']={0x3C,0x42,0x40,0x40,0x4E,0x42,0x42,0x3C}, ['H']={0x42,0x42,0x42,0x7E,0x42,0x42,0x42,0x42},
        ['I']={0x3E,0x08,0x08,0x08,0x08,0x08,0x08,0x3E}, ['J']={0x1F,0x04,0x04,0x04,0x04,0x04,0x44,0x38},
        ['K']={0x42,0x44,0x48,0x70,0x48,0x44,0x42,0x42}, ['L']={0x40,0x40,0x40,0x40,0x40,0x40,0x40,0x7E},
        ['M']={0x42,0x66,0x5A,0x42,0x42,0x42,0x42,0x42}, ['N']={0x42,0x62,0x52,0x4A,0x46,0x42,0x42,0x42},
        ['O']={0x3C,0x42,0x42,0x42,0x42,0x42,0x42,0x3C}, ['P']={0x7C,0x42,0x42,0x7C,0x40,0x40,0x40,0x40},
        ['Q']={0x3C,0x42,0x42,0x42,0x42,0x4A,0x44,0x3A}, ['R']={0x7C,0x42,0x42,0x7C,0x48,0x44,0x42,0x42},
        ['S']={0x3C,0x42,0x40,0x3C,0x02,0x02,0x42,0x3C}, ['T']={0x7E,0x08,0x08,0x08,0x08,0x08,0x08,0x08},
        ['U']={0x42,0x42,0x42,0x42,0x42,0x42,0x42,0x3C}, ['V']={0x42,0x42,0x42,0x42,0x42,0x24,0x24,0x18},
        ['W']={0x42,0x42,0x42,0x42,0x4A,0x5A,0x66,0x42}, ['X']={0x42,0x42,0x24,0x18,0x18,0x24,0x42,0x42},
        ['Y']={0x42,0x42,0x24,0x18,0x08,0x08,0x08,0x08}, ['Z']={0x7E,0x02,0x04,0x08,0x10,0x20,0x40,0x7E},
        ['1']={0x10,0x30,0x10,0x10,0x10,0x10,0x10,0x38}, ['2']={0x3C,0x42,0x02,0x3C,0x40,0x40,0x42,0x7E},
        ['3']={0x3C,0x42,0x02,0x3C,0x02,0x02,0x42,0x3C}, ['4']={0x08,0x18,0x28,0x48,0x7E,0x08,0x08,0x08},
        ['5']={0x7E,0x40,0x40,0x7C,0x02,0x02,0x42,0x3C}, ['6']={0x3C,0x40,0x40,0x7C,0x42,0x42,0x42,0x3C},
        ['7']={0x7E,0x02,0x04,0x08,0x10,0x20,0x20,0x20}, ['8']={0x3C,0x42,0x42,0x3C,0x42,0x42,0x42,0x3C},
        ['9']={0x3C,0x42,0x42,0x3E,0x02,0x02,0x42,0x3C}, ['0']={0x3C,0x42,0x46,0x4A,0x52,0x62,0x42,0x3C},
        ['.']={0x00,0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}, ['_']={0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x7E},
        ['-']={0x00,0x00,0x00,0x3E,0x00,0x00,0x00,0x00}, [':']={0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}
    };

    const char* qwerty[] = {
        "1234567890",
        "QWERTYUIOP",
        "ASDFGHJKL.",
        "ZXCVBNM-_"
    };

    typedef struct {
        SDL_Rect rect;
        char label[8];
        char action_char;
    } Key;

    Key keys[60];
    int key_count = 0;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    char *home = getenv("HOME");

    if (home == NULL) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not find the $HOME folder: %s", SDL_GetError());
        return 0;
    }

    snprintf(uploadPath, sizeof(uploadPath), "%s/.upload", home);

    // Create the directory with permissions (0755 = rwxr-xr-x)
    if (mkdir(uploadPath, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH) == 0) {
        SDL_Log("Folder %s created", uploadPath);
    } else {
        // If the mapping already exists (EEXIST), we simply proceed; otherwise, we report an error.
        if (errno != EEXIST) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not create the %s folder: %s", uploadPath, SDL_GetError());
            return 0;
        }
    }

    TTF_Font* fontMsg = TTF_OpenFont(sdlApp->fontPath, 16);
    int rMargin = win_w-100;

    // Scroll variables for the file selector
    int scrl_offset = 0;
    SDL_Rect scrl_up_rect = { rMargin-40, 60, 40, 40 };
    SDL_Rect scrl_dn_rect = { rMargin-40, 110, 40, 40 };

    // Action buttons
    SDL_Rect stop_rect = { rMargin-200, 180, 70, 40 };
    SDL_Rect dele_rect = { rMargin-120, 180, 70, 40 };
    SDL_Rect back_rect = { rMargin-56, 250, 70, 45 };
    SDL_Rect save_rect = { rMargin, 303, 70, 45 };
    SDL_Rect play_rect = { rMargin, 356, 70, 45 };
    SDL_Rect done_rect = { rMargin, 409, 70, 45 };
    SDL_Rect jmpf_rect = { rMargin-110, 180, 40, 40 };
    SDL_Rect jmpb_rect = { rMargin-60, 180, 40, 40 };


    SDL_Rect file_click_areas[RVISIBLE_FILES];

    void init_keyboard() {
        int start_y = back_rect.y;
        int key_w = back_rect.w-20;
        int key_h = back_rect.h;
        int gap = 8;
        key_count = 0;

        for (int row = 0; row < 4; row++) {
            int start_x = 50 + (row * 15);
            int len = strlen(qwerty[row]);
            for (int col = 0; col < len; col++) {
                Key k;
                k.rect.x = start_x + col * (key_w + gap);
                k.rect.y = start_y + row * (key_h + gap);
                k.rect.w = key_w;
                k.rect.h = key_h;
                k.action_char = qwerty[row][col];
                sprintf(k.label, "%c", k.action_char);
                keys[key_count++] = k;
            }
        }

        Key backspace   = { back_rect, "BACK", '\b' };
        keys[key_count++] = backspace;

        Key enter       = { save_rect, "SAVE", '\n' };
        keys[key_count++] = enter;

        Key play        = { play_rect, "PLAY", '\n' };
        keys[key_count++] = play;

        Key done        = { done_rect, "EXIT", '\n' };
        keys[key_count++] = done;
    }

    int is_valid_char(int c) {
        return isalnum(c) || c == '-' || c == '_' || c == '.';
    }

    load_files(&df_opts);
    init_keyboard();
    SDL_StartTextInput(); // Start SDL text input for physical keyboards

    int running = 1;
    SDL_Event e;
    SDL_Rect clicked_rect = {0,0,0,0 };
    int tMark = 0;

    while (running)
    {

        // Failed playback
        if (configParams->runPlbAlive==0 && configParams->runPlb==1) // Thread self terminated
        {
            snprintf(statusMsg, sizeof(statusMsg), "Playback failed due to a badly formatted NMEA-0183 file");
            configParams->runPlb = 0;
            cnmea.rwMode = 0;
            fclose(cnmea.pbFile);
            cnmea.pbFile = NULL;
            memset(df_opts.current_input, 0, sizeof(df_opts.current_input));
        }

        // Finish the write data session. rwMode 3 is set from doNmea() due to a expired file size limit
        // The write data session is running in separate thread
        if (cnmea.rwMode==3) {
            memset(df_opts.current_input, 0, sizeof(df_opts.current_input));
            cnmea.rwMode = 0;
            snprintf(statusMsg, sizeof(statusMsg), "Recording stopped at limit %d bytes", cnmea.conf->rwfilez);
        }

        while (SDL_PollEvent(&e)) {

            SDL_Point p;

            if (e.type == SDL_QUIT) {
                eType=e.type;
                running = 0;
                break;
            } else if (e.type == SDL_KEYDOWN) {   // Use physical keyboard
                if (e.key.keysym.sym == SDLK_BACKSPACE) {
                    size_t len = strlen(df_opts.current_input);
                    if (len > 0) df_opts.current_input[len - 1] = '\0';
                }
            } else if (e.type == SDL_TEXTINPUT) {
                size_t len = strlen(df_opts.current_input);
                // Allow only safe characters for filenames
                char c = e.text.text[0];
                if (len < RMAX_FILENAME - 1 && ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || 
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
                    strcat(df_opts.current_input, e.text.text);
                }
            } else if (e.type == SDL_MOUSEBUTTONDOWN)
            {   // Handle mouse clicks
                int mx = e.button.x;
                int my = e.button.y;

                // Virtual keyboard click
                for (int i = 0; i < key_count; i++) {
                    if (mx >= keys[i].rect.x && mx <= keys[i].rect.x + keys[i].rect.w &&
                        my >= keys[i].rect.y && my <= keys[i].rect.y + keys[i].rect.h)
                    {
                        char c = keys[i].action_char;
                        size_t len = strlen(df_opts.current_input);

                        clicked_rect.x = keys[i].rect.x;
                        clicked_rect.y = keys[i].rect.y;
                        clicked_rect.w = keys[i].rect.w;
                        clicked_rect.h = keys[i].rect.h;
                        p = (SDL_Point){ mx, my };

                        if (SDL_PointInRect(&p, &clicked_rect)) {
                            tMark = 10; // Highlight the clicked key
                        }

                        if (c == '\b') {
                            if (len > 0) df_opts.current_input[len - 1] = '\0';
                        } else {
                            if (len < RMAX_FILENAME - 1)
                            {
                                if (is_valid_char(c))
                                {
                                    df_opts.current_input[len] = tolower(c);
                                    df_opts.current_input[len + 1] = '\0';
                                }

                            }
                        }
                    }
                }

                // Clicking the scroll buttons
                if (mx >= scrl_up_rect.x && mx <= scrl_up_rect.x + scrl_up_rect.w &&
                    my >= scrl_up_rect.y && my <= scrl_up_rect.y + scrl_up_rect.h) {
                    if (scrl_offset > 0) scrl_offset--;
                    clicked_rect = scrl_up_rect;
                    tMark = 10;
                }
                if (mx >= scrl_dn_rect.x && mx <= scrl_dn_rect.x + scrl_dn_rect.w &&
                    my >= scrl_dn_rect.y && my <= scrl_dn_rect.y + scrl_dn_rect.h) {
                    if (scrl_offset < df_opts.file_count - RVISIBLE_FILES) scrl_offset++;
                    clicked_rect = scrl_dn_rect;
                    tMark = 10;
                }

                // Click on a file name in the list.
                for (int i = 0; i < RVISIBLE_FILES && (i + scrl_offset) < df_opts.file_count; i++) {
                    if (mx >= file_click_areas[i].x && mx <= file_click_areas[i].x + file_click_areas[i].w &&
                        my >= file_click_areas[i].y && my <= file_click_areas[i].y + file_click_areas[i].h) {
                        strncpy(df_opts.current_input, df_opts.file_list[i + scrl_offset], RMAX_FILENAME);
                    }
                }

                p = (SDL_Point){ mx, my };

                // We are done with this dialogue
                if (SDL_PointInRect(&p, &done_rect)) {
                    running = 0;
                    break;
                }

                if (SDL_PointInRect(&p, &jmpf_rect)) {
                    configParams->jumpf = 1;
                    clicked_rect = jmpf_rect;
                    tMark = 10;
                }

                if (SDL_PointInRect(&p, &jmpb_rect)) {
                    configParams->jumpf = -1;
                    clicked_rect = jmpb_rect;
                    tMark = 10;
                }

                // Delete a file
                if (SDL_PointInRect(&p, &dele_rect) && strlen(df_opts.current_input) && !cnmea.rwMode)
                {
                    snprintf(filePath, sizeof(filePath), "%s/%s", uploadPath, df_opts.current_input);
                    memset(df_opts.current_input, 0, sizeof(df_opts.current_input));
                    struct stat stats;
                    if (!stat(filePath, &stats))
                    {
                        if (unlink(filePath)) {
                            snprintf(statusMsg, sizeof(statusMsg), "Failed to remove %s: %s", filePath, SDL_GetError());
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "%s", statusMsg);
                        } else {
                            snprintf(statusMsg, sizeof(statusMsg), "File %s successfully removed", filePath);
                            SDL_Log("%s", statusMsg);
                            load_files(&df_opts);
                        }
                    } else {
                        snprintf(statusMsg, sizeof(statusMsg), "Failed to access %s: %s", filePath, SDL_GetError());
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,  "%s", statusMsg);
                    }
                }

                // Read a file
                if (SDL_PointInRect(&p, &play_rect) && cnmea.rwMode==0) {
                    do_file("r", &df_opts);
                }

                // Save a file
                if (SDL_PointInRect(&p, &save_rect) && cnmea.rwMode==0) {
                    do_file("w", &df_opts);
                }

                // Abort a file operation
                if (SDL_PointInRect(&p, &stop_rect) && cnmea.pbFile != NULL && cnmea.rwMode) {
                    configParams->runPlb = 0;   // Terminate the thread
                    SDL_Delay(1000);
                    cnmea.rwMode = 0;
                    fclose(cnmea.pbFile);
                    cnmea.pbFile = NULL;
                    memset(df_opts.current_input, 0, sizeof(df_opts.current_input));
                    snprintf(statusMsg, sizeof(statusMsg), "File operation stopped");
                }
            } else if (e.type == SDL_MOUSEWHEEL) {    // Handle mouse scroll input
                if (e.wheel.y > 0 && scrl_offset > 0) scrl_offset--;
                else if (e.wheel.y < 0 && scrl_offset < df_opts.file_count - RVISIBLE_FILES) scrl_offset++;
            }
        }

        // Draw background
        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0) {
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
        }

        // Draw status messages
        SDL_Color col = {240,255,240,255};
        if (strstr(statusMsg, "ailed") != NULL) {
            col.r = 255; col.g=190; col.b=190;
        }

        // Draw file selector
        draw_textc(sdlApp->renderer, fontMsg, statusMsg, 40, 20, 0, col);

        for (int i = 0; i < RVISIBLE_FILES && (i + scrl_offset) < df_opts.file_count; i++)
        {
            int item_y = 60 + (i * 22);

            // Save clickable area for the file
            file_click_areas[i].x = 50;
            file_click_areas[i].y = item_y;
            file_click_areas[i].w = 600;
            file_click_areas[i].h = 20;

            // Highlight the row faintly to indicate that it is interactive.
            SDL_SetRenderDrawColor(sdlApp->renderer, 45, 45, 45, 255);
            SDL_RenderFillRect(sdlApp->renderer, &file_click_areas[i]);
            SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 255);
            draw_text_r(sdlApp->renderer, df_opts.file_list[i + scrl_offset], 55, item_y + 2, 2, font8x8);
        }

        // Draw scroll buttons
        if (df_opts.file_count >= RVISIBLE_FILES)
        {
            SDL_SetRenderDrawColor(sdlApp->renderer, 60, 60, 60, 255);
            SDL_RenderFillRect(sdlApp->renderer, &scrl_up_rect);
            SDL_RenderFillRect(sdlApp->renderer, &scrl_dn_rect);
            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 255);
            draw_text_r(sdlApp->renderer, "UP", scrl_up_rect.x + 8, scrl_up_rect.y + 12, 1, font8x8);
            draw_text_r(sdlApp->renderer, "DN", scrl_dn_rect.x + 8, scrl_dn_rect.y + 12, 1, font8x8);
        }

        // Draw seek  buttons
        if (cnmea.rwMode==1)
        {
            SDL_SetRenderDrawColor(sdlApp->renderer, 60, 60, 60, 255);
            SDL_RenderFillRect(sdlApp->renderer, &jmpf_rect);
            SDL_RenderFillRect(sdlApp->renderer, &jmpb_rect);
            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 255);
            draw_text_r(sdlApp->renderer, "FF", jmpf_rect.x + 8, jmpf_rect.y + 12, 1, font8x8);
            draw_text_r(sdlApp->renderer, "FB", jmpb_rect.x + 8, jmpb_rect.y + 12, 1, font8x8);
        }

        // Draw stop button
        if (cnmea.rwMode)
        {
            SDL_SetRenderDrawColor(sdlApp->renderer, 60, 60, 60, 255);
            SDL_RenderFillRect(sdlApp->renderer, &stop_rect);
            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 255);
            draw_text_r(sdlApp->renderer, "STOP", stop_rect.x + 8, stop_rect.y + 12, 1,font8x8);
        }

        // Draw delete button
        if (strlen(df_opts.current_input) && !cnmea.rwMode)
        {
            SDL_SetRenderDrawColor(sdlApp->renderer, 60, 60, 60, 255);
            SDL_RenderFillRect(sdlApp->renderer, &dele_rect);
            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 255);
            draw_text_r(sdlApp->renderer, "DELETE", dele_rect.x + 8, dele_rect.y + 12, 1, font8x8);
        }

        // Draw input field
        SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 50, 255);
        SDL_Rect input_box = { 50, 180, 400, 40 };
        SDL_RenderFillRect(sdlApp->renderer, &input_box);
        SDL_SetRenderDrawColor(sdlApp->renderer, 0, 255, 0, 255);
        SDL_RenderDrawRect(sdlApp->renderer, &input_box);
        // Draw filename
        draw_text_r(sdlApp->renderer, df_opts.current_input, 58, 190, 2, font8x8);

        // Draw virtual keyboard
        for (int i = 0; i < key_count; i++)
        {
            SDL_SetRenderDrawColor(sdlApp->renderer, 70, 70, 70, 255);
            SDL_RenderFillRect(sdlApp->renderer, &keys[i].rect);
            SDL_SetRenderDrawColor(sdlApp->renderer, 150, 150, 150, 255);
            SDL_RenderDrawRect(sdlApp->renderer, &keys[i].rect);
            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 255);
            draw_text_r(sdlApp->renderer, keys[i].label, keys[i].rect.x + 10, keys[i].rect.y + 15, 1, font8x8);
        }

        //  Highlight the current key just clicked
        if (tMark-- > 0) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 100);
            SDL_RenderFillRect(sdlApp->renderer, &clicked_rect);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now; // Reset the timer to the current time
        }

        SDL_Delay(60);
    }

    TTF_CloseFont(fontMsg);
    SDL_StopTextInput();

    return eType;
}

// Manage an NMEA2K enabled radio
static int doMedia2k(sdl2_app *sdlApp)
{
    SDL_Event e;
    int eType = 0;

    JL2data jlData;

    memset(&jlData, 0, sizeof(jlData));

    static int is_initiated = 0;

    char buffer[128];

    static int jL_In_PipeFd = -1;
    static int jL_Out_PipeFd = -1;

    jlData.jL_In_PipeFd = jL_In_PipeFd;
    jlData.jL_Out_PipeFd = jL_Out_PipeFd;
    jlData.tot_ptime = 0;
    jlData.vol = 15;

    jlData.fr_start = 87.5f;
    jlData.fr_end = 108.0f;

    TTF_Font* fontSml = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontMsg = TTF_OpenFont(sdlApp->fontPath, 20);

    SDL_Texture* play =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "play.png");
    SDL_Texture* pause = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "pause.png");
    SDL_Texture* stop =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "stop.png");
    SDL_Texture* next =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "next.png");
    SDL_Texture* prev =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "prev.png");
    SDL_Texture* vup =   IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "vup.png");
    SDL_Texture* vdown = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "vdown.png");
    SDL_Texture* mquit =     IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mquit.png");

    SDL_Texture* textBox =  NULL;

    char curDir[PATH_MAX];
    getcwd(curDir, sizeof(curDir));

    if (sdlApp->conf->style == 0) {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
    } else {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
    }

    int w, h;
    SDL_GetWindowSize(sdlApp->window, &w, &h);

    SDL_Rect playR      = {90,h-80,60,60};
    SDL_Rect pauseR     = {playR.x+70,  playR.y,60,60};
    SDL_Rect stopR      = {pauseR.x+70, playR.y,60,60};
    SDL_Rect prevR      = {stopR.x+70,  playR.y,60,60};
    SDL_Rect nextR      = {prevR.x+70,  playR.y,60,60};
    SDL_Rect vdownR     = {nextR.x+90,  playR.y,60,60};
    SDL_Rect vupR       = {vdownR.x+70, playR.y,60,60};
    SDL_Rect vdpR       = {vdownR.x+66, playR.y-16,60,60};
    SDL_Rect mquitR     = {vupR.x+100,  playR.y,60,60};
    SDL_Rect pgBarR     = { 300, 355, 364, 22 };

    SDL_Rect arttBoxR   = {w-230,60,200,200};
    SDL_Rect textBoxR   = {arttBoxR.x-20,arttBoxR.y-14,arttBoxR.w+34,arttBoxR.h+34};

    SDL_Rect navBoxR    = {arttBoxR.x-150, (h/2)-76, 106, 100};

    char path[PATH_MAX];
    snprintf(path, sizeof(path)-1, "%s/%s%s", curDir, IMAGE_PATH, DEF_ACOVER);
    SDL_Texture* DefAlbumArt = IMG_LoadTexture(sdlApp->renderer, path);

    const SDL_Color color_black   = {0,0,0,255};
    const SDL_Color color_white   = {255,255,255,255};
    const SDL_Color color_green   = {0,255,0,255};
    const SDL_Color color_red     = {255,0,0,255};

    float m2f=cnmea.units==METRIC? 1.0f : 3.28084f;

    int running = 1;

    SDL_PumpEvents();
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);

    static time_t last_ct = 0;

    int showNavbox = 1;

    int is_online = 0;

    static int current_source = -1;

    DevSrcs dev_srcs[JL_SOURCE_MAX];
    RDpreset rd_presets[JL_RD_PRESET_MAX];

    SDL_Rect dev_rects[JL_SOURCE_MAX];
    SDL_Rect dev_rectsBox = {40,(h/2)+50,60,24};
    SDL_Rect adev_rect = {dev_rectsBox.x+2,dev_rectsBox.y+2,38,20};

    if (!is_initiated)
        memset(dev_srcs, 0, sizeof(dev_srcs));

    jlData.dev_srcs = dev_srcs;

    // Fetch initial mode i.e. FM, USB etc.
    doJl2k(JL_GETSTATUS, &jlData);

    while (running)
    {
        char msg_tod[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_hdg[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_sog[40] = { "" };
        char msg_stw[40] = { "" };

        time_t ct = time(NULL);     // Get a timestamp for this turn

        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        // Show nav data as a video overlay box
        // HDG - The direction the bow points
        if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
            sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

        // RMC - Recommended minimum specific GPS/Transit data
        if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
            sprintf(msg_sog, "SOG: %.1f", cnmea.sog);

        // VHW - Water speed and Heading
         if (!(ct - cnmea.stw_ts > S_TIMEOUT))
            sprintf(msg_stw, "STW: %.1f", cnmea.stw);

        // WND - Apparent wind speed
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
            sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

        // DBT - Depth Below Transponder
        if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
            sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", cnmea.dbt*m2f);

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);

        while(SDL_PollEvent(&e))
        {
            SDL_Point p;

            if(e.type==SDL_QUIT) {
                running=0;
                break;

            } else if (e.type == SDL_MOUSEMOTION) {

                p = (SDL_Point){e.motion.x, e.motion.y};

            } else if  (e.type == SDL_MOUSEBUTTONDOWN) {
                int x, y;

            if (e.type == SDL_FINGERDOWN) {
                    x = e.tfinger.x* w;
                    y = e.tfinger.y* h;
                    p = (SDL_Point){ x, y };
                } else {
                    p = (SDL_Point){e.button.x, e.button.y};
                }

                if (SDL_PointInRect(&p, &mquitR)) {
                    running=0;
                    break;
                }

                if (SDL_PointInRect(&p, &playR)) {
                    doJl2k(JL_PLAY, &jlData);
                    break;
                }

                if (SDL_PointInRect(&p, &pauseR)) {
                    doJl2k(JL_PAUSE, &jlData);
                    break;
                }

                if (SDL_PointInRect(&p, &stopR)) {
                    doJl2k(JL_STOP, &jlData);
                    break;
                }

                if (SDL_PointInRect(&p, &nextR)) {
                     doJl2k(JL_NEXT, &jlData);
                    break;
                }

                if (SDL_PointInRect(&p, &prevR)) {
                    doJl2k(JL_PREV, &jlData);
                    break;
                }

                if (SDL_PointInRect(&p, &vupR)) {
                    if (jlData.vol +5 <= 100) {
                        jlData.vol += 5;
                        doJl2k(JL_VOL, &jlData);
                    }
                    break;
                }

                if (SDL_PointInRect(&p, &vdownR)) {
                    if (jlData.vol -5 >= 0) {
                        jlData.vol -= 5;
                        doJl2k(JL_VOL, &jlData);
                    }
                    break;
                }

                if (SDL_PointInRect( &p, &dev_rectsBox))
                {
                    for (int i=0; i < jlData.tot_srcs; i++)
                    {
                        if (SDL_PointInRect( &p, &dev_rects[i]))
                        {
                            //printf("click was on %s\n", dev_srcs[i].name);
                            current_source = i;
                            jlData.src = i;
                            doJl2k(JL_SSRCS, &jlData);
                        }
                    }
                }

                if (SDL_PointInRect( &p, &navBoxR)) {
                    showNavbox = !showNavbox;
                    break;
                }
             }
        }

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0) {
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
        }

        SDL_RenderCopyEx(sdlApp->renderer, play,  NULL, &playR,  0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, pause, NULL, &pauseR, 0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, stop,  NULL, &stopR,  0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, next,  NULL, &nextR,  0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, prev,  NULL, &prevR,  0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, vup,   NULL, &vupR,   0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, vdown, NULL, &vdownR, 0, NULL, SDL_FLIP_NONE);

        char buf[10];
        snprintf(buf, sizeof(buf), "%d%c", jlData.vol, '%');
        draw_textc(sdlApp->renderer, fontSml, buf, vdpR.x, vdpR.y , 2, color_white);
        SDL_RenderCopyEx(sdlApp->renderer, mquit, NULL, &mquitR, 0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, DefAlbumArt, NULL, &arttBoxR, 0, NULL, SDL_FLIP_NONE);

        draw_textc(sdlApp->renderer, fontSml, msg_tod, 570, 10, 0, color_white);

        int y = navBoxR.y;
        int x = navBoxR.x +8;

        if (showNavbox) {
            if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_hdg,x, (y+=2), 0, color_green);
            }

            if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_stw,x, (y+=20), 0, color_green);
            }

            if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_sog,x, (y+=20), 0, color_green);
            }

            if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_mtw,x, (y+=20), 0, color_green);
            }

            if (!(ct - cnmea.dbt_ts > S_TIMEOUT)) {
                SDL_Color c = cnmea.dbt <= warn.depthw? color_red : color_green;
                draw_textc(sdlApp->renderer,fontMsg,msg_dbt,x, (y+=20), 0, c);
            }
        }

        if (jlData.tot_ptime || jlData.fr_cur)   // Show current meta data
        {
            char buf[80];
            int indx = (h/2)-100;
            const int incr=24;

            if (strlen(jlData.TrackTitle)>1) {
                snprintf(buf, sizeof(buf), "Title: %s", jlData.TrackTitle);
                draw_textc(sdlApp->renderer, fontMsg, buf, 40, indx, 0, color_black);
            }

            if (strlen(jlData.TrackArtist)>1) {
                snprintf(buf, sizeof(buf), "Artist:%s", jlData.TrackArtist);
                draw_textc(sdlApp->renderer, fontMsg, buf, 40, indx+=incr, 0, color_black);
            }

            if (strlen(jlData.TrackAlbum)>1) {
                snprintf(buf, sizeof(buf), "Album: %s", jlData.TrackAlbum);
                draw_textc(sdlApp->renderer, fontMsg, buf, 40, indx+=incr, 0, color_black);
            }

            if (strlen(jlData.NodeName)) {
                snprintf(buf, sizeof(buf), "Node: %s", jlData.NodeName);
                draw_textc(sdlApp->renderer, fontMsg, buf, 40, 50, 0, color_black);
            }

            jlData.pl.s_duration = jlData.tot_ptime;

            if (jlData.cur_src_type == JL_SOURCE_USB) {
                snprintf(buf, sizeof(buf),
                     "%-12s: %02" PRId64 ":%02" PRId64 " ",
                     "duration",
                     (long)jlData.pl.s_duration >= 0 ? (long)jlData.pl.s_duration / 60 : 0,
                     (long)jlData.pl.s_duration >= 0 ? (long)jlData.pl.s_duration % 60 : 0);

            } else if (jlData.cur_src_type <= JL_SOURCE_DAB) {
                 snprintf(buf, sizeof(buf), "frequency %*s: %.2f", 0, "", jlData.fr_cur);
            }

            if (jlData.cur_src_type <= JL_SOURCE_DAB || jlData.cur_src_type == JL_SOURCE_USB) {
                draw_textc(sdlApp->renderer, fontMsg, buf, 60, pgBarR.y+2, 0, color_white);
            }

            if (jlData.cur_src_type == JL_SOURCE_USB)
            {

                double rems = jlData.pl.s_duration - jlData.cur_ptime;
                snprintf(buf, sizeof(buf),"-%02d:%02d" , (int)rems / 60, (int)rems % 60);
                draw_textc(sdlApp->renderer, fontMsg, buf, pgBarR.x+pgBarR.w+10, pgBarR.y+2, 0, color_white);

                double curpos = jlData.cur_ptime;
                draw_progress_bar(sdlApp->renderer, pgBarR.x, pgBarR.y, pgBarR.w, pgBarR.h, curpos, &jlData.pl);

            } else if (jlData.cur_src_type <= JL_SOURCE_DAB)
            {

                snprintf(buf, sizeof(buf),"%.2f", jlData.fr_end);
                draw_textc(sdlApp->renderer, fontMsg, buf, pgBarR.x+pgBarR.w+10, pgBarR.y+2, 0, color_white);

                jlData.pl.s_duration = jlData.fr_end;
                double curpos = (jlData.fr_cur - jlData.fr_start) * jlData.fr_end / (jlData.fr_end - jlData.fr_start);

                draw_progress_bar(sdlApp->renderer, pgBarR.x, pgBarR.y, pgBarR.w, pgBarR.h, curpos, &jlData.pl);
            }
        }

        if (jlData.tot_srcs > 0 && is_initiated)    // Draw a box with available audio sources
        {
            SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 160);
            dev_rectsBox.w = (jlData.tot_srcs*adev_rect.w+2*jlData.tot_srcs)+2;
            SDL_RenderFillRect(sdlApp->renderer, &dev_rectsBox);

            for (int i=0; i < jlData.tot_srcs; i++) {
                SDL_SetRenderDrawColor(sdlApp->renderer, 50, 50, 50, 160);
                SDL_RenderFillRect(sdlApp->renderer, &dev_rects[i]);
                draw_textc(sdlApp->renderer, fontSml, dev_srcs[i].name,
                    dev_rects[i].x+19 ,dev_rectsBox.y+3, 2, current_source == i? color_green : color_white);
            }
        }

        SDL_RenderPresent(sdlApp->renderer);

        memset(buffer, 0, sizeof(buffer));

        if (!is_online || !is_initiated)
        {
            if (!jlData.jL_Out_PipeFd) {
                SDL_Delay(2000);
                continue;
            }

            if (!doJl2k(JL_NNAME, &jlData) && jlData.NodeName[0] != '\0')
            {
                if (!is_initiated)
                {
                    jlData.tot_srcs = 0;
                    doJl2k(JL_SRC_COUNT, &jlData);

                    for (int i = 0; i < jlData.tot_srcs; i++)
                    {
                        jlData.src = i;
                        doJl2k(JL_SRC, &jlData);

                        int parsed = sscanf(jlData.src_string, "%x:%x:%x:%19s",
                                            &dev_srcs[i].index,
                                            &dev_srcs[i].sourceType,
                                            &dev_srcs[i].sourceNumber,
                                            dev_srcs[i].name);

                        if (parsed == 4) {
                           // printf("Success! Index: %d, Type: %d, Num: %d, Name: %s\n",
                             //      dev_srcs[i].index, dev_srcs[i].sourceType, dev_srcs[i].sourceNumber, dev_srcs[i].name);
                            is_initiated = 1;
                        } else {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "(doMedia2k) Error when parsning %s (got %d of 4 field)", jlData.src_string, parsed);
                            memset(dev_srcs, 0, sizeof(dev_srcs));
                            jlData.tot_srcs = 0;
                            is_initiated = 0;
                            break;
                        }
                        adev_rect.x = ((adev_rect.w+2)*i)+dev_rectsBox.x+2;
                        dev_rects[i] = adev_rect;
                        if (dev_srcs[i].sourceType == jlData.cur_src_type)
                            current_source = i;
                    }
                }
                is_online = 1;
            }
        }

        if (doJl2k(JL_PING, &jlData)) {
            strncpy(jlData.NodeName, "Offline", sizeof(jlData.NodeName));
            is_online = 0;
            jlData.TrackTitle[0] =  '\0';
            jlData.TrackArtist[0] = '\0';
            jlData.TrackAlbum[0] =  '\0';
        }

        if (ct >= last_ct +2 && jlData.jL_Out_PipeFd >0 && is_online)
        {

            if (jlData.cur_src_type == JL_SOURCE_USB)
            {
                jlData.TrackTitle[0] =  '\0';
                jlData.TrackArtist[0] = '\0';
                jlData.TrackAlbum[0] =  '\0';
                jlData.pl.num_ticks = 0;

                if (!doJl2k(JL_PLAYD, &jlData) && is_online)
                {
                    int parsed = sscanf(jlData.buffer, "%63[^:]:%63[^:]:%63[^:]:%" SCNu16 ":%" SCNu16,
                        jlData.TrackTitle,
                        jlData.TrackArtist,
                        jlData.TrackAlbum,
                        &jlData.tot_ptime,
                        &jlData.cur_ptime);
                    if (parsed != 5) {
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                            "(doMedia2k) Error when parsning %s (got %d of 5 field)", buffer+9, parsed);
                    }
                }

                //printf("cur=%d, tot=%d %s  %s  %s\n", jlData.cur_ptime, jlData.tot_ptime, jlData.TrackAlbum,jlData.TrackArtist, jlData.TrackTitle);
                last_ct = ct;
            } else if (jlData.cur_src_type <= JL_SOURCE_DAB)
            {
                jlData.TrackTitle[0] =  '\0';
                jlData.TrackArtist[0] = '\0';
                jlData.TrackAlbum[0] =  '\0';

                // Ask for pre-sets just one per player session
                if (jlData.preset_stat && !jlData.tot_presets)
                {
                    RDpreset apreset;

                    int max_presets = 1;
                    jlData.tot_presets = 0;

                    for (int i = 0; i< max_presets; i++)
                    {
                        jlData.src = i;
                        doJl2k(JL_GET_PRESET_SRCS, &jlData);

                        if (jlData.PresetString[0] != '\0') {

                            int parsed = sscanf(jlData.PresetString, "%d:%d:%lf:%63[^:]",
                                &apreset.count,
                                &apreset.index,
                                &apreset.freqMHz,
                                apreset.name);
                                if (parsed != 4) {
                                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                        "(doMedia2k) Error when parsning %s (got %d of 4 field)", jlData.PresetString, parsed);
                                    max_presets = 0;
                                    break;
                                }

                            max_presets = apreset.count;
                            rd_presets[jlData.tot_presets++] = apreset;
                        }
                    }
                    jlData.pl.num_ticks = jlData.tot_presets;

                    for (int i =0; i < jlData.pl.num_ticks; i++) {
                        double curtick = rd_presets[i].freqMHz;
                        double tickpos = (curtick - jlData.fr_start) * jlData.fr_end / (jlData.fr_end - jlData.fr_start);

                        jlData.pl.ticks[i] = (int)tickpos;
                    }
                }


                if (!jlData.preset_stat) {
                    doJl2k(JL_PRESET_STAT, &jlData);
                }

                doJl2k(JL_GET_CUR_FREQ, &jlData);

            }
        }

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now; // Reset the timer to the current time
        }

        SDL_Delay(200);

    }

    TTF_CloseFont(fontSml);
    TTF_CloseFont(fontMsg);

    SDL_DestroyTexture(play);
    SDL_DestroyTexture(pause);
    SDL_DestroyTexture(stop);
    SDL_DestroyTexture(next);
    SDL_DestroyTexture(prev);
    SDL_DestroyTexture(vup);
    SDL_DestroyTexture(vdown);
    SDL_DestroyTexture(mquit);
    SDL_DestroyTexture(DefAlbumArt);

    return eType;
}

// Show the media page
static int doMedia(sdl2_app *sdlApp)
{
    SDL_Event e;
    int eType = 0;

    int wasMuted = sdlApp->conf->muted;
    sdlApp->conf->muted = 1;    // Prevent warnings

    int muted = 0;
    int apause = 0;

    struct stat stats;
    char curDir[PATH_MAX];

    TTF_Font* fontSml = TTF_OpenFont(sdlApp->fontPath, 14);
    TTF_Font* fontMsg = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontWar = TTF_OpenFont(sdlApp->fontPath, 32);

    SDL_Texture* play =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "play.png");
    SDL_Texture* pause = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "pause.png");
    SDL_Texture* stop =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "stop.png");
    SDL_Texture* next =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "next.png");
    SDL_Texture* prev =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "prev.png");
    SDL_Texture* vup =   IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "vup.png");
    SDL_Texture* vdown = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "vdown.png");

    SDL_Texture* up =    IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "up.png");
    SDL_Texture* down =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "down.png");
    SDL_Texture* back =  IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "back.png");
    SDL_Texture* aeq =   IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "aeq.png");
    SDL_Texture* scr =   IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "search.png");

    SDL_Texture* mquit =     IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mquit.png");
    SDL_Texture* muteBar =   IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");
    SDL_Texture* nfscrBar  = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "nfscr.png");
    SDL_Texture* jlBar     = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "jl-logo.png");

    SDL_Texture* textBox =  NULL;

    if (sdlApp->conf->style == 0) {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");       
    } else {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
    }

    // Save where we are ..
    getcwd(curDir, sizeof(curDir));

    int w, h;
    SDL_GetWindowSize(sdlApp->window, &w, &h);

    SDL_Rect playR      = {90,h-80,60,60};

    SDL_Rect aeqR       = {playR.x-70,  playR.y+10,40,40};
    SDL_Rect aeqCanvasR = {26, (h/2)-10, 400, 160};

    SDL_Rect pauseR     = {playR.x+70,  playR.y,60,60};
    SDL_Rect stopR      = {pauseR.x+70, playR.y,60,60};
    SDL_Rect prevR      = {stopR.x+70,  playR.y,60,60};
    SDL_Rect nextR      = {prevR.x+70,  playR.y,60,60};
    SDL_Rect vdownR     = {nextR.x+90,  playR.y,60,60};
    SDL_Rect vupR       = {vdownR.x+70, playR.y,60,60};
    SDL_Rect vdpR       = {vdownR.x+66, playR.y-16,60,60};
    SDL_Rect mquitR     = {vupR.x+100,  playR.y,60,60};
    SDL_Rect arttBoxR   = {w-230,60,200,200};
    SDL_Rect sliderR    = {10, 40, 30, 200};
    SDL_Rect textBoxR   = {arttBoxR.x-20,arttBoxR.y-14,arttBoxR.w+34,arttBoxR.h+34};
    SDL_Rect nfscrBarR  = {w-80,arttBoxR.y-14,60,60};   
    SDL_Rect videoBarR  = {0, 0, w, h};
    SDL_Rect navBoxR    = {20, 20, 106, 100};

    int rMargin = w/2+100;
    int scrl_offset = 0;
    SDL_Rect pgBarR       = { 300, 355, 364, 22 };
    SDL_Rect scrl_bk_rect = { rMargin-30, 40,  50, 50 };
    SDL_Rect scrl_up_rect = { rMargin-30, 100, 50, 50 };
    SDL_Rect scrl_dn_rect = { rMargin-30, 160, 50, 50 };
    SDL_Rect dbtR = {w-400, h-170, 300, 32};
    SDL_Rect file_click_areas[MVISIBLE_FILES];

    int col = 0;
    const int searchLetters = 26;

    int mx = 64;
    SDL_Rect searchBoxEnabledR = {mx, (h/2)-10, 42, 42};

    SDL_Rect searchBoxR = {mx, (h/2)-10, 382, 128 };
    SDL_Rect searchR[searchLetters];
    SDL_Rect searchaR = {mx, (h/2)-10, 40, 40};
    for (int i=0; i < searchLetters; i++) {
        if (++col > 8) {searchaR.y += 42; searchaR.x = mx; col = 0;}
        else searchaR.x += 42;
        searchR[i] = searchaR;
    }

    SDL_Rect mutebarR   = {w-70,h-70,40,40};
    SDL_Rect jlBarR     = {w-70,h-120,40,40};

    static char folder_path[RMAX_FILENAME];
    strcpy(folder_path, sdlApp->conf->media_path);

    static char current_input[RMAX_FILENAME];
    memset(current_input, 0, sizeof(current_input));

    // Playlist playlist;
    memset(&sdlApp->conf->playlist, 0 , sizeof(sdlApp->conf->playlist));

    static char albumArtPath[RMAX_FILENAME];
    strncpy(albumArtPath, folder_path, sizeof(albumArtPath));

    sdlApp->conf->playlist.path = folder_path;
    sdlApp->conf->playlist.apath = albumArtPath;

    // Fetch media root content
    if (scandirs(&sdlApp->conf->playlist))
        return eType;

#if 0
    // Print all saved filenames
    printf("Found in root dir %zu files:\n", playlist.count);

    for (size_t i = 0; i < playlist.count; i++) {
        printf("[%zu]: %s\n", i, playlist.files[i]);
    }
#endif

    chdir(folder_path);

    SDL_Log("doMedia: Begin: %d Hz, %d channels\n", sdlApp->conf->obtained.freq, sdlApp->conf->obtained.channels);

    g_job_mutex = SDL_CreateMutex();
    SDL_LockMutex(g_job_mutex);
    g_current_job = job;
    SDL_UnlockMutex(g_job_mutex);

    /* Start control the thread */
    if (sdlApp->conf->audioThread == NULL) {
        sdlApp->conf->audioThread = SDL_CreateThread(control_thread, "audio-control", &sdlApp->conf->playlist);
    }

    if (!sdlApp->conf->audioThread)
    {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "doMedia: Control thread error %s", SDL_GetError());
        return eType;
    }

    int running;
    int dragging;
    int newDir;
    int newDirBack;

    dragging = newDir = 0;
    running = 1;

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    float volume_percent = 0.0f;

    if (sdlApp->conf->snd_useMixer) {
        volume_percent = get_current_volume(sdlApp);
    }

    float volume_rel = volume_percent;
    float volume_show = volume_percent;

    int left_dirs[200];
    int left_dirs_indx = 0;
    int show_dbtw = 1;
    int current_position = 0;
    player_set_cur_pos_sec(0.0f);

    int fullScr = 0;   
    const int fullScr_tm = 300;
    int fullScr_t = fullScr_tm;
    int showNavbox = 1;

    int video_width=videoBarR.w;
    int video_height=videoBarR.h;

    // Allocate a target frame for YUV420P data:
    AVFrame *yuv_frame = av_frame_alloc();
    yuv_frame->format  = AV_PIX_FMT_YUV420P;
    yuv_frame->width   = video_width;
    yuv_frame->height  = video_height;
    av_frame_get_buffer(yuv_frame, 32);

    const SDL_Color color_black   = {0,0,0,255};
    const SDL_Color color_white   = {255,255,255,255};
    const SDL_Color color_green   = {0,255,0,255};
    const SDL_Color color_red     = {255,0,0,255};

    char path[PATH_MAX];
  
    SDL_Texture *dvd_texture = NULL;
    SDL_Texture* DefAlbumArt = NULL;
    SDL_Texture* albumArt = NULL;
    snprintf(path, sizeof(path)-1, "%s/%s%s", curDir, IMAGE_PATH, DEF_ACOVER);
    DefAlbumArt = IMG_LoadTexture(sdlApp->renderer, path);

    int aeq_enabled = 0;
    int seach_enabled = 0;
    int searchButton = 0;
    int in_root_path = 0;

    SDL_PumpEvents();
    SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);

    M2TsData m2tsd;
    memset(&m2tsd, 0, sizeof(m2tsd));

    char m2ts_root[RMAX_FILENAME] = { '\0' };

    int is_bd = 0;

    while (running)
    {
        char msg_tod[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_hdg[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_sog[40] = { "" };
        char msg_stw[40] = { "" };

        time_t ct = time(NULL);    // Get a timestamp for this turn

        if (fullScr && fullScr_t) {
                fullScr_t--;
        } else if (!fullScr) {fullScr_t = fullScr_tm;}

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        // Show nav data as a video overlay box
        // HDG - The direction the bow points
        if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
            sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

        // RMC - Recommended minimum specific GPS/Transit data
        if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
            sprintf(msg_sog, "SOG: %.1f", cnmea.sog);

        // VHW - Water speed and Heading
         if (!(ct - cnmea.stw_ts > S_TIMEOUT))
            sprintf(msg_stw, "STW: %.1f", cnmea.stw);

        // WND - Apparent wind speed
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
            sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

        // DBT - Depth Below Transponder
        if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
            sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", cnmea.dbt*m2f);

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);

        newDirBack = 0;

         while(SDL_PollEvent(&e))
        {
            SDL_Point p;

            if (sdlApp->conf->aeq.is_present && aeq_enabled && e.type != SDL_QUIT) {
                // Check if the event was meant for the equalizer
                if (doEqalizer(sdlApp, &aeqCanvasR, e, fontSml)) continue;
            }

            if(e.type==SDL_QUIT) {
                running=0;
                eType=e.type;
                break;

            } else if (e.type == SDL_MOUSEMOTION && dragging == 1) {

                    SDL_Point p = (SDL_Point){e.motion.x, e.motion.y};

                    if (SDL_PointInRect(&p, &sliderR) && !fullScr) {
                        int mouseY = p.y;
                        static int lastY;
                        int newY;

                        newY = mouseY/26;

                        if (abs(newY - lastY) <= 26) {  // ~row step within the scroll ed area

                            if (newY > lastY) {
                                if (scrl_offset < sdlApp->conf->playlist.count - MVISIBLE_FILES) {scrl_offset++;}
                            } else if (newY < lastY) {
                                if (scrl_offset > 0) scrl_offset--;
                            }

                            lastY = newY;
                        }
                }

            } else if  (e.type == SDL_MOUSEBUTTONDOWN) {
                int x, y;

            if (e.type == SDL_FINGERDOWN) {
                    x = e.tfinger.x* w;
                    y = e.tfinger.y* h;
                    p = (SDL_Point){ x, y };
                } else {
                    p = (SDL_Point){e.button.x, e.button.y};
                }
                if (SDL_PointInRect(&p, &aeqR) && sdlApp->conf->aeq.is_present) {
                    aeq_enabled = !aeq_enabled;
                }

                if (SDL_PointInRect(&p, &searchBoxR) && seach_enabled) {

                    for (int i = 0; i < searchLetters; i++) {
                        if (SDL_PointInRect(&p, &searchR[i])) {
                            sdlApp->conf->playlist.search = (char)i+0x41;
                            newDir = 1;
                            break;
                        }
                        if (newDir) break;
                    }
                }
                if (SDL_PointInRect(&p, &searchBoxEnabledR) && searchButton) {
                    seach_enabled = !seach_enabled;
                    if (!seach_enabled) {
                        sdlApp->conf->playlist.search = 0;
                        newDir = 1;
                    }
                }
                if (SDL_PointInRect(&p, &playR)) {
                    command_push(CMD_PLAY);
                    apause = 0;
                }
                if (SDL_PointInRect(&p, &pauseR)) {
                    if ((apause = ! apause)) {
                        fullScr_t = fullScr = 0;
                        command_push(CMD_PAUSE);
                    }
                    else {
                        command_push(CMD_PLAY);
                    }
                }
                if (SDL_PointInRect(&p, &stopR)) {
                    apause = fullScr_t = fullScr = 0;
                    command_push(CMD_STOP); SDL_Delay(500); command_push(CMD_STOP);
                    if (albumArt) {
                        SDL_DestroyTexture(albumArt);
                        albumArt = NULL;
                    }
                    freeEmbeddedArt();
                    if (dvd_texture) {
                        SDL_DestroyTexture(dvd_texture);
                        dvd_texture = NULL;
                    }
                }
                if (SDL_PointInRect(&p, &mquitR)) {
                    apause = fullScr_t = fullScr = 0;
                    command_push(CMD_STOP);
                    if (albumArt) {
                        SDL_DestroyTexture(albumArt);
                        albumArt = NULL;
                    }
                    freeEmbeddedArt();
                    if (dvd_texture) {
                        SDL_DestroyTexture(dvd_texture);
                        dvd_texture = NULL;
                    }
                    running=0;
                    break;
                }
                if (SDL_PointInRect(&p, &nextR)) {
                    command_push(CMD_NEXT);
                }
                if (SDL_PointInRect(&p, &prevR)) {
                    command_push(CMD_PREVIOUS);
                }
                if (SDL_PointInRect(&p, &sliderR) && !fullScr) {
                    dragging = 1;
                }
                if (SDL_PointInRect(&p, &dbtR)) {
                    show_dbtw = !show_dbtw;
                }
                if (SDL_PointInRect( &p, &navBoxR) && fullScr) {
                    showNavbox = !showNavbox;
                    fullScr_t =  0;
                    break;
                }
                if (SDL_PointInRect(&p, &arttBoxR) && media_is_video()) {
                    if (!apause)
                        fullScr = !fullScr;
                }
                if (SDL_PointInRect(&p, &videoBarR) && fullScr) {
                   fullScr_t = fullScr_tm;
                }
                if (SDL_PointInRect(&p, &pgBarR))
                {
                    // Calculate where in the bar the user clicked (0 to pgBarR.w)
                    int clicked_x = e.button.x - pgBarR.x;

                    // Clamd the value to be within range
                    if (clicked_x < 0) {
                        clicked_x = 0;
                    } else if (clicked_x > pgBarR.w) {
                        clicked_x = pgBarR.w;
                    }

                    // Calculate the proportion (0.0 to 1.0) and multiply by the duration
                    double  setval = (float)clicked_x / (float)pgBarR.w;
                    player_set_cur_pos_sec(round(setval * sdlApp->conf->playlist.s_duration));
                    command_push(CMD_JUMP);
                }
                if (sdlApp->conf->snd_useMixer && !muted) {

                    if (SDL_PointInRect(&p, &vupR)) {
                        volume_rel += 0.1f;
                        if (volume_rel < 0.0f) volume_rel = 0.0f;
                        if (volume_rel > 1.0f) volume_rel = 1.0f;

                        volume_show = volume_percent = volume_rel;
                        set_alsa_volume(sdlApp, volume_percent);
                        // Callback volume control for HDMI devices i.e use_sw_vol
                        sdlApp->conf->udata->volume = volume_rel;

                    } else if (SDL_PointInRect(&p, &vdownR)) {

                        volume_rel -= 0.1f;
                        if (volume_rel < 0.0f) volume_rel = 0.0f;
                        if (volume_rel > 1.0f) volume_rel = 1.0f;

                        volume_show = volume_percent = volume_rel;
                        set_alsa_volume(sdlApp, volume_percent);
                        sdlApp->conf->udata->volume = volume_rel;
                    }
                }

                if (SDL_PointInRect(&p, &mutebarR)) {
                    sdlApp->conf->udata->mute = (muted = ! muted);
                }

                if (SDL_PointInRect(&p, &jlBarR)) {
                    doMedia2k(sdlApp);
                }

                // Clicking the scroll buttons
                if (SDL_PointInRect(&p, &scrl_up_rect) && !fullScr) {
                    if (scrl_offset > 0) scrl_offset--;
                }
                if (SDL_PointInRect(&p, &scrl_dn_rect) && !fullScr) {
                    if (scrl_offset < sdlApp->conf->playlist.count - MVISIBLE_FILES) {scrl_offset++;}
                }

                // Move backwards in file path
                if (SDL_PointInRect(&p, &scrl_bk_rect) && !fullScr) {
                    if (strncmp(folder_path, sdlApp->conf->media_path, sizeof(folder_path)-1)) {
                    char *p = strrchr(folder_path, '/');
                        if (p != NULL) {
                            *p = '\0';
                            p = strrchr(folder_path, '/');
                            if (p != NULL) {
                                p++;
                                *p = '\0';
                            }
                        }
                        command_push(CMD_STOP);
                        if (left_dirs_indx > 0) --left_dirs_indx;
                        newDir = 1;
                        newDirBack= 1;
                        apause = 0;
                    }
                }

                if (!fullScr)
                {
                    // Click on a file name in the list.
                    for (int i = 0; i < MVISIBLE_FILES && (i + scrl_offset) < sdlApp->conf->playlist.count; i++) {
                        if (SDL_PointInRect(&p, &file_click_areas[i])) {
                            if (stat(sdlApp->conf->playlist.files[i + scrl_offset], &stats)) {
                                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,  "doMedia: Couldn't stat %s %s",
                                    sdlApp->conf->playlist.files[i + scrl_offset], SDL_GetError());
                                continue;
                            }
                            if (S_ISDIR(stats.st_mode)) {
                                strncat(folder_path, sdlApp->conf->playlist.files[i + scrl_offset], sizeof(folder_path)-1);
                                strncat(folder_path, "/", sizeof(folder_path)-1);
                                fullScr_t = fullScr = 0;
                                command_push(CMD_STOP);
                                newDir = 1;  sdlApp->conf->playlist.search = 0;
                                left_dirs[left_dirs_indx++] = scrl_offset;
                            } else {
                                strncpy(current_input, sdlApp->conf->playlist.files[i + scrl_offset], RMAX_FILENAME);
                                sdlApp->conf->playlist.index = i + scrl_offset;
                                fullScr_t = fullScr = 0;
                                command_push(CMD_STOP);
                                command_push(CMD_PLAYSEL);
                                p.x = p.y = 0;
                            }
                        }
                    }
                }

                if (newDir) {break;}

            } else if (e.type == SDL_MOUSEWHEEL && !fullScr) {    // Handle mouse scroll input
                if (e.wheel.y > 0 && scrl_offset > 0) scrl_offset--;
                else if (e.wheel.y < 0 && scrl_offset < sdlApp->conf->playlist.count - MVISIBLE_FILES) scrl_offset++;
            }

            if (e.type == SDL_MOUSEBUTTONUP)
                dragging = 0;
        }

        if (!running) break;

        if (sdlApp->conf->klicked_media_path != NULL) {
            strncpy(folder_path, sdlApp->conf->klicked_media_path, sizeof(folder_path));
            strncat(folder_path, "/", sizeof(folder_path)-1);
            sdlApp->conf->klicked_media_path = NULL;
            command_push(CMD_PLAY);
            newDir = 1;
        }

        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

        if (newDir == 1) {
            aeq_enabled = 0;
            apause = 0;

            SDL_Delay(40);

            if (albumArt) {
                SDL_DestroyTexture(albumArt);
                albumArt = NULL;
            }

            if (dvd_texture) {
                SDL_DestroyTexture(dvd_texture);
                dvd_texture = NULL;
            }

            freeEmbeddedArt();

            doVaClean(sdlApp);
            m2ts_clean(&m2tsd);
            is_bd = 0;

            char bd_disc_path[PATH_MAX] = { '\0' };

            // Check if we are moving inside a BDMV/STREAM  path
            if (newDirBack) {
                strncpy(bd_disc_path, folder_path, strlen(folder_path)-1);
                    char *p = strrchr(bd_disc_path, '/');
                    if (p != NULL) {
                        *p = '\0';
                        if (!strncmp(++p, "BDMV", 4)) {
                             p = strrchr(bd_disc_path, '/');
                             if (p != NULL) {
                                *p = '\0';
                                if (!stat(bd_disc_path, &stats)) {
                                    snprintf(folder_path, sizeof(folder_path), "%s/", bd_disc_path);
                                }
                            }
                        }
                    }
                    m2ts_root[0] = '\0';
            } else {
                snprintf(bd_disc_path, sizeof(bd_disc_path), "%sBDMV/", folder_path);
                if (!stat(bd_disc_path, &stats)) {
                    snprintf(bd_disc_path, sizeof(bd_disc_path), "%sBDMV/STREAM/", folder_path);
                    if (!stat(bd_disc_path, &stats)) {
                        strncpy(m2ts_root, folder_path, sizeof(m2ts_root));
                        strncpy(folder_path, bd_disc_path, sizeof(folder_path));
                    }
                }
            }

            scrl_offset = left_dirs[left_dirs_indx];
            sdlApp->conf->playlist.path = folder_path;
            sdlApp->conf->playlist.apath = albumArtPath;

            strncpy(albumArtPath, folder_path, sizeof(albumArtPath));

            // Scan the new folder
            if (scandirs(&sdlApp->conf->playlist)) {
                running = 0;
                continue;
            }

#if 0
            // Print all saved filenames
            printf("Found in new dir %zu files:\n", playlist.count);

            for (size_t i = 0; i < playlist.count; i++) {
                printf("[%zu]: %s\n", i, playlist.files[i]);
            }
#endif
            chdir(folder_path);
            newDir = 0;

            continue;
        }

        SDL_LockMutex(g_job_mutex);
        if (g_current_job != NULL)
        {
            update_video_texture(sdlApp->renderer, &vr,
                 &g_current_job->video_queue,
                 g_current_job->video_time_base,
                 get_video_clock());
        } else if (vr.texture != NULL) {
            video_renderer_cleanup(&vr);
        }
        SDL_UnlockMutex(g_job_mutex);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0) {
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
        }

        SDL_Rect vb = fullScr == 1? videoBarR : arttBoxR;
        if (vr.texture != NULL && vr.yuv_frame != NULL) {
            // Black background in the video frame (for potential letterbox bars)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
            SDL_RenderFillRect(sdlApp->renderer, &vb);

            // Draw the video itself with the correct proportions
            SDL_Rect dst = calculate_aspect_rect(vb, vr.yuv_frame->width, vr.yuv_frame->height);
            SDL_RenderCopy(sdlApp->renderer, vr.texture, NULL, &dst);

            if (fullScr && fullScr_t) {
                SDL_RenderCopyEx(sdlApp->renderer, nfscrBar, NULL, &nfscrBarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        // We are asked to go into DVD Menu Mode?
        if (media_is_iso() && g_current_job != NULL && SDL_AtomicGet(&g_current_job->ps.is_in_menu))
        {
            int rval = do_dvd_menu(sdlApp->renderer, g_current_job, w, h);
            if (!rval) {
                command_push(CMD_PLAY); // Play the selected chapter now
            }
            SDL_AtomicSet(&g_current_job->ps.is_in_menu, 0);
        }

        if (media_is_iso() && g_current_job != NULL && g_current_job->ps.v_ctx != NULL
             && !SDL_AtomicGet(&g_current_job->ps.is_in_menu))
        {
            // Create the texture as soon as the decoder has opened the video stream
            if (dvd_texture == NULL && g_current_job->ps.v_ctx != NULL &&
                g_current_job->ps.v_ctx->width > 0 && g_current_job->ps.v_ctx->height > 0)
            {
                dvd_texture = SDL_CreateTexture(sdlApp->renderer, SDL_PIXELFORMAT_YV12,
                    SDL_TEXTUREACCESS_STREAMING, g_current_job->ps.v_ctx->width, g_current_job->ps.v_ctx->height);
                if (!media_is_iso()) apause = 1; // Await CMD_PLAY
                g_current_job->ps.first_frame_drawn = 0;
            }

            if (dvd_texture != NULL)
            {
                // Only pick new squares from the queue if we are NOT paused!
                if (!g_current_job->ps.paused)
                {
                    // Check if there is a finished frame in the queue
                    SDL_LockMutex(g_current_job->ps.v_mutex);
                    int has_frame = (g_current_job->ps.v_size > 0);
                    SDL_UnlockMutex(g_current_job->ps.v_mutex);

                    if (has_frame)
                    {
                        VideoPicture *vp = &g_current_job->ps.v_queue[g_current_job->ps.v_rindex];

                        int action = 1; // Draw and remove, 0 = wait (leave as is), -1 = discard (left behind)

                        // Lip-sync: Compare the frame's PTS against the audio clock
                        if (g_current_job->ps.a_ctx && g_current_job->ps.bytes_per_sec > 0)
                        {
                            double a_clk = get_dvd_audio_clock(g_current_job);

                            if (a_clk > 0.001) {
                                SDL_LockMutex(g_current_job->ps.audio_mutex);
                                double video_delay = g_current_job->ps.video_sync_offset;
                                SDL_UnlockMutex(g_current_job->ps.audio_mutex);

                                double diff = vp->pts - a_clk + video_delay;

                                if (diff > 0.008) {
                                    action = 0;       // Video comes before sound: leave the box in the queue until the next round
                                } else if (diff < -0.10 && diff > -0.50) {
                                    action = -1;      // The video is behind the audio: discard the frame without rendering it
                                }
                            }
                        }

                        if (action == 1) {

                          SDL_UpdateYUVTexture(dvd_texture, NULL,
                                vp->yuv_frame->data[0], vp->yuv_frame->linesize[0],
                                vp->yuv_frame->data[1], vp->yuv_frame->linesize[1],
                                vp->yuv_frame->data[2], vp->yuv_frame->linesize[2]);
                                g_current_job->ps.first_frame_drawn = 1;
                        }

                        // Remove the box from the queue ONLY if it was drawn (1) or discarded (-1)
                        if (action != 0) {
                            SDL_LockMutex(g_current_job->ps.v_mutex);
                            av_frame_unref(vp->yuv_frame);
                            g_current_job->ps.v_rindex = (g_current_job->ps.v_rindex + 1) % VIDEO_QUEUE_SIZE;
                            g_current_job->ps.v_size--;
                            SDL_CondSignal(g_current_job->ps.v_cond);
                            SDL_UnlockMutex(g_current_job->ps.v_mutex);
                        }
                    }

                    SDL_Rect vb = fullScr == 1 ? videoBarR : arttBoxR;

                    SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
                    SDL_RenderFillRect(sdlApp->renderer, &vb);

                    if (g_current_job->ps.first_frame_drawn) {
                        SDL_Rect dst = calculate_aspect_rect(vb, g_current_job->ps.v_ctx->width, g_current_job->ps.v_ctx->height);
                        SDL_RenderCopy(sdlApp->renderer, dvd_texture, NULL, &dst);
                    }
                }
            }
        }

        if (!fullScr && searchButton) {
            SDL_RenderCopyEx(sdlApp->renderer, scr, NULL, &searchBoxEnabledR, 0, NULL, SDL_FLIP_NONE);
        }

        // Show the search dialogue
        if (seach_enabled && !fullScr) {
            char sc[sizeof(char)+1] = { 'A', '\0' };
            for (int i=0; i < searchLetters; i++) {
                SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(sdlApp->renderer, 128, 128, 128, 230);
                SDL_RenderFillRect(sdlApp->renderer, &searchR[i]);
                draw_textc(sdlApp->renderer, fontSml, sc, searchR[i].x+16 ,searchR[i].y+16, 0, (SDL_Color){255,255,255,255});
                sc[0]++;
            }
        }

        if (fullScr_t) {

            // Begin render stuff on this page
            SDL_RenderCopyEx(sdlApp->renderer, play,  NULL, &playR,  0, NULL, SDL_FLIP_NONE);

            if (sdlApp->conf->aeq.is_present && !fullScr) {
                SDL_RenderCopyEx(sdlApp->renderer, aeq,  NULL, &aeqR,  0, NULL, SDL_FLIP_NONE);
            }

            if (apause) {
                // Set the pause texture's alpha
                SDL_SetTextureAlphaMod(pause, 100);
            } else {
                // Restore to full visibility when the pause is over
                SDL_SetTextureAlphaMod(pause, 255);
            }

            SDL_RenderCopyEx(sdlApp->renderer, pause, NULL, &pauseR, 0, NULL, SDL_FLIP_NONE);
            SDL_RenderCopyEx(sdlApp->renderer, stop,  NULL, &stopR,  0, NULL, SDL_FLIP_NONE);
            SDL_RenderCopyEx(sdlApp->renderer, next,  NULL, &nextR,  0, NULL, SDL_FLIP_NONE);
            SDL_RenderCopyEx(sdlApp->renderer, prev,  NULL, &prevR,  0, NULL, SDL_FLIP_NONE);

            if (sdlApp->conf->snd_showMixer)
            {
                SDL_RenderCopyEx(sdlApp->renderer, vup,   NULL, &vupR,   0, NULL, SDL_FLIP_NONE);
                SDL_RenderCopyEx(sdlApp->renderer, vdown, NULL, &vdownR, 0, NULL, SDL_FLIP_NONE);
                if (volume_show)
                {
                    char buf[10];
                    snprintf(buf, sizeof(buf), "%.0f%c", volume_show*100, '%');
                    draw_textc(sdlApp->renderer, fontSml, buf, vdpR.x, vdpR.y , 2, color_white);
                }
            }

            SDL_RenderCopyEx(sdlApp->renderer, mquit, NULL, &mquitR, 0, NULL, SDL_FLIP_NONE);

            if (muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }

            SDL_RenderCopyEx(sdlApp->renderer, jlBar, NULL, &jlBarR, 0, NULL, SDL_FLIP_NONE);
        }

        static int last_item_y;
        const int irow_height = 26;

        char fb_disc_name[PATH_MAX] = { '\0' };

        if (sdlApp->conf->playlist.apath != NULL) {
            strncpy(fb_disc_name, sdlApp->conf->playlist.apath, strlen(sdlApp->conf->playlist.apath)-1);

            char *ptr = strrchr(fb_disc_name, '/');
            if (ptr) {
                *ptr = '\0';
                snprintf(fb_disc_name, 38, "%s", basename(fb_disc_name));
            } else fb_disc_name[0] = '\0';
        }

        if (scrl_offset >= sdlApp->conf->playlist.count) {scrl_offset = 0;}

        if (!fullScr)
        {
            if (!is_bd)
            {   // Initialize an m2ts session
                char *p = strrchr(sdlApp->conf->playlist.files[scrl_offset], '.');
                if (p != NULL && !strcasecmp(++p, "m2ts"))
                { 
                    m2ts_init(&m2tsd, &sdlApp->conf->playlist);

                    if ((m2tsd.m2ts_ntitles = get_m2ts_title(m2ts_root, &m2tsd)) >0 ) {
                        is_bd = 1;
                    } else {
                        is_bd = 0;
                        m2ts_clean(&m2tsd);
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                            "(doMedia) Could not initiate m2ts playback: %s", sdlApp->conf->playlist.files[scrl_offset]);
                    }
                }
            }

            int row_cnt = 0;

            // Draw the clickable file selector
            for (int i = 0; i < MVISIBLE_FILES && (i + scrl_offset) < sdlApp->conf->playlist.count; i++)
            {
                int item_y = 40 + (row_cnt++ * irow_height);
                sliderR.h = item_y - 16;
                // Save clickable area for the file
                file_click_areas[i].x = 50;
                file_click_areas[i].y = last_item_y = item_y;
                file_click_areas[i].w = 400;
                file_click_areas[i].h = 24;

                // Do not include VTS_. That is the task of the DVD menu.
                if (!strncmp(sdlApp->conf->playlist.files[i + scrl_offset], "VTS_", 4))
                    continue;

                int bd_title_not_found = 1;

                if (is_bd)
                {   // Check if this m2ts file from the list actually match the ones we want
                    for (int j = 0; j < m2tsd.m2ts_ntitles; j++)
                    {
                        char *ptr = strrchr(m2tsd.m2ts_path[j], '/');
                        ptr++;
                        if (!strcmp(ptr, sdlApp->conf->playlist.files[i + scrl_offset])) {
                            bd_title_not_found = 0; break;
                        }
                    }

                    if (bd_title_not_found) {
                        row_cnt--;
                        continue;
                    }
                }

                // Highlight the row faintly to indicate that it is interactive.
                SDL_SetRenderDrawColor(sdlApp->renderer, 45, 45, 45, 255);
                SDL_RenderFillRect(sdlApp->renderer, &file_click_areas[i]);
                SDL_SetRenderDrawColor(sdlApp->renderer, 200, 200, 200, 255);

                //  Highlight the current row just clicked and/or advance scrl_offset if auto-play ++
                if (SDL_AtomicGet(&sdlApp->conf->playlist.active) && sdlApp->conf->playlist.index - scrl_offset >=0
                    && sdlApp->conf->playlist.index - scrl_offset < MVISIBLE_FILES)
                {
                    SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
                    SDL_SetRenderDrawColor(sdlApp->renderer, 255 , 255, 255, 22);
                    SDL_RenderFillRect(sdlApp->renderer, &file_click_areas[sdlApp->conf->playlist.index - scrl_offset]);
                }

                char title[PATH_MAX] = {'\0'};
                SDL_Color color;
                stat(sdlApp->conf->playlist.files[i + scrl_offset], &stats);
                if (S_ISDIR(stats.st_mode)) {
                    color = color_green;
                } else {
                    color = color_white;
                    if (sdlApp->conf->playlist.track_no[i + scrl_offset] > 0) {
                        strncpy(title, sdlApp->conf->playlist.titles[i + scrl_offset], sizeof(title)-1);
                        title[38] = '\0';
                    }
                }

                char *display_name;

                if ( *title == '\0' || S_ISDIR(stats.st_mode)) {
                    // Present a file item without the suffix
                    char filenm[PATH_MAX];
                    strncpy(filenm, sdlApp->conf->playlist.files[i + scrl_offset], sizeof(filenm)-1);
                    filenm[38] = '\0';  // Don't spill through the rect.
                    char *p = strrchr(filenm, '.');
                    if (p != NULL) {*p = '\0';}

                    {
                        // Remove any leading track numbers
                            display_name = filenm;
                        if (isdigit((unsigned char)filenm[0])) {
                            int dummy_index;
                            int bytes_read = 0;
                            // %d reads the numbers, %n counts the total number of bytes read,
                            // and " " (the space) matches whitespace following the number
                            if (sscanf(filenm, "%d %n", &dummy_index, &bytes_read) >= 1) {
                                display_name = filenm + bytes_read;
                            }
                        }
                    }
                } else display_name = title;

                if (strlen(display_name) && !strncmp(display_name, "VIDEO_TS", 8) && fb_disc_name[0] != 0)
                {
                    display_name = fb_disc_name;
                }

                if (is_bd && m2tsd.m2ts_title != NULL && row_cnt-1 < m2tsd.m2ts_ntitles) {
                    if (strlen(m2tsd.m2ts_title[row_cnt-1])) display_name = m2tsd.m2ts_title[row_cnt-1];
                }

                draw_textc(sdlApp->renderer, fontMsg, display_name, 55, item_y + 2, 0, color);
            }

            // Slider background
            if ((sdlApp->conf->playlist.count >  MVISIBLE_FILES) && !is_bd)
            {
                SDL_SetRenderDrawColor(sdlApp->renderer, dragging == 0?80:130, dragging == 0?80:130, dragging == 0?80:130, 255);
                SDL_RenderFillRect(sdlApp->renderer, &sliderR);

                // Draw scroll buttons
                if (sdlApp->conf->playlist.count >= MVISIBLE_FILES)
                {
                    SDL_RenderCopyEx(sdlApp->renderer, up, NULL, &scrl_up_rect, 0, NULL, SDL_FLIP_NONE);
                    SDL_RenderCopyEx(sdlApp->renderer, down, NULL, &scrl_dn_rect, 0, NULL, SDL_FLIP_NONE);
                }
            }

            if (strncmp(folder_path, sdlApp->conf->media_path, sizeof(folder_path)-1)) {
                in_root_path = 0;
                SDL_RenderCopyEx(sdlApp->renderer, back, NULL, &scrl_bk_rect, 0, NULL, SDL_FLIP_NONE);
            } else {in_root_path = 1;}

            draw_textc(sdlApp->renderer, fontMsg, msg_tod, 570, 10, 0, color_white);
        }

        // Data to manage the progress bar
        static Uint64 track_start_ms;
        static Uint64 pause_start_ms;
        static Uint64 paused_total_ms;
        static int player_paused;
        static int pgIndx;

        int indx = 0;
        const int incr=20;

        if (!fullScr)
        {
            // Draw now playing fields whit meta data
            if (SDL_AtomicGet(&sdlApp->conf->playlist.active) && !aeq_enabled)
            {
                // Fetch meta data and show them
                show_audio_metadata(&sdlApp->conf->playlist);

                if (!track_start_ms) {
                    track_start_ms = SDL_GetTicks64();
                    paused_total_ms = 0;
                    pause_start_ms = 0;
                    player_paused = 0; 
                    pgIndx = sdlApp->conf->playlist.index;
                    goto endf;
                }

                if (sdlApp->conf->playlist.index != pgIndx)
                    track_start_ms = 0;

                if (sdlApp->conf->playlist.paused) {
                    if (!pause_start_ms)
                        pause_start_ms = SDL_GetTicks64();
                    player_paused = 1;
                }

                if (player_paused && !sdlApp->conf->playlist.paused) {
                    paused_total_ms += SDL_GetTicks64() - pause_start_ms;
                    player_paused = 0;
                    pause_start_ms = 0;
                }

                indx = last_item_y+irow_height+10;

                if (get_audio_clock() > 0.2f)   // Show meta data only when playing something
                {
                    if (strlen(sdlApp->conf->playlist.title)) {
                        sdlApp->conf->playlist.title[40] = '\0';
                        strncat(&sdlApp->conf->playlist.title[40], "...", sizeof(sdlApp->conf->playlist.title));
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.title, 60, indx, 0, color_black);
                    }
                    if (strlen(sdlApp->conf->playlist.artist)) {
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.artist, 60, indx+=incr, 0, color_black);
                    }
                    if (strlen(sdlApp->conf->playlist.album)) {
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.album, 60, indx+=incr, 0, color_black);
                    }
                    if (strlen(sdlApp->conf->playlist.album_artist)) {
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.album_artist, 60, indx+=incr, 0, color_black);
                    }
                    if (strlen(sdlApp->conf->playlist.genre)) {
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.genre, 60, indx+=incr, 0, color_black);
                    }
                    if (strlen(sdlApp->conf->playlist.date)) {
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.date, 60, indx+=incr, 0, color_black);
                    }
#if 0
                    if (strlen(sdlApp->conf->playlist.track)) {
                        draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.track, 60, indx+=incr, 0, color_black);
                    }
#endif
                    
                }
                
                endf:
            } else {
                track_start_ms = 0;
                pause_start_ms = 0;
                paused_total_ms = 0;
                player_paused = 0;
                pgIndx=0;
            }
        }

        aeqCanvasR.y = last_item_y+30;

        if (!fullScr) {
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        // Show DVD Album Title
        if (media_is_iso() && !fullScr && g_current_job->ps.first_frame_drawn && !aeq_enabled) {
            if (strlen(sdlApp->conf->playlist.album)) {
                draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.album, 60, indx, 0, color_black);
            }
        }

        // Show search button only on media root level
        if (in_root_path && !aeq_enabled && !fullScr) {
            searchButton = 1;
        } else { searchButton = 0; sdlApp->conf->playlist.search = 0; seach_enabled = 0; }


        // Load album art from file
        if (!media_is_video())
        {
            if (albumArt == NULL)
                albumArt = IMG_LoadTexture(sdlApp->renderer, albumArtPath);
        }

        // Show album art from file or embedded in the media file itself
        if ((!fullScr && !media_is_video()) || apause)
        {
            if (albumArt != NULL) {

                SDL_RenderCopyEx(sdlApp->renderer, albumArt, NULL, &arttBoxR, 0, NULL, SDL_FLIP_NONE);
            } else {
                if ((albumArt = getEmbeddedArt(sdlApp->renderer)) == NULL) {
                    SDL_RenderCopyEx(sdlApp->renderer, DefAlbumArt, NULL, &arttBoxR, 0, NULL, SDL_FLIP_NONE);
                }
            }
        }

        // Show the progress bar
        if (strnlen(sdlApp->conf->playlist.duration, 40) && fullScr_t && SDL_AtomicGet(&sdlApp->conf->playlist.active) && !aeq_enabled)
        {
            current_position = player_get_cur_pos_sec();

            draw_textc(sdlApp->renderer, fontMsg, sdlApp->conf->playlist.duration, 60, pgBarR.y+6, 0, color_white);

            int rems = sdlApp->conf->playlist.s_duration - current_position;
            char buf[20];
            snprintf(buf, sizeof(buf),"-%02d:%02d" , rems / 60, rems % 60);
            draw_textc(sdlApp->renderer, fontMsg, buf, pgBarR.x+pgBarR.w+10, pgBarR.y+6, 0, color_white);

            if (strlen(sdlApp->conf->playlist.duration)) {
                draw_progress_bar(sdlApp->renderer, pgBarR.x, pgBarR.y, pgBarR.w, pgBarR.h, current_position, &sdlApp->conf->playlist);
            }
        }

        // Show the equalizer
        if (aeq_enabled && !fullScr) {
            SDL_Event dummy_event;
            dummy_event.type = 0;
            doEqalizer(sdlApp, &aeqCanvasR, dummy_event, fontSml);
        }

        if (!(ct - cnmea.dbt_ts > S_TIMEOUT) && cnmea.dbt <= warn.depthw && ct % 5 && show_dbtw)
        {
            draw_textc(sdlApp->renderer, fontWar, msg_dbt, dbtR.x, dbtR.y, 0, color_red);
        }

        if (fullScr_t <= 0 && showNavbox && media_is_video()) {
            int y = navBoxR.y;
            int oy = y;
            int oh = navBoxR.h;
            int x = navBoxR.x +8;

            if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_hdg,x, (y+=2), 0, color_green);
            }

            if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_stw,x, (y+=20), 0, color_green);
            }

            if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_sog,x, (y+=20), 0, color_green);
            }

            if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontMsg,msg_mtw,x, (y+=20), 0, color_green);
            }

            if (!(ct - cnmea.dbt_ts > S_TIMEOUT)) {
                SDL_Color c = cnmea.dbt <= warn.depthw? color_red : color_green;
                draw_textc(sdlApp->renderer,fontMsg,msg_dbt,x, (y+=20), 0, c);
            }

            if (y > oy) {
                SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(sdlApp->renderer, 0 , 0, 0, 40);
                navBoxR.h = (y+2);
                SDL_RenderFillRect(sdlApp->renderer, &navBoxR);
                navBoxR.h = oh;
            }
        }

        if (fullScr && !SDL_AtomicGet(&sdlApp->conf->playlist.active)) {
            fullScr = 0;
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now; // Reset the timer to the current time
        }

        // React to an EOF for ISO
        if( media_is_iso() && sdlApp->conf->playlist.s_duration) {
            if (player_get_cur_pos_sec()+1 >= sdlApp->conf->playlist.s_duration) {
                fullScr_t = fullScr = 0;
                command_push(CMD_STOP); SDL_Delay(500); command_push(CMD_STOP);
                sdlApp->conf->playlist.duration[0] = '\0';
                sdlApp->conf->playlist.s_duration = 0;
            }
        }

        if (vr.texture == NULL && dvd_texture == NULL)
            SDL_Delay(100);
        else SDL_Delay(2);
    }

    int retry =(WATCHDOG_INTERVAL_MS/1000)+1;  // Force a watchdog time-out
    while (command_push(CMD_STOP) < 0) {
        if (!--retry) break;
        SDL_Delay(1000);
    }

    if (!retry) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "doMedia: STOP failed"); 
    }

    m2ts_clean(&m2tsd);
    doVaClean(sdlApp);

    freeEmbeddedArt();

    sdlApp->conf->udata->mute = 0;
    SDL_DestroyMutex(g_job_mutex);

    chdir(curDir);

    TTF_CloseFont(fontSml);
    TTF_CloseFont(fontMsg);
    TTF_CloseFont(fontWar);

    SDL_DestroyTexture(play);
    SDL_DestroyTexture(pause);
    SDL_DestroyTexture(stop);
    SDL_DestroyTexture(next);
    SDL_DestroyTexture(prev);
    SDL_DestroyTexture(vup);
    SDL_DestroyTexture(vdown);
    SDL_DestroyTexture(up);
    SDL_DestroyTexture(down);
    SDL_DestroyTexture(back);
    SDL_DestroyTexture(aeq);
    SDL_DestroyTexture(scr);
    SDL_DestroyTexture(mquit);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(nfscrBar);
    SDL_DestroyTexture(albumArt);
    SDL_DestroyTexture(DefAlbumArt);
    SDL_DestroyTexture(textBox);
    SDL_DestroyTexture(dvd_texture);
    SDL_DestroyTexture(jlBar);
    sdlApp->conf->muted = wasMuted;

    return eType;
}

// ------------------------------------------------------------
// Public funktion
// ------------------------------------------------------------

static int scan_cover_art(const char *base_path, CoverList *list)
{
    if (!base_path || !list)
        return -1;

    int rval = 0;

    list->paths = NULL;
    list->cover = NULL;
    list->count = 0;
    list->index = 0;

    if (scan_directory(base_path, list) != 0) {
        coverlist_free(list);
        rval = -1;
    }

    scan_directorys(-1, NULL);

    return rval;
}

// Show the media by (album) cover page
static int doMediaByCover(sdl2_app *sdlApp)
{
    SDL_Texture* mquit = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mclose.png");

    TTF_Font* fontMsg = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Event e;
    int eType = 0;

    int wasMuted = sdlApp->conf->muted;
    sdlApp->conf->muted = 1;    // Prevent warnings

    char folder_path[RMAX_FILENAME];
    static char klicked_folder_path[RMAX_FILENAME];

    CoverList covers = {0};

    if (!strlen(sdlApp->conf->media_path))
        return -1;

    strcpy(folder_path, sdlApp->conf->media_path);
    sdlApp->conf->klicked_media_path = NULL;

    covers.paths = NULL;
    covers.cover = NULL;
    covers.count = 0;
    covers.renderer = sdlApp->renderer;

    int w, h;
    SDL_GetWindowSize(sdlApp->window, &w, &h);

    SDL_Rect mquitR     = {w-75, h-40 ,64,30};

    int pic_indx = 0;

    const int x_start = 55;
    const int y_start = 20;
    const int w_start = 130;
    const int h_start = 130;
    const int wh_padding = 10;
    const int row_step = y_start + wh_padding;

    SDL_Event dummy_event;
    while (SDL_PollEvent(&dummy_event)) {
        // clear the event queue
    }

    if (scan_cover_art(folder_path, &covers) == 0)
    {
        int running = 1;
        int total_pages = (covers.count > 0) ? (covers.count + 14) / 15 : 1;

        // Variables for distinguishing between clicks and drag-scrolling over the album area
        int pointer_down = 0;
        int is_scrolling = 0;
        int drag_start_y = 0;
        int last_step_y = 0;
        const int DRAG_THRESHOLD = 10; // Pixels before the movement counts as a scroll

        // The entire area covering the 15 albums (5 columns x 3 rows)
        SDL_Rect gridArea = {
            x_start,
            y_start,
            5 * (w_start + wh_padding) - wh_padding,
            3 * (h_start + wh_padding) - wh_padding
        };

        while (running)
        {
            char msg_src[40] = { "" };

            while (SDL_PollEvent(&e))
            {

                SDL_Point p;

                if (e.type == SDL_QUIT) {
                    running = 0;
                    eType = e.type;
                    break;
                }

                // WHEN THE USER PRESSES DOWN (Mouse or touchscreen)
                if (e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_FINGERDOWN) {
                    if (e.type == SDL_FINGERDOWN) {
                        p.x = (int)(e.tfinger.x * w);
                        p.y = (int)(e.tfinger.y * h);
                    } else {
                        p.x = e.button.x;
                        p.y = e.button.y;
                    }

                    if (SDL_PointInRect(&p, &mquitR)) {
                        running = 0;
                        sdlApp->conf->klicked_media_path = NULL;
                        continue;
                    }

                    // Start tracking if the press occurs over the album area
                    if (SDL_PointInRect(&p, &gridArea)) {
                        pointer_down = 1;
                        is_scrolling = 0;
                        drag_start_y = p.y;
                        last_step_y = p.y;
                    }
                }
                // WHEN THE USER DRAGS WHILE KEEPING THE BUTTON/FINGER PRESSED DOWN
                else if ((e.type == SDL_MOUSEMOTION || e.type == SDL_FINGERMOTION) && pointer_down) {
                    if (e.type == SDL_FINGERMOTION) {
                        p.x = (int)(e.tfinger.x * w);
                        p.y = (int)(e.tfinger.y * h);
                    } else {
                        p.x = e.motion.x;
                        p.y = e.motion.y;
                    }

                    // Check whether we have moved past the threshold for a click
                    if (!is_scrolling && abs(p.y - drag_start_y) > DRAG_THRESHOLD) {
                        is_scrolling = 1;
                        last_step_y = p.y; // Reset here for a soft start
                    }

                    if (is_scrolling) {
                        int delta_y = p.y - last_step_y;

                        // Swipe up -> scroll down the list (+5)
                        if (delta_y <= -row_step) {
                            if (pic_indx + 5 < covers.count) {
                                pic_indx += 5;
                            }
                            last_step_y = p.y;
                        }
                        // Drag downwards -> scroll upwards in the list (-5)
                        else if (delta_y >= row_step) {
                            if (pic_indx >= 5) {
                                pic_indx -= 5;
                            } else {
                                pic_indx = 0;
                            }
                            last_step_y = p.y;
                        }
                    }
                }
                else if (e.type == SDL_MOUSEBUTTONUP || e.type == SDL_FINGERUP) {
                    if (pointer_down) {
                        if (e.type == SDL_FINGERUP) {
                            p.x = (int)(e.tfinger.x * w);
                            p.y = (int)(e.tfinger.y * h);
                        } else {
                            p.x = e.button.x;
                            p.y = e.button.y;
                        }

                        // If we have NOT scrolled -> interpret this as the selection of an album!
                        if (!is_scrolling && p.x >= x_start && p.y >= y_start) {
                            int clicked_col = (p.x - x_start) / (w_start + wh_padding);
                            int clicked_row = (p.y - y_start) / (h_start + wh_padding);

                            if (clicked_col >= 0 && clicked_col < 5 && clicked_row >= 0 && clicked_row < 3) {
                                int local_x = (p.x - x_start) % (w_start + wh_padding);
                                int local_y = (p.y - y_start) % (h_start + wh_padding);

                                if (local_x <= w_start && local_y <= h_start) {
                                    int j = (clicked_row * 5) + clicked_col;
                                    int clicked_index = pic_indx + j;

                                    if (clicked_index < (int)covers.count && covers.cover[clicked_index] != NULL) {
                                        strncpy(klicked_folder_path, covers.paths[clicked_index], sizeof(klicked_folder_path));
                                        klicked_folder_path[sizeof(klicked_folder_path) - 1] = '\0';

                                        char *slash = strrchr(klicked_folder_path, '/');
                                        if (slash != NULL) {
                                            *slash = '\0';
                                            sdlApp->conf->klicked_media_path = klicked_folder_path;

                                            // Restore status before we jump into playback
                                            pointer_down = 0;
                                            is_scrolling = 0;

                                            if (doMedia(sdlApp) == SDL_QUIT) {
                                                eType = SDL_QUIT;
                                                running = 0;
                                                break;
                                            }
                                            SDL_PumpEvents();
                                            SDL_FlushEvents(SDL_FIRSTEVENT, SDL_LASTEVENT);

                                        }
                                    }
                                }
                            }
                        }

                        pointer_down = 0;
                        is_scrolling = 0;
                    }
                }
                else if (e.type == SDL_MOUSEWHEEL) {
                    if (e.wheel.y > 0) {
                        if (pic_indx >= 5) {
                            pic_indx -= 5;
                        } else {
                            pic_indx = 0;
                        }
                    } else if (e.wheel.y < 0) {
                        if (pic_indx + 5 < covers.count) {
                            pic_indx += 5;
                        }
                    }
                }
            }

            if (sdlApp->conf->style == 0)
                SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
            else
                SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

            SDL_RenderClear(sdlApp->renderer);

            if (sdlApp->conf->style == 0) {
                SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
            }

            SDL_Rect pictBarR = {x_start, y_start, w_start, h_start};

            for (int i = pic_indx, j = 0; (i < 15 + pic_indx) && (i < (int)covers.count); i++, j++)
            {
                if (covers.cover[i] == NULL) {
                    continue;
                }

                // % 5 yields the column (0, 1, 2, 3, 4
                int col = j % 5;

                // / 5 yields the row (0, 1, 2)
                int row = j / 5;

                pictBarR.x = x_start + (col * (w_start+wh_padding));
                pictBarR.y = y_start + (row * (h_start+wh_padding));

                SDL_RenderCopyEx(sdlApp->renderer, covers.cover[i], NULL, &pictBarR, 0, NULL, SDL_FLIP_NONE);
            }

            SDL_SetTextureBlendMode(mquit, SDL_BLENDMODE_BLEND);
            SDL_SetTextureAlphaMod(mquit, 128);
            SDL_RenderCopyEx(sdlApp->renderer, mquit, NULL, &mquitR, 0, NULL, SDL_FLIP_NONE);

            int current_page = (pic_indx / 15) + 1;

            snprintf(msg_src, sizeof(msg_src), "Found %ld albums. Page %d of %d", covers.count, current_page, total_pages);

            SDL_Color c = (SDL_Color){255,255,255,255};

            draw_textc(sdlApp->renderer,fontMsg,msg_src, x_start ,h-40, 0, c);

            SDL_RenderPresent(sdlApp->renderer);

            Uint64 now = SDL_GetTicks64();
            if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
                sd_notify(0, "WATCHDOG=1");
                sdlApp->conf->last_watchdog_tick = now; // Reset the timer to the current time
            }

            SDL_Delay(100);
        }

        coverlist_free(&covers);

    } else { eType = -1;}

    TTF_CloseFont(fontMsg);
    SDL_DestroyTexture(mquit);

    if (covers.paths != NULL)
        coverlist_free(&covers);

    sdlApp->conf->muted = wasMuted;

    if (eType == -1)
        return doMedia(sdlApp);
    else return eType;

}

// Present the compass with heading and roll
static int doCompass(sdl2_app *sdlApp)
{
    SDL_Event e;
    TTF_Font* fontCog = TTF_OpenFont(sdlApp->fontPath, 42);
    TTF_Font* fontRoll = TTF_OpenFont(sdlApp->fontPath, 22);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Texture* compassRose;
    SDL_Texture* windScale;
    SDL_Texture* textBox;
    SDL_Texture* outerRing = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "outerRing.png");
    SDL_Texture* windDir = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "windDir.png");
    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");
    SDL_Texture* rsaBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "rsaBar.png");
    SDL_Texture* clinoMeter = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "clinometer.png");
    SDL_Texture* recordBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "record.png");
    SDL_Texture* i3dBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "3d.png");
    SDL_Texture* mediaBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "media.png");

    SDL_Texture* calBar = NULL;

    if (sdlApp->conf->style == 0) {
        compassRose = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "compassRose.png");
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
        windScale = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "windScale.png");
       
    } else {
        compassRose = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "compassRose-flat.png");
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
        windScale = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "windScale-flat.png");
    }

    sdlApp->curPage = COGPAGE;

    SDL_Texture* subTaskbar = NULL;

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        char icon[PATH_MAX];
        sprintf(icon , "%s/%s.png", IMAGE_PATH, sdlApp->subAppsIco[sdlApp->curPage][0]);
        if ((subTaskbar = IMG_LoadTexture(sdlApp->renderer, icon)) == NULL)
            subTaskbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "tool.png");           
    }

    if (sdlApp->conf->i2cFile != 0) {
        calBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "cal.png"); 
    }

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect subTaskbarR    = {30,400,50,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect textBoxR       = {470,70,290,42};
    SDL_Rect outerRingR     = {17,18,442,442};
    SDL_Rect calbarR        = {20,60,25,25};
    SDL_Rect compassR       = {39,38,400,400};
    SDL_Rect clinoMeterR    = {159,164,160,160};
    SDL_Rect windDirR       = {108,108,260,260};
    SDL_Rect windScaleR     = {29,28,420,420};
    SDL_Rect rsaLbarR       = {454,370,146,15};
    SDL_Rect rsaRbarR       = {600,370,146,15};
    SDL_Rect rsaMbarR       = {590,370,26,18};
    SDL_Rect rsaIbarR       = {458,370,292,15};
    SDL_Rect recordbarR     = {(win_w/2)-10,16,42,42};
    SDL_Rect i3dbarR        = {recordbarR.x+60,recordbarR.y,recordbarR.w,recordbarR.h};
    SDL_Rect mediaBarR      = {i3dbarR.x+60,recordbarR.y,recordbarR.w,recordbarR.h};

    if (sdlApp->conf->style == 1) {
        compassR.x=29;compassR.y=28;compassR.w=420;compassR.h=420;
    }

    SDL_Rect slider = {
        (SWINDOW_WIDTH_BR - SLIDER_WIDTH_BR) / 2,
        (SWINDOW_HEIGHT_BR - SLIDER_HEIGHT_BR) / 2,
        SLIDER_WIDTH_BR,
        SLIDER_HEIGHT_BR
    };

    float t_angle = 0;
    float angle = 0;
    float t_angle_a = 0;
    float angle_a = 0;
    float t_roll = 0;
    float roll = 0;
    int res = 1;
    int res_a = 1;
    int boxItems[] = {86,136,186,236,286};
    float dynUpd;

    const float offset = 131; // For scale

    int dragging = 0;
    int hideBrBar = 30;

    int has_mediap = 0;
    struct stat st;
    if (stat(sdlApp->conf->media_path, &st) == 0 && S_ISDIR(st.st_mode)) {
        has_mediap = 1;
    }

    SDL_SetTextureBlendMode(recordBar, SDL_BLENDMODE_BLEND);

    float m2f=cnmea.units==METRIC? 1.0f : 3.28084f;

    while (1) {

        int boxItem = 0;
        char msg_hdg[40] = { "-" };
        char msg_rll[40] = { "" };
        char msg_sog[40] = { "" };
        char msg_cog[40] = { "" };
        char msg_stw[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_src[40] = { "" };
        char msg_rsa[40] = { " 0 "};
        char msg_tod[40] = { "" };
        time_t ct;

        int doBreak = 0;

        ct = time(NULL);    // Get a timestamp for this turn
        
        while (SDL_PollEvent(&e)) {

            static int last_ct;

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;


            if (e.type == SDL_MOUSEMOTION && dragging) {

                SDL_Point p = (SDL_Point){e.motion.x/sdlApp->conf->scale, e.motion.y/sdlApp->conf->scale};

                if (SDL_PointInRect(&p, &slider)) {
                        int mouseY = p.y;

                        float rel = (double)(slider.y + slider.h - mouseY) / slider.h;

                        if (rel < 0.0f) rel = 0.0f;
                        if (rel > 1.0f) rel = 1.0f;

                        sdlApp->conf->br_percent = rel;
                        hideBrBar=40;
                    }
            }


            if (e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    if (e.type == TSKPAGE && subTaskbar != NULL) {
                        SDL_SetTextureColorMod(subTaskbar, 128, 128, 128);
                        SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
                        SDL_RenderPresent(sdlApp->renderer);
                    }
                    break;
                }

                SDL_Point p;
                int x, y;
                if (e.type == SDL_FINGERDOWN) {
                    x = e.tfinger.x* win_w;
                    y = e.tfinger.y* win_h;
                    p = (SDL_Point){ x, y };
                } else {
                    p = (SDL_Point){e.button.x/sdlApp->conf->scale, e.button.y/sdlApp->conf->scale};
                }

                if ( ct-1 > last_ct) {
                    last_ct = ct;
                    hideBrBar=40;
                }

                if (SDL_PointInRect(&p, &slider)) {
                    dragging = 1;
                }

                if (SDL_PointInRect(&p, &recordbarR)) {
                    if ((e.type=doRecord(sdlApp, sdlApp->conf))== SDL_QUIT) {
                        doBreak = 1;
                        break;
                    }
                    hideBrBar=0;
                    break;
                }

                if (SDL_PointInRect(&p, &i3dbarR)) {
                    if ((e.type=doCog3d(sdlApp))== SDL_QUIT) {
                        doBreak = 1;
                        break;
                    }
                    hideBrBar=0;
                    break;
                }
                if (SDL_PointInRect(&p, &mediaBarR) && sdlApp->conf->snd_showMixer && has_mediap) {
                        //if ((e.type=doMediaByCover(sdlApp))== SDL_QUIT) {
                        //if ((e.type=doMedia(sdlApp))== SDL_QUIT) {
                        if ((e.type=doMedia2k(sdlApp))== SDL_QUIT) {
                        doBreak = 1;
                        break;
                    }
                    hideBrBar=0;
                    break;
                }
            }
        }

        if (e.type == SDL_MOUSEBUTTONUP)
            dragging = 0;

        if (doBreak == 1) break;

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        if (!(ct - cnmea.rmc_nme_ts > S_TIMEOUT)) {
            // Set system UTC time
            if (cnmea.rmc_tm_set == 1)
                setUTCtime();
        }

        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

        // HDG - The direction the bow points. Magnetic BerryGPS or from Net/USB.
        if (!(ct - cnmea.hdg_i2cts > S_TIMEOUT)) {
            sprintf(msg_hdg, "%.0f%s", cnmea.hdg, "\u00B0");
            sprintf(msg_src, "HDG M");
        } else {
            sprintf(msg_hdg, "%.0f%s", cnmea.hdg, "\u00B0");
            if (!(ct - cnmea.net_ts > S_TIMEOUT))
                sprintf(msg_src, "HDG");
            else
                sprintf(msg_src, "HDG");
        }

        // COG - Course over ground
        if (!(ct - cnmea.cog_ts > S_TIMEOUT))
            sprintf(msg_cog, "COG: %.0f", cnmea.cog);

        // VHW - Water speed
        if (!(ct - cnmea.stw_ts > S_TIMEOUT))
            sprintf(msg_stw, "STW: %.1f", cnmea.stw);

        // Magnetic or Net Roll
        if (!(ct - cnmea.roll_i2cts > S_TIMEOUT)) {
            sprintf(msg_rll, "%.0f", fabsf(roll=cnmea.roll));
        } else if (!(ct - cnmea.xdr_ts > S_TIMEOUT)) {
            cnmea.roll_i2cts = cnmea.xdr_ts;
            sprintf(msg_rll, "%.0f", fabsf(roll=cnmea.roll));
        }

        // Calculate clinoMeter roll movement
        if (!(ct - cnmea.roll_i2cts > S_TIMEOUT) || (!(ct - cnmea.xdr_ts > S_TIMEOUT))) {
            if (roll > t_roll) t_roll += 0.8f * (fabsf(roll -t_roll) / 4.0f);
            else if (roll < t_roll) t_roll -= 0.8f * (fabsf(roll -t_roll) / 4.0f);
        }

        // RMC - Recommended minimum specific GPS/Transit data
        if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
            sprintf(msg_sog, "SOG: %.1f", cnmea.sog);


        // DBT - Depth Below Transponder
        if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
            sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", (double)(cnmea.dbt*m2f));

        // WND - Apparent wind speed
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
            sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

        // RUD - Rudder angle
        if (!(ct - cnmea.rsa_ts > S_TIMEOUT))
            sprintf(msg_rsa, " %.0f ", fabsf(cnmea.rsa));

        angle = rotate(roundf(cnmea.hdg), res); res=0;

        // Run the compass rose
        if (angle > t_angle) t_angle += 0.8f * (fabsf(angle -t_angle) / 24.0f);
        else if (angle < t_angle) t_angle -= 0.8f * (fabsf(angle -t_angle) / 24.0f);
     
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT || cnmea.vwra == 0)) {
            angle_a = cnmea.vwra; // 0-180

            if (cnmea.vwrd == 1) angle_a = 360 - angle_a; // Mirror the needle motion
            angle_a += offset;

            angle_a = round(rotate_a(angle_a, res_a)); res_a=0;

            // Run red wind arrow
            if (angle_a > t_angle_a) t_angle_a += 3.2f * (fabsf(angle_a -t_angle_a) / 24.0f);
            else if (angle_a < t_angle_a) t_angle_a -= 3.2f * (fabsf(angle_a -t_angle_a) / 24.0f);
        }

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0) {
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
        }

        SDL_RenderCopyEx(sdlApp->renderer, compassRose, NULL, &compassR, 360-t_angle, NULL, SDL_FLIP_NONE);

        SDL_RenderCopyEx(sdlApp->renderer, windScale, NULL, &windScaleR, 0, NULL, SDL_FLIP_NONE);

        if (!(ct - cnmea.roll_i2cts > S_TIMEOUT) || (!(ct - cnmea.xdr_ts > S_TIMEOUT)))
            SDL_RenderCopyEx(sdlApp->renderer, clinoMeter, NULL, &clinoMeterR, t_roll, NULL, SDL_FLIP_NONE);

        if (!(ct - cnmea.vwr_ts > S_TIMEOUT || cnmea.vwra == 0))
            SDL_RenderCopyEx(sdlApp->renderer, windDir, NULL, &windDirR, t_angle_a, NULL, SDL_FLIP_NONE);

        if (sdlApp->conf->style == 0) {
            SDL_RenderCopyEx(sdlApp->renderer, outerRing, NULL, &outerRingR, 0, NULL, SDL_FLIP_NONE);
        }

        draw_textc(sdlApp->renderer, fontSrc, msg_src, 222, 180, 0, (SDL_Color){0,0,0,255});

        draw_textc(sdlApp->renderer, fontCog, msg_hdg, 248, 200, 2, (SDL_Color){0,0,0,255});

        if (!(ct - cnmea.roll_i2cts > S_TIMEOUT) || (!(ct - cnmea.xdr_ts > S_TIMEOUT))) {
             draw_textc(sdlApp->renderer, fontRoll, msg_rll, 236, 248, 2, (SDL_Color){0,0,0,255});
        }

        if (!(ct - cnmea.cog_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_cog, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_stw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_sog, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.dbt_ts > S_TIMEOUT)) {
            SDL_Color c = cnmea.dbt <= warn.depthw? (SDL_Color){255,0,0,255} : (SDL_Color){255,255,255,255};
            draw_textc(sdlApp->renderer, fontCog, msg_dbt, 500, boxItems[boxItem++], 0, c);
        }

        if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_mtw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});

        }

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (subTaskbar != NULL) {
            SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->netStat == 1) {
            SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (cnmea.pbFile != NULL && cnmea.rwMode) {
            // Get the number of milliseconds since the program started
            Uint32 ticks = SDL_GetTicks();

            // Divide by 1,000 to get seconds.
            // By using modulo (% 2), we know whether we are on an even or odd second.
            if ((ticks / 1000) % 2 == 0) {
                // Even second: Show the image fully visible (Alpha = 255)
                SDL_SetTextureAlphaMod(recordBar, 255);
            } else {
                // Odd second: Make the image completely invisible (Alpha = 0)
                // Set to 50 to "dim" instead of disappearing completely)
                SDL_SetTextureAlphaMod(recordBar, 50);
            }
        } else SDL_SetTextureAlphaMod(recordBar, 255);

        SDL_RenderCopyEx(sdlApp->renderer, recordBar, NULL, &recordbarR, 0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, i3dBar, NULL, &i3dbarR, 0, NULL, SDL_FLIP_NONE);

        if (sdlApp->conf->snd_showMixer  && has_mediap) {
            SDL_RenderCopyEx(sdlApp->renderer, mediaBar, NULL, &mediaBarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->i2cFile != 0) {
            SDL_RenderCopyEx(sdlApp->renderer, calBar, NULL, &calbarR, 0, NULL, SDL_FLIP_NONE);
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontSrc);

        if (boxItem) {
            textBoxR.h = boxItem*50 +30;
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        if (!(ct - cnmea.rsa_ts > S_TIMEOUT)) {
            int x = rsaRbarR.x-15+(int)(cnmea.rsa*4);

            draw_textc(sdlApp->renderer, fontSrc, "RUD", rsaLbarR.x-30, rsaLbarR.y, 0, (SDL_Color){0,0,0,255});

            SDL_RenderCopyEx(sdlApp->renderer, rsaBar, NULL, &rsaIbarR, 0, NULL, SDL_FLIP_NONE);

            draw_textc(sdlApp->renderer, fontSrc, msg_rsa, x+19, rsaMbarR.y, 2, (SDL_Color){255,255,255,255});

            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 255);
            rsaMbarR.x = x+6;
            SDL_RenderDrawRect(sdlApp->renderer, &rsaMbarR);
        }

        if (--hideBrBar > 0) {

            slider.x = win_w - SLIDER_WIDTH_BR - RIGHT_MARGIN_BR;
            slider.w = SLIDER_WIDTH_BR;
            slider.h = SLIDER_HEIGHT_BR;

            slider.y = win_h - SLIDER_HEIGHT_BR - (int)(win_h * 0.32);

            /* Slider background */
            SDL_SetRenderDrawColor(sdlApp->renderer, 80, 80, 80, 255);
            SDL_RenderFillRect(sdlApp->renderer, &slider);

            /* Filled portion */
            SDL_Rect fill = slider;
            fill.h = (int)(slider.h * sdlApp->conf->br_percent);
            fill.y = slider.y + (slider.h - fill.h);

            /* Slider foreground green to red */
            SDL_SetRenderDrawColor(sdlApp->renderer, (Uint8)(sdlApp->conf->br_percent * 200.0f), 200-(Uint8)(sdlApp->conf->br_percent * 150.0f), 0, 255);
            SDL_RenderFillRect(sdlApp->renderer, &fill);

            /* Render volume text */
            char text[16];
            int percent_display = (int)(sdlApp->conf->br_percent * 100.0f);
            snprintf(text, sizeof(text), "%d%%", percent_display);

            SDL_Color black = {0, 0, 0, 255};
            SDL_Surface *surface = TTF_RenderText_Blended(fontSrc, text, black);

            SDL_Texture *texture = SDL_CreateTextureFromSurface(sdlApp->renderer, surface);

            SDL_Rect textRect;
            textRect.w = surface->w;
            textRect.h = surface->h;
            textRect.x = slider.x -4;
            textRect.y = slider.y - 20;
            SDL_RenderCopy(sdlApp->renderer, texture, NULL, &textRect);

            SDL_FreeSurface(surface);
            SDL_DestroyTexture(texture);
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * slider.h);
        if (br < 40) br = 0;
        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }

        // Reduce CPU load if only short scale movements
        dynUpd = (1/fabsf(angle -t_angle))*100;
        dynUpd = dynUpd > 100? 100:dynUpd;

        SDL_Delay(30+(int)dynUpd);

    }

    if (subTaskbar != NULL)
        SDL_DestroyTexture(subTaskbar);

    if (calBar != NULL)
        SDL_DestroyTexture(calBar);

    SDL_DestroyTexture(clinoMeter);
    SDL_DestroyTexture(compassRose);
    SDL_DestroyTexture(outerRing);
    SDL_DestroyTexture(windDir);
    SDL_DestroyTexture(windScale);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar);
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(recordBar);
    SDL_DestroyTexture(i3dBar);
    SDL_DestroyTexture(mediaBar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(rsaBar);
    SDL_DestroyTexture(textBox);
    TTF_CloseFont(fontCog);
    TTF_CloseFont(fontRoll);
    TTF_CloseFont(fontSrc);
    TTF_CloseFont(fontTod);

    return e.type;
}

// Present the Sumlog
static int doSumlog(sdl2_app *sdlApp)
{
    SDL_Event e;
    TTF_Font* fontLarge =  TTF_OpenFont(sdlApp->fontPath, 46);
    TTF_Font* fontSmall =  TTF_OpenFont(sdlApp->fontPath, 20);
    TTF_Font* fontCog = TTF_OpenFont(sdlApp->fontPath, 42);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Texture* gaugeSumlog;
    SDL_Texture* gaugeNeedleApp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "needle.png");
    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");

    sdlApp->curPage = SOGPAGE;

    if (sdlApp->conf->style == 0) {
        gaugeSumlog = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "sumlog.png");
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
    } else {
        gaugeSumlog = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "sumlog-flat.png");
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
    }

    SDL_Texture* subTaskbar = NULL;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        char icon[PATH_MAX];
        sprintf(icon , "%s/%s.png", IMAGE_PATH, sdlApp->subAppsIco[sdlApp->curPage][0]);
        if ((subTaskbar = IMG_LoadTexture(sdlApp->renderer, icon)) == NULL)
            subTaskbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "tool.png");           
    }

    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect subTaskbarR    = {30,400,50,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect textBoxR       = {470,70,290,42};
    SDL_Rect gaugeR         = {19,18,440,440};
	SDL_Rect logResetR      = {(gaugeR.x+gaugeR.w/2)-60,380,90,20};
	SDL_Rect logResetRT     = {gaugeR.x+gaugeR.w/2,165,130,20};

    SDL_Rect needleR        = {120,122,240,240};

    int boxItems[] = {86,136,186,236};
    float t_angle = 0;
    float angle = 0;

    float dynUpd;

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    while (1) {

        int boxItem = 0;
        char msg_stw[40] = { "" };
        char msg_sog[40] = { "" };
        char msg_cog[40] = { "" };
        char msg_log[40] = { "" };
        char msg_tlg[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_hdg[40] = { "" };
        char msg_tod[40] = { "" };
        char msg_spd[40] = { "" };
        time_t ct;

        float speed, wspeed;

        // Constants for instrument
        const float minangle = 13;  // Scale start
        const float maxangle = 237; // Scale end
        const float maxspeed = 10;

        float sogAvrg = 0;
        float sogHigh = 0;

        int doBreak = 0;

		ct = time(NULL);    // Get a timestamp for this turn
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    if (e.type == TSKPAGE && subTaskbar != NULL) {
                        SDL_SetTextureColorMod(subTaskbar, 128, 128, 128);
                        SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
                        SDL_RenderPresent(sdlApp->renderer);
                    }
                    break;
                }

				SDL_Point p = (SDL_Point){e.button.x, e.button.y};

                if (SDL_PointInRect(&p, &logResetR)) {
					cnmea.logDist = 0.0f;
                }

				if (SDL_PointInRect(&p, &logResetRT)) {
					cnmea.logtReset = 1;
                }
            }
        }
        if (doBreak == 1) break;

        SDL_RenderClear(sdlApp->renderer);

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        strftime(msg_tod, sizeof(msg_tod), TIMEDATFMT, localtime(&ct));

        // Collect accumulated speed data
        if (cnmea.sogAccRdy && cnmea.sogAccDur >=60) {
            for (size_t i=0; i < sizeof(cnmea.sogAcc)/sizeof(float); i++) {
                sogAvrg += cnmea.sogAcc[i];
                if (cnmea.sogAcc[i] > sogHigh)
                    sogHigh = cnmea.sogAcc[i];
            }

            if (ct -  cnmea.rmc_ts > 30) { // time out, reset all.
                cnmea.sogAccRdy = cnmea.sogAccIndx = cnmea.sogAccDur = 0;
                memset(cnmea.sogAcc, 0, sizeof(cnmea.sogAcc));
            } else {
                sprintf(msg_spd, "%d min AVGSOG=%.1f : TOPSOG=%.1f", (int)(cnmea.sogAccDur/60.0f), (sogAvrg/(sizeof(cnmea.sogAcc)/sizeof(float))), sogHigh);
            }
        }

        // VHW - Water speed and Heading
         if (ct - cnmea.stw_ts > S_TIMEOUT) {
            sprintf(msg_stw, "----");
            wspeed = 0.0f;
        } else {
            sprintf(msg_stw, "%.2f", cnmea.stw);
            wspeed = cnmea.stw;
        }

        if (!cnmea.logtReset) {
		    sprintf(msg_tlg, "TOT LOG:%.1fM", (double)cnmea.logDistT);
        } else {
            sprintf(msg_tlg, "TOT LOG: RESET");
        }

        // RMC - Recommended minimum specific GPS/Transit data
        if (ct - cnmea.rmc_ts > S_TIMEOUT) {
            sprintf(msg_sog, "----");
        } else {
            sprintf(msg_sog, "SOG:%.2f", cnmea.sog);
            if (wspeed == 0.0f) {
                wspeed = cnmea.sog;
                sprintf(msg_stw, "%.2f", cnmea.sog);
            }
			sprintf(msg_log, "LOG:%.1fM", (double)cnmea.logDist);
        }
       
        // HDG - The direction the bow points
        if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
            sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

        // COG - Course over ground
        if (!(ct - cnmea.cog_ts > S_TIMEOUT))
            sprintf(msg_cog, "COG: %.0f", cnmea.cog);
        
        // DBT - Depth Below Transponder
        if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
            sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", (double)cnmea.dbt*m2f);

        // WND - Apparent wind speed
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
            sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);
                         
        speed = wspeed * (maxangle/maxspeed);
        angle = roundf(speed+minangle);

        // Run needle with smooth acceleration
        if (angle > t_angle) t_angle += 3.2f * (fabsf(angle -t_angle) / 24.0f);
        else if (angle < t_angle) t_angle -= 3.2f * (fabsf(angle -t_angle) / 24.0f);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0)
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
       
        SDL_RenderCopyEx(sdlApp->renderer, gaugeSumlog, NULL, &gaugeR, 0, NULL, SDL_FLIP_NONE);

        if (wspeed) {
            SDL_RenderCopyEx(sdlApp->renderer, gaugeNeedleApp, NULL, &needleR, t_angle, NULL, SDL_FLIP_NONE);
        }

        draw_textc(sdlApp->renderer, fontLarge, msg_stw, gaugeR.x+gaugeR.w/2, 300, 2, (SDL_Color){0,0,0,255});

        if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_hdg, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.cog_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_cog, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.dbt_ts > S_TIMEOUT)) {
            SDL_Color c = cnmea.dbt <= warn.depthw? (SDL_Color){255,0,0,255} : (SDL_Color){255,255,255,255};
            draw_textc(sdlApp->renderer, fontCog, msg_dbt, 500, boxItems[boxItem++], 0, c);
        }

        if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_mtw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (cnmea.sogAccRdy) {
             draw_textc(sdlApp->renderer, fontSmall, msg_spd, 606, 356, 2, (SDL_Color){0,0,0,255});
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontSrc);

         if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontSmall, msg_sog, gaugeR.x+gaugeR.w/2, 360, 2, (SDL_Color){0,0,0,255});
        }

        draw_textc(sdlApp->renderer, fontSmall, msg_log, gaugeR.x+gaugeR.w/2, logResetR.y, 2, (SDL_Color){0,0,0,255});
        draw_textc(sdlApp->renderer, fontSmall, msg_tlg, logResetRT.x, logResetRT.y, 2, (SDL_Color){0,0,0,255});

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (subTaskbar != NULL) {
            SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->netStat == 1) {
           SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (boxItem) {
            textBoxR.h = boxItem*50 +30;
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }

        // Reduce CPU load if only short scale movements
        dynUpd = (1/fabsf(angle -t_angle))*200;
        dynUpd = dynUpd > 200? 200:dynUpd;

        SDL_Delay(30+(int)dynUpd);
    }

    if (subTaskbar != NULL) {
        SDL_DestroyTexture(subTaskbar);
    }

    SDL_DestroyTexture(gaugeSumlog);
    SDL_DestroyTexture(gaugeNeedleApp);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar);
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(textBox);
    TTF_CloseFont(fontLarge);
    TTF_CloseFont(fontSmall); 
    TTF_CloseFont(fontCog);
    TTF_CloseFont(fontSrc);
    TTF_CloseFont(fontTod);
  
    return e.type;
}

// Present GPS data
static int doGps(sdl2_app *sdlApp)
{
    SDL_Event e;
    TTF_Font* fontCog = TTF_OpenFont(sdlApp->fontPath, 42);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontPos = TTF_OpenFont(sdlApp->fontPath, 20);

    SDL_Texture* compassRose = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "compassRose-gps.png");
    SDL_Texture* outerRing = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "outerRing.png");
    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");
    SDL_Texture* textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");

    sdlApp->curPage = GPSPAGE;

    if (sdlApp->conf->style == 0) {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
    } else {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
    }
  
    SDL_Texture* subTaskbar = NULL;

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        char icon[PATH_MAX];
        sprintf(icon , "%s/%s.png", IMAGE_PATH, sdlApp->subAppsIco[sdlApp->curPage][0]);
        if ((subTaskbar = IMG_LoadTexture(sdlApp->renderer, icon)) == NULL)
            subTaskbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "tool.png");           
    }

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    SDL_Rect compassR       = {14,10,460,460};
    SDL_Rect outerRingR     = {24,16,442,442};
    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect subTaskbarR    = {30,400,50,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect textBoxR       = {470,70,290,42};
	SDL_Rect vctGraphR		= {compassR.x+compassR.w/2,compassR.h/2+compassR.y,150,0};

    int boxItems[] = {86,136,186,236};

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    while (1) {

        int boxItem = 0;
        char msg_hdg[40] = { "" };
        char msg_lat[40] = { "" };
        char msg_lon[40] = { "" };
        char msg_src[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_dft[40] = { "" };
        char msg_set[40] = { "" };
        char msg_cog[40] = { "" };
        char msg_crx[40] = { "" };
        char msg_sog[40] = { "" };
        char msg_stw[40] = { "" };
        char msg_tod[40] = { "" };
        time_t ct;

        int doBreak = 0;
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    if (e.type == TSKPAGE && subTaskbar != NULL) {
                        SDL_SetTextureColorMod(subTaskbar, 128, 128, 128);
                        SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
                        SDL_RenderPresent(sdlApp->renderer);
                    }
                    break;
                }
            }
        }
        if (doBreak == 1) break;

        SDL_RenderClear(sdlApp->renderer);

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        ct = time(NULL);    // Get a timestamp for this turn
        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, gmtime(&ct)); // Here we expose GMT/UTC time

        sprintf(msg_src, "  ");

        // RMC - Recommended minimum specific GPS/Transit data
         if (ct - cnmea.gll_ts < S_TIMEOUT) {
            float lat_dd = nmea2dd(cnmea.gll, cnmea.glns, 'L');
            float lon_dd = nmea2dd(cnmea.glo, cnmea.glne, 'O');

            if (!isnan(lat_dd) && !isnan(lon_dd)) {
                // Use fabsf() when printing, since we already have "N/S" or "E/W" in the cnmea string.
                sprintf(msg_lat, "LAT: %.3f%s%s", fabsf(lat_dd), "\u00B0", cnmea.glns);
                sprintf(msg_lon, "LON: %.3f%s%s", fabsf(lon_dd), "\u00B0", cnmea.glne);
            } else {
                sprintf(msg_lat, "LAT: --.---");
                sprintf(msg_lon, "LON: --.---");
            }
         }

        // Magnetic/Net or GPS HDM
        if (!(ct - cnmea.hdg_i2cts > S_TIMEOUT)) {
            sprintf(msg_hdg, "HDG: %.0f%sM", cnmea.hdg, "\u00B0");
        } else {
            sprintf(msg_hdg, "HDG: %.0f%s", cnmea.hdg, "\u00B0");
        }

        // COG - Course over ground
        if (!(ct - cnmea.cog_ts > S_TIMEOUT))
            sprintf(msg_cog, "COG: %.0f%s",  cnmea.cog, "\u00B0");

        // RMC SOG - Recommended minimum specific GPS/Transit data
        if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
            sprintf(msg_sog, "SOG: %.1f", cnmea.sog);

        // VHW - Water speed and Heading
         if (!(ct - cnmea.stw_ts > S_TIMEOUT))
            sprintf(msg_stw, "STW: %.1f", cnmea.stw);

        // WND - Apparent wind speed
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
            sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

        // DBT - Depth Below Transponder
        if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
            sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", (double)cnmea.dbt*m2f);

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0)
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);

        if (sdlApp->conf->style == 0) {
            SDL_RenderCopyEx(sdlApp->renderer, outerRing, NULL, &outerRingR, 0, NULL, SDL_FLIP_NONE);
        }

        SDL_RenderCopyEx(sdlApp->renderer, compassRose, NULL, &compassR, 0, NULL, SDL_FLIP_NONE);

        // Vector calculation
        Vector2D v_water  = nav_to_vector(cnmea.hdg, cnmea.stw);
        Vector2D v_ground = nav_to_vector(cnmea.cog, cnmea.sog);

        Vector2D v_drift;
        v_drift.x = v_ground.x - v_water.x;
        v_drift.y = v_ground.y - v_water.y;

        // Calculate SET and DRIFT
        float dft = sqrt(v_drift.x * v_drift.x + v_drift.y * v_drift.y);
        float set = to_degrees(atan2f(v_drift.x, v_drift.y));
        set = normalize_degrees(set);

        // Calculate the difference between where we are going (COG) and where we are pointing (HDG)
        float leeway = cnmea.cog - cnmea.hdg;

        // Normalize the angle to the range -180 to +180 degrees
        while (leeway > 180.0f)  leeway -= 360.0f;
        while (leeway < -180.0f) leeway += 360.0f;

        // If the difference is too small, we display 0° (no drift)
        if (fabsf(leeway) < 0.5) {
            sprintf(msg_crx, "CRX: 0%s", "\u00B0 CMG");
        } else {
            // If COG is greater than HDG, we drift to starboard (STB); otherwise, to port (PRT)
            // We round to the nearest whole degree (.0f) to match the current display style
            sprintf(msg_crx, "CRX: %.0f%s %s", fabsf(leeway), "\u00B0",(leeway > 0) ? "STB" : "PRT");
        }

        draw_textc(sdlApp->renderer, fontPos, msg_cog, compassR.x+compassR.w/2, 134, 2, (SDL_Color){0,255,0,255});
        draw_textc(sdlApp->renderer, fontPos, msg_hdg, compassR.x+compassR.w/2, 158, 2, (SDL_Color){0,0,255,255});
        draw_textc(sdlApp->renderer, fontPos, msg_lat, compassR.x+compassR.w/2, 182, 2, (SDL_Color){0,0,0,255});
        draw_textc(sdlApp->renderer, fontPos, msg_lon, compassR.x+compassR.w/2, 208, 2, (SDL_Color){0,0,0,255});

        if (ct - cnmea.hdg_ts < S_TIMEOUT && ct - cnmea.stw_ts < S_TIMEOUT && ct - cnmea.cog_ts < S_TIMEOUT && ct - cnmea.rmc_ts < S_TIMEOUT)
        {
            sprintf(msg_dft, "DFT: %.1f", dft);
            draw_textc(sdlApp->renderer, fontPos, msg_dft, compassR.x+compassR.w/2, 250, 2, (SDL_Color){0,0,0,255});

            sprintf(msg_set, "SET: %.0f%s",  set, "\u00B0");
            draw_textc(sdlApp->renderer, fontPos, msg_set, compassR.x+compassR.w/2, 274, 2, (SDL_Color){255,0,0,255});

            draw_textc(sdlApp->renderer, fontPos, msg_crx, compassR.x+compassR.w/2, 298, 2, (SDL_Color){0,0,0,255});

            draw_vector_triangle(sdlApp->renderer, vctGraphR.x, vctGraphR.y, vctGraphR.w, cnmea.hdg, cnmea.stw, cnmea.cog, cnmea.sog, set, dft);

        } else if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
             draw_textc(sdlApp->renderer, fontPos, "Uncomplete data", compassR.x+compassR.w/2, 250, 2, (SDL_Color){255,0,0,255});
		}

        if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_stw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_sog, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
            SDL_Color c = cnmea.dbt <= warn.depthw? (SDL_Color){255,0,0,255} : (SDL_Color){255,255,255,255};
            draw_textc(sdlApp->renderer, fontCog, msg_dbt, 500, boxItems[boxItem++], 0, c);
        }

        if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_mtw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontSrc);

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (subTaskbar != NULL) {
            SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->netStat == 1) {
           SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (boxItem) {
            textBoxR.h = boxItem*50 +30;
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer); 

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }

        SDL_Delay(400);
    }

    if (subTaskbar != NULL) {
        SDL_DestroyTexture(subTaskbar);
    }
    SDL_DestroyTexture(compassRose);
    SDL_DestroyTexture(outerRing);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar);
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(textBox);
    TTF_CloseFont(fontCog);
    TTF_CloseFont(fontSrc);
    TTF_CloseFont(fontTod);
    TTF_CloseFont(fontPos);
 
    return e.type;
}

// Present Depth data
static int doDepth(sdl2_app *sdlApp)
{
    SDL_Event e;
    TTF_Font* fontLarge =  TTF_OpenFont(sdlApp->fontPath, 46);
    TTF_Font* fontSmall =  TTF_OpenFont(sdlApp->fontPath, 18);
    TTF_Font* fontMedium =  TTF_OpenFont(sdlApp->fontPath, 24);
    TTF_Font* fontCog = TTF_OpenFont(sdlApp->fontPath, 42);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Texture* textBox;
    SDL_Texture* gauge;

    SDL_Texture* gaugeDepth;
    SDL_Texture* gaugeDepthW;
    SDL_Texture* gaugeDepthWx100;
    SDL_Texture* gaugeDepthx10;
    SDL_Texture* gaugeDepthx100;
    SDL_Texture* gaugeDepthx200 ;
    SDL_Texture* gaugeDud;

    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* gaugeNeedleApp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "needle.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");

    sdlApp->curPage = DPTPAGE;

    if (sdlApp->conf->style == 1) {
        gaugeDepth = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depth.png");
        gaugeDepthW = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthw.png");
        gaugeDepthWx100 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthwx100.png");
        gaugeDepthx10 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthx10.png");
        gaugeDepthx100 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthx100.png");
        gaugeDepthx200 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthx200.png");
        gaugeDud = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthUd.png");
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
    } else {
        gaugeDepth = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depth-l.png");
        gaugeDepthW = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthw-l.png");
        gaugeDepthWx100 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthwx100-l.png");
        gaugeDepthx10 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthx10-l.png");
        gaugeDepthx100 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthx100-l.png");
        gaugeDepthx200 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthx200-l.png");
        gaugeDud = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "depthUd-l.png");
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
    }

    SDL_Texture* subTaskbar = NULL;

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        char icon[PATH_MAX];
        sprintf(icon , "%s/%s.png", IMAGE_PATH, sdlApp->subAppsIco[sdlApp->curPage][0]);
        if ((subTaskbar = IMG_LoadTexture(sdlApp->renderer, icon)) == NULL)
            subTaskbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "tool.png");           
    }

    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect subTaskbarR    = {30,400,50,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect textBoxR       = {470,70,290,42};
    SDL_Rect gaugeR         = {19,18,440,440};
    SDL_Rect needleR        = {120,122,240,240};

    int boxItems[] = {86,136,186,236,286};

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    float t_angle = 0;
    float angle = 0;
    float dynUpd;

    while (1) {

        int boxItem = 0;
        float depth;
        float scale;
        char msg_dbt[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_dtw[40] = { "" };
        char msg_hdg[40] = { "" };
        char msg_cog[40] = { "" };
        char msg_stw[40] = { "" };
        char msg_rmc[40] = { "" };
        char msg_vwt[40] = { "" };
        char msg_tod[40] = { "" };
        time_t ct;

        // Constants for instrument
        const float minangle = 14;  // Scale start
        const float maxangle = 236; // Scale end
        const float maxsdepth = 10;
        int doBreak = 0;
        int doPlot = 0;
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    if (e.type == TSKPAGE && subTaskbar != NULL) {
                        SDL_SetTextureColorMod(subTaskbar, 128, 128, 128);
                        SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
                        SDL_RenderPresent(sdlApp->renderer);
                    }
                    break;
                }
            }
        }
        if (doBreak == 1) break;

        SDL_RenderClear(sdlApp->renderer);

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        ct = time(NULL);    // Get a timestamp for this turn 
        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

        // DPT - Depth
         if (ct - cnmea.dbt_ts > S_TIMEOUT || cnmea.dbt == 0)
            sprintf(msg_dbt, "----");
        else {
            sprintf(msg_dbt, cnmea.dbt >= 30.0? "%.0f" : "%.1f", cnmea.dbt*m2f);
            doPlot++;
        }

        sprintf(msg_dtw, "@%.1f", cnmea.units==US? warn.depthw*m2f : warn.depthw);

        // HDG - The direction the bow points
        if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
            sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

        // COG - Course over ground
        if (!(ct - cnmea.cog_ts > S_TIMEOUT))
            sprintf(msg_cog, "COG: %.0f", cnmea.cog);

        // RMC - Recommended minimum specific GPS/Transit data
        if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
             sprintf(msg_rmc, "SOG: %.1f", cnmea.sog);
        
        // VHW - Water speed and Heading
        if (!(ct - cnmea.stw_ts > S_TIMEOUT))
            sprintf(msg_stw, "STW: %.1f", cnmea.stw);

        // MTW - Water temperature
        if (ct - cnmea.mtw_ts > S_TIMEOUT || cnmea.mtw == 0)
            sprintf(msg_vwt, "----");
        else
            sprintf(msg_vwt, "Temp :%.1f%s%s", cnmea.mtw,"\u00B0",cnmea.units==METRIC? "C":"F");

        // WND - Apparent wind speed
        if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
            sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

        if (cnmea.units==METRIC) {

            switch((int)ceil(cnmea.dbt)) {
                case 1  ... 5:      gauge = gaugeDepthW;    break;
                case 6  ... 10:     gauge = gaugeDepth;     break;
                case 11 ... 100:    gauge = gaugeDepthx10;  break;
                case 101 ... 199:   gauge = gaugeDepthx100; break;
                case 200 ... 300:   gauge = gaugeDepthx200; break;
                default:            gauge = gaugeDud;       break;
            }

            if (cnmea.dbt <= 10 && cnmea.dbt <= warn.depthw) {
                gauge=gaugeDepthW;
            }

        } else {

            switch((int)ceil(cnmea.dbt)) {
                case 1  ... 3:      gauge = gaugeDepthW;    break;
                case 4  ... 30:     gauge = gaugeDepthx10;  break;
                case 31 ... 61:     gauge = gaugeDepthx100; break;
                case 62 ... 92:     gauge = gaugeDepthx200; break;
                default:            gauge = gaugeDud;       break;
            }

            if (cnmea.dbt >=3 && cnmea.dbt <= 30 && cnmea.dbt <= warn.depthw) {
                gauge=gaugeDepthWx100;
            }  
        }

        depth = cnmea.dbt*m2f;

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);
    
        if (depth > 10.0f && depth < 100.0f) depth /=10.0f;
        if (depth >= 100.0f && depth < 200.0f) { depth -= 100.0f; depth /=10.0f; }
        if (depth >= 200.0f) {depth -= 200.0f; depth /=10.0f; }

        scale = depth * (maxangle/maxsdepth);
        angle = roundf(scale+minangle);

        // Run needle with smooth acceleration
        if (angle > t_angle) t_angle += 3.2f * (fabsf(angle -t_angle) / 24.0f) ;
        else if (angle < t_angle) t_angle -= 3.2f * (fabsf(angle -t_angle) / 24.0f);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == METRIC) {
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
        }
    
        if (!sdlApp->plotMode) {
            SDL_RenderCopyEx(sdlApp->renderer, gauge, NULL, &gaugeR, 0, NULL, SDL_FLIP_NONE);
            float maxd=cnmea.units == METRIC? 300 : 92;

            if (!(ct - cnmea.dbt_ts > S_TIMEOUT || cnmea.dbt == 0) && cnmea.dbt < maxd)
            SDL_RenderCopyEx(sdlApp->renderer, gaugeNeedleApp, NULL, &needleR, t_angle, NULL, SDL_FLIP_NONE);
        }

        char *unit=cnmea.units==METRIC? "MTR" : "FT";
        draw_textc(sdlApp->renderer, fontSmall, unit, 106, 322, 0, (SDL_Color){0,0,0,255});

        if (!sdlApp->plotMode) {
            draw_textc(sdlApp->renderer, fontLarge, msg_dbt, 238, 300, 2, (SDL_Color){0,0,0,255});
        } else {
            SDL_Color c = cnmea.dbt <= warn.depthw? (SDL_Color){255,0,0,255} : (SDL_Color){0,255,0,255};
            draw_textc(sdlApp->renderer, fontLarge, msg_dbt, 180, 400, 0, c);
        }

        if (!sdlApp->plotMode)
        {
            draw_textc(sdlApp->renderer, fontSmall, msg_vwt, (gaugeR.x+gaugeR.w/2), 370, 2, (SDL_Color){0,0,0,255});

            if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer, fontCog, msg_hdg, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            }

            if (!(ct - cnmea.cog_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer, fontCog, msg_cog, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            }

            if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer, fontCog, msg_rmc, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            }

            if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer, fontCog, msg_stw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            }

            if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer, fontCog, msg_mtw, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            }
        }

        if ((cnmea.dbt <= 10/m2f && warn.depthw > 0) && !sdlApp->plotMode) {
            // Draw the wessel's draft warning  arc

            int lr = sdlApp->conf->style == 0? 15 : 0;

            float warn_draftw=cnmea.units==US? warn.draftw*3.28084f : warn.draftw;
            float grd=((warn_draftw*10)*365)/150;
            // Draw the arc using SDL2_gfx
            // Parameters: renderer, cx, cy, radius, start_angle, end_angle, R, G, B, A
            // The angles are in degrees and it moves clockwise.
            int cx = 236;                   // Center X
            int cy = 238;                   // Center Y
            int radius = 186-lr;            // Radius in pixels
            int startAngle = 150;           // Start at the protractor's 0 mark (left lower)
            int endAngle = 151+ceil(grd);   // Stop at x degrees (left higher to tight)

            int thickness = 12; // Desired thickness in pixels

            // Loops through the thickness and draws several thin arcs close together.
            for (int i = 0; i < thickness; i++) {
                // By adjusting the radius inwards, we create a thicker edge.
                if (i >= 0 && i < 3)
                    arcRGBA(sdlApp->renderer, cx, cy, radius - i, startAngle, endAngle, 255, 0, 0, 255);
                else if (i <= 12 && i > 7)
                    arcRGBA(sdlApp->renderer, cx, cy, radius - i, startAngle, endAngle, 255, 0, 0, 160);
                else
                    arcRGBA(sdlApp->renderer, cx, cy, radius - i, startAngle, endAngle, 255, 90, 0, 160);
            }
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontSrc);

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (subTaskbar != NULL) {
            SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->netStat == 1) {
           SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (!sdlApp->plotMode) {
            draw_textc(sdlApp->renderer, fontMedium, msg_dtw, 316, 160, 1, (SDL_Color){0,0,0,255});
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (boxItem) {
            textBoxR.h = boxItem*50 +30;
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        static float depthHist[DHISTORY];
        static int histHead;
        static int histCount;

        if (sdlApp->plotMode)
        {
            int w=DWINDOW_W;
            int h=DWINDOW_H;
            char buf[32];

            float cnmea_dbt = cnmea.dbt;

            SDL_Rect plot = {80,60,w-120,h-175};
            depthHist[histHead] = cnmea_dbt;

            histHead = (histHead+1)%DHISTORY;

            if(histCount<DHISTORY)
                histCount++;

            float maxDepth=0;

            for(int i=0;i<histCount;i++)
                if(depthHist[i]>maxDepth)
                    maxDepth=depthHist[i];

            float yMax = auto_scale(maxDepth);

            SDL_SetRenderDrawColor(sdlApp->renderer,12,18,28,255);

            SDL_SetRenderDrawColor(sdlApp->renderer,25,35,55,255);
            SDL_RenderFillRect(sdlApp->renderer,&plot);

            SDL_SetRenderDrawColor(sdlApp->renderer,150,150,150,255);
            SDL_RenderDrawRect(sdlApp->renderer,&plot);

            /* ---------- DEPTH ZONES ---------- */

            // Calculate where the red zone ends (the top of the red)
            int redY = plot.y + plot.h - (warn.depthw / yMax) * plot.h;
            
            // Draw the red zone (bottom)
            SDL_Rect red = {plot.x, redY, plot.w, plot.y + plot.h - redY};
            SDL_SetRenderDrawColor(sdlApp->renderer, 70, 0, 0, 255);
            SDL_RenderFillRect(sdlApp->renderer, &red);

            // Draw the shaded zone in 6 steps from redY up to plot.y
            int steps = 30;
            float stepHeight = (double)(redY - plot.y) / steps;

            for (int i = 0; i < steps; i++) {
                SDL_Rect section;
                section.x = plot.x;
                section.w = plot.w;
                // We draw from the bottom up
                section.y = redY - (int)((i + 1) * stepHeight);
                section.h = (int)stepHeight + 1; // +1 for avoiding gaps during rounding

                // Linear interpolation of color:
                // i=0 (near red): r=70, g=0
                // i=5 (the top):  r=0,  g=60
                int r = 20 - (i * 20 / (steps - 1));
                int g = (i * 160 / (steps - 1));

                SDL_SetRenderDrawColor(sdlApp->renderer, r, g, 0, 255);
                SDL_RenderFillRect(sdlApp->renderer, &section);
            }

            SDL_SetRenderDrawColor(sdlApp->renderer,70,0,0,255);
            SDL_RenderFillRect(sdlApp->renderer,&red);

            int thresholdY =
                plot.y + plot.h -
                (warn.depthw/yMax)*plot.h;

            SDL_SetRenderDrawColor(sdlApp->renderer,255,70,70,255);

            SDL_RenderDrawLine(
                sdlApp->renderer,
                plot.x,
                thresholdY,
                plot.x+plot.w,
                thresholdY);

            if (cnmea_dbt< 35) {
                sprintf(buf,"%.1f %s",warn.depthw*m2f,cnmea.units==US? "F":"M");
                draw_text(sdlApp->renderer,fontSrc,buf,plot.x,thresholdY);
            }

            int thresholdW =
                plot.y + plot.h -
                (warn.draftw/yMax)*plot.h;

            SDL_SetRenderDrawColor(sdlApp->renderer,255,255,0,255);

            SDL_RenderDrawLine(
                sdlApp->renderer,
                plot.x,
                thresholdW,
                plot.x+plot.w,
                thresholdW);

            if (cnmea_dbt < 35) {
                sprintf(buf,"%.1f %s",warn.draftw*m2f, cnmea.units==US? "F":"M");
                draw_text(sdlApp->renderer,fontSrc,buf,plot.x,thresholdW);
            }

            size_t newest = (histHead+DHISTORY-1)%DHISTORY;

            float stepX = (double)plot.w/(DHISTORY-1);

            int prevX=0,prevY=0;

            for(size_t age=histCount; age>0; age--)
            {
                size_t a = age-1;

                size_t idx = (newest+DHISTORY-a)%DHISTORY;

                float v = depthHist[idx];

                if(v>yMax) v=yMax;

                int x = plot.x + plot.w - a*stepX;

                int y = plot.y + plot.h -
                        (v/yMax)*plot.h;

                if((int)age<histCount)
                {
                    SDL_SetRenderDrawColor(sdlApp->renderer,50,180,255,255);
                    SDL_RenderDrawLine(sdlApp->renderer,prevX,prevY,x,y);
                }

                prevX=x;
                prevY=y;
            }

            sprintf(buf,"%.0f %s",yMax*m2f,cnmea.units==US? "F":"M");
            draw_text(sdlApp->renderer,fontSrc,buf,20,plot.y-6);

            sprintf(buf,"%.0f %s",(yMax/2)*m2f,cnmea.units==US? "F":"M");
            draw_text(sdlApp->renderer,fontSrc,buf,28,plot.y+plot.h/2-6);

            draw_text(sdlApp->renderer,fontSrc,"0",40,plot.y+plot.h-10);

            // ----- TIME MARKERS -----

            const char *labels[] = {"-20s","-15s","-10s","-5s","Now"};
            int marks = 5;

            for(int i=0;i<marks;i++)
            {
                int x = plot.x + (plot.w * i)/(marks-1);

                SDL_SetRenderDrawColor(sdlApp->renderer,180,180,180,255);

                SDL_RenderDrawLine(
                    sdlApp->renderer,
                    x,
                    plot.y + plot.h,
                    x,
                    plot.y + plot.h + 6);

                draw_text(
                    sdlApp->renderer,
                    fontSrc,
                    labels[i],
                    x - 15,
                    plot.y + plot.h + 10);
            }
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }

        if (!sdlApp->plotMode) {
            // Reduce CPU load if only short scale movements
            dynUpd = (1/fabsf(angle -t_angle))*200;
            dynUpd = dynUpd > 200? 200:dynUpd;
            SDL_Delay(30+(int)dynUpd);
        }   else {
            SDL_Delay(70);

        }
    }

    if (subTaskbar != NULL) {
        SDL_DestroyTexture(subTaskbar);
    }

    SDL_DestroyTexture(gaugeDepth);
    SDL_DestroyTexture(gaugeDepthW);
    SDL_DestroyTexture(gaugeDepthWx100);
    SDL_DestroyTexture(gaugeDepthx10);
    SDL_DestroyTexture(gaugeDepthx100);
    SDL_DestroyTexture(gaugeDepthx200);
    SDL_DestroyTexture(gaugeDud);
    SDL_DestroyTexture(gaugeNeedleApp);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar);
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(textBox);
    TTF_CloseFont(fontLarge);
    TTF_CloseFont(fontMedium);
    TTF_CloseFont(fontSmall);
    TTF_CloseFont(fontCog);
    TTF_CloseFont(fontSrc);
    TTF_CloseFont(fontTod);

    return e.type;
}

// Present Wind data
static int doWind(sdl2_app *sdlApp)
{
    SDL_Event e;
    TTF_Font* fontLarge =  TTF_OpenFont(sdlApp->fontPath, 46);
    TTF_Font* fontSmall =  TTF_OpenFont(sdlApp->fontPath, 20);
    TTF_Font* fontCog = TTF_OpenFont(sdlApp->fontPath, 42);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Texture* gaugeWind;
    SDL_Texture* textBox;
    SDL_Texture* gaugeNeedleApp;
    SDL_Texture* gaugeNeedleTrue;
    SDL_Texture* gaugeNeedleRudder;
    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");

    sdlApp->curPage = WNDPAGE;

    SDL_Texture* subTaskbar = NULL;

    if (sdlApp->conf->style == 0) {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
        gaugeWind = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "wind.png");
        gaugeNeedleApp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "needle.png");
        gaugeNeedleTrue = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "needle-black.png");
        gaugeNeedleRudder = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "rudder-l.png");
    } else {
        textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox-flat.png");
        gaugeWind = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "wind-flat.png");
        gaugeNeedleApp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "needle-wa.png");
        gaugeNeedleTrue = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "needle-wt.png");
        gaugeNeedleRudder = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "rudder.png");
    }

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        char icon[PATH_MAX];
        sprintf(icon , "%s/%s.png", IMAGE_PATH, sdlApp->subAppsIco[sdlApp->curPage][0]);
        if ((subTaskbar = IMG_LoadTexture(sdlApp->renderer, icon)) == NULL)
            subTaskbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "tool.png");           
    }

    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect subTaskbarR    = {30,400,50,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect textBoxR       = {470,70,290,42};

    SDL_Rect gaugeR         = {19,18,440,440};
    SDL_Rect needleR        = {120,122,240,240};

    if (sdlApp->conf->style == 0) {
        needleR.y -= 3;
    }

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    int boxItems[] = {86,136,186,236,286};

    float t_angle_a = 0;
    float t_angle_t = 0;
    float angle_a = 0;
    float angle_t = 0;
    int res = 1;
    int res_a = 1;
    float dynUpd;

    const float offset = 131; // For scale

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    while (1) {

        int boxItem = 0;
        char msg_vwrs[40] = { "" };
        char msg_vwts[40] = { "" };
        char msg_vwra[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_stw[40] = { "" };
        char msg_hdg[40] = { "" };
        char msg_cog[40] = { "" };
        char msg_rmc[40] = { "" };
        char msg_tod[40] = { "" };
        char msg_wav[40] = { "" };
        char msg_rsa[40] = { "" };
        time_t ct;
        int doBreak = 0;
        float windHigh = 0;
        float windAvrg = 0;
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    if (e.type == TSKPAGE && subTaskbar != NULL) {
                        SDL_SetTextureColorMod(subTaskbar, 128, 128, 128);
                        SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
                        SDL_RenderPresent(sdlApp->renderer);
                    }
                    break;
                }
            }
        }
        if (doBreak == 1) break;

        SDL_RenderClear(sdlApp->renderer);

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        ct = time(NULL);    // Get a timestamp for this turn
        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

        // Collect accumulated wind data
        if (cnmea.wsAccRdy && cnmea.wsAccDur >=60) {
            for (size_t i=0; i < sizeof(cnmea.wsAcc)/sizeof(float); i++) {
                windAvrg += cnmea.wsAcc[i];
                if (cnmea.wsAcc[i] > windHigh)
                    windHigh = cnmea.wsAcc[i];
            }

            if (ct -  cnmea.vwr_ts > 30) { // time out, reset all.
                cnmea.wsAccRdy = cnmea.wsAccIndx = cnmea.wsAccDur = 0;
                memset(cnmea.wsAcc, 0, sizeof(cnmea.wsAcc));
            } else {
                sprintf(msg_wav, "%d min AVGA=%.1f : TOPA=%.1f", cnmea.wsAccDur/60, (windAvrg/(sizeof(cnmea.wsAcc)/sizeof(float))), windHigh);
            }
        }

        // Wind speed and angle (apparent)
         if (ct -  cnmea.vwr_ts > S_TIMEOUT || cnmea.vwrs == 0)
            sprintf(msg_vwrs, "----");
        else
            sprintf(msg_vwrs, "%.1f", cnmea.vwrs);

        if (ct - cnmea.vwr_ts > S_TIMEOUT)
            sprintf(msg_vwra, "----");
        else {
            sprintf(msg_vwra, " %.0f%s", cnmea.vwra, "\u00B0");
        }

        // True wind speed
         if (ct -  cnmea.vwt_ts > S_TIMEOUT || cnmea.vwts == 0)
            sprintf(msg_vwts, "----");
        else
            sprintf(msg_vwts, "TRUE: %.1f", cnmea.vwts);

        // DPT - Depth
        if (!(ct - cnmea.dbt_ts > S_TIMEOUT || cnmea.dbt == 0))
            sprintf(msg_dbt, "DBT: %.1f", cnmea.dbt*m2f);
        
        // HDG - The direction the bow points
        if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
            sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

        // COG - Course over ground
        if (!(ct - cnmea.cog_ts > S_TIMEOUT))
            sprintf(msg_cog, "COG: %.0f", cnmea.cog);

        // RMC - Recommended minimum specific GPS/Transit data
        if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
             sprintf(msg_rmc, "SOG: %.1f", cnmea.sog);
        
        // VHW - Water speed and Heading
         if (!(ct - cnmea.stw_ts > S_TIMEOUT))
            sprintf(msg_stw, "STW: %.1f", cnmea.stw);

        // RSA - Rudder angle
        if (!(ct - cnmea.rsa_ts > S_TIMEOUT))
            sprintf(msg_rsa, " %.0f ", fabsf(cnmea.rsa));

        angle_a = cnmea.vwra; // 0-180

        if (cnmea.vwrd == 1) angle_a = 360 - angle_a; // Mirror the needle motion

        angle_a += offset;  

        angle_a = rotate(angle_a, res); res=0;

        // Run needle with smooth acceleration
        if (angle_a > t_angle_a) t_angle_a += 3.2f * (fabsf(angle_a -t_angle_a) / 24) ;
        else if (angle_a < t_angle_a) t_angle_a -= 3.2f * (fabsf(angle_a -t_angle_a) / 24.0f);

        angle_t = cnmea.vwta; // 0-180

        if (cnmea.vwrd == 1) angle_t = 360 - angle_t; // Mirror the needle motion

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);

        angle_t += offset;  

        angle_t = rotate_a(angle_t, res_a); res_a=0;
        
        // Run needle with smooth acceleration
        if (angle_t > t_angle_t) t_angle_t += 3.2f * (fabsf(angle_t -t_angle_t) / 24) ;
        else if (angle_t < t_angle_t) t_angle_t -= 3.2f * (fabsf(angle_t -t_angle_t) / 24);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0)
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
       
        SDL_RenderCopyEx(sdlApp->renderer, gaugeWind, NULL, &gaugeR, 0, NULL, SDL_FLIP_NONE);

        if (!(ct - cnmea.stw_ts > S_TIMEOUT) && cnmea.stw > 0.9f) {
            SDL_SetTextureBlendMode(gaugeNeedleTrue, SDL_BLENDMODE_BLEND);
            SDL_SetTextureAlphaMod(gaugeNeedleTrue, 230);
            SDL_RenderCopyEx(sdlApp->renderer, gaugeNeedleTrue, NULL, &needleR, t_angle_t, NULL, SDL_FLIP_NONE);
        }

        if (!(ct - cnmea.vwr_ts > S_TIMEOUT || cnmea.vwra == 0))
            SDL_RenderCopyEx(sdlApp->renderer, gaugeNeedleApp, NULL, &needleR, t_angle_a, NULL, SDL_FLIP_NONE);

        char *unit=cnmea.units==METRIC? "m/s" : "kts";
        draw_textc(sdlApp->renderer, fontSrc, unit, 130, 260, 0, (SDL_Color){0,0,0,255});
        draw_textc(sdlApp->renderer, fontSmall, msg_vwra, (gaugeR.x+gaugeR.w/2)-2, 130, 2, (SDL_Color){0,0,0,255});
        draw_textc(sdlApp->renderer, fontLarge, msg_vwrs, (gaugeR.x+gaugeR.w/2), 300, 2, (SDL_Color){0,0,0,255});

        if (!(ct - cnmea.stw_ts > S_TIMEOUT) && cnmea.stw > 0.9f) {
            draw_textc(sdlApp->renderer, fontSmall, msg_vwts, (gaugeR.x+gaugeR.w/2), 356, 2, (SDL_Color){0,0,0,255});
        }

        if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_hdg, 500,  boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.cog_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_cog, 500,  boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_stw, 500,  boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
            draw_textc(sdlApp->renderer, fontCog, msg_rmc, 500,  boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        if (!(ct - cnmea.dbt_ts > S_TIMEOUT || cnmea.dbt == 0)) {
            SDL_Color c = cnmea.dbt <= warn.depthw? (SDL_Color){255,0,0,255} : (SDL_Color){255,255,255,255};
            draw_textc(sdlApp->renderer, fontCog, msg_dbt, 500,  boxItems[boxItem++], 0, c);
        }

        if (!(ct - cnmea.rsa_ts > S_TIMEOUT)) {
            float invRsa = cnmea.rsa * -1.0f;
            int y=sdlApp->conf->style == 0? 227 : 230;
            SDL_RenderCopyEx(sdlApp->renderer, gaugeNeedleRudder, NULL, &needleR, invRsa, NULL, SDL_FLIP_NONE);
            draw_textc(sdlApp->renderer, fontSmall, msg_rsa,(gaugeR.x+gaugeR.w/2), y, 2, (SDL_Color){255,255,255,255});
        }

        if (cnmea.wsAccRdy) {
            draw_textc(sdlApp->renderer, fontSmall, msg_wav, 600, 356, 2, (SDL_Color){0,0,0,255});
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontSrc);

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (subTaskbar != NULL) {
            SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->netStat == 1) {
           SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (boxItem) {
            textBoxR.h = boxItem*50 +30;
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }
        
        // Reduce CPU load if only short scale movements
        dynUpd = (1/fabsf(angle_a -t_angle_a))*200;
        dynUpd = dynUpd > 200? 200:dynUpd;

        SDL_Delay(30+(int)dynUpd);
    }

    if (subTaskbar != NULL) {
        SDL_DestroyTexture(subTaskbar);
    }
    SDL_DestroyTexture(gaugeWind);
    SDL_DestroyTexture(gaugeNeedleApp);
    SDL_DestroyTexture(gaugeNeedleTrue);
    SDL_DestroyTexture(gaugeNeedleRudder);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar);
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(textBox);
    TTF_CloseFont(fontLarge);
    TTF_CloseFont(fontSmall);
    TTF_CloseFont(fontCog);
    TTF_CloseFont(fontSrc);
    TTF_CloseFont(fontTod);

    return e.type;
}

// Present Environmant page (Non standard NMEA)
static int doEnvironment(sdl2_app *sdlApp)
{
    SDL_Event e;
    TTF_Font* fontSmall = TTF_OpenFont(sdlApp->fontPath, 14);
    TTF_Font* fontLarge = TTF_OpenFont(sdlApp->fontPath, 18);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");
    SDL_Texture* needleVolt = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "sneedle.png");
    SDL_Texture* needleCurr = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "sneedle.png");
    SDL_Texture* needleTemp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "sneedle.png");
    SDL_Texture* gaugeVolt;
    SDL_Texture* gaugeVolt24;
    SDL_Texture* gaugeCurr;
    SDL_Texture* gaugeTemp ;

    sdlApp->curPage = PWRPAGE;

    if (sdlApp->conf->style == 0) {
        gaugeVolt = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "volt.png");
        gaugeVolt24 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "volt-24.png");
        gaugeCurr = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "curr.png");
        if (cnmea.units==METRIC)
            gaugeTemp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "temp.png");
        else
            gaugeTemp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "temp-fa.png");
    } else {
        gaugeVolt = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "volt-flat.png");
        gaugeVolt24 = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "volt-24-flat.png");
        gaugeCurr = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "curr-flat.png");
        if (cnmea.units==METRIC)
            gaugeTemp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "temp-flat.png");
        else
            gaugeTemp = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "temp-faf.png");
    }

    SDL_Texture* subTaskbar = NULL;

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] != NULL) {
        char icon[PATH_MAX];
        sprintf(icon , "%s/%s.png", IMAGE_PATH, sdlApp->subAppsIco[sdlApp->curPage][0]);
        if ((subTaskbar = IMG_LoadTexture(sdlApp->renderer, icon)) == NULL)
            subTaskbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "tool.png");           
    }

    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect subTaskbarR    = {30,400,50,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect gaugeVoltR     = {80,33,200,200};
    SDL_Rect gaugeCurrR     = {300,33,200,200};
    SDL_Rect gaugeTempR     = {520,33,200,200};
    SDL_Rect voltNeedleR    = {131,110,100,62};
    SDL_Rect currNeedleR    = {349,110,100,62};
    SDL_Rect tempNeedleR    = {572,110,100,62};

    SDL_Rect slider = {
        (SWINDOW_WIDTH - SLIDER_WIDTH) / 2,
        (SWINDOW_HEIGHT - SLIDER_HEIGHT) / 2,
        SLIDER_WIDTH,
        SLIDER_HEIGHT
    };

    // Scale adjustments
    float v_maxangle = 102;
    float v_offset = 6;
    float v_max = 16;
    float v_min = 8;
    float v_scaleoffset = 7.9;

    float c_maxangle = 120;
    float c_offset = 58;
    float c_max = 30;
    float c_scaleoffset = 0;

    float t_maxangle = 136;
    float t_offset = 33;
    float t_max = 50;
    float t_scaleoffset = 5;

    char msg_volt[20] = {"0.0"};
    char msg_curr[20] = {"0.0"};
    char msg_temp[20] = {"0.0"};

    char msg_volt_bank[20] = {"Bank -"};
    char msg_curr_bank[20] = {"Bank -"};
    char msg_temp_loca[20] = {"--"};

    // Volume adjustments
    float volume_percent = 0.0f;
    int dragging = 0;
    int w = 0, h = 0;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    if (sdlApp->conf->snd_useMixer) {
        volume_percent = get_current_volume(sdlApp);
        SDL_GetWindowSize(sdlApp->window, &w, &h);
    }

    while (1) {

        char msg_tod[40];
        char msg_stm[40];
        char msg_kWhp[80];
        char msg_kWhn[80];
        float v_angle, c_angle, t_angle;
        float volt_value = 0;
        float curr_value = 0;
        float temp_value = 0;
        int doPlot = 0;
        time_t ct;
        int doBreak = 0;
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (sdlApp->conf->snd_useMixer && !sdlApp->conf->muted) {
                if (e.type == SDL_MOUSEMOTION && dragging) {

                    SDL_Point p = (SDL_Point){e.motion.x/sdlApp->conf->scale, e.motion.y/sdlApp->conf->scale};

                    if (SDL_PointInRect(&p, &slider)) {
                        int mouseY = p.y;

                        float rel = (double)(slider.y + slider.h - mouseY) / slider.h;

                        if (rel < 0.0f) rel = 0.0f;
                        if (rel > 1.0f) rel = 1.0f;

                        volume_percent = rel;
                        set_alsa_volume(sdlApp, volume_percent);
                    }
                }
            }

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN || e.type == SDL_FINGERMOTION)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    if (e.type == TSKPAGE && subTaskbar != NULL) {
                        SDL_SetTextureColorMod(subTaskbar, 128, 128, 128);
                        SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
                        SDL_RenderPresent(sdlApp->renderer);
                    }
                    break;
                }

                SDL_Point p = (SDL_Point){e.button.x, e.button.y};

                if (SDL_PointInRect(&p, &slider)) {
                    dragging = 1;
                }
            }

            if (e.type == SDL_MOUSEBUTTONUP)
                dragging = 0;
            }

        if (doBreak == 1) break;

        SDL_LockMutex(sdlApp->conf->nm_mutex);

        ct = time(NULL);    // Get a timestamp for this turn
        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

        if (!(ct - cnmea.volt_ts > S_TIMEOUT)) {
            sprintf(msg_volt, "%.1f", cnmea.volt);
            volt_value = cnmea.volt > v_max? cnmea.volt/2: cnmea.volt;
            sprintf(msg_volt_bank, "%s", cnmea.volt_bank);
            doPlot++;
        }

        if (!(ct - cnmea.curr_ts > S_TIMEOUT)) {
            sprintf(msg_curr, "%.1f", cnmea.curr);
            curr_value = cnmea.curr;
            sprintf(msg_curr_bank, "%s", cnmea.curr_bank);
            doPlot++;
        }

        if (!(ct - cnmea.temp_ts > S_TIMEOUT)) {
            sprintf(msg_temp, "%.1f", cnmea.temp);
            temp_value=cnmea.units==US? (cnmea.temp-32)/1.8f : cnmea.temp;
            sprintf(msg_temp_loca, "%s", cnmea.temp_loc);
        }

        if (cnmea.startTime > 1) {
            strftime(msg_stm, sizeof(msg_stm),"%x:%H:%M", localtime(&cnmea.startTime));
            if (cnmea.kWhn < 1.0f)
                sprintf(msg_kWhn, "%.3f kWh spent since %s", cnmea.kWhn, msg_stm);
            else
                sprintf(msg_kWhn, "%.1f kWh spent since %s", cnmea.kWhn, msg_stm);
            
            if (cnmea.kWhp < 1.0f)
                sprintf(msg_kWhp, "%.3f kWh charged. Net : %.3f kWh", cnmea.kWhp, cnmea.kWhp - cnmea.kWhn);
            else
                sprintf(msg_kWhp, "%.1f kWh charged. Net : %.3f kWh", cnmea.kWhp, cnmea.kWhp - cnmea.kWhn);
        }

        SDL_UnlockMutex(sdlApp->conf->nm_mutex);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0)
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);

        SDL_RenderCopyEx(sdlApp->renderer, cnmea.volt < v_max? gaugeVolt:gaugeVolt24, NULL, &gaugeVoltR, 0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, gaugeCurr, NULL, &gaugeCurrR, 0, NULL, SDL_FLIP_NONE);
        SDL_RenderCopyEx(sdlApp->renderer, gaugeTemp, NULL, &gaugeTempR, 0, NULL, SDL_FLIP_NONE);

        if (!(ct - cnmea.volt_ts > S_TIMEOUT || volt_value < v_min || volt_value > v_max )) {
            v_angle = ((volt_value-v_scaleoffset) * (v_maxangle/v_max) *2)+v_offset;
            SDL_RenderCopyEx(sdlApp->renderer, needleVolt, NULL, &voltNeedleR, v_angle, NULL, SDL_FLIP_NONE);

            draw_textc(sdlApp->renderer, fontSmall, msg_volt, 164, 170, 0, (SDL_Color){0,0,0,255});
            draw_textc(sdlApp->renderer, fontSmall, msg_volt_bank, 180, 187, 2, (SDL_Color){0,0,0,255});
        }

        if (!(ct -  cnmea.curr_ts > S_TIMEOUT)) {
            if (fabsf(curr_value) < 33 ) {
                c_angle = (((curr_value*0.5f)-c_scaleoffset) * (c_maxangle/c_max)*2.0f)+c_offset;
                SDL_RenderCopyEx(sdlApp->renderer, needleCurr, NULL, &currNeedleR, c_angle, NULL, SDL_FLIP_NONE);
            }

            draw_textc(sdlApp->renderer, fontSmall, msg_curr, 386, 170, 0, (SDL_Color){0,0,0,255});
            draw_textc(sdlApp->renderer, fontSmall, msg_curr_bank, 398, 187, 2, (SDL_Color){0,0,0,255});
        }

        if (!(ct -  cnmea.temp_ts > S_TIMEOUT)) {
            t_angle = ((temp_value-t_scaleoffset) * (t_maxangle/t_max)*1.2f)+t_offset;
            SDL_RenderCopyEx(sdlApp->renderer, needleTemp, NULL, &tempNeedleR, t_angle, NULL, SDL_FLIP_NONE);

            draw_textc(sdlApp->renderer, fontSmall, msg_temp, 605, 170, 0, (SDL_Color){0,0,0,255});
            draw_textc(sdlApp->renderer, fontSmall, msg_temp_loca, 620, 187, 2, (SDL_Color){0,0,0,255});
        }

        if (sdlApp->conf->netStat == 1) {
           SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontTod);

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (cnmea.startTime > 1)
        {
            draw_textc(sdlApp->renderer, fontSmall, msg_kWhn, 104, 416, 0, (SDL_Color){0,0,0,255});
            draw_textc(sdlApp->renderer, fontSmall, msg_kWhp, 104, 432, 0, (SDL_Color){0,0,0,255});
        }

        if (subTaskbar != NULL) {
            SDL_RenderCopyEx(sdlApp->renderer, subTaskbar, NULL, &subTaskbarR, 0, NULL, SDL_FLIP_NONE);
        }

        static float powerHist[PHISTORY];
        static float voltHist[PHISTORY];

        static int histHead;
        static int histCount;

        // Do plotting
        if (cnmea.startTime)
        {
            SDL_Rect plot={100,240,PWINDOW_W-100,PWINDOW_H-120};

            float power = fabsf(cnmea.volt * cnmea.curr);
            float volt = fabsf(cnmea.volt);

            if (!dragging) {
                powerHist[histHead]=power;
                voltHist[histHead]=volt;

                histHead=(histHead+1)%PHISTORY;

                if(histCount<PHISTORY)
                    histCount++;
            }

            float maxPower=0;

            for(int i=0;i<SCALE_WINDOW;i++)
            {
                int idx=(histHead-i-1+PHISTORY)%PHISTORY;

                if(powerHist[idx]>maxPower)
                    maxPower=powerHist[idx];
            }

            float yMax=auto_scale_p(maxPower);

            SDL_SetRenderDrawColor(sdlApp->renderer,30,40,60,255);
            SDL_RenderFillRect(sdlApp->renderer,&plot);

            SDL_SetRenderDrawColor(sdlApp->renderer,160,160,160,255);
            SDL_RenderDrawRect(sdlApp->renderer,&plot);

            for(int i=1;i<5;i++)
            {
                int y=plot.y+i*plot.h/5;

                SDL_SetRenderDrawColor(sdlApp->renderer,70,70,80,255);
                SDL_RenderDrawLine(sdlApp->renderer,plot.x,y,plot.x+plot.w,y);
            }

            int newest=(histHead+PHISTORY-1)%PHISTORY;

            float stepX=(double)plot.w/(PHISTORY-1);

            int prevPX=0,prevPY=0;
            int prevVX=0,prevVY=0;

            for(int age=histCount;age>0;age--)
            {
                int a=age-1;
                int idx=(newest+PHISTORY-a)%PHISTORY;

                int x=plot.x+plot.w-a*stepX;

                float p=powerHist[idx];
                if(p>yMax) p=yMax;

                int py=plot.y+plot.h-(p/yMax)*plot.h;

                float v=voltHist[idx];

                int vy=plot.y+plot.h-((v-8.0f)/8.0f)*plot.h;

                if(age<histCount)
                {
                    if (cnmea.curr >=0 )
                        SDL_SetRenderDrawColor(sdlApp->renderer,60,255,140,255);
                    else
                        SDL_SetRenderDrawColor(sdlApp->renderer,255,100,100,255);

                    SDL_RenderDrawLine(sdlApp->renderer,prevPX,prevPY,x,py);

                    SDL_SetRenderDrawColor(sdlApp->renderer,220,140,50,255);
                    SDL_RenderDrawLine(sdlApp->renderer,prevVX,prevVY,x,vy);
                }

                prevPX=x;
                prevPY=py;

                prevVX=x;
                prevVY=vy;
            }

            char buf[32];
            SDL_Color c;

            if (cnmea.curr >=0 )
                c = (SDL_Color){100,255,100,255};
            else
                c = (SDL_Color){255,100,100,255};

            sprintf(buf,"%.1f W",power);
            draw_textc(sdlApp->renderer,fontLarge,buf, plot.x-75 ,plot.y-30, 0, c);

            sprintf(buf,"%.0f W",yMax);
            draw_textc(sdlApp->renderer,fontSmall,buf,88,plot.y-6, 1, (SDL_Color){0,0,0,255});

            sprintf(buf,"%.0f W",yMax/2);
            draw_textc(sdlApp->renderer,fontSmall,buf,88,plot.y+plot.h/2-6, 1, (SDL_Color){0,0,0,255});

            draw_textc(sdlApp->renderer,fontSmall,"0 W",88,plot.y+plot.h-10, 1, (SDL_Color){0,0,0,255});

            for(int v=8;v<=16;v++)
            {
                int y=plot.y+plot.h-((v-8.0f)/8.0f)*plot.h;

                SDL_SetRenderDrawColor(sdlApp->renderer,120,120,120,255);

                SDL_RenderDrawLine(
                    sdlApp->renderer,
                    plot.x+plot.w,
                    y,
                    plot.x+plot.w+6,
                    y);

                char txt[8];
                sprintf(txt,"%d",v);

                draw_text(sdlApp->renderer,fontSmall,txt,plot.x+plot.w+10,y-7);
            }

            draw_text(sdlApp->renderer,fontSmall,"Volts",plot.x+plot.w+10,plot.y-20);

            int ticks=25;

            for(int i=0;i<=ticks;i++)
            {
                int x=plot.x+(plot.w*i)/ticks;

                SDL_SetRenderDrawColor(sdlApp->renderer,170,170,170,255);

                SDL_RenderDrawLine(
                    sdlApp->renderer,
                    x,
                    plot.y+plot.h,
                    x,
                    plot.y+plot.h+6);

                char label[6];
                sprintf(label,"%d",25-i);

                draw_text(sdlApp->renderer,fontSmall,label,x-6,plot.y+plot.h+10);
            }
        }
    
        if (sdlApp->conf->snd_useMixer && sdlApp->conf->snd_showMixer && !sdlApp->conf->muted) {

            slider.x = w - SLIDER_WIDTH - RIGHT_MARGIN;
            slider.w = SLIDER_WIDTH;
            slider.h = SLIDER_HEIGHT;

            slider.y = h - SLIDER_HEIGHT - (int)(h * 0.25);

            /* Slider background */
            SDL_SetRenderDrawColor(sdlApp->renderer, 80, 80, 80, 255);
            SDL_RenderFillRect(sdlApp->renderer, &slider);

            /* Filled portion */
            SDL_Rect fill = slider;
            fill.h = (int)(slider.h * volume_percent);
            fill.y = slider.y + (slider.h - fill.h);

            /* Slider foreground green to red */
            SDL_SetRenderDrawColor(sdlApp->renderer, (Uint8)(volume_percent * 200.0f), 200-(Uint8)(volume_percent * 150.0f), 0, 255);
            SDL_RenderFillRect(sdlApp->renderer, &fill);

            /* Render volume text */
            char text[16];
            int percent_display = (int)(volume_percent * 100.0f);
            snprintf(text, sizeof(text), "%d%%", percent_display);

            SDL_Color black = {255, 255, 255, 0};
            SDL_Surface *surface = TTF_RenderText_Blended(fontSmall, text, black);

            SDL_Texture *texture = SDL_CreateTextureFromSurface(sdlApp->renderer, surface);

            SDL_Rect textRect;
            textRect.w = surface->w;
            textRect.h = surface->h;
            textRect.x = slider.x -4;
            textRect.y = slider.y - 20;
            SDL_RenderCopy(sdlApp->renderer, texture, NULL, &textRect);

            SDL_FreeSurface(surface);
            SDL_DestroyTexture(texture);

        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }
 
        if (!dragging) {
            SDL_Delay(90);
        }
    }

    if (subTaskbar != NULL) {
        SDL_DestroyTexture(subTaskbar);
    }

    SDL_DestroyTexture(gaugeVolt);
    SDL_DestroyTexture(gaugeVolt24);
    SDL_DestroyTexture(gaugeCurr);
    SDL_DestroyTexture(gaugeTemp);
    SDL_DestroyTexture(needleVolt);
    SDL_DestroyTexture(needleCurr);
    SDL_DestroyTexture(needleTemp);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar); 
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);  
    TTF_CloseFont(fontTod);
    TTF_CloseFont(fontSmall);
    TTF_CloseFont(fontLarge);
 
    return e.type;
}

static int doCamera(sdl2_app *sdlApp)
{
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");
    TTF_Font* fontSmall = TTF_OpenFont(sdlApp->fontPath, 14);
    TTF_Font* fontCog =  TTF_OpenFont(sdlApp->fontPath, 20);

    AVFormatContext *fmt = NULL;
    AVCodecContext *vctx = NULL;
    AVCodecContext *actx = NULL;
    struct SwrContext *swr = NULL;

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    // Volume adjustments
    float volume_percent = 0.0f;
    int dragging = 0;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    SDL_Rect pWaitR     = {0,0,win_w,win_h};
    SDL_Rect bgR        = {68,18,30,30};
    SDL_Rect mutebarR   = {70,20,25,25};
    SDL_Rect exitbuttR  = {62,60,40,40};

    SDL_Rect navBoxR = {win_w-120, 20, 120, 100};
    SDL_Rect navButtR = {win_w-100, 20, 30, 35};

    char pict[PATH_MAX];

    SDL_Texture* pWait = NULL;
    sprintf(pict , "%s/pwait.png", IMAGE_PATH);
    pWait = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "pwait.png");

    SDL_Texture* nData = NULL;
    sprintf(pict , "%s/nData.png", IMAGE_PATH);
    nData = IMG_LoadTexture(sdlApp->renderer, pict);

    SDL_RenderCopyEx(sdlApp->renderer, pWait, NULL, &pWaitR, 0, NULL, SDL_FLIP_NONE);
    SDL_RenderPresent(sdlApp->renderer);

    SDL_Texture* pQuit = NULL;
    sprintf(pict , "%s/quitButton.png", IMAGE_PATH);
    pQuit = IMG_LoadTexture(sdlApp->renderer, pict);

    SDL_Rect slider = {
        (SWINDOW_WIDTH - SLIDER_WIDTH) / 2,
        (SWINDOW_HEIGHT - SLIDER_HEIGHT) / 2,
        SLIDER_WIDTH,
        SLIDER_HEIGHT
    };

    int vstream = -1;
    int astream = -1;
    int audio_buf_size = 192000;
    int wasMuted;
    int running = 0;

    AVPacket pkt;
    AVFrame *frame = av_frame_alloc();

    uint8_t *audio_buf = NULL;
    audio_buf = (uint8_t*)malloc(audio_buf_size);

    SDL_Texture *tex = NULL;
    SDL_AudioDeviceID deviceId = 0;
    SDL_Event e;

    wasMuted = sdlApp->conf->muted;
    sdlApp->conf->muted = 1;    // Prevent warnings
    int muted = 0;

    int got_keyframe = 0;

    avformat_network_init();

    av_log_set_level(AV_LOG_QUIET);

    if (sdlApp->conf->snd_useMixer) {
        volume_percent = get_current_volume(sdlApp);
    }
    
    int toggle = 1;
    running = 4;

    if ((deviceId = sdlApp->conf->deviceId) != 0)   // Our global opened deviceId
        SDL_PauseAudioDevice(deviceId,0);           // Start the audio stream

    while (running)
    {
        AVDictionary *opts = NULL;

        char *proto[] = {"tcp", "udp"};

        av_dict_set(&opts,"rtsp_transport", proto[(toggle = !toggle)],0);
        av_dict_set(&opts,"fflags","nobuffer",0);
        av_dict_set(&opts,"flags","low_delay",0);
        av_dict_set(&opts,"max_delay","0",0);

        if (avformat_open_input(&fmt, sdlApp->conf->cam_url, NULL, &opts) < 0)
        {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                 "Failed to open RTSP %s stream %s... retrying %d", sdlApp->conf->cam_url, proto[toggle], running);

            Uint64 now = SDL_GetTicks64();
            if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
                sd_notify(0, "WATCHDOG=1");
                sdlApp->conf->last_watchdog_tick = now;
            }

            SDL_Delay(1000);
            av_dict_free(&opts);
            running--;
            continue;
        }

        if (avformat_find_stream_info(fmt,NULL) < 0)
        {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Stream info failed... retrying %d", running);
            avformat_close_input(&fmt);
            SDL_Delay(2000);
            running--;
            continue;
        }

        av_dict_free(&opts);

        vstream = -1;
        astream = -1;

        for (int i=0;i<(int)fmt->nb_streams;i++)
        {
            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && vstream==-1)
                vstream = i;

            if (fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && astream==-1)
                astream = i;
        }

        got_keyframe = 0;

        /* VIDEO */

        if (vstream >= 0)
        {
            const AVCodec *vcodec = avcodec_find_decoder(fmt->streams[vstream]->codecpar->codec_id);

            vctx = avcodec_alloc_context3(vcodec);
            avcodec_parameters_to_context(vctx, fmt->streams[vstream]->codecpar);
            avcodec_open2(vctx,vcodec,NULL);

            tex = SDL_CreateTexture(
                sdlApp->renderer,
                SDL_PIXELFORMAT_YV12,
                SDL_TEXTUREACCESS_STREAMING,
                vctx->width,
                vctx->height);
        }

        /* AUDIO */

        if (astream >= 0 && deviceId)
        {
            const AVCodec *acodec =
                avcodec_find_decoder(fmt->streams[astream]->codecpar->codec_id);

            actx = avcodec_alloc_context3(acodec);
            avcodec_parameters_to_context(actx, fmt->streams[astream]->codecpar);
            avcodec_open2(actx,acodec,NULL);

            rtsp_audio.muted = 0;

            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;

            if (swr_alloc_set_opts2(
                &swr,
                &stereo,
                AV_SAMPLE_FMT_S16,
                48000,
                &actx->ch_layout,
                actx->sample_fmt,
                actx->sample_rate,
                0,
                NULL) < 0)
            {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "swr_alloc_set_opts2 failed. Giving up");
                running = 0;
                break;
            }

            if (swr_init(swr) < 0)
            {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "swr_init failed. Giving up");
                running = 0;
                break;
            }
        }

        int hideQuit = 0;
        int showNavbox = 1;

        while (running && av_read_frame(fmt, &pkt) >= 0) {

            char msg_hdg[40] = { "" };
            char msg_dbt[40] = { "" };
            char msg_mtw[40] = { "" };
            char msg_sog[40] = { "" };
            char msg_stw[40] = { "" };
            time_t ct;

            ct = time(NULL);    // Get a timestamp for this turn

            if ( hideQuit <= 0 && showNavbox) {
                SDL_LockMutex(sdlApp->conf->nm_mutex);

                // HDG - The direction the bow points
                if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
                    sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

                // RMC - Recommended minimum specific GPS/Transit data
                if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
                    sprintf(msg_sog, "SOG: %.1f", cnmea.sog);

                // VHW - Water speed and Heading
                 if (!(ct - cnmea.stw_ts > S_TIMEOUT))
                    sprintf(msg_stw, "STW: %.1f", cnmea.stw);

                // WND - Apparent wind speed
                if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
                    sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

                // DBT - Depth Below Transponder
                if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
                    sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", cnmea.dbt*m2f);

                SDL_UnlockMutex(sdlApp->conf->nm_mutex);
            }

            while (SDL_PollEvent(&e)) {

                static int last_ct;

                if (e.type == SDL_QUIT) {
                    running = 0;
                    break;
                }

                if (checkConsole(e, sdlApp))
                    break;

                if (sdlApp->conf->snd_useMixer && !muted) {
                    if (e.type == SDL_MOUSEMOTION && dragging) {

                        SDL_Point p = (SDL_Point){e.motion.x/sdlApp->conf->scale, e.motion.y/sdlApp->conf->scale};

                        if (SDL_PointInRect(&p, &slider)) {
                            int mouseY = p.y;

                            float rel = (double)(slider.y + slider.h - mouseY) / slider.h;

                            if (rel < 0.0f) rel = 0.0f;
                            if (rel > 1.0f) rel = 1.0f;

                            volume_percent = rel;
                            set_alsa_volume(sdlApp, volume_percent);
                            hideQuit=40;
                        }
                    }
                }

                if (e.type == SDL_MOUSEBUTTONDOWN)
                {

                    SDL_Point p;
                    int x, y;
                    if (e.type == SDL_FINGERDOWN) {
                        x = e.tfinger.x* win_w;
                        y = e.tfinger.y* win_h;
                        p = (SDL_Point){ x, y };
                    } else {
                        p = (SDL_Point){e.button.x/sdlApp->conf->scale, e.button.y/sdlApp->conf->scale};
                    }

                    if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN) {
                        if (SDL_PointInRect(&p, &exitbuttR)) {
                            running = 0;
                            break;
                        }
                    }

                    if ((e.type == SDL_FINGERDOWN  || e.type == SDL_MOUSEBUTTONDOWN) && ct-1 > last_ct) {
                        last_ct = ct;

                        if (SDL_PointInRect( &p, &navBoxR)) {
                            showNavbox = !showNavbox;
                            hideQuit = 0;
                            break;
                        }

                        if (SDL_PointInRect(&p, &mutebarR)) {
                            muted = !muted;
                            hideQuit = 0;
                            break;
                        }
                        hideQuit=40;
                    }

                    if (SDL_PointInRect(&p, &slider)) {
                        dragging = 1;
                    }
                }

                if (e.type == SDL_MOUSEBUTTONUP)
                    dragging = 0;
            }

            if (running == 0) break;        

            /* VIDEO */

            if (pkt.stream_index == vstream)
            {
                if (!got_keyframe)
                {
                    if (!(pkt.flags & AV_PKT_FLAG_KEY))
                    {
                        av_packet_unref(&pkt);
                        continue;
                    }
                    got_keyframe = 1;
                }

                avcodec_send_packet(vctx,&pkt);

                while (avcodec_receive_frame(vctx,frame) == 0)
                {
                    SDL_UpdateYUVTexture(
                        tex,
                        NULL,
                        frame->data[0],frame->linesize[0],
                        frame->data[1],frame->linesize[1],
                        frame->data[2],frame->linesize[2]);

                    SDL_RenderClear(sdlApp->renderer);

                    SDL_RenderCopy(sdlApp->renderer,tex,NULL,NULL);

                    SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);

                    // Draw Exit button
                    if (pQuit != NULL) {
                        if (hideQuit-- >=0)
                            SDL_RenderCopyEx(sdlApp->renderer, pQuit, NULL, &exitbuttR, 0, NULL, SDL_FLIP_NONE);
                    }

                    if (deviceId) {
                        if (muted == 1 || hideQuit > 0 ) {
                            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 90);
                            SDL_RenderFillRect(sdlApp->renderer, &bgR);
                        }

                        if (hideQuit > 0 && !muted) {
                                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
                        }
                        if (muted == 1) {
                            SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
                        }
                    }

                    if (!showNavbox && hideQuit > 0) {
                            SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 90);
                            SDL_RenderFillRect(sdlApp->renderer, &navButtR);
                            SDL_RenderCopyEx(sdlApp->renderer, nData, NULL, &navButtR, 0, NULL, SDL_FLIP_NONE);
                    }

                    if (sdlApp->conf->snd_useMixer && sdlApp->conf->snd_showMixer && hideQuit > 0 && !muted)
                    {

                        slider.x = win_w - SLIDER_WIDTH - RIGHT_MARGIN;
                        slider.w = SLIDER_WIDTH;
                        slider.h = SLIDER_HEIGHT;

                        slider.y = win_h - SLIDER_HEIGHT - (int)(win_h * 0.25);

                        /* Slider background */
                        SDL_SetRenderDrawColor(sdlApp->renderer, 80, 80, 80, 255);
                        SDL_RenderFillRect(sdlApp->renderer, &slider);

                        /* Filled portion */
                        SDL_Rect fill = slider;
                        fill.h = (int)(slider.h * volume_percent);
                        fill.y = slider.y + (slider.h - fill.h);

                        /* Slider foreground green to red */
                        SDL_SetRenderDrawColor(sdlApp->renderer, (Uint8)(volume_percent * 200.0f), 200-(Uint8)(volume_percent * 150.0f), 0, 255);
                        SDL_RenderFillRect(sdlApp->renderer, &fill);

                        /* Render volume text */
                        char text[16];
                        int percent_display = (int)(volume_percent * 100.0f);
                        snprintf(text, sizeof(text), "%d%%", percent_display);

                        SDL_Color black = {125, 125, 125, 0};
                        SDL_Surface *surface = TTF_RenderText_Blended(fontSmall, text, black);

                        SDL_Texture *texture = SDL_CreateTextureFromSurface(sdlApp->renderer, surface);

                        SDL_Rect textRect;
                        textRect.w = surface->w;
                        textRect.h = surface->h;
                        textRect.x = slider.x -4;
                        textRect.y = slider.y - 20;
                        SDL_RenderCopy(sdlApp->renderer, texture, NULL, &textRect);

                        SDL_FreeSurface(surface);
                        SDL_DestroyTexture(texture);

                    }

                    if ( hideQuit <= 0 && showNavbox) {
                        int y = 40;
                        SDL_Color c = {100,255,100,255};
                        if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
                            draw_textc(sdlApp->renderer,fontCog,msg_hdg,win_w-120, (y+=20), 0, c);
                        }

                        if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
                            draw_textc(sdlApp->renderer,fontCog,msg_stw,win_w-120, (y+=20), 0, c);
                        }

                        if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
                            draw_textc(sdlApp->renderer,fontCog,msg_sog,win_w-120, (y+=20), 0, c);
                        }

                        if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
                            draw_textc(sdlApp->renderer,fontCog,msg_mtw,win_w-120, (y+=20), 0, c);
                        }

                        if (!(ct - cnmea.dbt_ts > S_TIMEOUT)) {
                            if (cnmea.dbt <= warn.depthw) {
                                c.r = 255; c.g = 100;
                            }
                            draw_textc(sdlApp->renderer,fontCog,msg_dbt,win_w-120, (y+=20), 0, c);
                        }
                    }

                    int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
                    if (br < 40) br = 0;

                    if (br) {
                        SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
                        SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
                        SDL_RenderFillRect(sdlApp->renderer, NULL);
                    }

                    SDL_RenderPresent(sdlApp->renderer);
                }
            }

            /* AUDIO */

            if (pkt.stream_index == astream && actx && swr && deviceId)
            {
                avcodec_send_packet(actx,&pkt);

                while (avcodec_receive_frame(actx,frame) == 0)
                {
                    uint8_t *out_planes[1] = { audio_buf };

                    int out_samples = swr_convert(
                        swr,
                        out_planes,
                        audio_buf_size/4,
                        (const uint8_t**)frame->data,
                        frame->nb_samples);

                    if (out_samples > 0 && deviceId > 0 && !muted)
                    {
                        int out_size = out_samples * 2 * 2;

                        SDL_LockMutex(rtsp_audio.mutex);

                        // Verify that there is actually space in the buffer
                        if (rtsp_audio.count + out_size <= RTSP_RING_SIZE) 
                        {
                            // Calculate where we should start writing
                            int write_pos = (rtsp_audio.read_pos + rtsp_audio.count) % RTSP_RING_SIZE;
                            int first_chunk = RTSP_RING_SIZE - write_pos;

                            if (first_chunk > out_size) {
                                first_chunk = out_size;
                            }

                            /*
                             * Mix in data directly into the SDL2 registerad audio callback
                             */
                            // Copy the first part
                            memcpy(rtsp_audio.data + write_pos, audio_buf, first_chunk);

                            // Copy the second part if we wrapped around the ring edge (wraparound)
                            if (out_size > first_chunk) {
                                memcpy(rtsp_audio.data, audio_buf + first_chunk, out_size - first_chunk);
                            }

                            rtsp_audio.count += out_size;
                        }
                        else
                        {
                            // The buffer is full (the network is delivering data faster than the sound card is playing it back,
                            // or the app is lagging). We discard the packet to avoid A/V desync.
                        }

                        SDL_UnlockMutex(rtsp_audio.mutex);
                    }

                    Uint64 now = SDL_GetTicks64();
                    if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
                        sd_notify(0, "WATCHDOG=1");
                        sdlApp->conf->last_watchdog_tick = now;
                    }

                }
            }

            av_packet_unref(&pkt);
        }

        avformat_close_input(&fmt);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }

        SDL_Delay(1000);
    }

    rtsp_audio.muted = 1;

    if (vctx) avcodec_free_context(&vctx);
    if (actx) avcodec_free_context(&actx);
    if (frame) av_frame_free(&frame);
    if (swr) swr_free(&swr);
    if (audio_buf) free(audio_buf);

    SDL_PauseAudioDevice(deviceId,1);


    TTF_CloseFont(fontSmall);
    TTF_CloseFont(fontCog);
    SDL_DestroyTexture(tex);
    SDL_DestroyTexture(nData);
    SDL_DestroyTexture(pQuit);
    SDL_DestroyTexture(pWait);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);

    sdlApp->conf->muted = wasMuted;

    if (e.type == SDL_QUIT)
        return e.type;

    return sdlApp->curPage;
}

static int threadAudio(void *ptr)
{
    audRunner *doRun = ptr;

    while ((!doRun->run)) {
        SDL_Delay(100);
    }

    // Search for the HDMI device in the SDL list based theese dnames
    char *dnames[] = { "MS2109", "Guermok USB2 Video", "MS2130", "MS2131", NULL };
    int num_devices = SDL_GetNumAudioDevices(1); // 1 = Letar efter Capture/Inspelning
    const char* found_sdl_device_name = NULL;

    for (int d = 0; dnames[d] != NULL; d++) {
        for (int i = 0; i < num_devices; i++) {
            const char* sdl_dev_name = SDL_GetAudioDeviceName(i, 1);
            if (strstr(sdl_dev_name, dnames[d]) != NULL) {
                found_sdl_device_name = sdl_dev_name;
                break;
            }
        }
        if (found_sdl_device_name) break;
    }

    SDL_Log("A/V SDL Capture Device found: %s", found_sdl_device_name ? found_sdl_device_name : "Default (Fallback)");

    // Create the resampler: From HDMI (48000Hz) to Speakers (44100Hz)
    doRun->hdmi_resampler = SDL_NewAudioStream(
        AUDIO_S16SYS, AUDIO_CHANNELS, 48000,  // IN: HDMI board standard
        AUDIO_S16SYS, AUDIO_CHANNELS, 44100   // OUT: The system's default
    );

    if (!doRun->hdmi_resampler) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not create HDMI resampler");
        return 0;
    }

    // Configure the SDL Capture settings
    SDL_AudioSpec wanted_spec, obtained_spec;
    SDL_zero(wanted_spec);
    wanted_spec.freq = 48000;
    wanted_spec.format = AUDIO_S16SYS;
    wanted_spec.channels = AUDIO_CHANNELS;
    wanted_spec.samples = AUDIO_BUFFER;
    wanted_spec.callback = hdmi_capture_callback;
    wanted_spec.userdata = doRun;

    // Open the recording device (Set the second parameter to 1 for Capture)
    SDL_AudioDeviceID capture_device = SDL_OpenAudioDevice(found_sdl_device_name, 1, &wanted_spec, &obtained_spec, 0);

    if (capture_device == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_OpenAudioDevice (Capture) failed: %s", SDL_GetError());
        SDL_FreeAudioStream(doRun->hdmi_resampler);
        doRun->hdmi_resampler = NULL;
        return 0;
    }

    // Start recording
    SDL_PauseAudioDevice(capture_device, 0);        // HDMI Source
    SDL_PauseAudioDevice(doRun->conf->deviceId, 0); // Default system sink

    // The thread now just needs to "sleep" and stay alive as long as the app is running.
    // All audio processing takes place asynchronously in hdmi_capture_callback!
    while (doRun->run) {
        SDL_Delay(100);
    }

    // Clean up when doRun->run becomes 0
    SDL_CloseAudioDevice(capture_device);

    SDL_LockMutex(doRun->conf->apropps.audio.mutex);
    if (doRun->hdmi_resampler) {
        SDL_FreeAudioStream(doRun->hdmi_resampler);
        doRun->hdmi_resampler = NULL;
    }
    SDL_UnlockMutex(doRun->conf->apropps.audio.mutex);

    SDL_PauseAudioDevice(doRun->conf->deviceId, 1);

    return 0;
}

// HDMI Video Capture
static int doVideoCapture(sdl2_app *sdlApp)
{
    TTF_Font* fontSmall = TTF_OpenFont(sdlApp->fontPath, 14);
    TTF_Font* fontCog =  TTF_OpenFont(sdlApp->fontPath, 20);
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");

    SDL_Thread *audioThread = NULL;
    int wasMuted;

    // Volume adjustments
    float volume_percent = 0.0f;
    int dragging = 0;

    struct buffer {
        void *start;
        size_t length;
    };

    float m2f=cnmea.units==METRIC? 1 : 3.28084f;

    static audRunner doRun;

    doRun.run = 0;
    doRun.astat = 1;
    doRun.conf = sdlApp->conf;
    strncpy(doRun.snd_card, sdlApp->conf->snd_card, sizeof(doRun.snd_card));

    if ((audioThread = SDL_CreateThread(threadAudio, "VideoAudio", &doRun)) == NULL) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread VideoAudio failed: %s", SDL_GetError());
        doRun.astat = 0;
    } else SDL_DetachThread(audioThread);

    SDL_Rect bgR        = {68,18,30,30};
    SDL_Rect mutebarR   = {70,20,25,25};
    SDL_Rect exitbuttR  = {62,60,40,40};

    SDL_Rect slider = {
        (SWINDOW_WIDTH - SLIDER_WIDTH) / 2,
        (SWINDOW_HEIGHT - SLIDER_HEIGHT) / 2,
        SLIDER_WIDTH,
        SLIDER_HEIGHT
    };

    int w, h;
    SDL_GetWindowSize(sdlApp->window, &w, &h);

    SDL_Rect navBoxR = {w-120, 20, 120, 100};
    SDL_Rect navButtR = {w-100, 20, 30, 35};

    // Use "v4l2-ctl --list-formats-ex" to figure out supported resolutions
    // 640x480 is good enough for a 8" display. Higher resolutions increase stuttering.
    int win_w=640;
    int win_h=480;

    SDL_Texture *tex = SDL_CreateTexture(
        sdlApp->renderer,
        SDL_PIXELFORMAT_YUY2,
        SDL_TEXTUREACCESS_STREAMING,
        win_w,
        win_h);

    char pict[PATH_MAX];
    SDL_Texture* pQuit = NULL;
    sprintf(pict , "%s/quitButton.png", IMAGE_PATH);
    pQuit = IMG_LoadTexture(sdlApp->renderer, pict);

    SDL_Texture* nData = NULL;
    sprintf(pict , "%s/nData.png", IMAGE_PATH);
    nData = IMG_LoadTexture(sdlApp->renderer, pict);

    if (sdlApp->conf->snd_useMixer) {
        volume_percent = get_current_volume(sdlApp);
    }

    if (!strlen(sdlApp->conf->vid_device))
        return sdlApp->curPage;

    int vfd = open(sdlApp->conf->vid_device, O_RDWR);
    if (vfd < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Open video device %s failed: %s", sdlApp->conf->vid_device, SDL_GetError());
        return sdlApp->curPage;
    }

    struct v4l2_format fmt = {0};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = win_w;
    fmt.fmt.pix.height = win_h;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (ioctl(vfd, VIDIOC_S_FMT, &fmt) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ioctl VIDIOC_S_FMT on %s failed: %s", sdlApp->conf->vid_device, SDL_GetError());
        close(vfd);
        return sdlApp->curPage;
    }

    struct v4l2_requestbuffers req = {0};
    req.count =  VIDEO_BUFFERS;;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if(ioctl(vfd, VIDIOC_REQBUFS, &req) < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ioctl VIDIOC_REQBUFS on %s failed: %s", sdlApp->conf->vid_device, SDL_GetError());
        close(vfd);
        return sdlApp->curPage;
    }

    struct buffer buffers[VIDEO_BUFFERS];

    for (int i=0;i<VIDEO_BUFFERS;i++)
    {
        struct v4l2_buffer buf = {0};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if(ioctl(vfd, VIDIOC_QUERYBUF, &buf) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ioctl VIDIOC_QUERYBUF on %s failed: %s", sdlApp->conf->vid_device, SDL_GetError());
            close(vfd);
            return sdlApp->curPage;
        }
        buffers[i].length = buf.length;
        buffers[i].start = mmap(NULL, buf.length, PROT_READ|PROT_WRITE, MAP_SHARED, vfd, buf.m.offset);
        if(!buffers[i].start) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ioctl VIDIOC_QUERYBUF on %s failed: %s", sdlApp->conf->vid_device, SDL_GetError());
            close(vfd);
            return sdlApp->curPage;
        }
        if(ioctl(vfd, VIDIOC_QBUF, &buf) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "ioctl VIDIOC_QBUF on %s failed: %s", sdlApp->conf->vid_device, SDL_GetError());
            close(vfd);
            return sdlApp->curPage;
        }
    }

    wasMuted = sdlApp->conf->muted;
    sdlApp->conf->muted = 1;    // Prevent warnings

    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(vfd, VIDIOC_STREAMON, &type);

    SDL_Event e;
    int running = 1;

    doRun.run = 1;
    doRun.mute = 0;

    int hideQuit = 0;
    int showNavbox = 1;

    while (running)
    {
        char msg_hdg[40] = { "" };
        char msg_dbt[40] = { "" };
        char msg_mtw[40] = { "" };
        char msg_sog[40] = { "" };
        char msg_stw[40] = { "" };
        time_t ct;

        ct = time(NULL);    // Get a timestamp for this turn

        if ( hideQuit <= 0 && showNavbox) {
            SDL_LockMutex(sdlApp->conf->nm_mutex);

            // HDG - The direction the bow points
            if (!(ct - cnmea.hdg_ts > S_TIMEOUT))
                sprintf(msg_hdg, "HDG: %.0f", cnmea.hdg);

            // RMC - Recommended minimum specific GPS/Transit data
            if (!(ct - cnmea.rmc_ts > S_TIMEOUT))
                sprintf(msg_sog, "SOG: %.1f", cnmea.sog);

            // VHW - Water speed and Heading
             if (!(ct - cnmea.stw_ts > S_TIMEOUT))
                sprintf(msg_stw, "STW: %.1f", cnmea.stw);

            // WND - Apparent wind speed
            if (!(ct - cnmea.vwr_ts > S_TIMEOUT))
                sprintf(msg_mtw, "WND: %.1f", cnmea.vwrs);

            // DBT - Depth Below Transponder
            if (!(ct - cnmea.dbt_ts > S_TIMEOUT))
                sprintf(msg_dbt, cnmea.dbt > 70.0f? "DBT: %.0f" : "DBT: %.1f", cnmea.dbt*m2f);

            SDL_UnlockMutex(sdlApp->conf->nm_mutex);
        }

        while (SDL_PollEvent(&e)) 
        {
            static int last_ct;

            if (e.type == SDL_QUIT) {
                running = 0;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (sdlApp->conf->snd_useMixer && !doRun.mute) {
                if (e.type == SDL_MOUSEMOTION && dragging) {
                    SDL_Point p = (SDL_Point){e.motion.x/sdlApp->conf->scale, e.motion.y/sdlApp->conf->scale};

                    if (SDL_PointInRect(&p, &slider)) {
                        int mouseY = p.y;

                        float rel = (double)(slider.y + slider.h - mouseY) / slider.h;

                        if (rel < 0.0f) rel = 0.0f;
                        if (rel > 1.0f) rel = 1.0f;

                        volume_percent = rel;
                        set_alsa_volume(sdlApp, volume_percent);
                        hideQuit=180;
                    }
                }
            }

            if (e.type == SDL_MOUSEBUTTONDOWN)
            {
                SDL_Point p;
                int x, y;
                if (e.type == SDL_FINGERDOWN) {
                    x = e.tfinger.x* w;
                    y = e.tfinger.y* h;
                    p = (SDL_Point){ x, y };
                } else {
                    p = (SDL_Point){e.button.x/sdlApp->conf->scale, e.button.y/sdlApp->conf->scale};
                }

                if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN) {
                    if (SDL_PointInRect(&p, &exitbuttR)) {
                        running = 0;
                        break;
                    }
                }

                if ((e.type == SDL_FINGERDOWN  || e.type == SDL_MOUSEBUTTONDOWN) && ct-1 > last_ct) {
                    last_ct = ct;

                    if (SDL_PointInRect( &p, &navBoxR)) {
                        showNavbox = !showNavbox;
                        hideQuit = 0;
                        break;
                    }

                    if (SDL_PointInRect(&p, &mutebarR)) {
                        doRun.mute = !doRun.mute;
                        hideQuit = 0;
                        break;
                    }
                    hideQuit=180;
                }

                if (SDL_PointInRect(&p, &slider)) {
                    dragging = 1;
                }
            }

            if (e.type == SDL_MOUSEBUTTONUP)
                dragging = 0;
        }

        if (running == 0) break;

        // --- Video ---
        struct v4l2_buffer buf = {0};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if(ioctl(vfd, VIDIOC_DQBUF, &buf) < 0) continue;

        SDL_UpdateTexture(tex, NULL, buffers[buf.index].start, win_w*2);

        SDL_RenderClear(sdlApp->renderer);
        SDL_RenderCopy(sdlApp->renderer, tex, NULL, NULL);

        SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);

        ioctl(vfd, VIDIOC_QBUF, &buf);

        // Draw Exit button
        if (pQuit != NULL) {
            if (hideQuit-- >0)
                SDL_RenderCopyEx(sdlApp->renderer, pQuit, NULL, &exitbuttR, 0, NULL, SDL_FLIP_NONE);
        }

        if (doRun.astat) 
        {
            if (doRun.mute == 1 || hideQuit > 0 ) {
                SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 90);
                SDL_RenderFillRect(sdlApp->renderer, &bgR);
            }

            if (hideQuit > 0 && !doRun.mute) {
                    SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
            if (doRun.mute == 1) {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (!showNavbox && hideQuit > 0) {
                SDL_SetRenderDrawColor(sdlApp->renderer, 255, 255, 255, 90);
                SDL_RenderFillRect(sdlApp->renderer, &navButtR);
                SDL_RenderCopyEx(sdlApp->renderer, nData, NULL, &navButtR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->snd_useMixer && sdlApp->conf->snd_showMixer && hideQuit > 0 && !doRun.mute) {

            slider.x = w - SLIDER_WIDTH - RIGHT_MARGIN;
            slider.w = SLIDER_WIDTH;
            slider.h = SLIDER_HEIGHT;

            slider.y = h - SLIDER_HEIGHT - (int)(h * 0.25);

            /* Slider background */
            SDL_SetRenderDrawColor(sdlApp->renderer, 80, 80, 80, 255);
            SDL_RenderFillRect(sdlApp->renderer, &slider);

            /* Filled portion */
            SDL_Rect fill = slider;
            fill.h = (int)(slider.h * volume_percent);
            fill.y = slider.y + (slider.h - fill.h);

            /* Slider foreground green to red */
            SDL_SetRenderDrawColor(sdlApp->renderer, (Uint8)(volume_percent * 200.0f), 200-(Uint8)(volume_percent * 150.0f), 0, 255);
            SDL_RenderFillRect(sdlApp->renderer, &fill);

            /* Render volume text */
            char text[16];
            int percent_display = (int)(volume_percent * 100.0f);
            snprintf(text, sizeof(text), "%d%%", percent_display);

            SDL_Color black = {125, 125, 125, 0};
            SDL_Surface *surface = TTF_RenderText_Blended(fontSmall, text, black);

            SDL_Texture *texture = SDL_CreateTextureFromSurface(sdlApp->renderer, surface);

            SDL_Rect textRect;
            textRect.w = surface->w;
            textRect.h = surface->h;
            textRect.x = slider.x -4;
            textRect.y = slider.y - 20;
            SDL_RenderCopy(sdlApp->renderer, texture, NULL, &textRect);

            SDL_FreeSurface(surface);
            SDL_DestroyTexture(texture);
        }

        if ( hideQuit <= 0 && showNavbox) {
            SDL_Color c = {100,255,100,255};
            int y = 40;
            if (!(ct - cnmea.hdg_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontCog,msg_hdg,w-120, (y+=20), 0, c);
            }

            if (!(ct - cnmea.stw_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontCog,msg_stw,w-120, (y+=20), 0, c);
            }

            if (!(ct - cnmea.rmc_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontCog,msg_sog,w-120, (y+=20), 0, c);
            }

            if (!(ct - cnmea.vwr_ts > S_TIMEOUT)) {
                draw_textc(sdlApp->renderer,fontCog,msg_mtw,w-120, (y+=20), 0, c);
            }

            if (!(ct - cnmea.dbt_ts > S_TIMEOUT)) {
                if (cnmea.dbt <= warn.depthw) {
                    c.r = 255; c.g = 100;
                }
                draw_textc(sdlApp->renderer,fontCog,msg_dbt,w-120, (y+=20), 0, c);
            }
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }
    }

    doRun.run = 0;  // Take down audio thread

    ioctl(vfd, VIDIOC_STREAMOFF, &type);

    for(int i=0;i<VIDEO_BUFFERS;i++)
        munmap(buffers[i].start, buffers[i].length);

    close(vfd);

    TTF_CloseFont(fontSmall);
    TTF_CloseFont(fontCog);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(pQuit);
    SDL_DestroyTexture(nData);
    SDL_DestroyTexture(tex);

    sdlApp->conf->muted = wasMuted;

    if (e.type == SDL_QUIT)
        return e.type;

    return sdlApp->curPage;
}

static int doVideo(sdl2_app *sdlApp)
{
    TTF_Font *font = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 28);

    SDL_Color black = {0,0,0,255};

    RadioButton r1, r2, r3;
    SDL_Rect commit;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h); 

    int centerX = win_w/2;
    int centerY = win_h/2;

    int spacing = 60;

    r1.circle = (SDL_Rect){centerX - 120, centerY - spacing*2, 20, 20};
    r2.circle = (SDL_Rect){centerX - 120, centerY - spacing, 20, 20};
    r3.circle = (SDL_Rect){centerX - 120, centerY, 20, 20};

    r1.text = renderText(sdlApp->renderer, font, "CAM capture", black, &r1.text_rect);
    r2.text = renderText(sdlApp->renderer, font, "HDMI capture", black, &r2.text_rect);
    r3.text = renderText(sdlApp->renderer, font, "Leave", black, &r3.text_rect);

    r1.text_rect.x = r1.circle.x + 35;
    r1.text_rect.y = r1.circle.y - 5;

    r2.text_rect.x = r2.circle.x + 35;
    r2.text_rect.y = r2.circle.y - 5;

    r3.text_rect.x = r3.circle.x + 35;
    r3.text_rect.y = r3.circle.y - 5;

    commit = (SDL_Rect){centerX-70, centerY + 90, 140, 50};

    SDL_Rect commit_text_rect;
    SDL_Texture *commit_text = renderText(sdlApp->renderer, font, "Commit", black, &commit_text_rect);

    commit_text_rect.x = commit.x + (commit.w - commit_text_rect.w)/2;
    commit_text_rect.y = commit.y + (commit.h - commit_text_rect.h)/2;

    int selected = 0;
    int running = 1;

    SDL_Event e;

    while(running)
    {
        while(SDL_PollEvent(&e))
        {        
            if (e.type == SDL_QUIT) {
                running = 0;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_MOUSEBUTTONDOWN)
            {
                SDL_Point p;
                int x, y;
                if (e.type == SDL_FINGERDOWN) {
                    x = e.tfinger.x* win_w;
                    y = e.tfinger.y* win_h;
                    p = (SDL_Point){ x, y };
                } else {
                    p = (SDL_Point){e.button.x/sdlApp->conf->scale, e.button.y/sdlApp->conf->scale};
                }

                if (SDL_PointInRect(&p, &r1.circle) || SDL_PointInRect(&p, &r1.text_rect))
                    selected = 1;

                if (strlen(sdlApp->conf->vid_device)) {
                    if (SDL_PointInRect(&p, &r2.circle) || SDL_PointInRect(&p, &r2.text_rect))
                        selected = 2;
                }

                if (SDL_PointInRect(&p, &r3.circle) || SDL_PointInRect(&p, &r3.text_rect))
                    selected = 3;

                if (SDL_PointInRect( &p, &commit))
                {
                    running = 0;
                    break;
                }
            }
        }

        if (running == 0) break;

        SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);

        SDL_SetRenderDrawColor(sdlApp->renderer,0,0,0,255);

        drawRadio(sdlApp->renderer,&r1,selected==1);
        if (!strlen(sdlApp->conf->vid_device)) {
            SDL_SetRenderDrawColor(sdlApp->renderer,255,100,0,255);
            SDL_RenderDrawLine(sdlApp->renderer,commit.x-60,commit.y-140,commit.x+186,commit.y-140);
        }

        SDL_SetRenderDrawColor(sdlApp->renderer,0,0,0,255);

        drawRadio(sdlApp->renderer,&r2,selected==2);
        drawRadio(sdlApp->renderer,&r3,selected==3);

        if (selected) {
            SDL_RenderDrawRect(sdlApp->renderer,&commit);
            SDL_RenderCopy(sdlApp->renderer,commit_text,NULL,&commit_text_rect);
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }
    }

    SDL_DestroyTexture(r1.text);
    SDL_DestroyTexture(r2.text);
    SDL_DestroyTexture(r3.text);
    SDL_DestroyTexture(commit_text);

    TTF_CloseFont(font);

    if (selected == 1)
         return doCamera(sdlApp);

    if (selected == 2)
         return doVideoCapture(sdlApp);

    if (selected == 3)
        return sdlApp->curPage;

    return e.type;
}

#ifdef DIGIFLOW
// Present Fresh Water data. Dendent on project  https://github.com/ehedman/flowSensor
static int doWater(sdl2_app *sdlApp)
{
    SDL_Event e;  
    FILE *tankFd;
    int tankIndx = 0;
    int rval = 1;
    char tBuff[40];
    struct stat statbuf;
    struct tm *info_t;
    static char buffer_t[60];

    sdlApp->curPage = WTRPAGE;

    TTF_Font* fontHD =  TTF_OpenFont(sdlApp->fontPath, 40);
    TTF_Font* fontLA =  TTF_OpenFont(sdlApp->fontPath, 40);
    TTF_Font* fontLO =  TTF_OpenFont(sdlApp->fontPath, 30);
    TTF_Font* fontMG =  TTF_OpenFont(sdlApp->fontPath, 14);
    TTF_Font* fontCog = TTF_OpenFont(sdlApp->fontPath, 42);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 16);
    TTF_Font* fontTod = TTF_OpenFont(sdlApp->fontPath, 16);

    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");
    SDL_Texture* netStatBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "netStat.png");
    SDL_Texture* noNetStatbar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "noNetStat.png");
    SDL_Texture* muteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "mute.png");
    SDL_Texture* unmuteBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "unmute.png");
    SDL_Texture* textBox = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "textBox.png");
    SDL_Texture* gaugeWtr;

    SDL_Rect menuBarR       = {400,400,393,50};
    SDL_Rect netStatbarR    = {20,20,25,25};
    SDL_Rect mutebarR       = {70,20,25,25};
    SDL_Rect textBoxR       = {470,70,290,42};
    SDL_Rect gaugeR         = {19,18,440,440};


    if (sdlApp->conf->style == 0)
        gaugeWtr = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "dflow.png");
    else
        gaugeWtr = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "dflow-flat.png");

    int boxItems[] = {120,170,220,270,320};

    if (!system("digiflow.sh /tmp/digiflow.txt") && (tankFd = fopen("/tmp/digiflow.txt","r")) != NULL) {
        if (fstat(fileno(tankFd), &statbuf) == 0 && statbuf.st_size != 0) {
            while( fgets(tBuff, sizeof(tBuff), tankFd) != NULL) {
                switch(tankIndx++) {
                    case 0: cnmea.fdate = atol(tBuff); break;
                    case 1: cnmea.tvol =  strtof(tBuff, NULL); break;
                    case 2: cnmea.gvol =  strtof(tBuff, NULL); break;
                    case 3: cnmea.tank =  strtof(tBuff, NULL); break;
                    case 4: cnmea.tds  =  atoi(tBuff); break;
                    case 5: cnmea.ttemp = strtof(tBuff, NULL);
                            rval = 0; 
                            break;
                    default: rval = 1; break;
                }
            }
        }

        fclose(tankFd);
        unlink("/tmp/digiflow.txt");

    } else rval = 1;

    int win_w, win_h;
    SDL_GetWindowSize(sdlApp->window, &win_w, &win_h);

    while (1) {

        int boxItem = 0;
        char msg_tnk[40];
        char msg_lft[40];
        char msg_use[40];
        char msg_gtv[40];
        char msg_flr[60];
        char msg_tds[40];
        char msg_tmp[40];
        char msg_cns[40];
        char msg_tod[40];
        time_t ct;

        int doBreak = 0;
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    break;
                }
            }
        }
 
        if (doBreak == 1) break;

        SDL_RenderClear(sdlApp->renderer);

        ct = time(NULL);    // Get a timestamp for this turn
        strftime(msg_tod, sizeof(msg_tod),TIMEDATFMT, localtime(&ct));

         if (rval == 1) {
            sprintf(msg_tnk, "----");
            sprintf(msg_lft, "----");
            sprintf(msg_flr, "----");
        } else {
            sprintf(msg_tnk, "%.0f", cnmea.tank);
            sprintf(msg_lft, "%.1f", cnmea.tank-cnmea.tvol);
            info_t = localtime( &cnmea.fdate);
            strftime(buffer_t, sizeof(buffer_t), "%Y-%m-%d", info_t);
            sprintf(msg_flr, "%s",  buffer_t);
            sprintf(msg_tmp, "TEMP: %.0f", cnmea.ttemp);
            sprintf(msg_tds, "TDS:  %d", cnmea.tds);
            float vleft = floor((((cnmea.tank-cnmea.tvol)/cnmea.tank)*100)+0.5);
            sprintf(msg_cns, "LEFT: %.0f%c", vleft, '%');
            sprintf(msg_gtv, "GTVL: %.0f", cnmea.gvol); 
            sprintf(msg_use, "USED: %.0f", cnmea.tvol);
        }

        if (sdlApp->conf->style == 0)
            SDL_SetRenderDrawColor(sdlApp->renderer, 0, 0, 0, 255);
        else
            SDL_SetRenderDrawColor(sdlApp->renderer, 105, 100, 110, 255);

        SDL_RenderClear(sdlApp->renderer);
        
        if (sdlApp->conf->style == 0)
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);
       
        SDL_RenderCopyEx(sdlApp->renderer, gaugeWtr, NULL, &gaugeR, 0, NULL, SDL_FLIP_NONE);


        draw_textc(sdlApp->renderer, fontHD, msg_tnk, 230, 142, 2, (SDL_Color){0,0,0,255});
        draw_textc(sdlApp->renderer, fontLA, msg_lft, 230, 216, 2, (SDL_Color){0,0,0,255});
        SDL_Color c = cnmea.fdate < ct+604800 ? (SDL_Color){255,0,0,255} : (SDL_Color){0,0,0,255};
        draw_textc(sdlApp->renderer, fontLO, msg_flr, 230, 292, 2, c);

        if (rval == 0) {
            draw_textc(sdlApp->renderer, fontCog, msg_cns, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            draw_textc(sdlApp->renderer, fontCog, msg_use, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            draw_textc(sdlApp->renderer, fontCog, msg_gtv, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            draw_textc(sdlApp->renderer, fontCog, msg_tmp, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
            draw_textc(sdlApp->renderer, fontCog, msg_tds, 500, boxItems[boxItem++], 0, (SDL_Color){255,255,255,255});
        }

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);

        addMenuItems(sdlApp, fontSrc);

        draw_textc(sdlApp->renderer, fontTod, msg_tod, win_w-220, 10, 0, (SDL_Color){255,255,255,255});

        if (sdlApp->conf->netStat == 1) {
           SDL_RenderCopyEx(sdlApp->renderer, netStatBar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        } else {
            SDL_RenderCopyEx(sdlApp->renderer, noNetStatbar, NULL, &netStatbarR, 0, NULL, SDL_FLIP_NONE);
        }

        if (sdlApp->conf->runAudio) {
            if (sdlApp->conf->muted == 0) {
                SDL_RenderCopyEx(sdlApp->renderer, muteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            } else {
                SDL_RenderCopyEx(sdlApp->renderer, unmuteBar, NULL, &mutebarR, 0, NULL, SDL_FLIP_NONE);
            }
        }

        if (boxItem) {
            textBoxR.h = boxItem*50 +30;
            SDL_RenderCopyEx(sdlApp->renderer, textBox, NULL, &textBoxR, 0, NULL, SDL_FLIP_NONE);
        }

        int br = BR_LOW_BR - (sdlApp->conf->br_percent * SLIDER_HEIGHT_BR);
        if (br < 40) br = 0;

        if (br) {
            SDL_SetRenderDrawBlendMode(sdlApp->renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(sdlApp->renderer, 20, 25, 65, br);
            SDL_RenderFillRect(sdlApp->renderer, NULL);
        }

        SDL_RenderPresent(sdlApp->renderer); 

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }

        SDL_Delay(1000);
    }

    SDL_DestroyTexture(gaugeWtr);
    SDL_DestroyTexture(menuBar);
    SDL_DestroyTexture(netStatBar);
    SDL_DestroyTexture(noNetStatbar);
    SDL_DestroyTexture(muteBar);
    SDL_DestroyTexture(unmuteBar);
    SDL_DestroyTexture(textBox);
    TTF_CloseFont(fontHD);
    TTF_CloseFont(fontLA);
    TTF_CloseFont(fontLO);
    TTF_CloseFont(fontMG);
    TTF_CloseFont(fontCog);
    TTF_CloseFont(fontSrc);
    TTF_CloseFont(fontTod);
 
    return e.type;
}
#endif /* DIGIFLOW */

static int threadCalibrator(void *ptr)
{

    calRunner *doRun = ptr;
    int magRaw[3];
    int fd;
    char buf[250];
    char dbuf[40];

    int magXmax = -32767;
    int magYmax = -32767;
    int magZmax = -32767;
    int magXmin = 32767;
    int magYmin = 32767;
    int magZmin = 32767;

    if (doRun->declination != 0.0f)
        sprintf(dbuf, ", declval = %.2f;\n", doRun->declination); 
    else
        sprintf(dbuf, ";\n");

    while (doRun->run)
    {
        i2creadMAG(magRaw, doRun->i2cFile);
		sprintf(doRun->progress, "magXmax %4i magYmax %4i magZmax %4i magXmin %4i magYmin %4i magZmin %4i declination %.2f", \
                                  magXmax,magYmax,magZmax,magXmin,magYmin,magZmin,doRun->declination);

		if (magRaw[0] > magXmax) magXmax = magRaw[0];
		if (magRaw[1] > magYmax) magYmax = magRaw[1];
		if (magRaw[2] > magZmax) magZmax = magRaw[2];

		if (magRaw[0] < magXmin) magXmin = magRaw[0];
		if (magRaw[1] < magYmin) magYmin = magRaw[1];
		if (magRaw[2] < magZmin) magZmin = magRaw[2];

		//Sleep for 0.25ms
		usleep(25000);
    }   

    // To be picked up by i2cCollector thread
    sprintf(buf, "UPDATE calib SET magXmax = %i, magYmax = %i, magZmax = %i, magXmin = %i, magYmin = %i, magZmin = %i", \
                  magXmax,magYmax,magZmax,magXmin,magYmin,magZmin);

    strcat(buf, dbuf);
 
    if ((fd = open(SQLCONFIG, O_WRONLY | O_CREAT | O_TRUNC, (mode_t)0644)) >0) {
        write(fd, buf, strlen(buf));
        close(fd);
    }

    return 0;
}

// Do calibration
static int doCalibration(sdl2_app *sdlApp, configuration *configParams)
{
    SDL_Event e;
    TTF_Font* fontCAL =  TTF_OpenFont(sdlApp->fontPath, 28);
    TTF_Font* fontPRG =  TTF_OpenFont(sdlApp->fontPath, 11);
    TTF_Font* fontSrc = TTF_OpenFont(sdlApp->fontPath, 14);

    SDL_Texture* menuBar = IMG_LoadTexture(sdlApp->renderer, IMAGE_PATH "menuBar.png");

    CURL *curl = NULL;

    calRunner doRun;

    if (!configParams->i2cFile)
        return COGPAGE;

    doRun.run = 1;
    doRun.i2cFile = configParams->i2cFile;

    SDL_Rect menuBarR       = {400,400,393,50};

    int progress = 10;
    int seconds = 0;
    const int cperiod = 60;
    char msg_cal[100];

    doRun.latitude = doRun.longitude = doRun.declination = 0;

    // If the GPS is running OK, prepare for NOAA declination fetch
    if (!(time(NULL) - cnmea.gll_ts > S_TIMEOUT)) {
        doRun.latitude = nmea2dd(cnmea.gll, cnmea.glns, 'L');
        doRun.longitude = nmea2dd(cnmea.glo, cnmea.glne, 'O');
    }

    // If we are on-line, try to update the declination from NOAA
    if (doRun.latitude + doRun.longitude)
        curl = curl_easy_init();

    if (curl)
    {
        char buf[250];
        FILE *fd = NULL;        
        CURLcode res = 1;
        float declination = 0.0f;
        char *dcfile = "/tmp/declination.csv";
        char month[10];
        char year[10];
        time_t timer;
        struct tm* tm_info;

        time(&timer);
        tm_info = localtime(&timer);
        strftime(month, 3, "%m", tm_info);
        strftime(year, 5, "%Y", tm_info);

        char *url = "https://www.ngdc.noaa.gov/geomag-web/calculators/calculateDeclination?";
        sprintf(buf,"%slat1=%f&lon1=%f&resultFormat=csv&startMonth=%s&startYear=%s", url, doRun.latitude, doRun.longitude, month, year); 
        if ((fd = fopen(dcfile,"w+")) != NULL) {
            curl_easy_setopt(curl, CURLOPT_URL, buf);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 6L);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, NULL);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, fd);
            res = curl_easy_perform(curl);
            curl_easy_cleanup(curl);
            fclose(fd);
        }

        if (!res) {
            char cmd[80];
            memset(buf, 0, sizeof(buf));
            sprintf(cmd, "tail -1 %s | cut -d, -f5", dcfile);
            if (fread(buf, 1, 40, (fd=popen(cmd, "r"))) > 0) {
                declination = ((float)M_PI/180)*strtof(buf, NULL);
                if (declination != 0.0f)
                        doRun.declination = declination;
            }
            pclose(fd);
        }
        unlink(dcfile);
    }  

    sprintf(doRun.progress, "Progress..");

    SDL_Thread *threadCalib = NULL;

    sprintf(msg_cal, "Calibration about to begin in %d seconds", progress);
    SDL_Log("%s", msg_cal);

    while (1) {

        int doBreak = 0;
        
        while (SDL_PollEvent(&e)) {

            if (e.type == SDL_QUIT) {
                doBreak = 1;
                break;
            }

            if (checkConsole(e, sdlApp))
                break;

            if (e.type == SDL_FINGERDOWN || e.type == SDL_MOUSEBUTTONDOWN)
            {
                if ((e.type=pageSelect(sdlApp, &e))) {
                    doBreak = 1;
                    break;
                }
            }
        }
        if (doBreak == 1) break;

        SDL_RenderClear(sdlApp->renderer);

        if (sdlApp->conf->style == 0)
            SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);

        if (seconds ++ > 10) {
            sprintf(msg_cal, "Calibration about to begin in %d seconds", progress--);
            seconds = 0;
            if (progress < 0) break;
        }  

        draw_textc(sdlApp->renderer, fontCAL, msg_cal, 10, 250, 1, (SDL_Color){0,0,0,255});

        SDL_RenderCopyEx(sdlApp->renderer, menuBar, NULL, &menuBarR, 0, NULL, SDL_FLIP_NONE);
        addMenuItems(sdlApp, fontSrc);

        SDL_RenderPresent(sdlApp->renderer);

        Uint64 now = SDL_GetTicks64();
        if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
            sd_notify(0, "WATCHDOG=1");
            sdlApp->conf->last_watchdog_tick = now;
        }
        
        SDL_Delay(100);
    }

    if (progress < 0) {

        progress = cperiod;   // Will unconditionally last for 'cperiod' seconds

        while (1) {

            e.type = COGPAGE;

            if (threadCalib == NULL) {

                threadCalib = SDL_CreateThread(threadCalibrator, "commpassCalibrator", &doRun);

                if (NULL == threadCalib) {
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread commpassCalibrator failed: %s", SDL_GetError());
                    break;
                } else SDL_DetachThread(threadCalib);
            }

            if (sdlApp->conf->style == 0)
                SDL_RenderCopy(sdlApp->renderer, Background_Tx, NULL, NULL);

            if (seconds++ > 10) {
                sprintf(msg_cal, "Calibration in progress for %d more seconds", progress--);
                seconds = 0;
                if (progress < 0) {
                    break;
                }
            }

            SDL_RenderClear(sdlApp->renderer);

            draw_textc(sdlApp->renderer, fontCAL, msg_cal, 10, 250, 1, (SDL_Color){0,0,0,255});
            draw_textc(sdlApp->renderer, fontPRG, doRun.progress, 10, 320, 1, (SDL_Color){0,0,0,255});

            SDL_RenderPresent(sdlApp->renderer); 

            Uint64 now = SDL_GetTicks64();
            if (now - sdlApp->conf->last_watchdog_tick >= WATCHDOG_INTERVAL_MS) {
                sd_notify(0, "WATCHDOG=1");
                sdlApp->conf->last_watchdog_tick = now;
            }
            
            SDL_Delay(100); 
        } 
    }

    doRun.run = 0;  // Quit the thread

    SDL_Delay(1000); 
    SDL_Log("Calibration completed");

    SDL_DestroyTexture(menuBar);
    TTF_CloseFont(fontCAL);
    TTF_CloseFont(fontPRG);
    TTF_CloseFont(fontSrc);

    return e.type;
}

static void closeSDL2(sdl2_app *sdlApp)
{
#if 0   // Excessive exit routine – let Linux handle the cleanup.

    SDL_PauseAudioDevice(sdlApp->conf->deviceId, 1);
    SDL_CloseAudioDevice(sdlApp->conf->deviceId);
    SDL_DestroyCond(sdlApp->conf->apropps.commands.cond);
    SDL_DestroyMutex(sdlApp->conf->apropps.commands.mutex);
    SDL_DestroyMutex(sdlApp->conf->apropps.audio.mutex);
    SDL_DestroyMutex(sdlApp->conf->apropps.commands.rtsp_mutex);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);

    snd_mixer_detach(sdlApp->conf->mixer, sdlApp->conf->snd_card);
    snd_mixer_free(sdlApp->conf->mixer);
    snd_mixer_close(sdlApp->conf->mixer);
    snd_mixer_close(sdlApp->conf->aeq.handle);
    snd_config_update_free_global();

    TTF_Quit();
    SDL_DestroyRenderer(sdlApp->renderer);
    SDL_DestroyWindow(sdlApp->window);
    SDL_VideoQuit();
    IMG_Quit();
    SDL_Quit();
#endif
}

static int openSDL2(configuration *configParams, sdl2_app *sdlApp, int doInit)
{
    SDL_Surface* Loading_Surf;
    SDL_Thread *threadNmea = NULL;
    SDL_Thread *threadI2C = NULL;
    SDL_Thread *threadSER = NULL;
    SDL_Thread *threadWrn = NULL;
    configParams->conn = NULL; 
    Uint32 flags;

    if (doInit) {
        if (SDL_Init(SDL_INIT_VIDEO) < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,  "Couldn't initialize SDL. Video driver %s!", SDL_GetError());
            return SDL_QUIT;
        }

		SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
        SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "0");

        if ((sdlApp->conf->nm_mutex = SDL_CreateMutex()) == NULL) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateMutex nm_mutex failed: %s", SDL_GetError());
            return SDL_QUIT;
        }

        if (sqlite3_open_v2(SQLDBPATH, &configParams->conn, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, 0)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to open configuration databas : %s", (char*)sqlite3_errmsg(configParams->conn));
            (void)sqlite3_close(configParams->conn);
            configParams->conn = NULL;
            return SDL_QUIT;
        }
        int flags = IMG_INIT_PNG | IMG_INIT_JPG;
        IMG_Init(flags);
    }

    if (configParams->runNet) {
        if (strncmp(configParams->server, "none", 4)) {
            threadNmea = SDL_CreateThread(nmeaNetCollector, "nmeaNetCollector", configParams);

            if (NULL == threadNmea) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread nmeaNetCollector failed: %s", SDL_GetError());
            } else SDL_DetachThread(threadNmea);
        } else
            configParams->runNet = 0;
    }

    if (configParams->runi2c && doInit) {
        threadI2C = SDL_CreateThread(i2cCollector, "i2cCollector", configParams);

        if (0 == threadI2C) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread threadI2C failed: %s", SDL_GetError());
        } else SDL_DetachThread(threadI2C);
    }

    if (configParams->runSer) {
        if (strncmp(configParams->tty, "none", 4)) {
            threadSER = SDL_CreateThread(threadSerial, "threadSER", configParams);

            if (NULL == threadSER) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread threadSER failed: %s", SDL_GetError());
            } else SDL_DetachThread(threadSER);
        } else {
            configParams->runSer = 0;
            SDL_Log("Serial device \"none\" ignored (See -g option)");
        }
    }

    if (configParams->runAudio) {
        if (!configParams->snd_useMixer) {
            configParams->runAudio = 0;
        } else {
            threadWrn = SDL_CreateThread(threadWarn, "threadWarn", configParams);

            if (NULL == threadWrn) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread threadWarn failed: %s", SDL_GetError());
                configParams->runAudio = 0;
            } else SDL_DetachThread(threadWrn);
        }
    }

    if (doInit) {
            
        if (configParams->useWm == 1)
            flags = SDL_WINDOW_BORDERLESS | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_ALWAYS_ON_TOP;
        else if (configParams->cursor == 1)
            flags = SDL_WINDOW_SHOWN;
        else
            flags = SDL_WINDOW_SHOWN | SDL_WINDOW_BORDERLESS;

        flags = flags | SDL_WINDOW_OPENGL | SDL_WINDOW_ALLOW_HIGHDPI;

        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK,SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION,2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION,0);
        SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER,1);
        SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE,24);
        SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS,1);
        SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES,4);

        if ((sdlApp->window = SDL_CreateWindow("sdlSpeedometer",
                0, 0, // Pos x/y
                configParams->window_w, configParams->window_h,
                flags)) == NULL) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateWindow failed: %s", SDL_GetError());
                configParams->runSer = configParams->runi2c = configParams->runNet = configParams->runAudio = 0;
                return SDL_QUIT;
        }

        SDL_ShowCursor(configParams->cursor == 1? SDL_ENABLE : SDL_DISABLE);

        if (configParams->useWm == 1) {
            SDL_SetWindowBordered( sdlApp->window, SDL_FALSE );
        }

       sdlApp->renderer = SDL_CreateRenderer(sdlApp->window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);

        SDL_RenderSetScale(sdlApp->renderer, configParams->scale, configParams->scale);

        TTF_Init();
    }

    if (doInit) {
        if ((Loading_Surf = SDL_LoadBMP(DEFAULT_BACKGROUND)) != NULL) {
            Background_Tx = SDL_CreateTextureFromSurface(sdlApp->renderer, Loading_Surf);
            SDL_FreeSurface(Loading_Surf);
        } else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_LoadBMP(DEFAULT_BACKGROUND) failed: %s", SDL_GetError());
            return SDL_QUIT;
        }
    }

    SDL_SetWindowAlwaysOnTop(sdlApp->window, SDL_TRUE);

    return 0;
}

// Check if subtask is within PATH.
static int checkSubtask(sdl2_app *sdlApp, configuration *configParams)
{
    char subtask[PATH_MAX];
    char buff[PATH_MAX];
    int rval;
    FILE *fd;
    sqlite3_stmt *res;
    const char *tail;

    if (sdlApp->subAppsCmd[0][0] == NULL) {
        if (configParams->conn == NULL) {
           return 0;
        }

        int c = 1;
        if ((rval=sqlite3_prepare_v2(configParams->conn, "select task,args,icon from subtasks", -1, &res, &tail)) == SQLITE_OK)
        {
            while (sqlite3_step(res) != SQLITE_DONE) {  
                strncpy((sdlApp->subAppsCmd[c][0]=(char*)malloc(PATH_MAX)), (char*)sqlite3_column_text(res, 0), PATH_MAX);
                strncpy((sdlApp->subAppsCmd[c][1]=(char*)malloc(PATH_MAX)), (char*)sqlite3_column_text(res, 1), PATH_MAX);
                strncpy((sdlApp->subAppsIco[c][0]=(char*)malloc(PATH_MAX)), (char*)sqlite3_column_text(res, 2), PATH_MAX);

                sprintf(subtask, "which %s", sdlApp->subAppsCmd[c][0]);
 
                *buff = '\0';

                if ((fd = popen(subtask, "r")) != NULL) {
                    fgets(buff, sizeof(buff) , fd);
                    pclose(fd);
                }
                if (strlen(buff) < 2) {
                    free(sdlApp->subAppsCmd[c][0]);
                    free(sdlApp->subAppsCmd[c][1]);
                    free(sdlApp->subAppsIco[c][0]);
                    sdlApp->subAppsCmd[c][0] = NULL;
                }

                if (c++ >= VIDPAGE) {
                    break;
                }
            }

            if (c >1) {
                sdlApp->subAppsCmd[0][0] = "1"; // Checked
            }

            sqlite3_finalize(res);
        }
    }

    if (sdlApp->subAppsCmd[sdlApp->curPage][0] == NULL)
        return 0;

    return 1;
}

// Enable the audio equalizer
static int eq_init(configuration *conf)
{
    conf->aeq.handle = NULL;
    conf->aeq.band_count = 0;

    if (snd_mixer_open(&conf->aeq.handle, 0) < 0) return -1;

    // Opens the "equal" control interface alongside existing audio
    if (snd_mixer_attach(conf->aeq.handle, "equal") < 0) {
        snd_mixer_close(conf->aeq.handle);
        conf->aeq.handle = NULL;
        return -1;
    }

    if (snd_mixer_selem_register(conf->aeq.handle, NULL, NULL) < 0 ||
        snd_mixer_load(conf->aeq.handle) < 0) {
        snd_mixer_close(conf->aeq.handle);
        conf->aeq.handle = NULL;
        return -1;
    }

    snd_mixer_elem_t *elem = snd_mixer_first_elem(conf->aeq.handle);
    while (elem != NULL && conf->aeq.band_count < 10) {
        if (snd_mixer_selem_has_playback_volume(elem)) {
            snd_mixer_selem_set_playback_volume_range(elem, 0, 100);
            conf->aeq.bands[conf->aeq.band_count++] = elem;
        }
        elem = snd_mixer_elem_next(elem);
    }

    return (conf->aeq.band_count > 0) ? 0 : -1;
}

void eq_set_band(AlsaEqual *eq, int band_index, long value)
{
    if (!eq->handle || band_index < 0 || band_index >= eq->band_count) return;

    if (value < 0) value = 0;
    if (value > 100) value = 100;

    snd_mixer_selem_set_playback_volume_all(eq->bands[band_index], value);
}

static void init_av(configuration *configParams)
{
    const char *adev = configParams->snd_card;  // e.g., "hw:2,0" for SDL2
    char card[sizeof(configParams->snd_card)];
    int rval = 0;

    av_log_set_level(AV_LOG_ERROR);

    if (adev) {
        // copy up to comma or end of string
        const char *comma = strchr(adev, ',');
        if (comma) {
            size_t len = comma - adev;
            if (len >= sizeof(card)) len = sizeof(card)-1;
            strncpy(card, adev, len);
            card[len] = '\0';
        } else {
            strncpy(card, adev, sizeof(card)-1);
            card[sizeof(card)-1] = '\0';
        }
    } else {
        strcpy(card, "default");
    }

    configParams->snd_showMixer = 1;

    if ((rval = snd_mixer_open(&configParams->mixer, 0)) <0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to open audio mixer for %s: %s", adev, snd_strerror(rval));
    } else {

        if ((rval = snd_mixer_attach(configParams->mixer, card)) <0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to attach audio mixer for %s: %s", adev, snd_strerror(rval));
            configParams->snd_showMixer = 0;
        }

        if ((rval = snd_mixer_selem_register(configParams->mixer, NULL, NULL)) <0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to register audio mixer for %s:  %s", adev, snd_strerror(rval));
            configParams->snd_showMixer = 0;
        }

        if ((rval = snd_mixer_load(configParams->mixer)) <0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to load audio mixer for %s: %s",  adev, snd_strerror(rval));
            configParams->snd_showMixer = 0;
        }
    }

    snd_mixer_selem_id_t *sid;
    snd_mixer_selem_id_alloca(&sid);
    snd_mixer_selem_id_set_index(sid, 0);
    snd_mixer_selem_id_set_name(sid, "PCM");

    configParams->elem = NULL;

    configParams->elem = snd_mixer_find_selem(configParams->mixer, sid);

    // FALLBACK: If PCM was not found
    if (configParams->elem == NULL) {
        snd_mixer_selem_id_set_name(sid, "Playback");
        configParams->elem = snd_mixer_find_selem(configParams->mixer, sid);
    }
    if (configParams->elem == NULL) {
        snd_mixer_selem_id_set_name(sid, "Speaker");
        configParams->elem = snd_mixer_find_selem(configParams->mixer, sid);
    }

    if (configParams->elem == NULL) {
        configParams->snd_useMixer = 0;
        configParams->snd_showMixer = 0;
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to initialize ALSA sound: Cannot find mixer element for %s:", adev);
        if (configParams->mixer) {
            snd_mixer_close(configParams->mixer);
            configParams->mixer = NULL;
        }
    } else {
            setenv("SDL_AUDIODRIVER", "alsa", 1);
            SDL_Init(SDL_INIT_AUDIO);
            configParams->snd_useMixer = 1;
            snd_mixer_selem_get_playback_volume_range(configParams->elem, &configParams->snd_minv, &configParams->snd_maxv);

            const char *target_card_num = 0;
            const char *colon = strchr(card, ':');
            if (colon && *(colon + 1)) {
                target_card_num = colon + 1;
            }

            int cardn = -1;
            char sdl_compat_name[256] = {'\0'};

            while (snd_card_next(&cardn) == 0 && cardn >= 0) {
                if (cardn == atoi(target_card_num)) {
                    char *card_short;
                    snd_card_get_name(cardn, &card_short);

                    // Find PCM name
                    char hw_name[60];
                    sprintf(hw_name, "hw:%d", cardn);

                    snd_ctl_t *handle;
                    if (snd_ctl_open(&handle, hw_name, 0) >= 0) {
                        snd_pcm_info_t *pcminfo;
                        snd_pcm_info_alloca(&pcminfo);

                        // Check unit (0) to get the name
                        snd_pcm_info_set_device(pcminfo, 0);
                        snd_pcm_info_set_subdevice(pcminfo, 0);
                        snd_pcm_info_set_stream(pcminfo, SND_PCM_STREAM_PLAYBACK);

                        if (snd_ctl_pcm_info(handle, pcminfo) >= 0) {
                            const char *device_name = snd_pcm_info_get_name(pcminfo);
                            // Create the the format "ShortName, UnitName"
                            // Example: "USB Audio, USB Audio"
                            snprintf(sdl_compat_name, sizeof(sdl_compat_name), "%s, %s", card_short, device_name);
                        }
                        snd_ctl_close(handle);
                    }

                    if (strlen(sdl_compat_name)) {
                        strncpy(configParams->snd_card_name, sdl_compat_name, sizeof(((configuration *)0)->snd_card_name));
                        SDL_Log("Using ALSA device %s named \"%s\"", card, configParams->snd_card_name);
                    } else {
                        configParams->snd_showMixer = 0;
                        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Unable to find audio mixer device name for %s", card);
                    }

                    if (configParams->snd_showMixer)
                    {
                        configParams->apropps.audio.mutex           = SDL_CreateMutex();
                        configParams->apropps.commands.mutex        = SDL_CreateMutex();
                        configParams->apropps.commands.cond         = SDL_CreateCond();
                        configParams->apropps.commands.rtsp_mutex   = SDL_CreateMutex();

                        if (!configParams->apropps.audio.mutex || !configParams->apropps.commands.mutex
                            || !configParams->apropps.commands.cond || !configParams->apropps.commands.rtsp_mutex)
                        {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "initAv: Mutex/condition error: %s", SDL_GetError());
                        }

                        static audUserd udata;

                        if (!strcmp(card, "hw:0") || !strcmp(card, "hw:1"))  {
                            udata.use_sw_vol = 1;
                            SDL_Log("Using soft volume control for audio device %s", card);
                        }
                        configParams->udata = &udata;
                        SDL_zero(configParams->wanted);

                        configParams->wanted.freq =       AUDIO_RATE;
                        configParams->wanted.format =     AUDIO_S16SYS;
                        configParams->wanted.channels =   AUDIO_CHANNELS;
                        configParams->wanted.samples =    AUDIO_BUFFER;
                        configParams->wanted.callback =   audio_callback;
                        configParams->wanted.userdata =   &udata;

                        if (configParams->snd_useMixer)
                        {
                            char eq_dev[32];
                            snprintf(eq_dev, sizeof(eq_dev), "equal:%d", cardn);
                            setenv("AUDIODEV", eq_dev, 1);
                      
                            if ((configParams->deviceId = SDL_OpenAudioDevice(NULL, 0,
                                &configParams->wanted,  &configParams->obtained, SDL_AUDIO_ALLOW_ANY_CHANGE)) == 0) {
                                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                                        "Failed to SDL_OpenAudioDevice %s: %s", configParams->snd_card_name, SDL_GetError());
                                    configParams->snd_useMixer = 0;
                            }
                        }

                        if (configParams->snd_useMixer)
                        {
                            configParams->apropps.audio_device = configParams->deviceId;

                            // Init shared data structures
                            player_init(&configParams->apropps);

                            if (eq_init(configParams) < 0) {
                                 SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Could not start the ALSA equalizer; continuing without EQ");
                                    configParams->aeq.is_present = 0;
                            } else {
                                SDL_Log("ALSA Equalizer ready with %d bands!", configParams->aeq.band_count);
                                configParams->aeq.is_present = 1;

                                for (int i=0; i < configParams->aeq.band_count; i++) {
                                    eq_set_band(&configParams->aeq, i, 50);
                                    configParams->aeq.levels[i] = 50;
                                }
                            }

                            if (udata.use_sw_vol)
                            {
                                long min = 0, max = 0, raw = 0;
                                int percent;

                                snd_mixer_handle_events(configParams->mixer);

                                if (snd_mixer_selem_has_playback_volume(configParams->elem) &&
                                    snd_mixer_selem_has_playback_channel(configParams->elem, SND_MIXER_SCHN_FRONT_LEFT)) {
                                    snd_mixer_selem_get_playback_volume_range(configParams->elem, &min, &max);
                                    if (snd_mixer_selem_get_playback_volume(configParams->elem, SND_MIXER_SCHN_FRONT_LEFT, &raw) == 0 && max > min) {
                                        percent = (int)(((double)(raw - min) / (double)(max - min)) * 100.0 + 0.5);
                                        udata.volume = (float)percent / 100;
                                    }
                                }
                            }
                        }
                    }

                    free(card_short);
                    break;
                }
            }
        }

    /** Video **/
    int fd=0;
    int ndev;
    struct v4l2_capability caps;
    struct v4l2_input input;
    char dev_name[100] = {'\0'};

    for (ndev=0; ndev <64; ndev++) {
        sprintf(configParams->vid_device, "/dev/video%d", ndev);
        if ((fd = open(configParams->vid_device, O_RDWR)) <0) {
            continue;
        }

        memset(&input, 0, sizeof(input));
        input.index = 0;

        if (ioctl(fd, VIDIOC_ENUMINPUT, &input) == 0) {
            sprintf(dev_name, "Found Video Capture - %s: ", (char*)input.name);
            if (ioctl(fd, VIDIOC_QUERYCAP, &caps) == 0) {
                if ((caps.device_caps & (V4L2_CAP_VIDEO_OUTPUT | V4L2_CAP_VIDEO_OUTPUT_MPLANE))) {
                    close(fd);
                    continue;
                }
                strcat(dev_name, (char*)caps.card);
            }
            close(fd); 
            break;
        }
        close(fd);
    }
    if (ndev >= 63) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "No video capture card found");
        *configParams->vid_device = 0;
    } else {
        SDL_Log("%s\n", dev_name);
    }
}

// Give up many resources in favor of a subtask execution.
static int doSubtask(sdl2_app *sdlApp, configuration *configParams)
{
    int runners[3] = {0,0,0};
    int t_wmax = 3;
    int status, i=0;
    char *args[20];
    char cmd[1024];

    if (!checkSubtask(sdlApp, configParams))
        return COGPAGE;

    sprintf(cmd, "/bin/bash %s %s %s", SPAWNCMD, sdlApp->subAppsCmd[sdlApp->curPage][0], sdlApp->subAppsCmd[sdlApp->curPage][1]);

    SDL_Log("Launch subcommand: %s", cmd);

    // Break up cmd to an argv array
    args[i] = strtok(cmd, " ");
    while(args[i] != NULL)
        args[++i] = strtok(NULL, " ");

    // Take down threads
    if (!configParams->runTcp)
    {
        runners[0] = configParams->runSer;
        runners[1] = configParams->runNet;
        runners[2] = configParams->runAudio;
        configParams->runSer = configParams->runNet = configParams->runAudio = 0;


        while(configParams->numThreads && t_wmax--) {
            SDL_Delay(350*configParams->numThreads);
            if ((configParams->numThreads - configParams->runi2c) !=0) {
                SDL_Log("Taking down threads #%d remains", configParams->numThreads - configParams->runi2c);
            }
        }

        if (configParams->numThreads - configParams->runi2c) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to take down all threads: %d linger.", configParams->numThreads - configParams->runi2c);
        }
    }

    SDL_HideWindow(sdlApp->window);

    // Release the audio system so that subtasks not find them busy
    if (configParams->snd_useMixer)
    {
        // Stop and close SDL audio
        if (configParams->deviceId) {
            SDL_PauseAudioDevice(configParams->deviceId, 1);
            SDL_CloseAudioDevice(configParams->deviceId);
            configParams->deviceId = 0;
        }

        // Close mixer and its internally attached HCTL
        if (configParams->mixer) {
            snd_mixer_close(configParams->mixer);
            configParams->mixer = NULL;
        }

        // Close the equalizer
        if (configParams->aeq.handle != NULL) {
            snd_mixer_close(configParams->aeq.handle);
            configParams->aeq.handle = NULL;
        }
    }

    sd_notify(0, "WATCHDOG_USEC=0");

    configParams->subTaskPID = fork ();

    if (configParams->subTaskPID == 0) {
        // Child
        setpgid(0, 0);
        unsetenv("NOTIFY_SOCKET");
        unsetenv("AUDIODEV");
        prctl(PR_SET_PDEATHSIG, SIGINT);
        execv ("/bin/bash", args);
        _exit(1);
    }

    // You've picked my bones clean, speak now ...
    waitpid(configParams->subTaskPID, &status, 0);
    // ... before I reclaim the meat. (Solonius)

    snprintf(cmd, sizeof(cmd), "WATCHDOG_USEC=%d\nWATCHDOG=1", WATCHDOG_INTERVAL_MS);
    sd_notify(0, cmd);

    if (!configParams->runTcp)
    {
        // Restore runner's original run status
        configParams->runSer = runners[0];
        configParams->runNet = runners[1];
        configParams->runAudio = runners[2];

        status = openSDL2(configParams, sdlApp, 0);
    }

    // Restore the audio system
    if (configParams->snd_useMixer)
    {
        init_av(configParams);
    }

    SDL_ShowWindow(sdlApp->window);    // Forcing the window forward
    SDL_RaiseWindow(sdlApp->window);   // Puts focus

    return sdlApp->curPage;;
}

int main(int argc, char *argv[])
{
    int c, t_wmax = 20;
    static configuration configParams;
    static calibration   calibParams;
    sdl2_app sdlApp;
    char buf[FILENAME_MAX];
    struct stat stats;
    struct timespec ts;
    extern mCompass Comppass;

    memset(&cnmea, 0, sizeof(cnmea));
    memset(&sdlApp, 0, sizeof(sdlApp));
    memset(&configParams, 0, sizeof(configParams));
    memset(&calibParams, 0, sizeof(calibParams));
    sdlApp.conf = &configParams;
    cnmea.conf =  &configParams;
    cnmea.calib = &configParams.calib;
    cnmea.mcomp = &Comppass;

    configParams.sdlApp = &sdlApp;

    cnmea.wsAccRdy = cnmea.wsAccIndx = cnmea.wsAccDur = 0;
    memset(cnmea.wsAcc, 0, sizeof(cnmea.wsAcc));

    clock_gettime(CLOCK_MONOTONIC, &ts);
	cnmea.logStart = ts.tv_sec + (ts.tv_nsec / 1000000000.0f);

    sdlApp.fontPath = DEFAULT_FONT;

    SDL_LogSetOutputFunction((void*)logCallBack, argv[0]);   

    strcpy(configParams.ssize, DEFAULT_SCREEN_SIZE);
    configParams.scale = DEFAULT_SCREEN_SCALE;

    configParams.style  = 1;
    configParams.br_percent = 1;

    configParams.runSer = configParams.runi2c = configParams.runNet = 1;
        
    sdlApp.nextPage = COGPAGE; // Start-page

    if (configureDb(&configParams) != SQLITE_OK) {  // Fetch configuration
        exit(EXIT_FAILURE);
    }

    while ((c = getopt (argc, argv, "cC:hlrv:ginwVAPs:t:z:")) != -1)
    {
        switch (c)
            {
            case 'l':
                useSyslog = 1;
                break;
            case 'c':   exit(EXIT_SUCCESS);         // Check/Create databasse only and exit
                break;
            case 'C':   configParams.runTyd = atoi(optarg);    // Remote configuration shell
                break;
            case 'g':   configParams.runSer = 0;    // Diable Serial data collection
                break;
            case 'i':   configParams.runi2c = 0;    // Disable i2c data collection
                break;
            case 'n':   configParams.runNet = 0;    // Disable NMEA net data collection
                break;
            case 'w':   configParams.useWm  = 1;    // Use private WM
                break;
            case 'V':   configParams.runVnc = 1;    // Enable (wayvnc) VNC server
                break;
            case 'v':   configParams.doFokusCheck = atoi(optarg);   // Run under VNC port #
                break;
            case 'A':   configParams.runAudio = 1;      // Anable Audio
                break;
            case 'P':   configParams.cursor = 1;    // Show pointer cursor
                break;
            case 's':   strncpy(configParams.ssize, optarg, sizeof(configParams.ssize));    // Screen size w/h
                break;
            case 't':   configParams.runTcp = atoi(optarg);   // Enable TCP nmea Server @ portn
                break;
            case 'z':   configParams.scale = strtof(optarg, NULL);    // Scale the screen
                break;
            case 'r':
                fprintf(stderr, "revision: %s\n", SWREV);
                exit(EXIT_SUCCESS);
                break;
            case 'h':
            default:
                fprintf(stderr, "Usage: %s -l -c -C -g -i -n -A -P -V -v -w -z -s -t -r (revision)\n", basename(argv[0]));
                fprintf(stderr, "       Where: -l use syslog : -c Create database only: -P show cursor : -g Disable Serial : -i Disable i2c : -A Enable Audio\n");
                fprintf(stderr, "              -n Disabe NMEA Net : -w use WM : -V Enable VNC Server : -v Run under VNC port : -C (port>1024) Remote config\n");
                fprintf(stderr, "              -z Scale factor : -s Window size w/h : -t Enable TCP Server\n");
                exit(EXIT_FAILURE);
                break;
            }
    }

    {
        // Resolve -s option
        const char s[2] = "x";
        char *token;
        int first = 0;
        /* get the first token */
        token = strtok(configParams.ssize, s);

        /* walk through other tokens */
        while( token != NULL ) {
            if (first++ == 0)
                configParams.window_w = atoi(token);
            else
                configParams.window_h = atoi(token);

          token = strtok(NULL, s);
        }
    }

    if (useSyslog) {
        setlogmask (LOG_UPTO (LOG_NOTICE));
        openlog (basename(argv[0]), LOG_CONS | LOG_PID | LOG_NDELAY, LOG_LOCAL1);
        syslog (LOG_NOTICE, "Program started by User %d", getuid ());
    }

    // Run this early so that it not inherit to many properties (audio)
    if (configParams.runVnc == 1 && !stat("/usr/bin/wayvnc", &stats))
    {

        // Manager for the wayvnc process
		SDL_Log("Attempt to start wayvnc");

        pid_t spedoMeterPid = getpid();
        configParams.wayvncPid = fork();

        if (configParams.wayvncPid == 0)
        {
            int fdnull;
            // close stdin, stderr, stdout
            if ((fdnull = open("/dev/null", O_RDWR)) > 0)
            {
                dup2 (fdnull, STDIN_FILENO);
                dup2 (fdnull, STDERR_FILENO);
                close(fdnull);
            }

            setpgid(0, 0);

			pid_t vnc_pid = -1;

            int reTry = 3;

            while(configParams.runVnc && reTry--)
            {

				if (kill(spedoMeterPid, 0) != 0) {
					kill(vnc_pid, SIGTERM);
                    _exit(0);
                }

                vnc_pid = fork();

                if (vnc_pid == 0) {
                    // Child to run wayvnc
                    setpgid(0, 0);
                    prctl(PR_SET_PDEATHSIG, SIGTERM);
                    char str[20] = {'\0'};
                    sprintf(str, "%d", configParams.vncPort);
                    char *args[] = { "/usr/bin/wayvnc", "0.0.0.0", str, NULL };
                    execvp(args[0], args);
                    SDL_Log("Failed to exec wayvnc (not fatal): %s", strerror(errno));
                    _exit(0);
                } else if (vnc_pid > 0) {
                    // Manager waits until wayvnc dies
                    int status;
                    waitpid(vnc_pid, &status, 0); // Clean the zombie
                    if (kill(spedoMeterPid, 0) != 0) {
                        _exit(0);
                    }
                    if (configParams.runVnc == 0) break;
                    SDL_Log("wayvnc exited, restarting in 3 seconds...");
                    sleep(3);
                } else {
                    SDL_Log("Failed to fork wayvnc (non fatal): %s", strerror(errno));
                    _exit(0);
                }
            }

            if (reTry <0 ) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to restart wayvnc after repeated attempts. Giving up this");
                 _exit(0);
            }
        }
    } else if (configParams.runVnc == 1) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to run /usr/bin/wayvnc (non fatal): %s", strerror(errno));
        configParams.runVnc = 0;
    }

    sprintf(buf, "%d", configParams.window_h); SDL_setenv("WINDOW_W", buf, 0);
    sprintf(buf, "%d", configParams.window_w); SDL_setenv("WINDOW_H", buf, 0);

    if (SDL_getenv("WAYLAND_DISPLAY") != NULL) {
        SDL_setenv("SDL_VIDEODRIVER", "wayland", 0);
        SDL_Log("Using Wayland Videodriver");
        configParams.useWm = 0;
    } else if (SDL_getenv("DISPLAY") != NULL) {

        SDL_setenv("SDL_VIDEODRIVER", "x11", 0);
        SDL_Log("Using X11/xwayland Videodriver");

        pid_t pid0, pid1=0, pid2;
        int status;

        if (configParams.useWm  == 1 && system("xprop -root|grep -q _NET_CLIENT_LIST >/dev/null 2>&1") != 0) {
            // Deprecated Xorg section

            sprintf(buf, "xrandr -s %dx%d &>/dev/null", configParams.window_w, configParams.window_h);
            system(buf);

            pid0 = fork();

            if (pid0 == 0) {
                // Disabe decorations from wm.
                SDL_Log("Attempt to start devilspie2");
                char *args[] = { "/usr/bin/devilspie2", "-f", "/usr/local/etc/devilspie2",  NULL }; 
                execvp(args[0], args);
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to execute  %s: %s (non fatal)\n", args[0], strerror(errno));
                _exit(0);
            }           

            if (waitpid(pid0,&status,WNOHANG) == 0) {

                pid1 = fork();

                if (pid1 == 0) {

                    pid_t pidWmMgr;

                    for (int i = 1; i < 8; i++) {

                        SDL_Log("Attempt to start a window manager");

                        pidWmMgr = fork();

                        if (pidWmMgr == 0) {

                            int fdnull;

                            // close stdin, stderr, stdout
                            if ((fdnull = open("/dev/null", O_RDWR)) > 0)
                            {
                                dup2 (fdnull, STDIN_FILENO);
                                dup2 (fdnull, STDOUT_FILENO);
                                dup2 (fdnull, STDERR_FILENO);
                                close(fdnull);
                            }

                            char *args[] = { "/usr/bin/xfwm4", "--sm-client-disable", "--compositor=off", NULL };
                            execvp(args[0], args);
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to execute  %s: %s (non fatal)\n", args[0], strerror(errno));
                            _exit(1);
                        }

                        for (int i = 0; i < 5; i++) {
                            sleep(1);
                            // Make sure to be on top if wm restarts
                            if (!system("wmctrl -a sdlSpeedometer >/dev/null 2>&1;")) {
                                break;
                            }
                        }

                        if (waitpid(pidWmMgr,&status,WUNTRACED) != 0) {
                            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "The window manager died unexpectedly. Retry  #%d", i);
                            sleep(2);
                        }
                    }
                    _exit(0);
                }
            }

            sleep(2);

            if (pid1>0 && waitpid(pid1,&status,WNOHANG) != 0) {
                kill(pid0, SIGINT);
                sleep(1);
                waitpid(pid0,&status,WNOHANG);
            }

            sleep(1);

            sprintf(buf, "/usr/local/share/images/splash-%dx%d.png", configParams.window_w, configParams.window_h);

            if (stat(buf, &stats) == 0) {

                pid2 = fork();

                if (pid2 == 0 ) {
                    // Start the splashscreen
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Attempt to initiate the splash screen");
                    char *args[] = { "/usr/bin/xloadimage", "-quiet", "-fullscreen", buf, NULL };
                    execvp(args[0], args);
                    SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to execute  %s %s : %s (non fatal)", args[0], buf, strerror(errno));
                    _exit(0);
                }
            } else {
                SDL_Log("Splash file \"%s not found\"\n", buf);
            }

        }  else {
            if (configParams.useWm == 1) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "A window manager is already running. The -w option is disabled.");
                configParams.useWm = 0;
            }
        }

    } else {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Neither x11 or wayland are available as SDL_VIDEODRIVER");
            exit(1);
    }

    if (configParams.runTyd > 1024) {

        SDL_Log("Attempt to start the ttyd daemon for remote configurtion");

        int useSudo = (system("id -nG | grep -qw sudo") == 0);

        pid_t pid = fork();

        if (pid == 0) {

            int fd = open("/dev/null", O_RDWR);
            if (fd >= 0) {
                dup2(fd, STDERR_FILENO);
                dup2(fd, STDIN_FILENO);
                close(fd);
            }

            setenv("DISPLAY", ":0", 1); // May be required by subtasks although not by ttyd itself.

            sprintf(buf, "%d", configParams.runTyd);

            if (useSudo) {
                char *args[] = {
                    "/usr/bin/sudo",
                    "/usr/bin/ttyd",
                    "-p", buf,
                    "--writable",
                    CONFICMD,
                    NULL
                };

                execv(args[0], args);
            }
            else {
                char *args[] = {
                    "/usr/bin/ttyd",
                    "-p", buf,
                    "--writable",
                    CONFICMD,
                    NULL
                };

                execv(args[0], args);
            }

            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "Failed to execute (non fatal) ttyd: %s",
                         strerror(errno));

            _exit(0);
        }

        configParams.ttydPID = pid;
    }

    if (configParams.runAudio) {
        init_av(&configParams);
    }

    if (openSDL2(&configParams, &sdlApp, 1))
        exit(EXIT_FAILURE);

    SDL_Thread *threadTCPs = NULL;
    int threadTcp_server(void *conf);

    if (configParams.runTcp != 0) {

        threadTCPs = SDL_CreateThread(threadTcp_server, "threadTCPs", &cnmea);

        if (NULL == threadTCPs) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateThread threadTCPs failed: %s", SDL_GetError());
            configParams.runTcp = 0;
        } else {
            if ((configParams.tcp_mutex = SDL_CreateMutex()) == NULL) {
                configParams.runTcp = 0;
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateMutex tcp_mutex failed: %s", SDL_GetError());
            } else {
                SDL_DetachThread(threadTCPs);
            }
        }
    }

    (void)checkSubtask(&sdlApp, &configParams);

    sd_notify(0, "READY=1");

    while(1)
    {
        SDL_Delay(200);
        SDL_FlushEvents(SDL_FINGERDOWN, SDL_FINGERMOTION);

        switch (sdlApp.nextPage)
        {
            case COGPAGE: sdlApp.nextPage = doCompass(&sdlApp);
                break;
            case SOGPAGE: sdlApp.nextPage = doSumlog(&sdlApp);
                break;
            case DPTPAGE: sdlApp.nextPage = doDepth(&sdlApp);
                break;
            case WNDPAGE: sdlApp.nextPage = doWind(&sdlApp);
                break;
            case GPSPAGE: sdlApp.nextPage = doGps(&sdlApp);
                break;
            case PWRPAGE: sdlApp.nextPage = doEnvironment(&sdlApp);
                break;
#ifdef DIGIFLOW
            case WTRPAGE: sdlApp.nextPage = doWater(&sdlApp);
                break;
#endif
            case VIDPAGE: sdlApp.nextPage = doVideo(&sdlApp);
                break;
            case CALPAGE: sdlApp.nextPage = doCalibration(&sdlApp, &configParams);
                break;
            case TSKPAGE: sdlApp.nextPage = doSubtask(&sdlApp, &configParams);
                break;
            default: sdlApp.nextPage = COGPAGE;
                break;
        }
        if (sdlApp.nextPage == SDL_QUIT)
            break;
    }

    if (cnmea.pbFile != NULL) {
        fclose(cnmea.pbFile);
    }

	if (configParams.wayvncPid > 0) {
        configParams.runVnc = 0;
		kill(configParams.wayvncPid, SIGTERM);
		SDL_Log("Taking down wayvnc server pid=%d", configParams.wayvncPid);
	}

    if (configParams.subTaskPID > 0) {
        kill(-configParams.subTaskPID, SIGTERM);    // TERM by process group
        SDL_Log("Taking down any subtask pid=%d", configParams.subTaskPID);
    }

    // Terminate the threads - 2 times since restart can happen in the time slice
    configParams.runSer = configParams.runi2c = configParams.runNet = configParams.runAudio = configParams.runPlb = configParams.runTcp = 0;
    SDL_Delay(2000);
    configParams.runSer = configParams.runi2c = configParams.runNet = configParams.runAudio = configParams.runPlb = configParams.runTcp = 0;

    // .. and let them close cleanly
    while(configParams.numThreads && t_wmax--) {
        SDL_Delay(1200);
        if (configParams.numThreads) {
            SDL_Log("Taking down threads #%d linger", configParams.numThreads);
        }
    }

    if (configParams.numThreads) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Failed to take down all threads: %d linger.", configParams.numThreads);
    }

    if (configParams.ttydPID) {
        kill(configParams.ttydPID, SIGINT);
        SDL_Log("Taking down remote config process");
    }

    SDL_Log("Exit completed");

    closeSDL2(&sdlApp);

    exit(EXIT_SUCCESS);
}
