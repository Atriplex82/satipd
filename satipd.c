/* SAT>IP converter for an RTP multicast IPTV lineup.
 *
 * Exposes each RTP multicast channel on synthetic DVB-T, DVB-C and DVB-S/S2
 * frequencies. When a SAT>IP client tunes a frequency, this server
 * joins the corresponding stream and forwards its RTP packets over unicast
 * RTP/RTCP. It also advertises itself over SSDP and serves its description and
 * an importable satip.m3u.
 */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define RTSP_PORT 554
#define HTTP_PORT 8766
#define MAX_SESSIONS 8
#define MAX_PIDS 32
#define SESSION_TIMEOUT 60
#define RTCP_INTERVAL 0.2
/* Keep the device ID used by existing clients. */
#define DEVICE_UUID "uuid:frequenz-satip-0001"

struct channel {
    const char *name;
    unsigned int number;
    const char *group;
    unsigned short port;
    const char *source;
    unsigned int freq_khz;   /* DVB-T 8 MHz raster */
    unsigned int dvbc_khz;
    unsigned int dvbs_khz;
};

#include "satip_resources.h"

struct psi {
    int have_pat;
    int have_pmt;
    unsigned pmt_pid;
    unsigned pcr_pid;
    unsigned pids[MAX_PIDS];
    int npids;
};

struct session {
    int used;
    int rtsp_fd;
    char id[16];
    int channel;
    int system;
    int stream_id;
    int mcast_fd;
    int rtp_fd;
    int rtcp_fd;
    struct sockaddr_in client_rtp;
    struct sockaddr_in client_rtcp;
    int tcp_interleaved;
    int rtp_channel;
    int rtcp_channel;
    int playing;
    char pol[8];
    char sr[16];
    char bw[8];
    char tmode[8];
    char mtype[12];
    char gi[8];
    char fec[8];
    char msys[8];
    char pilot[8];
    char rolloff[8];
    time_t last_active;
    double last_rtcp;
    uint32_t ssrc;
    uint32_t timestamp;
    uint32_t packets;
    uint64_t octets;
    struct psi psi;
};

static const char *advertise_ip = NULL;
static int rtsp_port = RTSP_PORT;
static int http_port = HTTP_PORT;
static int ssdp_enabled = 1;
static volatile sig_atomic_t stopping = 0;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static struct session sessions[MAX_SESSIONS];
static int stream_channels[256];
static int stream_systems[256];
static int next_stream = 1;
static FILE *log_file = NULL;

enum { SYS_DVBT = 0, SYS_DVBC = 1, SYS_DVBS = 2 };

static void logmsg(const char *fmt, ...)
{
    va_list args;
    pthread_mutex_lock(&log_lock);
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    fflush(stderr);
    pthread_mutex_unlock(&log_lock);
}

