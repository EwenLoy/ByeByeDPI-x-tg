/*
    dns_pump.c вЂ” DNS interception pump for ByeByeDPI x TG.

    Owns the TUN file descriptor, intercepts DNS traffic on port 53 (UDP and
    TCP, IPv4) and forwards it to a local DNSCrypt resolver (UDP wire format
    for both transports). All other packets are relayed to hev-socks5-tunnel
    through a SOCK_SEQPACKET socketpair, one IP packet per message, so the
    tunnel itself stays untouched.

    Fail-closed: while the pump runs, DNS leaves only through the resolver.
    If the resolver is unreachable, DNS fails (sessions are closed, no
    fallback path). IPv4 fragments are dropped, IPv6 is relayed as-is
    (documented v1 limitation).

    Checksum calculation, UDP reply building and DNS TCP framing algorithms
    are ported from InviZible Pro:

        This file is part of InviZible Pro.

        InviZible Pro is free software: you can redistribute it and/or modify
        it under the terms of the GNU General Public License as published by
        the Free Software Foundation, either version 3 of the License, or
        (at your option) any later version.

        InviZible Pro is distributed in the hope that it will be useful,
        but WITHOUT ANY WARRANTY; without even the implied warranty of
        MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
        GNU General Public License for more details.

        You should have received a copy of the GNU General Public License
        along with InviZible Pro.  If not, see <http://www.gnu.org/licenses/>.

        Copyright 2019-2026 by Garmatin Oleksandr invizible.soft@gmail.com
*/
#define _GNU_SOURCE 1

#include "dns_pump.h"

#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define LOG_TAG "DnsPump"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

#define DNS_PORT 53
#define DNS_HEADER_LEN 12
#define MAX_SESSIONS 1024
#define READ_BUF_SIZE 65536
#define PACKET_BUF_SIZE 65664 /* 20 + 60 + 8 + 65535 + margin */
#define SOCKETPAIR_BUF_SIZE (4 * 1024 * 1024)
#define UDP_TIMEOUT 15      /* seconds, InViZible UDP_TIMEOUT_53 */
#define TCP_INIT_TIMEOUT 20 /* seconds, InViZible TCP_INIT_TIMEOUT */
#define TCP_IDLE_TIMEOUT 300
#define TCP_CLOSE_TIMEOUT 20
#define TCP_DEFAULT_MSS 1460
#define TCP_ADV_WINDOW 65535
#define IPDEFTTL 64
#define EPOLL_POLL_MS 200

#define IPPROTO_ICMP_PUMP 1
#define IPPROTO_TCP_PUMP 6
#define IPPROTO_UDP_PUMP 17

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10
#define TH_URG 0x20

/* Packed header shapes; multi-byte fields stay in network byte order. */
struct pump_udphdr {
    uint16_t source;
    uint16_t dest;
    uint16_t len;
    uint16_t check;
} __attribute__((packed));

struct pump_tcphdr {
    uint16_t source;
    uint16_t dest;
    uint32_t seq;
    uint32_t ack_seq;
    uint8_t data_offset; /* byte 12: data offset in the high nibble */
    uint8_t flags;       /* byte 13: control bits */
    uint16_t window;
    uint16_t check;
    uint16_t urgent;
} __attribute__((packed));

struct pump_pseudo {
    uint32_t source;
    uint32_t destination;
    uint8_t zero;
    uint8_t protocol;
    uint16_t length;
} __attribute__((packed));

static uint16_t read_net16(const uint8_t *data) {
    return (uint16_t) ((uint16_t) data[0] << 8 | data[1]);
}

/* RFC 1071 checksum, scalar variant of InviZible Pro's calc_checksum. */
static uint16_t calc_checksum(uint32_t start, const uint8_t *buffer, size_t length) {
    uint32_t sum = start;
    while (length > 1) {
        uint16_t word;
        memcpy(&word, buffer, sizeof(word));
        sum += word;
        buffer += 2;
        length -= 2;
    }
    if (length > 0)
        sum += *buffer;
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t) sum;
}

/*
    DNS message inspection for logging. Best effort: read-only, bounded
    loops; malformed messages are skipped silently.
*/

static const char *dns_qtype_name(uint16_t type) {
    switch (type) {
    case 1:
        return "A";
    case 2:
        return "NS";
    case 5:
        return "CNAME";
    case 6:
        return "SOA";
    case 12:
        return "PTR";
    case 15:
        return "MX";
    case 16:
        return "TXT";
    case 28:
        return "AAAA";
    case 33:
        return "SRV";
    case 65:
        return "HTTPS";
    case 255:
        return "ANY";
    default:
        return NULL;
    }
}

static const char *dns_rcode_name(uint8_t rcode) {
    switch (rcode & 0x0F) {
    case 0:
        return "NOERROR";
    case 1:
        return "FORMERR";
    case 2:
        return "SERVFAIL";
    case 3:
        return "NXDOMAIN";
    case 4:
        return "NOTIMPL";
    case 5:
        return "REFUSED";
    default:
        return NULL;
    }
}

