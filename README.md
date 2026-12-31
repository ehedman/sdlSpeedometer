# sdlSpeedometer
README Nov-2026

The sdlSpeedometer application is a marine instrument solution that features electronic instrument displays, typically used on private sailing yachts.
The look and feel of the visualized instruments tries to mimic the look of real physical instruments in a 3D gui style or by configuration, a modern flat gui style.

This application is based on the Rasperry Pi and the [Simple DirectMedia Layer - SDL](https://www.libsdl.org/)

Used systems re Raspberry Pi 4B/5 with OS bookworm/trixie.

As of February 2026 the Xorg environment is deprecated in favor of a labwc kiosk environment i.e. a wayland solution with xwayland=true.

The instruments can be accessed one-by-one by a mouse click or directly from the touch screen menu.

The communication mechanism between this application with its GUI and data sources uses two parallel paths:
 - Data collected from a [BerryGPS-IMUv2](http://ozzmaker.com/new-products-berrygps-berrygps-imu) - GPS and 10DOF sensor for The Raspberry Pi - Accelerometer, Gyroscope, Magnetometer and Barometric/Altitude Sensor.
 - If present the BerryGPS-IMU v2 will take over data sources such as GPS, compass, roll and pitch if  primary data providers are turned off or in a failed state.
 - Data from an NMEA-0183 network server such as the open source [kplex](http://www.stripydog.com/kplex/) application to drive other instrument from the yacht's network.
 - Alternatively data from an NMEA-2K (SeatalkNG) to NMEA-0183 USB dongle.
 - NMEA data saved by this application (or another plane NMEA-0183 file) onto disk to be re-played later. Data saved by this application extends each NMEA sentence with a time stamp so that the re-play can be shown at the natural recorded speed.

This instrument can work independently and always provide compass, heading, position, speed and roll even if all power fails on the yacht, if the Pi has its own battery backup.

Currently there are eight virtual pages with instruments working:

    Compass       : With heading, pitch and rudder/wind angle from NMEA-net and/or from BerryGPS-IMUv2
    Compass 3D    : OpenGL compass with roll, pitch, wind angle, target steering and and audible warnings for course deviations
    GPS           : Lo, Lat, Heading, course over ground, drift a graphical Vector Triangle showing current Set, Drift, and Drift Angle (CRX).
    Log           : SOW, SOG from NMEA-net
    Wind          : Real, Relative and speed from NMEA-net
    Depth         : With low water warning and water temp from NMEA-net and a depth plotting screen.
    Environment   : Page with Voltage, Current, Temp, volume and Power plotting (proprietary NMEA net "$P" sentences)
    Water         : Page with fresh water tank status and TDS quality (Requires https://github.com/ehedman/flowSensor)
    Victron Venus : Victron Venus sub-system (Requires https://github.com/ehedman/victron-venus-container)
    RTSP Camera   : Capture video and audio from an RTSP camera
    HDMI Capture  : Capture HDMI Video and Audio (used for plotters with HDMI out). Requires a USB HDMI capture device.

There is also a page to perform compass calibration of the BerryGPS-IMUv2 includning on-line fetch of declination values from [NOAA](https://www.ngdc.noaa.gov/geomag/calculators/magcalc.shtml)

### External Applications
sdlSpeedometer in itself is a very responsive application runing in an embedded system context with SDL2. However, sdlSpeedometer can be parametized to launch almost any external application by means of a configuration tool invoked from a shell or remotely from a web page. Run ./sdlSpeedometer-config to add XyGrip and/or Opencpn.

Kodi can be added as an external application to be used as a Jukebox style player togheter with its [Kore](https://play.google.com/store/apps/details?id=org.xbmc.kore&hl=sv&gl=US) remote control phone app.

sdlSpeedometer has also a built-in RFB (VNC) server function so that an external VNC client can connect as a slave instrument on a computer and/or a tablet with a VNC client.

### Tested runtime environment
- Note this this is mainly an EMBEDDED Kiosk solution based on the Lite versions of the Pi OS and is less suitable for installation in a desktop environment but running the stand alone binary for testing/review purposes is doable.
- Raspberry Pi 4B/5 and a 8 inch touch display.
- Optionaly a NMEA Network Server (kplex) to feed the  yacht's set of instrument data running either on the Pi or accessible in the network neighborhood.
- Optionaly a NMEA2K (Raymarine seatalk ng) USB to NMEA-0183 converter can be added.

### System Software prerequisites
- An updated Raspberry Pi OS Lite 32 or 64 bit to start with
- sudo apt install whiptail ttyd seatd yad gcc git make
- sudo apt install wlr-randr wayvnc labwc xwayland libinput-tools wayland-utils
- sudo apt install x11-utils (some tools also needed for labwc/xwayland)
- sudo apt install pulseaudio-utils (we need /usr/bin/pactl only, not the service)

### Note on ttyd
- As in March 2026 the package ttyd is missing for the 64-bit trixie. You can get it from here instead.
- wget https://github.com/tsl0922/ttyd/releases/download/1.7.7/ttyd.aarch64 and install it as /usr/bin/ttyd
- When insalling ttyd with apt it will also start ttyd as a systemd service listening on port 7681. You probably don't want that. Disable it with sudo systemctl disable ttyd. In this applicaktion it is only used to run the remote configurator.

### Note on Audio
- This is a alsa level application for warning sounds, mediaplayer, camera and hdmi audio interfaces. Higher level services such as PipeWire-Pulse may interfere with this application.

### Note on the Media Player
- The media player features a layout designed for touchscreens and is well-suited for small screens and large fingers.
- The Player plays both video and audio from these file extensions: flac, mp3, wav, avi, mp4, m4a, mkv, wma, m2ts and DVD iso files.
- The Player manages a JL-Audio compatible NMEA2K enabled rmarine adio/media-player such as the Clarion CMM-30.
- The player requires the -A option at application start.

### Notes on VNC
- sdlSpeedometer will enable the wayvnc VNC server if invoked with "-V" where default port is 5903 and no password.
- For the wayvnc VNC server, certificates can optionally be generated (check the wayvnc file ~/.config/wayvnc/config for compliance):
- openssl req -x509 -nodes -days 365 -newkey rsa:2048 -keyout /home/$USER/certs/labwc/tls.key -out /home/$USER/certs/labwc/tls.crt -subj "/C=SE/ST=None/L=None/O=None/CN=raspberrypi"

### Notes on internationalization
- US Customary type of units usage has been added

### Notes on the built in TCP/IP Server
- External net clients (read opencpn) can connect directly to this application and view a chart simultaneously as the instruments are on display i sdlS pedometer.
- Add this to the command line "-t 10111" where 10111 is the port number to be used by the client.
- One use case is to replay recorded NMEA data and watch opencpn and sdlSpeedometer at the same time and do Fast Forward/Fastbackward for smooth analyzis.

### Notes on the OpenGL 3D Compass
- There are a number of touch sensitive areas on the screen
- Touch COG or HDG: Engage  the course aid and lock to the current course over ground
- Touch the green LCK* text: Disengage the course aid
- Touch ROLL: or PTC: Toggle precision for integers or decimals
- Touch the center of the compass and slide up or down: Set the vertical view (mixed with pitch)
- A course lock from an AP will override the manual course aid
- Severe course deviations will raise visible animations and spoken messages if speaker systems  are present

### System Software prerequisites for Xorg (deprecated)
- sudo apt install xorg wmctrl xloadimage (not on a workstation)
- sudo apt install devilspie2 xfwm4 xdotool

### SDL2 Software prerequisites
The SDL2 packages needed are:
- sudo apt install libsdl2-dev libsdl2-image-dev libsdl2-net-dev libsdl2-ttf-dev libwebp-dev libsdl2-gfx-dev

### Library dependencies from Debian repos
- sudo apt install libcurl4-gnutls-dev i2c-tools libi2c-dev sqlite3 libsqlite3-dev libpng-dev
- sudo apt install libtiff5-dev libjpeg-dev libfreetype6-dev libts-dev libinput-dev libsystemd-dev
- sudo apt install libavformat-dev libavcodec-dev libavutil-dev libasound2-plugin-equal libswscale-dev 
- sudo apt install libswresample-dev ffmpeg v4l-utils libgles2-mesa-dev libdvdread-dev libdvdnav-dev libbluray-dev

### External applications to be launched from sdlSpeedometer
- sudo apt install xygrib-maps xygrib
- sudo apt install opencpn
- sudo apt install kodi
- Use ./sdlSpeedometer-config to add these applications and also add sdlSpeedometer-stat (included) to show system status.

### Software used
- Raspberry Pi OS Lite bookworm and trixie 32 and 64 bit.

### Build and install on a Pi
- make install (build and install executables)
- make install_system (build and (re)start the system services) NOTE: Don't do this on a desktop system.

### Rebuild and test new configuration
- Executed from a ssh session from a host to the pi.
- sudo systemctl stop sdlSpeedometer.service
- ./sdlSPeedometer-config (Check the configuration - default values should do)
- WAYLAND_DISPLAY=wayland-0 ./sdlSpeedometer -i -g (-i,-g: do not use the BerryGPS hat). labwc with xwayland service must be running.
- make install
- systemclt restart sdlSpeedometer.service (will be enabled at boot time) or make start
- Make sure that your user name property is enabled in /etc/sudoers.d

### Remote configuration
- A running sdlSpeedometer keeps a web based configuration terminal if it is started with the -C <port> option.
This option makes no sence unless sdlSpeedometer is running as a systemd service, so add this option to /etc/default/sdlSpeedometer.
- Example: http://<rpi-ip>:7600 assuming the -C option is defined as <port> number 7600.
- The remote configurator will restart the service locally if any changes was made. Again mke sure that your user name property is enabled in /etc/sudoers.d.

### Build and test on the host (Mint, Ubuntu, Debian and Zorin)
- make
- ./sdlSpeedometer -c (create a default configuration and exit)
- ./sdlSPeedometer-config (Check the configuration - default values should do)
- ./sdlSpeedometer -i -g -P

### Utility commands for embedded solutions
- make stop (stop the service)
- make status (check the service)
- make start ((re)start a new session)

### Enable audible warnings
- Set audio preferences with sdlSPeedometer-config
- Start sdlSpeedometer with ./sdlSpeedometer -A and possible -i -g as well
- Eventually set these preferences in /etc/default/sdlSpeedometer after "make install" has been executed on a Pi
- A volume control bar is available in the PWR page.

### Notes on display variables
Since this application is capable to run either as an X application (DISPLAY=:0:0) thanks to xwayland or as a Wayland application (WAYLAND_DISPLAY=wayland-1) you can use either of these variables. However, when subtasks are launched they get the "DISPLAY=:0:0" set to ensure compatibility for all GUI based applications.
See the spawnSubtask script.

### Notes on HDMI sources
- Types of HDMI capture USB cards tested are based on MS2109, MS213* and Guermok USB2 Video
- Tested HDMI sources so far are a Raymarine Axiom 2 Pro 9 S and for fun a Chromecast dongle.
- sdlSpeedometer adds a live navigation image overlay on top of the (hdmi) picture.

### HOWTOs
- [How to Enable i2c on the Raspberry Pi](https://www.raspberrypi-spy.co.uk/2014/11/enabling-the-i2c-interface-on-the-raspberry-pi/)
- [BerryGPS setup Guide for Raspberry Pi](http://ozzmaker.com/berrygps-setup-guide-raspberry-pi)
- [Create a Digital Compass with the Raspberry Pi](http://ozzmaker.com/compass1)

For bookworm with Xorg add video=HDMI-A-1:800x480M@59 to /boot/cmdline.txt and this sample file to /usr/share/X11/xorg.conf.d/Xorg.conf

    Section "Device"
        Identifier "Card0"
        Option "HDMI-1"
    EndSection

    Section "Monitor"
            Identifier "HDMI-1"
            ModelName "LEN L1950wD"
            Modeline "800x480" 29.22  800 824 896 992  480 483 493 500 -hsync +vsync
            Option "PreferredMode" "800x480"

### See also
[An Open Source Yacht Glass Cockpit](https://github.com/ehedman/websocketNmea)

### Screenshots
- Modern Flat GUI style examples
<img src="https://hedmanshome.se/sdlspeedometer29.png" width=100%>
-- 3D Compass page in OpenGL. All axis are moving live
<img src="https://hedmanshome.se/sdlspeedometer47.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer30.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer39.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer35.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer38.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer37.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer32.png" width=100%>
- Read and Write NMEA files in real-time
<img src="https://hedmanshome.se/sdlspeedometer41.png" width=100%>
- Victron Venus running in a docker and started from sdlSpeedometer
<img src="https://hedmanshome.se/sdlspeedometer40.png" width=100%>
- CAM (rtsp) Capture and HDMI Capture from any source but typically from a Navigator with HDMI out
<img src="https://hedmanshome.se/sdlspeedometer33.png" width=100%>
- A  media player for audio/video now extended to handle NMEA2K enabled CanBus media systems
- A media player with depth waring !!!
<img src="https://hedmanshome.se/sdlspeedometer49.png" width=100%>
- Legacy 3D style
<img src="https://hedmanshome.se/sdlspeedometer20.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer21.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer22.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer23.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer24.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer9.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer10.png" width=100%>
<img src="https://hedmanshome.se/sdlspeedometer27.png" width=100%>
- XyGrib just launched on a 7" touch display
<img src="https://hedmanshome.se/sdlspeedometer11.png" width=100%>
- sdlSpeedometers' configurator
<img src="https://hedmanshome.se/sdlspeedometer28.png" width=100%>