static int send_all(int fd, const void *data, size_t size)
{
    const char *p = data;
    while (size) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static int parse_port(const char *text, int *value)
{
    char *end;
    long result = strtol(text, &end, 10);
    if (end == text || *end != '\0' || result < 1 || result > 65535) return -1;
    *value = (int)result;
    return 0;
}

static unsigned channel_frequency(const struct channel *channel, int system)
{
    if (system == SYS_DVBC) return channel->dvbc_khz;
    if (system == SYS_DVBS) return channel->dvbs_khz;
    return channel->freq_khz;
}

static int find_channel_by_frequency(int system, double mhz)
{
    if (!(mhz >= 0.0 && mhz <= 20000.0)) return -1;
    unsigned int khz = (unsigned int)(mhz * 1000.0 + 0.5);
    for (size_t i = 0; i < CHANNEL_COUNT; ++i)
        if (channel_frequency(&channels[i], system) == khz) return (int)i;
    return -1;
}

static int find_channel_by_number(int number)
{
    for (size_t i = 0; i < CHANNEL_COUNT; ++i)
        if ((int)channels[i].number == number) return (int)i;
    return -1;
}

static const char *query_value(const char *url, const char *name, char *out, size_t size)
{
    const char *start = strchr(url, '?');
    if (!start) return NULL;
    ++start;
    size_t keylen = strlen(name);
    while (*start) {
        const char *end = strpbrk(start, "&#");
        size_t len = end ? (size_t)(end - start) : strlen(start);
        if (len > keylen && start[keylen] == '=' && strncmp(start, name, keylen) == 0) {
            size_t vlen = len - keylen - 1;
            if (vlen >= size) vlen = size - 1;
            memcpy(out, start + keylen + 1, vlen);
            out[vlen] = '\0';
            return out;
        }
        if (!end) break;
        start = end + 1;
    }
    return NULL;
}

static int delivery_system(const char *url)
{
    char value[32];
    if (query_value(url, "msys", value, sizeof(value))) {
        if (!strcasecmp(value, "dvbc") || !strcasecmp(value, "dvbc2"))
            return SYS_DVBC;
        if (!strcasecmp(value, "dvbs") || !strcasecmp(value, "dvbs2"))
            return SYS_DVBS;
    }
    return SYS_DVBT;
}

static int channel_from_url(const char *url, const char *session_header, int *system_out)
{
    char value[128];
    int system = delivery_system(url);
    if (query_value(url, "freq", value, sizeof(value))) {
        int channel = find_channel_by_frequency(system, strtod(value, NULL));
        if (channel >= 0) {
            if (system_out) *system_out = system;
            return channel;
        }
    }
    if (query_value(url, "ch", value, sizeof(value))) {
        int channel = find_channel_by_number(atoi(value));
        if (channel >= 0) {
            if (system_out) *system_out = system;
            return channel;
        }
    }
    const char *stream = strstr(url, "stream=");
    if (stream) {
        int id = atoi(stream + 7);
        if (id > 0 && id < 256 && stream_channels[id] >= 0) {
            if (system_out) *system_out = stream_systems[id];
            return stream_channels[id];
        }
    }
    if (session_header) {
        const char *s = strstr(session_header, "stream=");
        if (s) {
            int id = atoi(s + 7);
            if (id > 0 && id < 256 && stream_channels[id] >= 0) {
                if (system_out) *system_out = stream_systems[id];
                return stream_channels[id];
            }
        }
    }
    if (system_out) *system_out = system;
    return -1;
}

static void copy_field(char *out, size_t size, const char *value)
{
    size_t length = strlen(value);
    if (length >= size) length = size - 1;
    memcpy(out, value, length);
    out[length] = '\0';
}

static void spec_modulation(const char *value, char *out, size_t size)
{
    if (strstr(value, "256")) copy_field(out, size, "qam256");
    else if (strstr(value, "128")) copy_field(out, size, "qam128");
    else if (strstr(value, "64")) copy_field(out, size, "qam64");
    else if (strstr(value, "32")) copy_field(out, size, "qam32");
    else if (strstr(value, "16")) copy_field(out, size, "qam16");
    else if (strstr(value, "8psk")) copy_field(out, size, "8psk");
    else if (strstr(value, "qpsk")) copy_field(out, size, "qpsk");
    else copy_field(out, size, value);
}

static void default_tuning(struct session *s, int system)
{
    copy_field(s->pol, sizeof(s->pol), system == SYS_DVBS ? "h" : "");
    if (system == SYS_DVBC)
        copy_field(s->sr, sizeof(s->sr), "6900");
    else if (system == SYS_DVBS)
        copy_field(s->sr, sizeof(s->sr), "22000");
    else
        s->sr[0] = '\0';
    copy_field(s->bw, sizeof(s->bw), "8");
    copy_field(s->tmode, sizeof(s->tmode), "8k");
    if (system == SYS_DVBC)
        copy_field(s->mtype, sizeof(s->mtype), "qam256");
    else if (system == SYS_DVBS)
        copy_field(s->mtype, sizeof(s->mtype), "qpsk");
    else
        copy_field(s->mtype, sizeof(s->mtype), "qam64");
    copy_field(s->gi, sizeof(s->gi), "14");
    copy_field(s->fec, sizeof(s->fec), "23");
    copy_field(s->msys, sizeof(s->msys),
               system == SYS_DVBC ? "dvbc" : system == SYS_DVBS ? "dvbs2" : "dvbt");
    copy_field(s->pilot, sizeof(s->pilot), "off");
    copy_field(s->rolloff, sizeof(s->rolloff), "0.35");
}

static void capture_tuning(struct session *s, const char *url, int system)
{
    char value[24];
    if (query_value(url, "pol", value, sizeof(value)))
        copy_field(s->pol, sizeof(s->pol), value);
    if (query_value(url, "sr", value, sizeof(value)))
        copy_field(s->sr, sizeof(s->sr), value);
    if (query_value(url, "bw", value, sizeof(value)))
        copy_field(s->bw, sizeof(s->bw), value);
    if (query_value(url, "tmode", value, sizeof(value)))
        copy_field(s->tmode, sizeof(s->tmode), value);
    if (query_value(url, "mtype", value, sizeof(value)))
        spec_modulation(value, s->mtype, sizeof(s->mtype));
    if (query_value(url, "gi", value, sizeof(value)))
        copy_field(s->gi, sizeof(s->gi), value);
    if (query_value(url, "fec", value, sizeof(value)))
        copy_field(s->fec, sizeof(s->fec), value);
    if (query_value(url, "msys", value, sizeof(value)))
        copy_field(s->msys, sizeof(s->msys), value);
    if (query_value(url, "plts", value, sizeof(value)))
        copy_field(s->pilot, sizeof(s->pilot), value);
    if (query_value(url, "ro", value, sizeof(value)))
        copy_field(s->rolloff, sizeof(s->rolloff), value);
    (void)system;
}

static int has_frequency(const char *url)
{
    char value[24];
    return query_value(url, "freq", value, sizeof(value)) != NULL;
}

/* ---------- RTP / MPEG-TS ---------- */

static size_t rtp_payload(const unsigned char *rtp, size_t size, size_t *offset)
{
    if (size < 12 || (rtp[0] >> 6) != 2) return 0;
    unsigned int type = rtp[1] & 127;
    if (type != 33 && type < 96) return 0;
    size_t start = 12 + 4 * (rtp[0] & 15);
    if (start > size) return 0;
    if (rtp[0] & 0x10) {
        if (size - start < 4) return 0;
        size_t words = ((size_t)rtp[start + 2] << 8) | rtp[start + 3];
        start += 4 + 4 * words;
        if (start > size) return 0;
    }
    if (rtp[0] & 0x20) {
        unsigned int padding = rtp[size - 1];
        if (!padding || padding > size - start) return 0;
        size -= padding;
    }
    if (size == start || (size - start) % 188 != 0) return 0;
    for (size_t i = start; i < size; i += 188)
        if (rtp[i] != 0x47) return 0;
    *offset = start;
    return size - start;
}

static void add_pid(struct psi *psi, unsigned pid)
{
    if (pid > 0x1fff) return;
    for (int i = 0; i < psi->npids; ++i)
        if (psi->pids[i] == pid) return;
    if (psi->npids < MAX_PIDS) psi->pids[psi->npids++] = pid;
}

static void parse_pat(struct psi *psi, const unsigned char *section, size_t len)
{
    if (len < 12 || section[0] != 0x00) return;
    unsigned section_length = ((section[1] & 0x0f) << 8) | section[2];
    if (section_length < 8 || section_length + 3 > len) return;
    unsigned offset = 8;
    unsigned end = 3 + section_length - 4; /* exclude CRC */
    while (offset + 4 <= end) {
        unsigned program = (section[offset] << 8) | section[offset + 1];
        unsigned pid = ((section[offset + 2] & 0x1f) << 8) | section[offset + 3];
        if (program != 0) {
            psi->pmt_pid = pid;
            psi->have_pat = 1;
            add_pid(psi, 0);
            add_pid(psi, pid);
            return;
        }
        offset += 4;
    }
}

static void parse_pmt(struct psi *psi, const unsigned char *section, size_t len)
{
    if (len < 12 || section[0] != 0x02) return;
    unsigned section_length = ((section[1] & 0x0f) << 8) | section[2];
    if (section_length + 3 > len || section_length < 13) return;
    psi->pcr_pid = ((section[8] & 0x1f) << 8) | section[9];
    unsigned info_length = ((section[10] & 0x0f) << 8) | section[11];
    unsigned offset = 12 + info_length;
    unsigned end = 3 + section_length - 4; /* exclude CRC */
    while (offset + 5 <= end) {
        unsigned pid = ((section[offset + 1] & 0x1f) << 8) | section[offset + 2];
        unsigned es_length = ((section[offset + 3] & 0x0f) << 8) | section[offset + 4];
        add_pid(psi, pid);
        offset += 5 + es_length;
    }
    add_pid(psi, psi->pcr_pid);
    psi->have_pmt = 1;
    add_pid(psi, 0);
    add_pid(psi, psi->pmt_pid);
}

static void parse_ts(struct session *s, const unsigned char *ts, size_t size)
{
    for (size_t i = 0; i + 188 <= size; i += 188) {
        const unsigned char *packet = ts + i;
        if (packet[0] != 0x47) continue;
        int start = (packet[1] & 0x40) != 0;
        unsigned pid = ((packet[1] & 0x1f) << 8) | packet[2];
        int adaptation = (packet[3] & 0x30) >> 4;
        unsigned offset = 4;
        if (adaptation == 2) continue;
        if (adaptation == 3) offset += 1 + packet[4];
        if (offset >= 188) continue;
        const unsigned char *payload = packet + offset;
        size_t payload_size = 188 - offset;
        if ((packet[3] & 0x10) && payload_size) {
            unsigned pointer = payload[0];
            if (1u + pointer > payload_size) continue;
            payload += 1 + pointer;
            payload_size -= 1 + pointer;
        }
        if (!start || payload_size < 3) continue;
        if (pid == 0 && s->psi.pmt_pid == 0) parse_pat(&s->psi, payload, payload_size);
        else if (pid == s->psi.pmt_pid && !s->psi.have_pmt)
            parse_pmt(&s->psi, payload, payload_size);
    }
}

/* ---------- RTCP ---------- */

static size_t build_pids(struct session *s, char *out, size_t size)
{
    size_t used = 0;
    if (!s->psi.npids) return (size_t)snprintf(out, size, "0");
    for (int i = 0; i < s->psi.npids && used + 12 < size; ++i)
        used += (size_t)snprintf(out + used, size - used, "%s%u",
                                 used ? "," : "", s->psi.pids[i]);
    return used;
}

static void put32(unsigned char *p, uint32_t value)
{
    p[0] = (unsigned char)(value >> 24);
    p[1] = (unsigned char)(value >> 16);
    p[2] = (unsigned char)(value >> 8);
    p[3] = (unsigned char)value;
}

static double monotonic_now(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static int build_rtcp(struct session *s, unsigned char *packet, size_t size)
{
    char pids[256], status[512];
    build_pids(s, pids, sizeof(pids));
    const struct channel *channel = &channels[s->channel];
    double freq = channel_frequency(channel, s->system) / 1000.0;
    int locked = s->packets != 0;
    const char *format;
    int slen;
    int level = locked ? 240 : 0, lock = locked ? 1 : 0, quality = locked ? 15 : 0;
    if (s->system == SYS_DVBC) {
        format = "ver=1.1;tuner=1,%d,%d,%d,%.2f,,%s,%s,%s,,,,;pids=%s";
        slen = snprintf(status, sizeof(status), format, level, lock, quality,
                        freq, s->msys, s->mtype, s->sr, pids);
    } else if (s->system == SYS_DVBS) {
        format = "ver=1.0;src=1;tuner=1,%d,%d,%d,%.2f,%s,%s,%s,%s,%s,%s,%s;pids=%s";
        slen = snprintf(status, sizeof(status), format, level, lock, quality,
                        freq, s->pol, s->msys, s->mtype, s->pilot, s->rolloff,
                        s->sr, s->fec, pids);
    } else {
        format = "ver=1.1;tuner=1,%d,%d,%d,%.2f,%s,%s,%s,%s,%s,%s,,,;pids=%s";
        slen = snprintf(status, sizeof(status), format, level, lock, quality,
                        freq, s->bw, s->msys, s->tmode, s->mtype, s->gi, s->fec,
                        pids);
    }
    if (slen < 0) return 0;
    size_t status_len = (size_t)slen;
    if (status_len > sizeof(status) - 1) status_len = sizeof(status) - 1;

    size_t off = 0;
    if (size < 28) return 0;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t ntp = ((uint64_t)(now.tv_sec + 2208988800u) << 32) |
                   (uint32_t)((double)now.tv_nsec * 4294967296.0 / 1e9);
    unsigned char *sr = packet;
    sr[0] = 0x80;
    sr[1] = 200;
    sr[2] = 0;
    sr[3] = 6;
    put32(sr + 4, s->ssrc);
    put32(sr + 8, (uint32_t)(ntp >> 32));
    put32(sr + 12, (uint32_t)ntp);
    put32(sr + 16, s->timestamp);
    put32(sr + 20, s->packets);
    put32(sr + 24, (uint32_t)s->octets);
    off += 28;

    const char cname[] = "satipd@converter";
    size_t cname_len = sizeof(cname) - 1;
    size_t sdes_body = 4 + 2 + cname_len + 1;
    size_t sdes_padded = (sdes_body + 3) & ~(size_t)3;
    if (off + 4 + sdes_padded > size) return (int)off;
    unsigned char *sdes = packet + off;
    size_t sdes_words = (4 + sdes_padded) / 4 - 1;
    sdes[0] = 0x81;
    sdes[1] = 202;
    sdes[2] = (unsigned char)(sdes_words >> 8);
    sdes[3] = (unsigned char)sdes_words;
    put32(sdes + 4, s->ssrc);
    sdes[8] = 1;
    sdes[9] = (unsigned char)cname_len;
    memcpy(sdes + 10, cname, cname_len);
    memset(sdes + 10 + cname_len, 0, (4 + sdes_padded) - (10 + cname_len));
    off += 4 + sdes_padded;

    size_t app_data = 12 + status_len;
    size_t app_padded = (app_data + 3) & ~(size_t)3;
    size_t app_bytes = 4 + app_padded;
    if (off + app_bytes > size) return (int)off;
    unsigned char *app = packet + off;
    size_t app_words = app_bytes / 4 - 1;
    app[0] = 0x80;
    app[1] = 204;
    app[2] = (unsigned char)(app_words >> 8);
    app[3] = (unsigned char)app_words;
    put32(app + 4, 0);
    memcpy(app + 8, "SES1", 4);
    app[12] = 0;
    app[13] = 0;
    app[14] = (unsigned char)(status_len >> 8);
    app[15] = (unsigned char)status_len;
    memcpy(app + 16, status, status_len);
    memset(app + 16 + status_len, 0, app_padded - app_data);
    off += app_bytes;
    return (int)off;
}

static void send_rtcp(struct session *s)
{
    unsigned char packet[1400];
    int length = build_rtcp(s, packet, sizeof(packet));
    if (length <= 0) return;
    if (s->tcp_interleaved) {
        unsigned char header[4];
        header[0] = '$';
        header[1] = (unsigned char)s->rtcp_channel;
        header[2] = (unsigned char)(length >> 8);
        header[3] = (unsigned char)length;
        if (send_all(s->rtsp_fd, header, 4) == 0)
            send_all(s->rtsp_fd, packet, (size_t)length);
    } else if (s->rtcp_fd >= 0) {
        sendto(s->rtcp_fd, packet, (size_t)length, 0,
               (struct sockaddr *)&s->client_rtcp, sizeof(s->client_rtcp));
    }
}

/* ---------- sessions ---------- */

static struct session *allocate_session(void)
{
    for (int i = 0; i < MAX_SESSIONS; ++i) {
        if (!sessions[i].used) {
            memset(&sessions[i], 0, sizeof(sessions[i]));
            sessions[i].used = 1;
            sessions[i].channel = -1;
            sessions[i].mcast_fd = -1;
            sessions[i].rtp_fd = -1;
            sessions[i].rtcp_fd = -1;
            sessions[i].last_active = time(NULL);
            default_tuning(&sessions[i], SYS_DVBT);
            snprintf(sessions[i].id, sizeof(sessions[i].id), "%08X",
                     (unsigned)(time(NULL) ^ (getpid() << 8) ^ (i * 7919u)));
            return &sessions[i];
        }
    }
    return NULL;
}

static struct session *session_by_id(const char *id)
{
    if (!id) return NULL;
    for (int i = 0; i < MAX_SESSIONS; ++i)
        if (sessions[i].used && strncmp(sessions[i].id, id, strlen(sessions[i].id)) == 0)
            return &sessions[i];
    return NULL;
}

static void stop_stream(struct session *s)
{
    if (s->mcast_fd >= 0) {
        close(s->mcast_fd);
        s->mcast_fd = -1;
    }
    s->playing = 0;
}

static void free_session(struct session *s)
{
    if (!s || !s->used) return;
    stop_stream(s);
    if (s->rtp_fd >= 0) close(s->rtp_fd);
    if (s->rtcp_fd >= 0) close(s->rtcp_fd);
    if (s->rtsp_fd >= 0) close(s->rtsp_fd);
    s->used = 0;
}

static int join_channel(struct session *s)
{
    const struct channel *channel = &channels[s->channel];
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int one = 1, buffer = 1024 * 1024;
    struct sockaddr_in dest = { .sin_family = AF_INET,
                                .sin_port = htons(channel->port) };
    inet_pton(AF_INET, channel->group, &dest.sin_addr);
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        bind(fd, (struct sockaddr *)&dest, sizeof(dest)) < 0) {
        close(fd);
        return -1;
    }
    if (*channel->source) {
        struct ip_mreq_source membership = { .imr_multiaddr = dest.sin_addr };
        inet_pton(AF_INET, channel->source, &membership.imr_sourceaddr);
        membership.imr_interface.s_addr = htonl(INADDR_ANY);
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP,
                       &membership, sizeof(membership)) < 0) {
            close(fd);
            return -1;
        }
    } else {
        struct ip_mreq membership = { .imr_multiaddr = dest.sin_addr,
                                      .imr_interface.s_addr = htonl(INADDR_ANY) };
        if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                       &membership, sizeof(membership)) < 0) {
            close(fd);
            return -1;
        }
    }
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    return fd;
}