/*
    Writes a DNS name to out, following compression pointers. Returns the
    offset just past the name in the packet, or -1 on a malformed name.
    out may be NULL to only advance the offset.
*/
static long dns_read_name(const uint8_t *data, size_t datalen, size_t offset,
                          char *out, size_t outlen) {
    size_t pos = offset;
    size_t name_end = 0;
    int have_end = 0;
    size_t written = 0;
    int jumps = 0;

    if (out != NULL && outlen > 0)
        out[0] = '\0';

    for (;;) {
        if (pos >= datalen)
            return -1;
        uint8_t len = data[pos];
        if (len == 0) {
            pos += 1;
            if (!have_end) {
                name_end = pos;
                have_end = 1;
            }
            break;
        }
        if ((len & 0xC0) == 0xC0) {
            if (pos + 1 >= datalen)
                return -1;
            if (!have_end) {
                name_end = pos + 2;
                have_end = 1;
            }
            if (++jumps > 4)
                break;
            if (out != NULL && written > 0 && written + 1 < outlen)
                out[written++] = '.';
            pos = (size_t) (((len & 0x3F) << 8) | data[pos + 1]);
            continue;
        }
        if ((len & 0xC0) != 0)
            return -1; /* reserved label types */
        if (pos + 1 + (size_t) len > datalen)
            return -1;
        if (out != NULL) {
            if (written > 0 && written + 1 < outlen)
                out[written++] = '.';
            size_t copy = len;
            if (written + copy > outlen - 1)
                copy = outlen - 1 - written;
            memcpy(out + written, data + pos + 1, copy);
            written += copy;
            out[written] = '\0';
        }
        pos += 1 + len;
    }

    if (!have_end)
        return -1;
    return (long) name_end;
}

/* Formats the question section as "name TYPE" into out. Returns 0 on success. */
static int dns_format_question(const uint8_t *data, size_t datalen, char *out, size_t outlen) {
    if (datalen < DNS_HEADER_LEN || read_net16(data + 4) < 1)
        return -1;

    char name[128];
    long end = dns_read_name(data, datalen, DNS_HEADER_LEN, name, sizeof(name));
    if (end < 0)
        return -1;

    size_t offset = (size_t) end;
    if (offset + 4 > datalen)
        return -1;

    uint16_t qtype = read_net16(data + offset);
    const char *type = dns_qtype_name(qtype);
    if (type != NULL)
        snprintf(out, outlen, "%s %s", name, type);
    else
        snprintf(out, outlen, "%s TYPE%u", name, (unsigned) qtype);
    return 0;
}

#define DNS_LOG_MAX_ADDRS 6

/*
    Collects up to DNS_LOG_MAX_ADDRS A/AAAA addresses from the answer section
    into out, comma separated. Returns the number of address records seen.
*/
static int dns_format_answers(const uint8_t *data, size_t datalen, char *out, size_t outlen) {
    if (datalen < DNS_HEADER_LEN)
        return -1;

    uint16_t qdcount = read_net16(data + 4);
    uint16_t ancount = read_net16(data + 6);

    size_t offset = DNS_HEADER_LEN;
    for (uint16_t i = 0; i < qdcount; i++) {
        long end = dns_read_name(data, datalen, offset, NULL, 0);
        if (end < 0)
            return -1;
        offset = (size_t) end + 4; /* QTYPE + QCLASS */
        if (offset > datalen)
            return -1;
    }

    size_t written = 0;
    int listed = 0;
    int seen = 0;
    out[0] = '\0';

    for (uint16_t i = 0; i < ancount; i++) {
        long end = dns_read_name(data, datalen, offset, NULL, 0);
        if (end < 0)
            break;
        offset = (size_t) end;
        if (offset + 10 > datalen)
            break;
        uint16_t type = read_net16(data + offset);
        uint16_t rdlength = read_net16(data + offset + 8);
        offset += 10;
        if (offset + rdlength > datalen)
            break;

        if ((type == 1 && rdlength == 4) || (type == 28 && rdlength == 16)) {
            seen++;
            if (listed < DNS_LOG_MAX_ADDRS && written + 1 < outlen) {
                char addr[INET6_ADDRSTRLEN];
                if (inet_ntop(type == 1 ? AF_INET : AF_INET6, data + offset,
                              addr, sizeof(addr)) != NULL) {
                    int n = snprintf(out + written, outlen - written, "%s%s",
                                     written > 0 ? ", " : "", addr);
                    if (n > 0 && (size_t) n < outlen - written)
                        written += (size_t) n;
                    listed++;
                }
            }
        }
        offset += rdlength;
    }

    return seen;
}

/*
    Emits one DNS log line: logcat always, and when file logging is enabled
    also the log file with a local "HH:MM:SS.mmm" prefix (the file has no
    timestamps of its own).
*/
static FILE *g_log_file = NULL;

static void dns_log_message(const char *msg) {
    LOGI("%s", msg);
    if (g_log_file != NULL) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct tm tm;
        localtime_r(&tv.tv_sec, &tm);
        fprintf(g_log_file, "%02d:%02d:%02d.%03d  %s\n", tm.tm_hour, tm.tm_min,
                tm.tm_sec, (int) (tv.tv_usec / 1000), msg);
        fflush(g_log_file);
    }
}

static void log_dns_query(const char *transport, uint32_t src_ip, uint16_t src_port,
                          const uint8_t *data, size_t datalen) {
    char question[160];
    if (dns_format_question(data, datalen, question, sizeof(question)) != 0)
        return;
    char src[INET_ADDRSTRLEN];
    if (inet_ntop(AF_INET, &src_ip, src, sizeof(src)) == NULL)
        return;
    char msg[256];
    snprintf(msg, sizeof(msg), "DNS query %s %s:%u -> %s", transport, src,
             (unsigned) src_port, question);
    dns_log_message(msg);
}

/* Logs a DNS response received from the resolver. */
static void log_dns_response(const char *transport, const uint8_t *data, size_t datalen) {
    char question[160];
    if (dns_format_question(data, datalen, question, sizeof(question)) != 0)
        return;
    char answers[256];
    int addrs = dns_format_answers(data, datalen, answers, sizeof(answers));
    const char *rcode = dns_rcode_name(data[3]);
    uint16_t ancount = read_net16(data + 6);
    char msg[512];
    if (addrs > 0)
        snprintf(msg, sizeof(msg), "DNS response %s %s rcode=%s answers=%u -> %s",
                 transport, question, rcode != NULL ? rcode : "?",
                 (unsigned) ancount, answers);
    else
        snprintf(msg, sizeof(msg), "DNS response %s %s rcode=%s answers=%u",
                 transport, question, rcode != NULL ? rcode : "?", (unsigned) ancount);
    dns_log_message(msg);
}

