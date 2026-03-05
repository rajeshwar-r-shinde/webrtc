/*
 * video_stream.c
 *
 * Pipeline:
 *   V4L2 camera (/dev/video0)
 *     → FFmpeg YUYV→YUV420P scale
 *       → FFmpeg H264 encode
 *         → RTP packetize (H264)
 *           → libdatachannel Video Track
 *             → Browser (viewer.html via WebSocket signaling)
 *
 * Build:
 *   gcc video_stream.c -o video_stream \
 *     -I/usr/local/include \
 *     -L/usr/local/lib -ldatachannel \
 *     $(pkg-config --cflags --libs libavcodec libavformat \
 *                  libavdevice libavutil libswscale) \
 *     -lpthread
 *
 * Run:
 *   export LD_LIBRARY_PATH=/usr/local/lib:$LD_LIBRARY_PATH
 *   ./video_stream
 *   Then open viewer.html in browser.
 */

#include <rtc/rtc.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavdevice/avdevice.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>

/* ── Config ─────────────────────────────────────────────── */
#define CAMERA_DEV   "/dev/video0"
#define CAM_WIDTH    640
#define CAM_HEIGHT   480
#define CAM_FPS      30
#define WS_PORT      8765          /* signaling port */
#define STUN_SERVER  "stun:stun.l.google.com:19302"
#define RTP_PAYLOAD  102           /* H264 dynamic payload type */
#define RTP_CLOCK    90000         /* H264 RTP clock rate */

/* ── Globals ─────────────────────────────────────────────── */
static int  g_pc   = -1;
static int  g_tr   = -1;          /* video track handle */
static char g_local_sdp[32768]  = {0};
static char g_local_type[16]    = {0};
static int  g_gathering_done    = 0;
static int  g_connected         = 0;

/* signaling websocket fd */
static int  g_sig_fd = -1;

/* RTP sequence / timestamp */
static uint16_t g_rtp_seq  = 0;
static uint32_t g_rtp_ts   = 0;
static uint32_t g_rtp_ssrc = 0x12345678;

/* ── Simple RTP packetizer for H264 ─────────────────────── */
/*
 * Sends one H264 NAL unit as RTP packets.
 * Uses Single NAL (<= 1200 bytes) or FU-A fragmentation.
 */
#define RTP_HDR   12
#define MTU       1200