/* ---------- RTSP ---------- */

static void reply(int fd, const char *cseq, const char *session, const char *extra,
                  int code, const char *status, const char *type,
                  const char *body, int body_len)
{
    char header[1024];
    int n = snprintf(header, sizeof(header),
                     "RTSP/1.0 %d %s\r\nCSeq: %s\r\n", code, status,
                     cseq ? cseq : "0");
    if (session && *session)
        n += snprintf(header + n, sizeof(header) - (size_t)n,
                      "Session: %s;timeout=%d\r\n", session, SESSION_TIMEOUT);
    if (extra) n += snprintf(header + n, sizeof(header) - (size_t)n, "%s", extra);
    if (type) n += snprintf(header + n, sizeof(header) - (size_t)n,
                            "Content-Type: %s\r\n", type);
    if (body_len >= 0)
        n += snprintf(header + n, sizeof(header) - (size_t)n,
                      "Content-Length: %d\r\n", body_len);
    n += snprintf(header + n, sizeof(header) - (size_t)n, "\r\n");
    if (send_all(fd, header, (size_t)n) < 0) return;
    if (body && body_len > 0) send_all(fd, body, (size_t)body_len);
}

static void handle_describe(struct session *s, const char *url, const char *cseq)
{
    int system = SYS_DVBT;
    int has_freq = has_frequency(url);
    int channel = channel_from_url(url, NULL, &system);
    char value[64];
    if (query_value(url, "stream", value, sizeof(value))) {
        int id = atoi(value);
        if (id > 0 && id < 256 && stream_channels[id] >= 0) {
            channel = stream_channels[id];
            system = stream_systems[id];
        }
    }
    if (channel < 0) {
        if (has_freq) {
            /* This scan frequency is not part of our lineup. */
            reply(s->rtsp_fd, cseq, NULL, NULL, 404, "Not Found", NULL, NULL, -1);
            return;
        }
        if (s->channel >= 0) {
            channel = s->channel;
            system = s->system;
        } else {
            /* Root/control DESCRIBE: return a valid default SDP. */
            channel = 0;
            system = SYS_DVBT;
        }
    }
    int id = next_stream++ & 255;
    if (id == 0) id = next_stream++ & 255;
    stream_channels[id] = channel;
    stream_systems[id] = system;
    s->channel = channel;
    s->system = system;
    s->stream_id = id;
    if (has_freq) default_tuning(s, system);
    capture_tuning(s, url, system);

    const struct channel *ch = &channels[channel];
    const char *format;
    if (system == SYS_DVBC)
        format = "ver=1.1;tuner=1,240,1,15,%.2f,,%s,%s,%s,,,,;pids=0";
    else if (system == SYS_DVBS)
        format = "ver=1.0;src=1;tuner=1,240,1,15,%.2f,%s,%s,%s,%s,%s,%s,%s;pids=0";
    else
        format = "ver=1.1;tuner=1,240,1,15,%.2f,%s,%s,%s,%s,%s,%s,,,;pids=0";
    char fmtp[256];
    double frequency = channel_frequency(ch, system) / 1000.0;
    if (system == SYS_DVBC)
        snprintf(fmtp, sizeof(fmtp), format, frequency, s->msys, s->mtype, s->sr);
    else if (system == SYS_DVBS)
        snprintf(fmtp, sizeof(fmtp), format, frequency, s->pol, s->msys,
                 s->mtype, s->pilot, s->rolloff, s->sr, s->fec);
    else
        snprintf(fmtp, sizeof(fmtp), format, frequency, s->bw, s->msys,
                 s->tmode, s->mtype, s->gi, s->fec);
    char body[1024];
    int length = snprintf(body, sizeof(body),
                          "v=0\r\n"
                          "o=- %u %u IN IP4 %s\r\n"
                          "s=SatIPServer:1 1\r\n"
                          "t=0 0\r\n"
                          "m=video 0 RTP/AVP 33\r\n"
                          "c=IN IP4 %s\r\n"
                          "a=control:stream=%d\r\n"
                          "a=fmtp:33 %s\r\n"
                          "a=sendonly\r\n",
                          (unsigned)time(NULL), (unsigned)getpid(), advertise_ip,
                          advertise_ip, id, fmtp);
    char extra[256];
    snprintf(extra, sizeof(extra), "Content-Base: rtsp://%s:%d/\r\n",
             advertise_ip, rtsp_port);
    reply(s->rtsp_fd, cseq, NULL, extra, 200, "OK",
          "application/sdp", body, length);
}