/*
    DNS-over-TCP clients prefix every message with its 2-byte length. The
    resolver receives plain DNS datagrams over UDP, so strip the prefix and
    forward a single complete message; split or pipelined messages are not
    relayed (v1 limitation, real clients send one query per segment).
*/
static int tcp_dns_unframe(const uint8_t *data, size_t data_length,
                           const uint8_t **out, size_t *out_length) {
    if (data_length < 2)
        return -1;
    size_t msg_len = read_net16(data);
    if (msg_len < DNS_HEADER_LEN || 2 + msg_len > data_length)
        return -1;
    *out = data + 2;
    *out_length = msg_len;
    return 0;
}

/* Parses the IPv4 header. Returns 0 on success, -1 on a malformed header,
   -2 on a fragment (dropped fail-closed, it cannot be inspected). */
static int pump_parse_ip(const uint8_t *pkt, size_t length,
                         const uint8_t **transport, size_t *transport_len) {
    if (length < 20 || (pkt[0] >> 4) != 4 || (pkt[0] & 0x0F) < 5)
        return -1;
    size_t header_len = (size_t) (pkt[0] & 0x0F) * 4;
    if (length < header_len)
        return -1;
    uint16_t total;
    memcpy(&total, pkt + 2, sizeof(total));
    total = ntohs(total);
    if (total < header_len || total > length)
        return -1;
    uint16_t frag;
    memcpy(&frag, pkt + 6, sizeof(frag));
    frag = ntohs(frag);
    if ((frag & 0x1FFF) != 0 || (frag & 0x2000) != 0) /* offset or MF */
        return -2;
    *transport = pkt + header_len;
    *transport_len = total - header_len;
    return 0;
}

/*
    Session tracking structures and helpers.
*/

enum udp_state {
    UDP_ACTIVE = 0,
    UDP_CLOSING,
    UDP_CLOSED
};

enum tcp_state {
    TCP_LISTEN = 0,
    TCP_SYN_RECEIVED,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,
    TCP_FIN_WAIT_2,
    TCP_CLOSING,
    TCP_TIME_WAIT,
    TCP_CLOSED
};

enum session_kind {
    SESSION_UDP,
    SESSION_TCP
};

struct udp_session {
    enum session_kind kind;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
    int socket;
    time_t last_activity;
    enum udp_state state;
    struct udp_session *next;
};

struct tcp_session {
    enum session_kind kind;
    uint32_t src_ip;
    uint32_t dst_ip;
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t remote_seq;
    uint32_t local_seq;
    uint32_t remote_start;
    uint32_t local_start;
    int socket;
    time_t last_activity;
    enum tcp_state state;
    uint8_t recv_window;
    uint8_t send_window;
    struct tcp_session *next;
};

struct pump_ctx {
    int tun_fd;
    int tunnel_fd;
    int epoll_fd;
    int stop_fd;
    struct udp_session *udp_sessions;
    struct tcp_session *tcp_sessions;
    int session_count;
    struct dns_pump_config config;
    pthread_t thread;
    atomic_int running;
    uint8_t packet_buf[PACKET_BUF_SIZE];
};

static struct pump_ctx g_ctx = {0};

static void udp_session_free(struct udp_session *s) {
    if (s->socket >= 0)
        close(s->socket);
    free(s);
}

static void tcp_session_free(struct tcp_session *s) {
    if (s->socket >= 0)
        close(s->socket);
    free(s);
}

static struct udp_session *udp_session_find(uint32_t src_ip, uint32_t dst_ip,
                                            uint16_t src_port, uint16_t dst_port) {
    struct udp_session *s = g_ctx.udp_sessions;
    while (s != NULL) {
        if (s->src_ip == src_ip && s->dst_ip == dst_ip &&
            s->src_port == src_port && s->dst_port == dst_port)
            return s;
        s = s->next;
    }
    return NULL;
}

static struct tcp_session *tcp_session_find(uint32_t src_ip, uint32_t dst_ip,
                                            uint16_t src_port, uint16_t dst_port) {
    struct tcp_session *s = g_ctx.tcp_sessions;
    while (s != NULL) {
        if (s->src_ip == src_ip && s->dst_ip == dst_ip &&
            s->src_port == src_port && s->dst_port == dst_port)
            return s;
        s = s->next;
    }
    return NULL;
}

static void udp_session_add(struct udp_session *s) {
    s->next = g_ctx.udp_sessions;
    g_ctx.udp_sessions = s;
    g_ctx.session_count++;
}

static void tcp_session_add(struct tcp_session *s) {
    s->next = g_ctx.tcp_sessions;
    g_ctx.tcp_sessions = s;
    g_ctx.session_count++;
}

static void udp_session_remove(struct udp_session *s) {
    struct udp_session **link = &g_ctx.udp_sessions;
    while (*link != NULL) {
        if (*link == s) {
            *link = s->next;
            g_ctx.session_count--;
            return;
        }
        link = &(*link)->next;
    }
}

static void tcp_session_remove(struct tcp_session *s) {
    struct tcp_session **link = &g_ctx.tcp_sessions;
    while (*link != NULL) {
        if (*link == s) {
            *link = s->next;
            g_ctx.session_count--;
            return;
        }
        link = &(*link)->next;
    }
}

