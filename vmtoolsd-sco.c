/* vmtoolsd-sco — minimal VMware Tools daemon for SCO OpenServer 5.
 *
 * Provides:
 *   - Time sync (settimeofday from host)
 *   - Heartbeat (host shows "Tools Running")
 *   - Power op handling (host-initiated halt / reboot / suspend)
 *   - Hook scripts
 *
 * Run as root, single binary, no dependencies.
 *
 * Hook scripts (run if they exist and are +x):
 *   /usr/local/etc/vmtoolsd/halt        before halt
 *   /usr/local/etc/vmtoolsd/reboot      before reboot
 *   /usr/local/etc/vmtoolsd/suspend     before suspend
 *   /usr/local/etc/vmtoolsd/resume      after resume
 *   /usr/local/etc/vmtoolsd/poweron     on daemon start
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <syslog.h>

/* ------------------------- VMware backdoor ------------------------- */

#define BDOOR_MAGIC                 0x564D5868u
#define BDOOR_PORT                  0x5658u
#define BDOOR_CMD_GETVERSION        10
#define BDOOR_CMD_GETTIME           23
#define BDOOR_CMD_MESSAGE           30
#define BDOOR_CMD_GETTIMEFULL       46

#define MSG_TYPE_OPEN               0
#define MSG_TYPE_SENDSIZE           1
#define MSG_TYPE_SENDPAYLOAD        2
#define MSG_TYPE_RECVSIZE           3
#define MSG_TYPE_RECVPAYLOAD        4
#define MSG_TYPE_RECVSTATUS         5
#define MSG_TYPE_CLOSE              6

#define MSG_STATUS_SUCCESS          0x0001
#define MSG_STATUS_DORECV           0x0002

#define TCLO_PROTO                  0x4F4C4354u  /* 'TCLO' — host-to-guest cmds */
#define RPCI_PROTO                  0x49435052u  /* 'RPCI' — guest-to-host cmds */
#define GUESTMSG_FLAG_COOKIE        0x80000000u

/* All backdoor I/O goes through one assembly helper (bdoor.s).
 * Six registers in/out via a struct — sidesteps GCC 3.4's inline-asm cap. */
struct bdoor_regs {
    unsigned int eax, ebx, ecx, edx, esi, edi;
};
extern void bdoor_call(struct bdoor_regs *r);

#define HOOK_DIR "/usr/local/etc/vmtoolsd"

/* rpcin.c backs off while idle; its maxDelay is 10 ticks of 10ms. */
#define MAX_DELAY_MS 100

/* ------------------------- TCLO channel ------------------------- */

typedef struct {
    unsigned int id;
    unsigned int cookie_high;
    unsigned int cookie_low;
} channel_t;

static int verbose = 0;

static void log_line(const char *fmt, ...) {
    va_list ap;
    char buf[512];
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (verbose) fprintf(stderr, "vmtoolsd: %s\n", buf);
    syslog(LOG_INFO, "%s", buf);
}

static int in_vmware(void) {
    unsigned int eax = BDOOR_MAGIC, ebx = 0, ecx = BDOOR_CMD_GETVERSION;
    unsigned int edx = BDOOR_PORT, esi = 0;
    {
        struct bdoor_regs r = { eax, ebx, ecx, edx, esi, 0 };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx; esi = r.esi;
    }
    return ebx == BDOOR_MAGIC;
}

/* Open a backdoor message channel with the given protocol.
 * On the OPEN call, ESI/EDI return the cookie pair. */