static int open_udp_pair(int *rtp_fd, int *rtcp_fd, int *rtp_port_out, int *rtcp_port_out)
{
    for (unsigned port = 50000; port < 60000; port += 2) {
        int rtp = socket(AF_INET, SOCK_DGRAM, 0);
        int rtcp = socket(AF_INET, SOCK_DGRAM, 0);
        if (rtp < 0 || rtcp < 0) {
            if (rtp >= 0) close(rtp);
            if (rtcp >= 0) close(rtcp);
            return -1;
        }
        struct sockaddr_in addr = { .sin_family = AF_INET,
                                    .sin_port = htons((unsigned short)port) };
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(rtp, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            close(rtp);
            close(rtcp);
            continue;
        }
        addr.sin_port = htons((unsigned short)(port + 1));
        if (bind(rtcp, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            close(rtp);
            close(rtcp);
            continue;
        }
        *rtp_fd = rtp;
        *rtcp_fd = rtcp;
        *rtp_port_out = (int)port;
        *rtcp_port_out = (int)port + 1;
        return 0;
    }
    return -1;
}

static void handle_setup(struct session *s, const char *url, const char *cseq,
                         const char *transport)
{
    int system = s->system;
    int channel = channel_from_url(url, NULL, &system);
    if (channel < 0 && s->channel >= 0) {
        channel = s->channel;
        system = s->system;
    }
    if (channel < 0) {
        reply(s->rtsp_fd, cseq, NULL, NULL, 404, "Not Found", NULL, NULL, -1);
        return;
    }
    s->channel = channel;
    s->system = system;
    if (has_frequency(url)) default_tuning(s, system);
    capture_tuning(s, url, system);

    if (strstr(transport, "TCP") || strstr(transport, "interleaved")) {
        int rtp = 0, rtcp = 1;
        const char *inter = strstr(transport, "interleaved=");
        if (inter) sscanf(inter + 12, "%d-%d", &rtp, &rtcp);
        s->tcp_interleaved = 1;
        s->rtp_channel = rtp;
        s->rtcp_channel = rtcp;
        char extra[128];
        snprintf(extra, sizeof(extra),
                 "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d\r\n", rtp, rtcp);
        reply(s->rtsp_fd, cseq, s->id, extra, 200, "OK", NULL, NULL, -1);
        return;
    }

    int cp1 = 0, cp2 = 0;
    const char *cp = strstr(transport, "client_port=");
    if (cp) sscanf(cp + 12, "%d-%d", &cp1, &cp2);
    if (cp1 <= 0) {
        reply(s->rtsp_fd, cseq, NULL, NULL, 461, "Unsupported Transport",
              NULL, NULL, -1);
        return;
    }
    if (s->rtp_fd >= 0) { close(s->rtp_fd); s->rtp_fd = -1; }
    if (s->rtcp_fd >= 0) { close(s->rtcp_fd); s->rtcp_fd = -1; }
    int sp1 = 0, sp2 = 0;
    if (open_udp_pair(&s->rtp_fd, &s->rtcp_fd, &sp1, &sp2) < 0) {
        reply(s->rtsp_fd, cseq, NULL, NULL, 500, "Internal Server Error",
              NULL, NULL, -1);
        return;
    }
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    if (getpeername(s->rtsp_fd, (struct sockaddr *)&peer, &plen) == 0) {
        s->client_rtp = peer;
        s->client_rtp.sin_port = htons((unsigned short)cp1);
        s->client_rtcp = peer;
        s->client_rtcp.sin_port = htons((unsigned short)(cp2 ? cp2 : cp1 + 1));
    }
    char extra[256];
    snprintf(extra, sizeof(extra),
             "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08X\r\n",
             cp1, cp2 ? cp2 : cp1 + 1, sp1, sp2, (unsigned)0x46524551u);
    reply(s->rtsp_fd, cseq, s->id, extra, 200, "OK", NULL, NULL, -1);
}

static void handle_play(struct session *s, const char *cseq, const char *url)
{
    int system = s->system;
    int channel = channel_from_url(url, NULL, &system);
    if (channel >= 0) {
        if (s->playing && (channel != s->channel || system != s->system))
            stop_stream(s);
        if (channel != s->channel || system != s->system) {
            memset(&s->psi, 0, sizeof(s->psi));
            s->packets = 0;
            s->octets = 0;
            s->ssrc = 0;
            s->timestamp = 0;
        }
        s->channel = channel;
        s->system = system;
        if (has_frequency(url)) default_tuning(s, system);
        capture_tuning(s, url, system);
    }
    if (s->channel < 0) {
        reply(s->rtsp_fd, cseq, NULL, NULL, 404, "Not Found", NULL, NULL, -1);
        return;
    }
    if (s->mcast_fd < 0) {
        s->mcast_fd = join_channel(s);
        if (s->mcast_fd < 0) {
            reply(s->rtsp_fd, cseq, s->id, NULL, 503, "Service Unavailable",
                  NULL, NULL, -1);
            return;
        }
    }
    memset(&s->psi, 0, sizeof(s->psi));
    s->playing = 1;
    s->last_active = time(NULL);
    reply(s->rtsp_fd, cseq, s->id, "Range: npt=0.000-\r\n", 200, "OK",
          NULL, NULL, -1);
}

static void handle_request(struct session *s, char *request)
{
    char *line_end = strstr(request, "\r\n");
    if (!line_end) return;
    *line_end = '\0';
    char method[16] = "", url[1024] = "";
    if (sscanf(request, "%15s %1023s", method, url) < 1) return;
    char cseq[32] = "", transport[256] = "", session_id[64] = "";
    for (char *line = line_end + 2; line && *line;) {
        char *next = strstr(line, "\r\n");
        if (next) *next = '\0';
        if (strncasecmp(line, "CSeq:", 5) == 0)
            snprintf(cseq, sizeof(cseq), "%s", line + 5);
        else if (strncasecmp(line, "Transport:", 10) == 0)
            snprintf(transport, sizeof(transport), "%s", line + 10);
        else if (strncasecmp(line, "Session:", 8) == 0)
            snprintf(session_id, sizeof(session_id), "%s", line + 8);
        if (!next) break;
        line = next + 2;
    }
    char *cseq_trim = cseq;
    while (*cseq_trim == ' ') ++cseq_trim;
    logmsg("RTSP %s %s", method, url);
    while (strlen(session_id) && (session_id[strlen(session_id) - 1] == ' ' ||
           session_id[strlen(session_id) - 1] == ';'))
        session_id[strlen(session_id) - 1] = '\0';
    struct session *wanted = session_by_id(session_id);
    if (wanted && wanted != s && wanted->rtsp_fd != s->rtsp_fd) {
        /* Keep the connection's session authoritative. */
        wanted = NULL;
    }
    s->last_active = time(NULL);

    if (strcmp(method, "OPTIONS") == 0) {
        reply(s->rtsp_fd, cseq_trim, s->used ? s->id : NULL,
              "Public: OPTIONS, DESCRIBE, SETUP, PLAY, TEARDOWN, GET_PARAMETER\r\n",
              200, "OK", NULL, NULL, -1);
    } else if (strcmp(method, "DESCRIBE") == 0) {
        handle_describe(s, url, cseq_trim);
    } else if (strcmp(method, "SETUP") == 0) {
        handle_setup(s, url, cseq_trim, transport);
    } else if (strcmp(method, "PLAY") == 0) {
        handle_play(s, cseq_trim, url);
    } else if (strcmp(method, "PAUSE") == 0) {
        stop_stream(s);
        reply(s->rtsp_fd, cseq_trim, s->id, NULL, 200, "OK", NULL, NULL, -1);
    } else if (strcmp(method, "TEARDOWN") == 0) {
        reply(s->rtsp_fd, cseq_trim, s->id, NULL, 200, "OK", NULL, NULL, -1);
        free_session(s);
    } else if (strcmp(method, "GET_PARAMETER") == 0) {
        reply(s->rtsp_fd, cseq_trim, s->id, NULL, 200, "OK", NULL, NULL, -1);
    } else {
        reply(s->rtsp_fd, cseq_trim, s->id, NULL, 501, "Not Implemented",
              NULL, NULL, -1);
    }
}

static void forward_rtp(struct session *s, const unsigned char *packet, size_t size)
{
    if (size < 12) return;
    s->ssrc = ((uint32_t)packet[4] << 24) | ((uint32_t)packet[5] << 16) |
              ((uint32_t)packet[6] << 8) | packet[7];
    s->timestamp = ((uint32_t)packet[8] << 24) | ((uint32_t)packet[9] << 16) |
                   ((uint32_t)packet[10] << 8) | packet[11];
    s->packets++;
    s->octets += size;
    size_t offset;
    size_t payload = rtp_payload(packet, size, &offset);
    if (payload) parse_ts(s, packet + offset, payload);
    if (s->tcp_interleaved) {
        unsigned char header[4] = { '$', (unsigned char)s->rtp_channel,
                                    (unsigned char)(size >> 8), (unsigned char)size };
        if (send_all(s->rtsp_fd, header, 4) == 0)
            send_all(s->rtsp_fd, packet, size);
    } else if (s->rtp_fd >= 0) {
        sendto(s->rtp_fd, packet, size, 0,
               (struct sockaddr *)&s->client_rtp, sizeof(s->client_rtp));
    }
}

/* ---------- HTTP ---------- */

static char *build_playlist(void)
{
    size_t size = sizeof("#EXTM3U\n");
    for (size_t i = 0; i < CHANNEL_COUNT; ++i)
        size += strlen(channels[i].name) + 256;
    char *out = malloc(size);
    if (!out) return NULL;
    size_t used = (size_t)snprintf(out, size, "#EXTM3U\n");
    for (size_t i = 0; i < CHANNEL_COUNT; ++i) {
        const struct channel *ch = &channels[i];
        used += (size_t)snprintf(out + used, size - used,
                                 "#EXTINF:0,%u. %s\n"
                                 "#EXTVLCOPT:network-caching=1000\n"
                                 "rtsp://%s:%d/?src=1&freq=%.2f&msys=dvbc&sr=6900"
                                 "&mtype=256qam&specinv=0&pids=0\n",
                                 ch->number, ch->name, advertise_ip, rtsp_port,
                                 ch->dvbc_khz / 1000.0);
    }
    return out;
}

static void build_description(char *out, size_t size)
{
    snprintf(out, size,
             "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
             "<root xmlns=\"urn:schemas-upnp-org:device-1-0\" "
             "xmlns:satip=\"urn:ses-com:satip\">\n"
             "<specVersion><major>1</major><minor>0</minor></specVersion>\n"
             "<device>\n"
             "<deviceType>urn:ses-com:device:SatIPServer:1</deviceType>\n"
             "<friendlyName>IPTV SAT&gt;IP Converter</friendlyName>\n"
             "<manufacturer>satipd</manufacturer>\n"
             "<modelDescription>IPTV to SAT&gt;IP gateway</modelDescription>\n"
             "<modelName>satipd</modelName>\n"
             "<modelNumber>1.0</modelNumber>\n"
             "<serialNumber>1</serialNumber>\n"
             "<UDN>" DEVICE_UUID "</UDN>\n"
             "<satip:X_SATIPCAP>dvbt-1,dvbc-1,dvbs2-1</satip:X_SATIPCAP>\n"
             "<satip:X_SATIPM3U>http://%s:%d/satip.m3u</satip:X_SATIPM3U>\n"
             "</device>\n</root>\n",
             advertise_ip, http_port);
}

static void http_client(int client)
{
    char request[2048];
    struct sockaddr_in peer;
    socklen_t peer_len = sizeof(peer);
    if (getpeername(client, (struct sockaddr *)&peer, &peer_len) == 0)
        logmsg("HTTP request from %s", inet_ntoa(peer.sin_addr));
    ssize_t n = recv(client, request, sizeof(request) - 1, 0);
    if (n <= 0) { close(client); return; }
    request[n] = '\0';
    char method[16], path[1024];
    if (sscanf(request, "%15s %1023s", method, path) < 2) { close(client); return; }
    logmsg("HTTP %s %s", method, path);
    char description[1024];
    char *playlist = NULL;
    const char *body = description;
    const char *type = "text/plain";
    const char *status = "200 OK";
    if (strcmp(path, "/description.xml") == 0) {
        build_description(description, sizeof(description));
        type = "text/xml; charset=utf-8";
    } else if (strcmp(path, "/satip.m3u") == 0 || strcmp(path, "/") == 0) {
        playlist = build_playlist();
        if (playlist) {
            body = playlist;
            type = "audio/x-mpegurl";
        } else {
            body = "internal server error\n";
            status = "500 Internal Server Error";
        }
    } else {
        body = "not found\n";
        status = "404 Not Found";
    }
    size_t length = strlen(body);
    char header[256];
    int h = snprintf(header, sizeof(header),
                     "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Connection: close\r\n\r\n", status, type, length);
    send_all(client, header, (size_t)h);
    send_all(client, body, length);
    free(playlist);
    close(client);
}

static int http_listener(void)
{
    int server = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = htons((unsigned short)http_port) };
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (server < 0 ||
        setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        bind(server, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(server, 8) < 0) {
        logmsg("SAT>IP HTTP: bind %d failed: %s", http_port, strerror(errno));
        if (server >= 0) close(server);
        return -1;
    }
    return server;
}

static void *http_thread(void *arg)
{
    int server = *(int *)arg;
    while (!stopping) {
        int client = accept(server, NULL, NULL);
        if (client < 0) continue;
        http_client(client);
    }
    close(server);
    return NULL;
}

/* ---------- SSDP ---------- */

static void *ssdp_thread(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return NULL;
    int one = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in local = { .sin_family = AF_INET };
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(1900);
    if (bind(sock, (struct sockaddr *)&local, sizeof(local)) < 0) {
        logmsg("SAT>IP SSDP: port 1900 unavailable: %s", strerror(errno));
        close(sock);
        return NULL;
    }
    struct ip_mreq mreq;
    inet_pton(AF_INET, "239.255.255.250", &mreq.imr_multiaddr);
    inet_pton(AF_INET, advertise_ip, &mreq.imr_interface);
    if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) < 0) {
        logmsg("SAT>IP SSDP: multicast join failed: %s", strerror(errno));
        close(sock);
        return NULL;
    }
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &mreq.imr_interface,
               sizeof(mreq.imr_interface));
    unsigned char ttl = 2;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    unsigned char loop = 1;
    setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    struct timeval timeout = { .tv_sec = 1 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    logmsg("SAT>IP SSDP on %s", advertise_ip);

    const char *type = "urn:ses-com:device:SatIPServer:1";
    const char *usn = DEVICE_UUID "::urn:ses-com:device:SatIPServer:1";
    char message[1024];
    time_t last = 0;
    while (!stopping) {
        unsigned char buffer[2048];
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        ssize_t n = recvfrom(sock, buffer, sizeof(buffer) - 1, 0,
                             (struct sockaddr *)&from, &fromlen);
        if (n > 0) {
            buffer[n] = '\0';
            if (strstr((char *)buffer, "M-SEARCH")) {
                char st[160] = "";
                char *line = strtok((char *)buffer, "\r\n");
                while (line) {
                    if (strncasecmp(line, "ST:", 3) == 0) {
                        char *value = line + 3;
                        while (*value == ' ') ++value;
                        snprintf(st, sizeof(st), "%s", value);
                        break;
                    }
                    line = strtok(NULL, "\r\n");
                }
                if (strcmp(st, "ssdp:all") == 0 || strcmp(st, type) == 0) {
                    logmsg("SSDP M-SEARCH from %s ST %s", inet_ntoa(from.sin_addr), st);
                    int len = snprintf(message, sizeof(message),
                                       "HTTP/1.1 200 OK\r\n"
                                       "CACHE-CONTROL: max-age=1800\r\nEXT:\r\n"
                                       "LOCATION: http://%s:%d/description.xml\r\n"
                                       "SERVER: Linux/3.10 UPnP/1.0 Frequenz/1.0\r\n"
                                       "ST: %s\r\nUSN: %s\r\n\r\n",
                                       advertise_ip, http_port, type, usn);
                    sendto(sock, message, (size_t)len, 0,
                           (struct sockaddr *)&from, fromlen);
                }
            }
        }
        if (time(NULL) - last >= 5) {
            int len = snprintf(message, sizeof(message),
                               "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
                               "CACHE-CONTROL: max-age=1800\r\n"
                               "LOCATION: http://%s:%d/description.xml\r\n"
                               "NT: %s\r\nNTS: ssdp:alive\r\n"
                               "SERVER: Linux/3.10 UPnP/1.0 Frequenz/1.0\r\n"
                               "USN: %s\r\n\r\n", advertise_ip, http_port, type, usn);
            struct sockaddr_in multicast;
            multicast.sin_family = AF_INET;
            multicast.sin_port = htons(1900);
            inet_pton(AF_INET, "239.255.255.250", &multicast.sin_addr);
            sendto(sock, message, (size_t)len, 0,
                   (struct sockaddr *)&multicast, sizeof(multicast));
            last = time(NULL);
        }
    }
    close(sock);
    return NULL;
}

