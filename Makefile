CC     = gcc
CFLAGS = -Wall -Wextra -g -I/usr/local/include \
         $(shell pkg-config --cflags libavcodec libavformat libavdevice libavutil libswscale)
LIBS   = -L/usr/local/lib -ldatachannel \
         $(shell pkg-config --libs libavcodec libavformat libavdevice libavutil libswscale) \
         -lssl -lcrypto -lpthread

all: video_stream

video_stream: video_stream.c
	$(CC) $(CFLAGS) video_stream.c -o video_stream $(LIBS)

clean:
	rm -f video_stream

## ─────────────────────────────────────────────
## BUILD
## ─────────────────────────────────────────────
##   make
##
## RUN
## ─────────────────────────────────────────────
##   export LD_LIBRARY_PATH=/usr/local/lib:$LD_LIBRARY_PATH
##   ./video_stream
##
## Then open viewer.html in Chrome/Firefox:
##   firefox viewer.html
##   OR
##   google-chrome viewer.html
##
## ─────────────────────────────────────────────
## EXPECTED FLOW
## ─────────────────────────────────────────────
##   [*] WebRTC Camera Streamer
##   [CAM] Camera opened: /dev/video0
##   [ICE] Gathering complete.
##   [WS]  Signaling server listening on ws://localhost:8765
##   [WS]  Browser connected!
##   [WS]  Handshake complete.
##   [WS]  Offer sent to browser.
##   [WS]  Answer received.
##   [RTC] Remote description set.
##   [PC]  State -> CONNECTED
##   [*]   Connected! Starting camera...
##   [CAM] Encoding and streaming...