static int channel_open(channel_t *chan, unsigned int proto) {
    int tried_no_cookie = 0;

retry:
    {
        struct bdoor_regs r;
        r.eax = BDOOR_MAGIC;
        r.ebx = proto | (tried_no_cookie ? 0 : GUESTMSG_FLAG_COOKIE);
        r.ecx = (MSG_TYPE_OPEN << 16) | BDOOR_CMD_MESSAGE;
        r.edx = BDOOR_PORT;
        r.esi = 0;
        r.edi = 0;
        bdoor_call(&r);
        if (!(r.ecx & (MSG_STATUS_SUCCESS << 16))) {
            if (!tried_no_cookie) {
                tried_no_cookie = 1;
                goto retry;
            }
            log_line("channel open failed (proto=0x%08x)", proto);
            return -1;
        }
        chan->id          = (r.edx >> 16) & 0xFFFFu;
        chan->cookie_high = r.esi;
        chan->cookie_low  = r.edi;
    }
    if (proto == TCLO_PROTO) log_line("channel opened: id=0x%04x", chan->id);
    return 0;
}

static void channel_close(channel_t *chan) {
    unsigned int eax = BDOOR_MAGIC, ebx = 0;
    unsigned int ecx = (MSG_TYPE_CLOSE << 16) | BDOOR_CMD_MESSAGE;
    unsigned int edx = (chan->id << 16) | BDOOR_PORT;
    {
        struct bdoor_regs r = { eax, ebx, ecx, edx, chan->cookie_high, chan->cookie_low };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx;
    }
}

/* Returns: 1 if msg retrieved, 0 if no msg, -1 on error. */
static int channel_recv(channel_t *chan, char *buf, size_t bufsize,
                        size_t *out_len) {
    unsigned int eax, ebx, ecx, edx;
    size_t msg_size, i, remain;

    /* RECVSIZE */
    eax = BDOOR_MAGIC; ebx = 0;
    ecx = (MSG_TYPE_RECVSIZE << 16) | BDOOR_CMD_MESSAGE;
    edx = (chan->id << 16) | BDOOR_PORT;
    {
        struct bdoor_regs r = { eax, ebx, ecx, edx, chan->cookie_high, chan->cookie_low };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx;
    }

    if (!(ecx & (MSG_STATUS_SUCCESS << 16))) return -1;
    if (!(ecx & (MSG_STATUS_DORECV << 16)))  return 0;

    msg_size = ebx;
    if (msg_size + 1 > bufsize) {
        log_line("incoming message too big (%lu bytes)", (unsigned long)msg_size);
        return -1;
    }

    /* RECVPAYLOAD — 4 bytes per call. */
    i = 0;
    while (i < msg_size) {
        eax = BDOOR_MAGIC;
        ebx = MSG_STATUS_SUCCESS;
        ecx = (MSG_TYPE_RECVPAYLOAD << 16) | BDOOR_CMD_MESSAGE;
        edx = (chan->id << 16) | BDOOR_PORT;
        {
        struct bdoor_regs r = { eax, ebx, ecx, edx, chan->cookie_high, chan->cookie_low };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx;
    }
        if (!(ecx & (MSG_STATUS_SUCCESS << 16))) return -1;

        remain = msg_size - i;
        if (remain >= 4) {
            buf[i++] = (char)(ebx & 0xff);
            buf[i++] = (char)((ebx >> 8) & 0xff);
            buf[i++] = (char)((ebx >> 16) & 0xff);
            buf[i++] = (char)((ebx >> 24) & 0xff);
        } else {
            if (remain >= 1) buf[i++] = (char)(ebx & 0xff);
            if (remain >= 2) buf[i++] = (char)((ebx >> 8) & 0xff);
            if (remain >= 3) buf[i++] = (char)((ebx >> 16) & 0xff);
        }
    }
    buf[msg_size] = '\0';
    *out_len = msg_size;

    /* RECVSTATUS — ack full receipt. */
    eax = BDOOR_MAGIC; ebx = MSG_STATUS_SUCCESS;
    ecx = (MSG_TYPE_RECVSTATUS << 16) | BDOOR_CMD_MESSAGE;
    edx = (chan->id << 16) | BDOOR_PORT;
    {
        struct bdoor_regs r = { eax, ebx, ecx, edx, chan->cookie_high, chan->cookie_low };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx;
    }
    if (!(ecx & (MSG_STATUS_SUCCESS << 16))) return -1;
    return 1;
}