static void cleanup_sessions(void) {
    struct udp_session *u = g_ctx.udp_sessions;
    while (u != NULL) {
        struct udp_session *next = u->next;
        if (u->state != UDP_ACTIVE && u->last_activity + UDP_TIMEOUT < time(NULL)) {
            udp_session_remove(u);
            udp_session_free(u);
        }
        u = next;
    }
    struct tcp_session *t = g_ctx.tcp_sessions;
    while (t != NULL) {
        struct tcp_session *next = t->next;
        if (t->state != TCP_ESTABLISHED && t->last_activity + TCP_INIT_TIMEOUT < time(NULL)) {
            tcp_session_remove(t);
            tcp_session_free(t);
        }
        t = next;
    }
}

/*
    Packet construction and transmission helpers.
*/

/*
    Builds and sends a UDP packet through the TUN interface.
    Ported from InviZible Pro's write_udp with adaptations for DNS pump.
*/
static int write_udp_reply(struct pump_ctx *ctx, const struct udp_session *session,
                           uint8_t *data, size_t datalen) {
    size_t len;
    uint8_t *buffer;
    struct pump_udphdr *udp;
    uint16_t csum;

    len = 20 + 8 + datalen;
    buffer = ctx->packet_buf;
    if (len > PACKET_BUF_SIZE)
        return -1;

    uint8_t *ip4 = buffer;
    udp = (struct pump_udphdr *) (buffer + 20);
    if (datalen)
        memcpy(buffer + 20 + 8, data, datalen);

    memset(ip4, 0, 20);
    ip4[0] = 0x45;
    uint16_t total_len = htons((uint16_t) len);
    memcpy(ip4 + 2, &total_len, 2);
    ip4[8] = IPDEFTTL;
    ip4[9] = IPPROTO_UDP_PUMP;
    memcpy(ip4 + 12, &session->dst_ip, 4);
    memcpy(ip4 + 16, &session->src_ip, 4);

    uint16_t ip_csum = ~calc_checksum(0, ip4, 20);
    memcpy(ip4 + 10, &ip_csum, 2);

    struct pump_pseudo pseudo;
    memset(&pseudo, 0, sizeof(pseudo));
    memcpy(&pseudo.source, &session->dst_ip, 4);
    memcpy(&pseudo.destination, &session->src_ip, 4);
    pseudo.protocol = IPPROTO_UDP_PUMP;
    pseudo.length = htons((uint16_t) (8 + datalen));

    csum = calc_checksum(0, (uint8_t *) &pseudo, sizeof(pseudo));

    memset(udp, 0, 8);
    udp->source = session->dst_port;
    udp->dest = session->src_port;
    udp->len = htons((uint16_t) (8 + datalen));

    csum = calc_checksum(csum, (uint8_t *) udp, 8);
    csum = calc_checksum(csum, data, datalen);
    udp->check = ~csum;

    ssize_t res = write(ctx->tun_fd, buffer, len);
    if (res < 0 || (size_t) res != len)
        return -1;
    return 0;
}

/*
    Builds and sends a TCP packet through the TUN interface.
    Ported from InviZible Pro's write_tcp with adaptations for DNS pump.
*/
static int write_tcp_reply(struct pump_ctx *ctx, const struct tcp_session *session,
                           const uint8_t *data, size_t datalen,
                           int syn, int ack, int fin, int rst) {
    size_t len;
    uint8_t *buffer;
    struct pump_tcphdr *tcp;
    uint16_t csum;

    const size_t optlen = syn ? 8 : 0;
    len = 20 + 20 + optlen + datalen;
    if (len > PACKET_BUF_SIZE)
        return -1;

    buffer = ctx->packet_buf;
    uint8_t *ip4 = buffer;
    tcp = (struct pump_tcphdr *) (buffer + 20);
    uint8_t *options = buffer + 20 + 20;
    if (datalen)
        memcpy(buffer + 20 + 20 + optlen, data, datalen);

    memset(ip4, 0, 20);
    ip4[0] = 0x45;
    uint16_t total_len = htons((uint16_t) len);
    memcpy(ip4 + 2, &total_len, 2);
    ip4[8] = IPDEFTTL;
    ip4[9] = IPPROTO_TCP_PUMP;
    memcpy(ip4 + 12, &session->dst_ip, 4);
    memcpy(ip4 + 16, &session->src_ip, 4);

    uint16_t ip_csum = ~calc_checksum(0, ip4, 20);
    memcpy(ip4 + 10, &ip_csum, 2);

    struct pump_pseudo pseudo;
    memset(&pseudo, 0, sizeof(pseudo));
    memcpy(&pseudo.source, &session->dst_ip, 4);
    memcpy(&pseudo.destination, &session->src_ip, 4);
    pseudo.protocol = IPPROTO_TCP_PUMP;
    pseudo.length = htons((uint16_t) (20 + optlen + datalen));

    csum = calc_checksum(0, (uint8_t *) &pseudo, sizeof(pseudo));

    memset(tcp, 0, 20);
    tcp->source = session->dst_port;
    tcp->dest = session->src_port;
    tcp->seq = htonl(session->local_seq);
    tcp->ack_seq = htonl(session->remote_seq);
    tcp->data_offset = (uint8_t) ((20 + optlen) >> 2);
    tcp->window = htons(TCP_ADV_WINDOW);

    if (syn)
        tcp->flags |= TH_SYN;
    if (ack)
        tcp->flags |= TH_ACK;
    if (fin)
        tcp->flags |= TH_FIN;
    if (rst)
        tcp->flags |= TH_RST;

    if (!ack)
        tcp->ack_seq = 0;

    if (syn) {
        options[0] = 2;
        options[1] = 4;
        uint16_t mss = htons(TCP_DEFAULT_MSS);
        memcpy(options + 2, &mss, 2);
        options[4] = 3;
        options[5] = 3;
        options[6] = session->recv_window;
        options[7] = 0;
    }

    csum = calc_checksum(csum, (uint8_t *) tcp, 20);
    csum = calc_checksum(csum, options, optlen);
    csum = calc_checksum(csum, options + optlen, datalen);
    tcp->check = ~csum;

    ssize_t res = write(ctx->tun_fd, buffer, len);
    if (res < 0 || (size_t) res != len)
        return -1;
    return 0;
}