/* ---------- main ---------- */

static void on_signal(int sig)
{
    (void)sig;
    stopping = 1;
}

static char *default_ip(void)
{
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) < 0) return NULL;
    char *result = NULL;
    for (struct ifaddrs *item = list; item; item = item->ifa_next) {
        if (!item->ifa_addr || item->ifa_addr->sa_family != AF_INET) continue;
        if (!(item->ifa_flags & IFF_UP) || (item->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_in *addr = (struct sockaddr_in *)item->ifa_addr;
        result = strdup(inet_ntoa(addr->sin_addr));
        if (result) break;
    }
    freeifaddrs(list);
    return result;
}

int main(int argc, char **argv)
{
    int background = 0;
    int wait_for_network = 0;
    const char *log_path = NULL;
    const char *usage = "Usage: satipd [--start] [--ip ADDRESS] [--log FILE] "
                        "[--wait-for-network] [--rtsp-port N] [--http-port N] [--no-ssdp]\n";
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0) {
            fputs(usage, stdout);
            return 0;
        }
        if (strcmp(argv[i], "--start") == 0) background = 1;
        else if (strcmp(argv[i], "--wait-for-network") == 0) wait_for_network = 1;
        else if (strcmp(argv[i], "--ip") == 0 && i + 1 < argc) {
            struct in_addr address;
            advertise_ip = argv[++i];
            if (inet_pton(AF_INET, advertise_ip, &address) != 1) {
                fprintf(stderr, "satipd: invalid IPv4 address: %s\n", advertise_ip);
                return 2;
            }
        }
        else if (strcmp(argv[i], "--log") == 0 && i + 1 < argc) log_path = argv[++i];
        else if (strcmp(argv[i], "--rtsp-port") == 0 && i + 1 < argc) {
            if (parse_port(argv[++i], &rtsp_port) < 0) {
                fputs(usage, stderr);
                return 2;
            }
        } else if (strcmp(argv[i], "--http-port") == 0 && i + 1 < argc) {
            if (parse_port(argv[++i], &http_port) < 0) {
                fputs(usage, stderr);
                return 2;
            }
        } else if (strcmp(argv[i], "--no-ssdp") == 0) ssdp_enabled = 0;
        else {
            fputs(usage, stderr);
            return 2;
        }
    }
    if (log_path) {
        log_file = fopen(log_path, "a");
        if (log_file) {
            dup2(fileno(log_file), 1);
            dup2(fileno(log_file), 2);
        }
    }
    if (background && daemon(0, log_file != NULL) < 0) {
        perror("satipd: daemon");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    char *owned_ip = NULL;
    if (!advertise_ip) {
        owned_ip = default_ip();
        if (wait_for_network && !owned_ip)
            logmsg("SAT>IP waiting for a LAN IPv4 address");
        while (wait_for_network && !owned_ip && !stopping) {
            sleep(1);
            if (!stopping) owned_ip = default_ip();
        }
        if (stopping) {
            free(owned_ip);
            return 0;
        }
        advertise_ip = owned_ip ? owned_ip : "127.0.0.1";
    }
    for (int i = 0; i < 256; ++i) {
        stream_channels[i] = -1;
        stream_systems[i] = SYS_DVBT;
    }

    int listener = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_port = htons((unsigned short)rtsp_port) };
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (listener < 0 || setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
        bind(listener, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
        listen(listener, 8) < 0) {
        logmsg("SAT>IP RTSP: bind %d failed: %s", rtsp_port, strerror(errno));
        return 1;
    }
    int flags = fcntl(listener, F_GETFL, 0);
    fcntl(listener, F_SETFL, flags | O_NONBLOCK);
    int http_server = http_listener();
    if (http_server < 0) {
        close(listener);
        free(owned_ip);
        return 1;
    }
    pthread_t http_tid, ssdp_tid;
    int error = pthread_create(&http_tid, NULL, http_thread, &http_server);
    if (error) {
        logmsg("SAT>IP HTTP: thread startup failed: %s", strerror(error));
        close(http_server);
        close(listener);
        free(owned_ip);
        return 1;
    }
    logmsg("SAT>IP RTSP listening on %s:%d, HTTP %d, SSDP %s",
           advertise_ip, rtsp_port, http_port, ssdp_enabled ? "on" : "off");
    if (ssdp_enabled) pthread_create(&ssdp_tid, NULL, ssdp_thread, NULL);

    while (!stopping) {
        struct pollfd fds[1 + MAX_SESSIONS * 2];
        int count = 0;
        fds[count].fd = listener;
        fds[count].events = POLLIN;
        fds[count++].revents = 0;
        for (int i = 0; i < MAX_SESSIONS; ++i) {
            if (!sessions[i].used) continue;
            fds[count].fd = sessions[i].rtsp_fd;
            fds[count].events = POLLIN;
            fds[count++].revents = 0;
            if (sessions[i].mcast_fd >= 0) {
                fds[count].fd = sessions[i].mcast_fd;
                fds[count].events = POLLIN;
                fds[count++].revents = 0;
            }
        }
        int ready = poll(fds, (nfds_t)count, 100);
        if (ready < 0 && errno != EINTR) break;
        for (int i = 0; i < count; ++i) {
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            if (fds[i].fd == listener) {
                int client = accept(listener, NULL, NULL);
                if (client < 0) continue;
                struct session *s = allocate_session();
                if (!s) { close(client); continue; }
                s->rtsp_fd = client;
                logmsg("RTSP connection %s", s->id);
                continue;
            }
            struct session *s = NULL;
            for (int j = 0; j < MAX_SESSIONS; ++j) {
                if (sessions[j].used &&
                    (sessions[j].rtsp_fd == fds[i].fd || sessions[j].mcast_fd == fds[i].fd)) {
                    s = &sessions[j];
                    break;
                }
            }
            if (!s) continue;
            if (fds[i].fd == s->rtsp_fd) {
                char request[8192];
                ssize_t n = recv(s->rtsp_fd, request, sizeof(request) - 1, 0);
                if (n <= 0) {
                    logmsg("RTSP closed %s", s->id);
                    free_session(s);
                    continue;
                }
                request[n] = '\0';
                handle_request(s, request);
            } else if (fds[i].fd == s->mcast_fd) {
                unsigned char packet[65536];
                ssize_t n = recv(s->mcast_fd, packet, sizeof(packet), 0);
                if (n > 0) forward_rtp(s, packet, (size_t)n);
            }
        }
        double now = monotonic_now();
        for (int i = 0; i < MAX_SESSIONS; ++i) {
            struct session *s = &sessions[i];
            if (!s->used || !s->playing) continue;
            if (now - s->last_rtcp >= RTCP_INTERVAL || s->last_rtcp == 0) {
                send_rtcp(s);
                s->last_rtcp = now;
            }
            if (time(NULL) - s->last_active > SESSION_TIMEOUT) {
                logmsg("RTSP session %s timed out", s->id);
                free_session(s);
            }
        }
    }
    for (int i = 0; i < MAX_SESSIONS; ++i)
        if (sessions[i].used) free_session(&sessions[i]);
    close(listener);
    logmsg("SAT>IP server stopped");
    free(owned_ip);
    return 0;
}
