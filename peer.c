#include <rtc/rtc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int  g_pc  = -1;
static int  g_dc  = -1;
static int  g_role = 0;
static char g_local_sdp[16384] = {0};
static int  g_gathering_done   = 0;

static void read_sdp(const char *prompt, char *buf, int bufsz)
{
    printf("\n%s\n(paste SDP, type END on its own line)\n> ", prompt);
    fflush(stdout);
    buf[0] = '\0';
    char line[1024];
    while (fgets(line, sizeof(line), stdin)) {
        if (strncmp(line, "END", 3) == 0) break;
        strncat(buf, line, bufsz - (int)strlen(buf) - 1);
    }
}

static void on_dc_open(int dc)
{
    printf("\n[DC] Channel OPEN (id=%d)\n", dc);
    const char *msg = g_role == 0 ? "Hello from OFFERER!" : "Hello from ANSWERER!";
    rtcSendMessage(dc, msg, (int)strlen(msg));
    printf("[DC] Sent: %s\n", msg);
}

static void on_dc_message(int dc, const char *msg, int sz)
{
    printf("[DC] Received (%d bytes): %.*s\n", sz, sz, msg);
    char reply[512];
    snprintf(reply, sizeof(reply), "Echo: %.*s", sz, msg);
    rtcSendMessage(dc, reply, (int)strlen(reply));
}

static void on_dc_closed(int dc)   { (void)dc; printf("[DC] Closed.\n"); }
static void on_dc_error(int dc, const char *e) { (void)dc; fprintf(stderr,"[DC] Error: %s\n",e); }

static void on_datachannel(int pc, int dc)
{
    (void)pc;
    g_dc = dc;
    printf("[PC] Incoming DataChannel id=%d\n", dc);
    rtcSetOpenCallback(dc,    on_dc_open);
    rtcSetMessageCallback(dc, on_dc_message);
    rtcSetClosedCallback(dc,  on_dc_closed);
    rtcSetErrorCallback(dc,   on_dc_error);
}

static void on_local_description(int pc, const char *sdp, const char *type)
{
    (void)pc; (void)type;
    strncpy(g_local_sdp, sdp, sizeof(g_local_sdp)-1);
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
}

static void on_ice_state(int pc, rtcIceState st)
{
    (void)pc;
    const char *s[]={"NEW","CHECKING","CONNECTED","COMPLETED","FAILED","DISCONNECTED","CLOSED"};
    printf("[ICE] -> %s\n", s[(int)st]);
}

int main(int argc, char *argv[])
{
    if (argc < 2 || (strcmp(argv[1],"offer") && strcmp(argv[1],"answer"))) {
        fprintf(stderr, "Usage: %s offer|answer\n", argv[0]); return 1;
    }
    g_role = strcmp(argv[1],"answer") == 0 ? 1 : 0;
    printf("[*] Role: %s\n", g_role ? "ANSWERER" : "OFFERER");

    rtcInitLogger(RTC_LOG_WARNING, NULL);

    rtcConfiguration cfg;
    memset(&cfg, 0, sizeof(cfg));
    const char *stun = "stun:stun.l.google.com:19302";
    cfg.iceServers = &stun;
    cfg.iceServersCount = 1;

    g_pc = rtcCreatePeerConnection(&cfg);
    if (g_pc < 0) { fprintf(stderr,"PeerConnection failed\n"); return 1; }

    rtcSetLocalDescriptionCallback(g_pc,      on_local_description);
    rtcSetGatheringStateChangeCallback(g_pc,  on_gathering_state);
    rtcSetStateChangeCallback(g_pc,           on_state_change);
    rtcSetIceStateChangeCallback(g_pc,        on_ice_state);

    if (g_role == 0) {
        g_dc = rtcCreateDataChannel(g_pc, "chat");
        if (g_dc < 0) { fprintf(stderr,"DataChannel failed\n"); return 1; }
        rtcSetOpenCallback(g_dc,    on_dc_open);
        rtcSetMessageCallback(g_dc, on_dc_message);
        rtcSetClosedCallback(g_dc,  on_dc_closed);
        rtcSetErrorCallback(g_dc,   on_dc_error);

        rtcSetLocalDescription(g_pc, "offer");
        printf("[*] Gathering...\n");
        while (!g_gathering_done) usleep(100000);

        printf("\n=== COPY OFFER SDP TO ANSWERER ===\n%s=================================\n", g_local_sdp);

        char remote[16384] = {0};
        read_sdp("Paste ANSWER SDP from answerer:", remote, sizeof(remote));
        rtcSetRemoteDescription(g_pc, remote, "answer");
    } else {
        rtcSetDataChannelCallback(g_pc, on_datachannel);

        char remote[16384] = {0};
        read_sdp("Paste OFFER SDP from offerer:", remote, sizeof(remote));
        rtcSetRemoteDescription(g_pc, remote, "offer");

        rtcSetLocalDescription(g_pc, "answer");
        printf("[*] Gathering...\n");
        while (!g_gathering_done) usleep(100000);

        printf("\n=== COPY ANSWER SDP TO OFFERER ===\n%s==================================\n", g_local_sdp);
    }

    printf("\n[*] Type messages and Enter to send. Ctrl+C to quit.\n\n");
    char input[512];
    while (fgets(input, sizeof(input), stdin)) {
        input[strcspn(input,"\n")] = '\0';
        if (g_dc >= 0 && strlen(input) > 0)
            rtcSendMessage(g_dc, input, (int)strlen(input));
    }

    rtcDeleteDataChannel(g_dc);
    rtcDeletePeerConnection(g_pc);
    rtcCleanup();
    return 0;
}