static void relay_packet(struct pump_ctx *ctx, const uint8_t *pkt, size_t length) {
    ssize_t res = write(ctx->tunnel_fd, pkt, length);
    if (res < 0)
        LOGE("relay write error %d: %s", errno, strerror(errno));
}

/*
    UDP DNS interception and forwarding.
*/

static int open_resolver_socket(struct pump_ctx *ctx) {
    int sock = socket(PF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP_PUMP);
    if (sock < 0) {
        LOGE("UDP socket error %d: %s", errno, strerror(errno));
        return -1;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        LOGE("fcntl socket O_NONBLOCK error %d: %s", errno, strerror(errno));
        close(sock);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t) ctx->config.resolver_port);
    if (inet_pton(AF_INET, ctx->config.resolver_address, &addr.sin_addr) != 1) {
        LOGE("Invalid resolver address: %s", ctx->config.resolver_address);
        close(sock);
        return -1;
    }

    if (connect(sock, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        LOGE("connect resolver error %d: %s", errno, strerror(errno));
        close(sock);
        return -1;
    }

    return sock;
}

static void handle_udp_dns(struct pump_ctx *ctx, const uint8_t *pkt, size_t length,
                           const uint8_t *payload, size_t payload_len) {
    if (payload_len < sizeof(struct pump_udphdr))
        return;

    const struct pump_udphdr *udphdr = (const struct pump_udphdr *) payload;
    const uint8_t *data = payload + sizeof(struct pump_udphdr);
    const size_t datalen = payload_len - sizeof(struct pump_udphdr);

    uint32_t src_ip, dst_ip;
    memcpy(&src_ip, pkt + 12, 4);
    memcpy(&dst_ip, pkt + 16, 4);

    if (ntohs(udphdr->dest) == DNS_PORT && datalen < DNS_HEADER_LEN) {
        LOGW("DNS request too short");
        return;
    }

    struct udp_session *session = udp_session_find(src_ip, dst_ip,
                                                   ntohs(udphdr->source), ntohs(udphdr->dest));

    if (session != NULL && session->socket < 0) {
        udp_session_remove(session);
        udp_session_free(session);
        return;
    }

    if (session != NULL && session->state != UDP_ACTIVE)
        return;

    if (session == NULL) {
        if (ctx->session_count >= MAX_SESSIONS) {
            LOGW("UDP session limit reached");
            return;
        }

        session = calloc(1, sizeof(struct udp_session));
        if (session == NULL)
            return;

        session->kind = SESSION_UDP;
        session->src_ip = src_ip;
        session->dst_ip = dst_ip;
        session->src_port = udphdr->source;
        session->dst_port = udphdr->dest;
        session->state = UDP_ACTIVE;
        session->last_activity = time(NULL);
        session->socket = -1;

        session->socket = open_resolver_socket(ctx);
        if (session->socket < 0) {
            free(session);
            return;
        }

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLERR;
        ev.data.ptr = session;
        if (epoll_ctl(ctx->epoll_fd, EPOLL_CTL_ADD, session->socket, &ev))
            LOGE("epoll add udp error %d: %s", errno, strerror(errno));

        udp_session_add(session);
    }

    session->last_activity = time(NULL);

    if (ntohs(udphdr->dest) == DNS_PORT)
        log_dns_query("udp", src_ip, ntohs(udphdr->source), data, datalen);

    ssize_t sent = send(session->socket, data, datalen, 0);
    if (sent < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            LOGE("DNS send error %d: %s", errno, strerror(errno));
            session->state = UDP_CLOSING;
        }
    }
}

static void check_udp_socket(struct pump_ctx *ctx, const struct epoll_event *ev) {
    struct udp_session *s = (struct udp_session *) ev->data.ptr;
    if (s->socket < 0 || s->state != UDP_ACTIVE)
        return;

    if (ev->events & EPOLLERR) {
        s->last_activity = time(NULL);
        int serr = 0;
        socklen_t optlen = sizeof(int);
        int err = getsockopt(s->socket, SOL_SOCKET, SO_ERROR, &serr, &optlen);
        if (err < 0)
            LOGE("UDP getsockopt error %d: %s", errno, strerror(errno));
        else if (serr)
            LOGE("UDP SO_ERROR %d: %s", serr, strerror(serr));
        if (err < 0 || serr != 0)
            s->state = UDP_CLOSING;
    } else if (ev->events & EPOLLIN) {
        s->last_activity = time(NULL);

        uint8_t *buffer = malloc(READ_BUF_SIZE);
        if (buffer == NULL) {
            s->state = UDP_CLOSING;
            return;
        }

        ssize_t bytes = recv(s->socket, buffer, READ_BUF_SIZE, 0);
        if (bytes < 0) {
            int serr = errno;
            LOGW("UDP recv error %d: %s", serr, strerror(serr));
            if (serr != EINTR && serr != EAGAIN)
                s->state = UDP_CLOSING;
        } else if (bytes == 0) {
            LOGW("UDP recv eof");
            s->state = UDP_CLOSING;
        } else {
            if (ntohs(s->dst_port) == DNS_PORT)
                log_dns_response("udp", buffer, (size_t) bytes);
            write_udp_reply(ctx, s, buffer, (size_t) bytes);
            if (ntohs(s->dst_port) == DNS_PORT)
                s->state = UDP_CLOSING;
        }
        free(buffer);
    }
}