static void rtp_send_nal(const uint8_t *nal, int nal_len, int marker)
{
    if (!g_connected || g_tr < 0) return;

    /* skip start code 00 00 00 01 or 00 00 01 */
    if (nal_len >= 4 && nal[0]==0 && nal[1]==0 && nal[2]==0 && nal[3]==1) {
        nal += 4; nal_len -= 4;
    } else if (nal_len >= 3 && nal[0]==0 && nal[1]==0 && nal[2]==1) {
        nal += 3; nal_len -= 3;
    }
    if (nal_len <= 0) return;

    if (nal_len <= MTU) {
        /* Single NAL unit packet */
        uint8_t pkt[RTP_HDR + MTU];
        pkt[0] = 0x80;
        pkt[1] = (marker ? 0x80 : 0x00) | RTP_PAYLOAD;
        pkt[2] = (g_rtp_seq >> 8) & 0xff;
        pkt[3] =  g_rtp_seq       & 0xff;
        pkt[4] = (g_rtp_ts >> 24) & 0xff;
        pkt[5] = (g_rtp_ts >> 16) & 0xff;
        pkt[6] = (g_rtp_ts >>  8) & 0xff;
        pkt[7] =  g_rtp_ts        & 0xff;
        pkt[8]  = (g_rtp_ssrc>>24)&0xff;
        pkt[9]  = (g_rtp_ssrc>>16)&0xff;
        pkt[10] = (g_rtp_ssrc>> 8)&0xff;
        pkt[11] =  g_rtp_ssrc     &0xff;
        memcpy(pkt + RTP_HDR, nal, nal_len);
        g_rtp_seq++;
        rtcSendMessage(g_tr, (const char*)pkt, RTP_HDR + nal_len);
    } else {
        /* FU-A fragmentation */
        uint8_t nal_hdr  = nal[0];
        uint8_t fu_ind   = (nal_hdr & 0xe0) | 28;   /* FU indicator */
        const uint8_t *p = nal + 1;
        int remaining    = nal_len - 1;
        int first        = 1;

        while (remaining > 0) {
            int chunk = remaining > MTU ? MTU : remaining;
            int last  = (remaining <= MTU);
            uint8_t pkt[RTP_HDR + 2 + MTU];

            pkt[0] = 0x80;
            pkt[1] = ((last && marker) ? 0x80 : 0x00) | RTP_PAYLOAD;
            pkt[2] = (g_rtp_seq >> 8) & 0xff;
            pkt[3] =  g_rtp_seq       & 0xff;
            pkt[4] = (g_rtp_ts >> 24) & 0xff;
            pkt[5] = (g_rtp_ts >> 16) & 0xff;
            pkt[6] = (g_rtp_ts >>  8) & 0xff;
            pkt[7] =  g_rtp_ts        & 0xff;
            pkt[8]  = (g_rtp_ssrc>>24)&0xff;
            pkt[9]  = (g_rtp_ssrc>>16)&0xff;
            pkt[10] = (g_rtp_ssrc>> 8)&0xff;
            pkt[11] =  g_rtp_ssrc     &0xff;
            pkt[RTP_HDR]   = fu_ind;
            pkt[RTP_HDR+1] = (nal_hdr & 0x1f)
                           | (first ? 0x80 : 0x00)
                           | (last  ? 0x40 : 0x00);
            memcpy(pkt + RTP_HDR + 2, p, chunk);
            g_rtp_seq++;
            rtcSendMessage(g_tr, (const char*)pkt, RTP_HDR + 2 + chunk);
            p         += chunk;
            remaining -= chunk;
            first      = 0;
        }
    }
}

/* Split encoded buffer into NAL units and send each */
static void send_h264_frame(const uint8_t *data, int size)
{
    /* Update RTP timestamp per frame (90000 Hz / 30fps = 3000) */
    g_rtp_ts += RTP_CLOCK / CAM_FPS;

    /* Find NAL boundaries (start codes) */
    int i = 0, nal_start = -1;
    while (i < size - 3) {
        int sc4 = (i+3 < size) &&
                  data[i]==0 && data[i+1]==0 && data[i+2]==0 && data[i+3]==1;
        int sc3 = !sc4 &&
                  data[i]==0 && data[i+1]==0 && data[i+2]==1;
        if (sc4 || sc3) {
            if (nal_start >= 0) {
                rtp_send_nal(data + nal_start, i - nal_start, 0);
            }
            nal_start = i;
            i += sc4 ? 4 : 3;
        } else {
            i++;
        }
    }
    /* Last NAL — set marker bit */
    if (nal_start >= 0)
        rtp_send_nal(data + nal_start, size - nal_start, 1);
}

/* ── libdatachannel callbacks ────────────────────────────── */
static void on_local_description(int pc, const char *sdp, const char *type)
{
    (void)pc;
    strncpy(g_local_sdp,  sdp,  sizeof(g_local_sdp)-1);
    strncpy(g_local_type, type, sizeof(g_local_type)-1);
}

static void on_gathering_state(int pc, rtcGatheringState st)
{
    (void)pc;
    if (st == RTC_GATHERING_COMPLETE) {
        g_gathering_done = 1;
        printf("[ICE] Gathering complete.\n");
    }
}

static void on_state_change(int pc, rtcState st)
{
    (void)pc;
    const char *s[]={"NEW","CONNECTING","CONNECTED","DISCONNECTED","FAILED","CLOSED"};
    printf("[PC] State -> %s\n", s[(int)st]);
    if (st == RTC_CONNECTED) g_connected = 1;
}