static int channel_send(channel_t *chan, const char *buf, size_t len) {
    unsigned int eax, ebx, ecx, edx, word;
    size_t i, remain;

    /* SENDSIZE */
    eax = BDOOR_MAGIC; ebx = (unsigned int)len;
    ecx = (MSG_TYPE_SENDSIZE << 16) | BDOOR_CMD_MESSAGE;
    edx = (chan->id << 16) | BDOOR_PORT;
    {
        struct bdoor_regs r = { eax, ebx, ecx, edx, chan->cookie_high, chan->cookie_low };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx;
    }
    if (!(ecx & (MSG_STATUS_SUCCESS << 16))) return -1;

    /* SENDPAYLOAD */
    i = 0;
    while (i < len) {
        word = 0;
        remain = len - i;
        if (remain >= 4) {
            word = (unsigned char)buf[i]
                 | ((unsigned char)buf[i+1] << 8)
                 | ((unsigned char)buf[i+2] << 16)
                 | ((unsigned char)buf[i+3] << 24);
            i += 4;
        } else {
            if (remain >= 1) word |= (unsigned char)buf[i];
            if (remain >= 2) word |= ((unsigned char)buf[i+1] << 8);
            if (remain >= 3) word |= ((unsigned char)buf[i+2] << 16);
            i += remain;
        }

        eax = BDOOR_MAGIC; ebx = word;
        ecx = (MSG_TYPE_SENDPAYLOAD << 16) | BDOOR_CMD_MESSAGE;
        edx = (chan->id << 16) | BDOOR_PORT;
        {
        struct bdoor_regs r = { eax, ebx, ecx, edx, chan->cookie_high, chan->cookie_low };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx;
    }
        if (!(ecx & (MSG_STATUS_SUCCESS << 16))) return -1;
    }
    return 0;
}

/* ------------------------- RPCI (guest->host) ------------------------- */

/* Open a one-shot RPCI channel, send `cmd`, capture the host's reply, close.
 * NUL terminator of `cmd` is NOT counted in the wire length — the VMX
 * expects "tools.capability.foo " (trailing space, no NUL) for the
 * NOVAL-form capability advertisements; see open-vm-tools 2010.03.20
 * services/vmtoolsd/toolsRpc.c (TOOLS_CAP_OLD_NOVAL branch).
 * Reply convention: "1 <ok>" or "0 <error>". */
static int rpci_send_n(const char *cmd, size_t cmdlen);

static int rpci_send_one(const char *cmd) {
    return rpci_send_n(cmd, strlen(cmd));
}

static int rpci_send_n(const char *cmd, size_t cmdlen) {
    channel_t rch;
    char reply[256];
    size_t rlen = 0;
    int tries, got = 0;

    if (channel_open(&rch, RPCI_PROTO) != 0) {
        log_line("rpci open failed for: %s", cmd);
        return -1;
    }
    if (channel_send(&rch, cmd, cmdlen) != 0) {
        log_line("rpci send failed for: %s", cmd);
        channel_close(&rch);
        return -1;
    }
    for (tries = 0; tries < 20; tries++) {
        int r = channel_recv(&rch, reply, sizeof reply, &rlen);
        if (r > 0) { got = 1; break; }
        if (r < 0) break;
        usleep(10000);
    }
    channel_close(&rch);
    if (got) {
        log_line("rpci [%s] -> [%.*s]", cmd,
                 (int)(rlen > 80 ? 80 : rlen), reply);
        return (reply[0] == '1') ? 0 : -1;
    }
    log_line("rpci [%s] -> (no reply)", cmd);
    return -1;
}

/* Send the trailing-space-no-NUL capability strings.
 * The VMX expects this exact wire form for TOOLS_CAP_OLD_NOVAL caps;
 * see open-vm-tools 2010.03.20 lib/rpcOut/rpcout.c. */
static void send_capabilities(void) {
    rpci_send_one("tools.capability.statechange ");
    rpci_send_one("tools.capability.softpowerop_retry ");
    rpci_send_one("tools.capability.guest_conf_directory " HOOK_DIR);
}