/*
    TCP DNS interception and minimal TCP endpoint.
*/

static int open_tcp_resolver_socket(struct pump_ctx *ctx) {
    int sock = socket(PF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP_PUMP);
    if (sock < 0) {
        LOGE("TCP-DNS UDP socket error %d: %s", errno, strerror(errno));
        return -1;
    }

    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0 || fcntl(sock, F_SETFL, flags | O_NONBLOCK) < 0) {
        LOGE("fcntl socket O_NONBLOCK error %d: %s", errno, strerror(errno));
        close(sock);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t) ctx->config.resolver_port);
    if (inet_pton(AF_INET, ctx->config.resolver_address, &addr.sin_addr) != 1) {
        LOGE("Invalid resolver address: %s", ctx->config.resolver_address);
        close(sock);
        return -1;
    }

    if (connect(sock, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        LOGE("connect resolver error %d: %s", errno, strerror(errno));
        close(sock);
        return -1;
    }

    return sock;
}

static void tcp_send_rst(struct pump_ctx *ctx, struct tcp_session *session) {
    int ack = 0;
    if (session->state == TCP_LISTEN) {
        ack = 1;
        session->remote_seq++;
    }
    write_tcp_reply(ctx, session, NULL, 0, 0, ack, 0, 1);
    if (session->state != TCP_CLOSED)
        session->state = TCP_CLOSING;
}

static void handle_tcp_dns(struct pump_ctx *ctx, const uint8_t *pkt, size_t length,
                           const uint8_t *payload, size_t payload_len) {
    if (payload_len < 20)
        return;

    const struct pump_tcphdr *tcphdr = (const struct pump_tcphdr *) payload;
    const size_t header_length = (size_t) (tcphdr->data_offset >> 4) * 4;
    if (header_length < 20 || header_length > payload_len)
        return;

    const uint8_t *data = payload + header_length;
    const size_t data_length = payload_len - header_length;

    uint32_t src_ip, dst_ip;
    memcpy(&src_ip, pkt + 12, 4);
    memcpy(&dst_ip, pkt + 16, 4);

    struct tcp_session *session = tcp_session_find(src_ip, dst_ip,
                                                   ntohs(tcphdr->source), ntohs(tcphdr->dest));

    if (tcphdr->flags & TH_RST) {
        if (session != NULL) {
            tcp_session_remove(session);
            tcp_session_free(session);
        }
        return;
    }

    if (tcphdr->flags & TH_SYN) {
        if (session != NULL) {
            if (session->state == TCP_LISTEN) {
                session->state = TCP_SYN_RECEIVED;
                session->remote_seq = ntohl(tcphdr->seq) + 1;
                session->remote_start = ntohl(tcphdr->seq);
                session->local_seq = session->remote_seq;
                session->local_start = session->remote_seq;
                session->last_activity = time(NULL);
                write_tcp_reply(ctx, session, NULL, 0, 1, 1, 0, 0);
            }
            return;
        }

        if (ctx->session_count >= MAX_SESSIONS) {
            LOGW("TCP session limit reached");
            tcp_send_rst(ctx, session);
            return;
        }

        session = calloc(1, sizeof(struct tcp_session));
        if (session == NULL)
            return;

        session->kind = SESSION_TCP;
        session->src_ip = src_ip;
        session->dst_ip = dst_ip;
        session->src_port = tcphdr->source;
        session->dst_port = tcphdr->dest;
        session->state = TCP_LISTEN;
        session->last_activity = time(NULL);
        session->socket = -1;

        session->socket = open_tcp_resolver_socket(ctx);
        if (session->socket < 0) {
            free(session);
            tcp_send_rst(ctx, session);
            return;
        }

        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN | EPOLLERR;
        ev.data.ptr = session;
        if (epoll_ctl(ctx->epoll_fd, EPOLL_CTL_ADD, session->socket, &ev))
            LOGE("epoll add tcp error %d: %s", errno, strerror(errno));

        tcp_session_add(session);

        session->state = TCP_SYN_RECEIVED;
        session->remote_seq = ntohl(tcphdr->seq) + 1;
        session->remote_start = ntohl(tcphdr->seq);
        session->local_seq = session->remote_seq;
        session->local_start = session->remote_seq;
        write_tcp_reply(ctx, session, NULL, 0, 1, 1, 0, 0);
        return;
    }

    if (session == NULL) {
        tcp_send_rst(ctx, session);
        return;
    }

    if (session->state != TCP_ESTABLISHED && session->state != TCP_SYN_RECEIVED)
        return;

    session->last_activity = time(NULL);

    if (tcphdr->flags & TH_FIN) {
        session->state = TCP_FIN_WAIT_1;
        session->remote_seq = ntohl(tcphdr->seq) + data_length + 1;
        const uint8_t *msg;
        size_t msg_len;
        if (data_length > 0 && session->socket >= 0 &&
            tcp_dns_unframe(data, data_length, &msg, &msg_len) == 0) {
            log_dns_query("tcp", src_ip, ntohs(tcphdr->source), msg, msg_len);
            send(session->socket, msg, msg_len, 0);
        }
        write_tcp_reply(ctx, session, NULL, 0, 0, 1, 0, 0);
        return;
    }

    if (data_length > 0 && session->socket >= 0) {
        const uint8_t *msg;
        size_t msg_len;
        if (tcp_dns_unframe(data, data_length, &msg, &msg_len) == 0) {
            log_dns_query("tcp", src_ip, ntohs(tcphdr->source), msg, msg_len);
            ssize_t sent = send(session->socket, msg, msg_len, 0);
            if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                LOGE("TCP-DNS send error %d: %s", errno, strerror(errno));
                session->state = TCP_CLOSING;
            } else {
                session->remote_seq = ntohl(tcphdr->seq) + data_length;
                if (session->state == TCP_SYN_RECEIVED)
                    session->state = TCP_ESTABLISHED;
            }
        }
    }
}