static void on_ice_state(int pc, rtcIceState st)
{
    (void)pc;
    const char *s[]={"NEW","CHECKING","CONNECTED","COMPLETED","FAILED","DISCONNECTED","CLOSED"};
    printf("[ICE] -> %s\n", s[(int)st]);
}

/* ── Simple HTTP/WS signaling server (single client) ────── */
/*
 * We implement a minimal WebSocket server for SDP exchange.
 * The browser connects, we send the offer, browser sends answer.
 */

/* Read a line from socket */
static int sock_readline(int fd, char *buf, int maxlen)
{
    int i = 0;
    char c;
    while (i < maxlen-1) {
        if (recv(fd, &c, 1, 0) <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r') buf[i++] = c;
    }
    buf[i] = '\0';
    return i;
}

/* Base64 encode (for WS handshake) */
static const char b64[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static void base64_encode(const uint8_t *in, int len, char *out)
{
    int i=0,j=0;
    while(i<len){
        uint32_t a=i<len?in[i++]:0;
        uint32_t b=i<len?in[i++]:0;
        uint32_t c=i<len?in[i++]:0;
        uint32_t t=(a<<16)|(b<<8)|c;
        out[j++]=b64[(t>>18)&63];
        out[j++]=b64[(t>>12)&63];
        out[j++]=b64[(t>> 6)&63];
        out[j++]=b64[(t    )&63];
    }
    /* padding */
    int mod=len%3;
    if(mod==1){out[j-2]='=';out[j-1]='=';}
    else if(mod==2){out[j-1]='=';}
    out[j]='\0';
}

/* SHA1 for WS handshake */
#include <openssl/sha.h>
static void ws_accept_key(const char *client_key, char *out)
{
    char combined[256];
    snprintf(combined, sizeof(combined),
             "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", client_key);
    uint8_t hash[20];
    SHA1((uint8_t*)combined, strlen(combined), hash);
    base64_encode(hash, 20, out);
}

/* Send a WebSocket text frame */
static void ws_send_text(int fd, const char *msg)
{
    int len = strlen(msg);
    uint8_t hdr[10];
    int hlen;
    hdr[0] = 0x81; /* FIN + text opcode */
    if (len <= 125) {
        hdr[1] = len; hlen = 2;
    } else if (len <= 65535) {
        hdr[1] = 126;
        hdr[2] = (len>>8)&0xff;
        hdr[3] =  len    &0xff;
        hlen = 4;
    } else {
        hdr[1] = 127;
        memset(hdr+2,0,4);
        hdr[6]=(len>>24)&0xff; hdr[7]=(len>>16)&0xff;
        hdr[8]=(len>> 8)&0xff; hdr[9]= len     &0xff;
        hlen = 10;
    }
    send(fd, hdr, hlen, 0);
    send(fd, msg, len, 0);
}

/* Read one WebSocket frame (text, unmasked payload returned) */
static int ws_recv_text(int fd, char *buf, int bufsz)
{
    uint8_t hdr[2];
    if (recv(fd, hdr, 2, MSG_WAITALL) != 2) return -1;
    int masked = (hdr[1] & 0x80) != 0;
    int plen   =  hdr[1] & 0x7f;
    if (plen == 126) {
        uint8_t ext[2];
        recv(fd, ext, 2, MSG_WAITALL);
        plen = (ext[0]<<8)|ext[1];
    }
    uint8_t mask[4] = {0};
    if (masked) recv(fd, mask, 4, MSG_WAITALL);
    if (plen >= bufsz) return -1;
    recv(fd, buf, plen, MSG_WAITALL);
    if (masked)
        for (int i=0;i<plen;i++) buf[i] ^= mask[i%4];
    buf[plen] = '\0';
    return plen;
}

/* ── Camera + encode thread ──────────────────────────────── */
static void *camera_thread(void *arg)
{
    (void)arg;

    /* ── Open V4L2 camera via FFmpeg ── */
    avdevice_register_all();

    const AVInputFormat *ifmt = av_find_input_format("v4l2");
    AVFormatContext *fmt_ctx = NULL;
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "video_size", "640x480", 0);
    av_dict_set(&opts, "framerate",  "30",      0);
    av_dict_set(&opts, "input_format", "yuyv422", 0);

    if (avformat_open_input(&fmt_ctx, CAMERA_DEV, ifmt, &opts) < 0) {
        fprintf(stderr, "[CAM] Cannot open %s\n", CAMERA_DEV);
        /* retry with mjpeg */
        av_dict_set(&opts, "input_format", "mjpeg", 0);
        if (avformat_open_input(&fmt_ctx, CAMERA_DEV, ifmt, &opts) < 0) {
            fprintf(stderr, "[CAM] Failed to open camera\n");
            return NULL;
        }
    }
    avformat_find_stream_info(fmt_ctx, NULL);
    printf("[CAM] Camera opened: %s\n", CAMERA_DEV);

    /* Find video stream */
    int vstream = -1;
    for (unsigned i = 0; i < fmt_ctx->nb_streams; i++) {
        if (fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            vstream = i; break;
        }
    }
    if (vstream < 0) { fprintf(stderr,"[CAM] No video stream\n"); return NULL; }

    /* ── Decoder for camera frames ── */
    AVCodecParameters *par = fmt_ctx->streams[vstream]->codecpar;
    const AVCodec *dec = avcodec_find_decoder(par->codec_id);
    AVCodecContext *dec_ctx = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(dec_ctx, par);
    avcodec_open2(dec_ctx, dec, NULL);

    /* ── H264 encoder ── */
    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_H264);
    AVCodecContext *enc_ctx = avcodec_alloc_context3(enc);
    enc_ctx->width     = CAM_WIDTH;
    enc_ctx->height    = CAM_HEIGHT;
    enc_ctx->pix_fmt   = AV_PIX_FMT_YUV420P;
    enc_ctx->time_base = (AVRational){1, CAM_FPS};
    enc_ctx->framerate = (AVRational){CAM_FPS, 1};
    enc_ctx->bit_rate  = 800000;
    enc_ctx->gop_size  = 30;
    enc_ctx->max_b_frames = 0;         /* no B-frames for low latency */
    av_opt_set(enc_ctx->priv_data, "preset",  "ultrafast", 0);
    av_opt_set(enc_ctx->priv_data, "tune",    "zerolatency", 0);
    av_opt_set(enc_ctx->priv_data, "profile", "baseline", 0);
    avcodec_open2(enc_ctx, enc, NULL);

    /* ── Scaler: camera format → YUV420P ── */
    struct SwsContext *sws = sws_getContext(
        dec_ctx->width, dec_ctx->height, dec_ctx->pix_fmt,
        CAM_WIDTH, CAM_HEIGHT, AV_PIX_FMT_YUV420P,
        SWS_BILINEAR, NULL, NULL, NULL);

    AVPacket *pkt     = av_packet_alloc();
    AVFrame  *raw     = av_frame_alloc();
    AVFrame  *yuv     = av_frame_alloc();
    AVPacket *enc_pkt = av_packet_alloc();

    yuv->format = AV_PIX_FMT_YUV420P;
    yuv->width  = CAM_WIDTH;
    yuv->height = CAM_HEIGHT;
    av_frame_get_buffer(yuv, 0);

    int64_t pts = 0;
    printf("[CAM] Encoding and streaming...\n");

    while (av_read_frame(fmt_ctx, pkt) >= 0) {
        if (pkt->stream_index != vstream) {
            av_packet_unref(pkt); continue;
        }

        /* Decode */
        avcodec_send_packet(dec_ctx, pkt);
        av_packet_unref(pkt);
        if (avcodec_receive_frame(dec_ctx, raw) < 0) continue;

        /* Scale to YUV420P */
        sws_scale(sws,
            (const uint8_t *const*)raw->data, raw->linesize, 0, dec_ctx->height,
            yuv->data, yuv->linesize);
        yuv->pts = pts++;

        /* Encode */
        avcodec_send_frame(enc_ctx, yuv);
        while (avcodec_receive_packet(enc_ctx, enc_pkt) == 0) {
            if (g_connected)
                send_h264_frame(enc_pkt->data, enc_pkt->size);
            av_packet_unref(enc_pkt);
        }
        av_frame_unref(raw);
    }

    /* Cleanup */
    av_packet_free(&pkt);
    av_packet_free(&enc_pkt);
    av_frame_free(&raw);
    av_frame_free(&yuv);
    avcodec_free_context(&dec_ctx);
    avcodec_free_context(&enc_ctx);
    avformat_close_input(&fmt_ctx);
    sws_freeContext(sws);
    return NULL;
}