/* Per ToolsCoreCheckReset() in services/vmtoolsd/toolsRpc.c, after each
 * `reset` the guest must announce the unified-loop capability so the host
 * routes Set_Option / OS_Halt / OS_Reboot etc. over THIS TCLO channel
 * instead of looking for a separate legacy "vmware-guestd" channel.
 * Workstation 17 is strict about this — without it, soft power-ops are
 * silently dropped and the host falls back to ACPI. */
static void post_reset_announcements(void) {
    rpci_send_one("vmx.capability.unified_loop toolbox");
    rpci_send_one("log toolbox: Version: vmtoolsd-sco");
}

/* Capabilities_Register response: re-advertise caps and tools type/version,
 * matching modern ToolsCoreRpcCapReg() in toolsRpc.c.
 *
 * Try `tools.set.versiontype <ver> <type>` first (modern path, tells the
 * host this is an OVT-style daemon). On older hosts that don't recognise
 * versiontype, fall back to the legacy `tools.set.version <ver>`.
 *
 * version = TOOLS_VERSION_UNMANAGED (0x7fffffff = 2147483647)
 * type    = TOOLS_TYPE_OVT          (4)  — open-vm-tools build identifier */
static void handle_capabilities_register(void) {
    send_capabilities();
    if (rpci_send_one("tools.set.versiontype 2147483647 4") != 0) {
        log_line("versiontype unsupported, falling back to set.version");
        rpci_send_one("tools.set.version 2147483647");
    }
}

/* ------------------------- Time sync ------------------------- */