static void check_tcp_socket(struct pump_ctx *ctx, const struct epoll_event *ev) {
    struct tcp_session *s = (struct tcp_session *) ev->data.ptr;
    if (s->socket < 0)
        return;

    if (ev->events & EPOLLERR) {
        s->last_activity = time(NULL);
        int serr = 0;
        socklen_t optlen = sizeof(int);
        int err = getsockopt(s->socket, SOL_SOCKET, SO_ERROR, &serr, &optlen);
        if (err < 0 || serr != 0) {
            LOGE("TCP-DNS socket error %d: %s", serr, strerror(serr));
            s->state = TCP_CLOSING;
        }
        return;
    }

    if (ev->events & EPOLLIN) {
        s->last_activity = time(NULL);

        uint8_t *buffer = malloc(READ_BUF_SIZE);
        if (buffer == NULL) {
            s->state = TCP_CLOSING;
            return;
        }

        ssize_t bytes = recv(s->socket, buffer, READ_BUF_SIZE, 0);
        if (bytes < 0) {
            int serr = errno;
            if (serr != EINTR && serr != EAGAIN) {
                LOGW("TCP-DNS recv error %d: %s", serr, strerror(serr));
                s->state = TCP_CLOSING;
            }
        } else if (bytes == 0) {
            s->state = TCP_CLOSING;
        } else {
            log_dns_response("tcp", buffer, (size_t) bytes);
            size_t offset = 0;
            while (offset < (size_t) bytes) {
                size_t remaining = (size_t) bytes - offset;
                size_t frame_size = remaining > 65535 ? 65535 : remaining;
                uint8_t frame[65537];
                frame[0] = (uint8_t) (frame_size >> 8);
                frame[1] = (uint8_t) (frame_size & 0xFF);
                memcpy(frame + 2, buffer + offset, frame_size);
                write_tcp_reply(ctx, s, frame, frame_size + 2, 0, 1, 0, 0);
                offset += frame_size;
            }
            s->remote_seq += (uint32_t) bytes;
        }
        free(buffer);
    }
}

/*
    Main event loop and packet processing.
*/

static void process_packet(struct pump_ctx *ctx, const uint8_t *pkt, size_t length) {
    const uint8_t *transport;
    size_t transport_len;
    int parse_result = pump_parse_ip(pkt, length, &transport, &transport_len);

    if (parse_result == -2) {
        LOGW("Dropping IP fragment");
        return;
    }

    if (parse_result < 0) {
        LOGW("Malformed IPv4 packet");
        return;
    }

    if (transport_len < 8) {
        LOGW("Transport header too short");
        return;
    }

    uint8_t protocol = pkt[9];

    if (protocol == IPPROTO_UDP_PUMP) {
        const struct pump_udphdr *udphdr = (const struct pump_udphdr *) transport;
        if (ntohs(udphdr->dest) == DNS_PORT || ntohs(udphdr->source) == DNS_PORT) {
            handle_udp_dns(ctx, pkt, length, transport, transport_len);
            return;
        }
    } else if (protocol == IPPROTO_TCP_PUMP) {
        const struct pump_tcphdr *tcphdr = (const struct pump_tcphdr *) transport;
        if (ntohs(tcphdr->dest) == DNS_PORT || ntohs(tcphdr->source) == DNS_PORT) {
            handle_tcp_dns(ctx, pkt, length, transport, transport_len);
            return;
        }
    }

    relay_packet(ctx, pkt, length);
}

static void *pump_thread(void *arg) {
    struct pump_ctx *ctx = (struct pump_ctx *) arg;
    struct epoll_event events[64];
    time_t last_cleanup = time(NULL);

    while (atomic_load(&ctx->running)) {
        int nfds = epoll_wait(ctx->epoll_fd, events, 64, EPOLL_POLL_MS);
        if (nfds < 0) {
            if (errno == EINTR)
                continue;
            LOGE("epoll_wait error %d: %s", errno, strerror(errno));
            break;
        }

        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;

            if (fd == ctx->tun_fd) {
                if (events[i].events & (EPOLLIN | EPOLLERR)) {
                    ssize_t bytes = read(ctx->tun_fd, ctx->packet_buf, PACKET_BUF_SIZE);
                    if (bytes > 0)
                        process_packet(ctx, ctx->packet_buf, (size_t) bytes);
                    else if (bytes < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        LOGE("TUN read error %d: %s", errno, strerror(errno));
                        atomic_store(&ctx->running, 0);
                    }
                }
            } else if (fd == ctx->tunnel_fd) {
                if (events[i].events & (EPOLLIN | EPOLLERR)) {
                    ssize_t bytes = read(ctx->tunnel_fd, ctx->packet_buf, PACKET_BUF_SIZE);
                    if (bytes > 0) {
                        ssize_t res = write(ctx->tun_fd, ctx->packet_buf, bytes);
                        if (res < 0)
                            LOGE("TUN write error %d: %s", errno, strerror(errno));
                    } else if (bytes < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                        LOGE("tunnel read error %d: %s", errno, strerror(errno));
                        atomic_store(&ctx->running, 0);
                    }
                }
            } else if (fd == ctx->stop_fd) {
                uint8_t dummy;
                read(ctx->stop_fd, &dummy, 1);
                atomic_store(&ctx->running, 0);
            } else {
                /*
                    Session events carry the session pointer in data.ptr
                    (not in data.fd); the kind field tells the two session
                    types apart.
                */
                struct udp_session *hdr = (struct udp_session *) events[i].data.ptr;
                if (hdr != NULL && hdr->kind == SESSION_UDP)
                    check_udp_socket(ctx, &events[i]);
                else
                    check_tcp_socket(ctx, &events[i]);
            }
        }

        time_t now = time(NULL);
        if (now - last_cleanup >= 1) {
            cleanup_sessions();
            last_cleanup = now;
        }
    }

    return NULL;
}