/* ── main ────────────────────────────────────────────────── */
int main(void)
{
    printf("[*] WebRTC Camera Streamer\n");
    printf("[*] Open viewer.html in your browser\n\n");

    /* 1. Init libdatachannel */
    rtcInitLogger(RTC_LOG_WARNING, NULL);

    rtcConfiguration cfg;
    memset(&cfg, 0, sizeof(cfg));
    const char *stun = STUN_SERVER;
    cfg.iceServers      = &stun;
    cfg.iceServersCount = 1;
    cfg.iceTransportPolicy = RTC_TRANSPORT_POLICY_ALL;
    cfg.bindAddress = "0.0.0.0";  // force bind to all interfaces

    g_pc = rtcCreatePeerConnection(&cfg);

    rtcSetLocalDescriptionCallback(g_pc,        on_local_description);
    rtcSetGatheringStateChangeCallback(g_pc,    on_gathering_state);
    rtcSetStateChangeCallback(g_pc,             on_state_change);
    rtcSetIceStateChangeCallback(g_pc,          on_ice_state);

    /* 2. Add H264 video track */
    const char *video_sdp =
        "m=video 9 UDP/TLS/RTP/SAVPF 102\r\n"
        "a=rtpmap:102 H264/90000\r\n"
        "a=fmtp:102 profile-level-id=42e01f;packetization-mode=1\r\n"
        "a=sendonly\r\n";

    rtcTrackInit ti;
    memset(&ti, 0, sizeof(ti));
    ti.direction = RTC_DIRECTION_SENDONLY;
    ti.codec     = RTC_CODEC_H264;
    ti.payloadType = RTP_PAYLOAD;
    ti.ssrc        = g_rtp_ssrc;
    ti.name        = "video";
    ti.msid        = "stream1";
    ti.trackId     = "video0";

    g_tr = rtcAddTrackEx(g_pc, &ti);
    printf("[RTC] Video track added (handle=%d)\n", g_tr);

    /* 3. Generate offer */
    rtcSetLocalDescription(g_pc, "offer");
    printf("[*] Gathering ICE candidates...\n");
    while (!g_gathering_done) usleep(100000);
    printf("[*] Done. Waiting for browser connection...\n");

    /* 4. Start signaling server */
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(WS_PORT);
    bind(srv, (struct sockaddr*)&addr, sizeof(addr));
    listen(srv, 1);
    printf("[WS] Signaling server listening on ws://localhost:%d\n", WS_PORT);

    g_sig_fd = accept(srv, NULL, NULL);
    printf("[WS] Browser connected!\n");

    /* 5. WebSocket handshake */
    char line[512], ws_key[128] = {0};
    while (1) {
        sock_readline(g_sig_fd, line, sizeof(line));
        if (strncmp(line, "Sec-WebSocket-Key:", 18) == 0)
            sscanf(line + 18, " %127s", ws_key);
        if (strlen(line) == 0) break;
    }
    char accept_key[64];
    ws_accept_key(ws_key, accept_key);
    char hs[512];
    snprintf(hs, sizeof(hs),
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: %s\r\n\r\n", accept_key);
    send(g_sig_fd, hs, strlen(hs), 0);
    printf("[WS] Handshake complete.\n");

    /* Build JSON offer — escape SDP correctly for JSON */
    char escaped[33000]; int ei = 0;
    for (int i = 0; g_local_sdp[i] && ei < (int)sizeof(escaped)-3; i++) {
        char c = g_local_sdp[i];
        if      (c == '\n') { escaped[ei++]='\\'; escaped[ei++]='n';  }
        else if (c == '\r') { escaped[ei++]='\\'; escaped[ei++]='r';  }
        else if (c == '"')  { escaped[ei++]='\\'; escaped[ei++]='"';  }
        else if (c == '\\') { escaped[ei++]='\\'; escaped[ei++]='\\'; }
        else                { escaped[ei++] = c; }
    }
    escaped[ei] = '\0';
    char offer_msg[34000];
    snprintf(offer_msg, sizeof(offer_msg),
             "{\"type\":\"offer\",\"sdp\":\"%s\"}", escaped);
    ws_send_text(g_sig_fd, offer_msg);
    printf("[WS] Offer sent to browser.\n");

    /* 7. Receive answer from browser */
    char ans_buf[33000];
    ws_recv_text(g_sig_fd, ans_buf, sizeof(ans_buf));
    printf("[WS] Answer received.\n");

    /* Parse JSON answer — extract sdp, handle \n \r \\ \" escapes */
    char *sdp_start = strstr(ans_buf, "\"sdp\":\"");
    if (sdp_start) {
        sdp_start += 7;   /* skip  "sdp":"  */
        char sdp_val[32768]; int si = 0;
        while (*sdp_start && si < (int)sizeof(sdp_val)-1) {
            if (*sdp_start == '\\') {
                sdp_start++;
                switch (*sdp_start) {
                    case 'n':  sdp_val[si++] = '\n'; break;
                    case 'r':  sdp_val[si++] = '\r'; break;
                    case '"':  sdp_val[si++] = '"';  break;
                    case '\\': sdp_val[si++] = '\\'; break;
                    default:   sdp_val[si++] = *sdp_start; break;
                }
                sdp_start++;
            } else if (*sdp_start == '"') {
                break;   /* end of SDP string */
            } else {
                sdp_val[si++] = *sdp_start++;
            }
        }
        sdp_val[si] = '\0';
        printf("[RTC] Parsed SDP answer (%d bytes)\n", si);
        printf("[RTC] First 120 chars:\n%.120s\n", sdp_val);
        rtcSetRemoteDescription(g_pc, sdp_val, "answer");
        printf("[RTC] Remote description set.\n");
    } else {
        fprintf(stderr, "[!] Could not find 'sdp' in answer JSON\n");
        fprintf(stderr, "[!] Raw answer: %.300s\n", ans_buf);
    }

    /* 8. Wait for connection then start camera thread */
    printf("[*] Waiting for ICE connection...\n");
    int timeout = 30;
    while (!g_connected && timeout-- > 0) sleep(1);

    if (!g_connected) {
        fprintf(stderr, "[!] Connection timeout\n"); return 1;
    }
    printf("[*] Connected! Starting camera...\n");

    pthread_t cam_tid;
    pthread_create(&cam_tid, NULL, camera_thread, NULL);
    pthread_join(cam_tid, NULL);

    rtcDeleteTrack(g_tr);
    rtcDeletePeerConnection(g_pc);
    rtcCleanup();
    close(g_sig_fd);
    close(srv);
    return 0;
}