static int sync_time(void) {
    unsigned int eax, ebx, ecx, edx, esi;
    time_t host_sec;
    long host_usec;
    struct timeval tv;
    struct timezone tz;
    unsigned long long us;

    eax = BDOOR_MAGIC; ebx = 0; ecx = BDOOR_CMD_GETTIMEFULL;
    edx = BDOOR_PORT; esi = 0;
    {
        struct bdoor_regs r = { eax, ebx, ecx, edx, esi, 0 };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx; esi = r.esi;
    }
    if (eax != BDOOR_MAGIC) {
        us = ((unsigned long long)esi << 32) | edx;
        host_sec = (time_t)(us / 1000000ULL);
        host_usec = (long)(us % 1000000ULL);
    } else {
        eax = BDOOR_MAGIC; ebx = 0; ecx = BDOOR_CMD_GETTIME;
        edx = BDOOR_PORT; esi = 0;
        {
        struct bdoor_regs r = { eax, ebx, ecx, edx, esi, 0 };
        bdoor_call(&r);
        eax = r.eax; ebx = r.ebx; ecx = r.ecx; edx = r.edx; esi = r.esi;
    }
        host_sec = (time_t)eax;
        host_usec = (long)ebx;
        if (host_usec < 0 || host_usec >= 1000000) host_usec = 0;
    }

    tv.tv_sec = host_sec;
    tv.tv_usec = host_usec;
    memset(&tz, 0, sizeof(tz));
    if (settimeofday(&tv, &tz) != 0) {
        log_line("settimeofday failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* ------------------------- Hook scripts ------------------------- */

static void run_hook(const char *name) {
    char path[256];
    pid_t pid;
    int status;
    snprintf(path, sizeof path, "%s/%s", HOOK_DIR, name);
    if (access(path, X_OK) != 0) return;
    log_line("running hook: %s", path);
    pid = fork();
    if (pid == 0) {
        execl(path, path, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        waitpid(pid, &status, 0);
    }
}

/* ------------------------- Power ops ------------------------- */

static volatile int stop_flag = 0;

/* After accepting a state-change request the guest must report the outcome, or
 * the VMX waits 30 seconds and logs "Timed out waiting for state change
 * status", never completing the operation: it is this report, not the halt
 * itself, that lets the host finish a Shut Down Guest and power the VM off.
 *
 * Per services/plugins/powerOps/powerOps.c::PowerOpsStateChangeDone the message
 * is "tools.os.statechange.status <success> <state>", sent with strlen + 1 so
 * the NUL goes on the wire, and it is sent BEFORE the shutdown is performed.
 * States are from lib/include/vmware/guestrpc/powerops.h:
 * NONE 0, HALT 1, REBOOT 2, POWERON 3, RESUME 4, SUSPEND 5. */
#define STATECHANGE_HALT     1
#define STATECHANGE_REBOOT   2
#define STATECHANGE_POWERON  3
#define STATECHANGE_RESUME   4
#define STATECHANGE_SUSPEND  5

static void statechange_done(int state) {
    char msg[64];
    sprintf(msg, "tools.os.statechange.status 1 %d", state);
    rpci_send_n(msg, strlen(msg) + 1);
}

static void do_halt(void) {
    pid_t pid;
    log_line("host requested halt");
    run_hook("halt");
    statechange_done(STATECHANGE_HALT);
    pid = fork();
    if (pid == 0) {
        execl("/etc/shutdown", "shutdown", "-y", "-g0", "-i0", (char *)NULL);
        execl("/sbin/shutdown", "shutdown", "-h", "now", (char *)NULL);
        _exit(127);
    }
    /* Do NOT set stop_flag here. dispatch() has queued the "OK " reply and the
     * loop sends it on the next iteration, so exiting now means the host never
     * receives the acknowledgement: it logs "Unable to send state change 1:
     * RPC error", never learns the soft halt succeeded, and so never powers the
     * VM off. Upstream keeps the daemon running and lets init take it down,
     * which also keeps the heartbeat alive so the host can watch the guest
     * stop. /etc/shutdown will SIGTERM us at run level 0. */
}

static void do_reboot(void) {
    pid_t pid;
    log_line("host requested reboot");
    run_hook("reboot");
    statechange_done(STATECHANGE_REBOOT);
    pid = fork();
    if (pid == 0) {
        execl("/etc/shutdown", "shutdown", "-y", "-g0", "-i6", (char *)NULL);
        execl("/sbin/shutdown", "shutdown", "-r", "now", (char *)NULL);
        _exit(127);
    }
    /* Do NOT set stop_flag here. dispatch() has queued the "OK " reply and the
     * loop sends it on the next iteration, so exiting now means the host never
     * receives the acknowledgement: it logs "Unable to send state change 1:
     * RPC error", never learns the soft halt succeeded, and so never powers the
     * VM off. Upstream keeps the daemon running and lets init take it down,
     * which also keeps the heartbeat alive so the host can watch the guest
     * stop. /etc/shutdown will SIGTERM us at run level 0. */
}

static void do_suspend(void) {
    log_line("host requested suspend");
    run_hook("suspend");
}

static void do_resume(void) {
    log_line("host signalled resume");
    run_hook("resume");
    sync_time();
}

/* ------------------------- Message dispatch ------------------------- */

/* Diagnostic: dump a Vix_1_Relayed_Command message in hex so we can decode
 * which VIX opcode the host is sending. Format observed:
 *   Vix_1_Relayed_Command "<token>"\0<VixCommandRequestHeader><body>
 * The header is packed; opCode lives at offset 23 of the binary part:
 *   0  magic u32      | 4  msgVersion u16 | 6  totalLen u32  | 10 hdrLen u32
 *   14 bodyLen u32    | 18 credLen u32    | 22 commonFlags u8
 *   23 opCode u32     | 27 reqFlags u32   | ...
 */
static void dump_vix(const char *msg, size_t mlen) {
    size_t i, bin_start;
    unsigned char b[4];
    unsigned int opcode;
    char hex[1024];
    char *p = hex;

    /* Skip past `Vix_1_Relayed_Command "..." \0` to the binary header. */
    for (i = 0; i < mlen && msg[i] != '"'; i++) ;
    if (i >= mlen) return;
    for (i++; i < mlen && msg[i] != '"'; i++) ;
    if (i >= mlen) return;
    /* now at second `"`, then NUL, then binary */
    i++;
    while (i < mlen && msg[i] == '\0') i++;
    bin_start = i;
    if (mlen < bin_start + 27) {
        log_line("vix: msg too short to contain header (%lu bytes)",
                 (unsigned long)mlen);
        return;
    }
    b[0] = (unsigned char)msg[bin_start + 23];
    b[1] = (unsigned char)msg[bin_start + 24];
    b[2] = (unsigned char)msg[bin_start + 25];
    b[3] = (unsigned char)msg[bin_start + 26];
    opcode = b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24);
    log_line("vix opcode: %u (0x%x)", opcode, opcode);

    /* Hex-dump the first 96 bytes of the binary header for diagnostics. */
    for (i = 0; i < 96 && bin_start + i < mlen && (p - hex) < (int)(sizeof hex - 4); i++) {
        sprintf(p, "%02x ", (unsigned char)msg[bin_start + i]);
        p += 3;
    }
    *p = '\0';
    log_line("vix hex: %s", hex);
}

/* Reply for VIX Relayed_Command (Vix_1_Relayed_Command, opcode 62 =
 * VIX_COMMAND_GET_TOOLS_STATE): TCLO "OK " prefix + VIX body
 * "<vix_err_int64> <errno> <base64_payload>" + trailing NUL.
 *
 * The body's payload is a base64-encoded VixPropertyList per
 * lib/foundryMsg/foundryPropertyListCommon.c::VixPropertyList_Serialize().
 * Each property: ID(4 LE) | Type(4 LE) | ValueLen(4 LE) | Value.
 * Types: INTEGER=1, STRING=2, BOOL=3 (1 byte value).
 *
 * Critical note from modern open-vm-tools commit be211ff
 * (services/plugins/vix/vixTools.c::VixToolsSetAPIEnabledProperties):
 *
 *    "If the client side doesn't see an ENABLED property for an API it
 *    knows about, it assumes the tools are out-of-date, and returns
 *    the appropriate error."
 *
 * SCO 2010 vmtools (8.4.x) doesn't send these BOOL ENABLED properties.
 * Workstation 17 (2022) sees that absence and categorizes us as
 * OutOfDate, refusing graceful shutdown. We send all 29 ENABLED flags
 * as FALSE — presence alone marks us as modern-era tools, false values
 * say "feature unsupported" rather than "tools missing entirely".
 *
 * 569-byte buffer = 10 core props + 29 BOOL ENABLED flags.
 * Generated by /home/paul/sco-compile/gen_vix_state.py. */
static const char VIX_REPLY_OK_PROPLIST[] =
    "OK 0 0 "
    "lxEAAAIAAAAVAAAAU0NPIE9wZW5TZXJ2ZXIgNS4wLjcAqBEAAAIAAAAHAAAAc2NvNTA3AJ8R"
    "AAACAAAADQAAAFZNd2FyZSBUb29scwCUEQAAAgAAAAUAAAA4OTAwAJkRAAACAAAACAAAAHNj"
    "b3N5c3YAlREAAAEAAAAEAAAAAwAAAJYRAAABAAAABAAAAAEAAACYEQAAAgAAAAEAAAAAywAA"
    "AAIAAAAFAAAAL3RtcACnEQAAAQAAAAQAAAAgAAAAvBEAAAMAAAABAAAAAL0RAAADAAAAAQAA"
    "AAC+EQAAAwAAAAEAAAAAvxEAAAMAAAABAAAAAMARAAADAAAAAQAAAADBEQAAAwAAAAEAAAAA"
    "whEAAAMAAAABAAAAAMMRAAADAAAAAQAAAADEEQAAAwAAAAEAAAAAxREAAAMAAAABAAAAAMYR"
    "AAADAAAAAQAAAADHEQAAAwAAAAEAAAAAyBEAAAMAAAABAAAAAMkRAAADAAAAAQAAAADKEQAA"
    "AwAAAAEAAAAAyxEAAAMAAAABAAAAAMwRAAADAAAAAQAAAADNEQAAAwAAAAEAAAAAzhEAAAMA"
    "AAABAAAAAM8RAAADAAAAAQAAAADQEQAAAwAAAAEAAAAA0REAAAMAAAABAAAAANIRAAADAAAA"
    "AQAAAADTEQAAAwAAAAEAAAAA1BEAAAMAAAABAAAAANURAAADAAAAAQAAAADWEQAAAwAAAAEA"
    "AAAA1xEAAAMAAAABAAAAANgRAAADAAAAAQAAAAA=";
/* sizeof includes the NUL terminator that the wire format requires. */

/* DIAGNOSTIC 14 Dec 2026: the host rejects the full property-list reply with
 * "VMAutomation: Invalid string received over Guest RPC in
 * OnBackdoorCallReturns" and VIX_E_INVALID_ARG, and the TCLO channel then
 * errors out. Because a state-change request (OS_Halt) issued into that dead
 * window is lost, this is what stops host-initiated shutdown.
 *
 * Short reply used to test whether the length of the property-list reply is
 * itself the fault: VIX_OK, errno 0, empty property list. */
static const char VIX_REPLY_OK_EMPTY[] = "OK 0 0 ";

/* dispatch() fills *out_buf / *out_len with the bytes to send back over
 * TCLO. Most handlers reply with a plain string (NUL not counted), but
 * VIX requires the NUL — hence the explicit length out-parameter. */
static void dispatch(const char *msg, size_t mlen,
                     const char **out_buf, size_t *out_len) {
    const char *r;

    if (strncmp(msg, "Vix_1_Relayed_Command", 21) == 0) {
        *out_buf = VIX_REPLY_OK_EMPTY;
        /* TEST: strlen, not sizeof. Every other reply omits the NUL; sending
         * it here may mis-frame the host's next message and kill the channel. */
        *out_len = sizeof VIX_REPLY_OK_EMPTY - 1;
        return;
    }
    if (strncmp(msg, "ping", 4) == 0)            r = "OK ";
    else if (strncmp(msg, "reset", 5) == 0) {
        /* Mirrors ToolsCoreCheckReset(): on every reset, re-announce
         * unified_loop so the host keeps routing soft power-ops to us. */
        post_reset_announcements();
        r = "OK ATR toolbox";
    }
    else if (strncmp(msg, "Capabilities_Register", 21) == 0) {
        handle_capabilities_register();
        r = "OK ";
    }
    else if (strncmp(msg, "Set_Option", 10) == 0)  r = "OK ";
    else if (strncmp(msg, "OS_Halt", 7) == 0 ||
             strncmp(msg, "OS_PowerOff", 11) == 0) {
        do_halt();
        r = "OK ";
    }
    else if (strncmp(msg, "OS_Reboot", 9) == 0) {
        do_reboot();
        r = "OK ";
    }
    else if (strncmp(msg, "OS_Suspend", 10) == 0) {
        do_suspend();
        r = "OK ";
    }
    else if (strncmp(msg, "OS_Resume", 9) == 0) {
        do_resume();
        r = "OK ";
    }
    else r = "OK ";

    *out_buf = r;
    *out_len = strlen(r);
    (void)mlen;
}

/* ------------------------- Main loop ------------------------- */

static void on_term(int sig) { (void)sig; stop_flag = 1; }

static void usage(void) {
    fprintf(stderr,
        "Usage: vmtoolsd-sco [-v] [-i N] [-f] [-h]\n"
        "  -v   Verbose (also log to stderr)\n"
        "  -i N Time-sync interval in seconds (default 60)\n"
        "  -f   Foreground (don't daemonize)\n"
        "  -h   Help\n");
}

int main(int argc, char **argv) {
    channel_t chan;
    char buf[16384];
    int interval = 60;
    int foreground = 0;
    int i, r;
    time_t last_sync = 0;
    time_t now;
    size_t mlen;
    pid_t pid;
    const char *reply;
    size_t reply_len;
    unsigned long delay;
    int reopen_wait = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-v") == 0) verbose = 1;
        else if (strcmp(argv[i], "-f") == 0) foreground = 1;
        else if (strcmp(argv[i], "-h") == 0) { usage(); return 0; }
        else if (strcmp(argv[i], "-i") == 0 && i+1 < argc) {
            interval = atoi(argv[++i]);
            if (interval < 5) interval = 5;
        } else { usage(); return 1; }
    }

    if (!in_vmware()) {
        fprintf(stderr, "vmtoolsd-sco: not running inside a VMware VM\n");
        return 2;
    }

    openlog("vmtoolsd-sco", LOG_PID, LOG_DAEMON);

    if (!foreground) {
        pid = fork();
        if (pid > 0) return 0;
        if (pid < 0) { perror("fork"); return 3; }
        setsid();
        pid = fork();
        if (pid > 0) _exit(0);
        if (pid < 0) _exit(3);
        chdir("/");
        umask(0);
        close(0); close(1); close(2);
        open("/dev/null", O_RDWR);
        dup(0); dup(0);
    }

    signal(SIGTERM, on_term);
    signal(SIGINT,  on_term);
    signal(SIGCHLD, SIG_IGN);

    log_line("starting (interval=%d)", interval);
    run_hook("poweron");

    while (!stop_flag) {
        if (reopen_wait) {
            for (i = 0; i < 2 && !stop_flag; i++) sleep(1);
            reopen_wait = 0;
        }
        if (channel_open(&chan, TCLO_PROTO) != 0) {
            log_line("channel open failed, sleeping 30s");
            for (i = 0; i < 30 && !stop_flag; i++) sleep(1);
            continue;
        }

        /* No kickoff send here. Per lib/rpcIn/rpcin.c::RpcIn_start the channel
         * is opened with no pending result and mustSend set, and the loop's
         * first iteration performs the 0-byte send that announces the guest.
         * Sending here as well puts two sends back to back with no receive
         * between them, which the protocol refuses: the second fails and the
         * channel is torn down and reopened in a tight loop. */

        /* Per lib/rpcIn/rpcin.c::RpcInLoop, each iteration sends the PREVIOUS
         * result and only then receives the next request. The send is
         * unconditional: when there was no request the result is empty and a
         * 0-byte message goes out anyway, because (rpcin.c's own words) "this
         * is the only way to signal the existence of this guest application to
         * VMware". A loop that sends only after receiving something leaves the
         * host no window once the channel falls quiet, so a request the host
         * raises on its own account, a state change such as OS_Halt, fails
         * with "Unable to send state change 1: RPC error".
         *
         * rpcin.c also backs off exponentially while idle, up to maxDelay, and
         * drops straight back to no delay as soon as a request arrives. */
        reply = "";
        reply_len = 0;
        delay = 0;

        while (!stop_flag) {
            now = time(NULL);
            if (now - last_sync >= interval) {
                if (sync_time() == 0)
                    log_line("clock synced to host");
                last_sync = now;
            }

            /* Send the previous result, empty or not. */
            if (channel_send(&chan, reply, reply_len) != 0) {
                log_line("channel error on send, will reopen");
                channel_close(&chan);
                reopen_wait = 1;
                break;
            }
            reply = "";
            reply_len = 0;

            r = channel_recv(&chan, buf, sizeof buf, &mlen);
            if (r < 0) {
                log_line("channel error, will reopen");
                channel_close(&chan);
                reopen_wait = 1;
                break;
            }
            if (r > 0) {
                log_line("rpc in: %.*s", (int)(mlen > 80 ? 80 : mlen), buf);
                if (strncmp(buf, "Vix_1_Relayed_Command", 21) == 0)
                    dump_vix(buf, mlen);
                dispatch(buf, mlen, &reply, &reply_len);
                delay = 0;          /* busy: come straight back */
            } else {
                if (delay < MAX_DELAY_MS)
                    delay = delay ? (delay * 2) : 10;
                if (delay > MAX_DELAY_MS) delay = MAX_DELAY_MS;
            }

            if (delay) usleep(delay * 1000);
        }
    }

    channel_close(&chan);
    log_line("stopped");
    closelog();
    return 0;
}