/*
    Public API implementation.
*/

int dns_pump_start(int tun_fd, const dns_pump_config *config, int *tunnel_fd_out) {
    if (atomic_load(&g_ctx.running)) {
        LOGE("Pump already running");
        return -1;
    }

    memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.tun_fd = tun_fd;
    g_ctx.epoll_fd = -1;
    g_ctx.stop_fd = -1;
    g_ctx.tunnel_fd = -1;
    g_ctx.config.resolver_port = config->resolver_port;
    strncpy(g_ctx.config.resolver_address, config->resolver_address,
            sizeof(g_ctx.config.resolver_address) - 1);
    g_ctx.config.logging = config->logging;
    strncpy(g_ctx.config.log_path, config->log_path,
            sizeof(g_ctx.config.log_path) - 1);

    int sockpair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockpair)) {
        LOGE("socketpair error %d: %s", errno, strerror(errno));
        return -1;
    }

    g_ctx.tunnel_fd = sockpair[0];
    *tunnel_fd_out = sockpair[1];

    g_ctx.epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (g_ctx.epoll_fd < 0) {
        LOGE("epoll_create1 error %d: %s", errno, strerror(errno));
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    g_ctx.stop_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (g_ctx.stop_fd < 0) {
        LOGE("eventfd error %d: %s", errno, strerror(errno));
        close(g_ctx.epoll_fd);
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    int flags = fcntl(tun_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(tun_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        LOGE("fcntl tun O_NONBLOCK error %d: %s", errno, strerror(errno));
        close(g_ctx.stop_fd);
        close(g_ctx.epoll_fd);
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLERR;
    ev.data.fd = tun_fd;
    if (epoll_ctl(g_ctx.epoll_fd, EPOLL_CTL_ADD, tun_fd, &ev)) {
        LOGE("epoll add tun error %d: %s", errno, strerror(errno));
        close(g_ctx.stop_fd);
        close(g_ctx.epoll_fd);
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN | EPOLLERR;
    ev.data.fd = sockpair[0];
    if (epoll_ctl(g_ctx.epoll_fd, EPOLL_CTL_ADD, sockpair[0], &ev)) {
        LOGE("epoll add socketpair error %d: %s", errno, strerror(errno));
        close(g_ctx.stop_fd);
        close(g_ctx.epoll_fd);
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = g_ctx.stop_fd;
    if (epoll_ctl(g_ctx.epoll_fd, EPOLL_CTL_ADD, g_ctx.stop_fd, &ev)) {
        LOGE("epoll add stop error %d: %s", errno, strerror(errno));
        close(g_ctx.stop_fd);
        close(g_ctx.epoll_fd);
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    int sockopt = SOCKETPAIR_BUF_SIZE;
    setsockopt(sockpair[0], SOL_SOCKET, SO_SNDBUF, &sockopt, sizeof(sockopt));
    setsockopt(sockpair[0], SOL_SOCKET, SO_RCVBUF, &sockopt, sizeof(sockopt));

    atomic_store(&g_ctx.running, 1);
    if (pthread_create(&g_ctx.thread, NULL, pump_thread, &g_ctx)) {
        LOGE("pthread_create error");
        atomic_store(&g_ctx.running, 0);
        close(g_ctx.stop_fd);
        close(g_ctx.epoll_fd);
        close(sockpair[0]);
        close(sockpair[1]);
        *tunnel_fd_out = -1;
        return -1;
    }

    if (config->logging && config->log_path[0] != '\0') {
        g_log_file = fopen(config->log_path, "a");
        if (g_log_file == NULL)
            LOGW("Cannot open DNS log file %s: %s", config->log_path, strerror(errno));
    }

    LOGI("DNS pump started, resolver %s:%d", config->resolver_address, config->resolver_port);
    return 0;
}

void dns_pump_stop(void) {
    if (!atomic_load(&g_ctx.running))
        return;

    atomic_store(&g_ctx.running, 0);
    uint8_t dummy = 1;
    ssize_t res = write(g_ctx.stop_fd, &dummy, 1);
    if (res < 0)
        LOGE("stop write error %d: %s", errno, strerror(errno));

    pthread_join(g_ctx.thread, NULL);

    struct udp_session *u = g_ctx.udp_sessions;
    while (u != NULL) {
        struct udp_session *next = u->next;
        udp_session_free(u);
        u = next;
    }

    struct tcp_session *t = g_ctx.tcp_sessions;
    while (t != NULL) {
        struct tcp_session *next = t->next;
        tcp_session_free(t);
        t = next;
    }

    close(g_ctx.tunnel_fd);
    close(g_ctx.stop_fd);
    close(g_ctx.epoll_fd);

    if (g_log_file != NULL) {
        fclose(g_log_file);
        g_log_file = NULL;
    }

    LOGI("DNS pump stopped");
}

int dns_pump_active(void) {
    return atomic_load(&g_ctx.running);
}

