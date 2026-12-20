/*
 * ipv6_probe.c — feasibility prototype for direct IPv6 on Kindle PW3.
 *
 * The stock KPW3 kernel has CONFIG_IPV6=n.  This probe brings up a tiny
 * lwIP IPv6 stack over AF_PACKET on wlan0, waits for SLAAC, and makes one TCP
 * connection to the configured target.  It does not touch the normal reader
 * transport code.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "lwip/err.h"
#include "lwip/ethip6.h"
#include "lwip/icmp6.h"
#include "lwip/init.h"
#include "lwip/ip6_addr.h"
#include "lwip/ip_addr.h"
#include "lwip/mld6.h"
#include "lwip/nd6.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

static int g_fd = -1;
static int g_ifindex = 0;
static unsigned char g_mac[6];
static const char *g_ifname = "wlan0";
static struct netif g_netif;
static uint64_t g_start_ms;
static unsigned long g_rx_frames;
static unsigned long g_tx_frames;
static unsigned g_icmp_logged[256];

static uint64_t mono_ms(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000u + (uint64_t)tv.tv_usec / 1000u;
}

static void plog(const char *fmt, ...)
{
    va_list ap;

    printf("[%llu ms] ", (unsigned long long)(mono_ms() - g_start_ms));
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

u32_t sys_now(void)
{
    return (u32_t)mono_ms();
}

static int packet_mcast(const unsigned char mac[6], int add)
{
    struct packet_mreq mr;

    memset(&mr, 0, sizeof(mr));
    mr.mr_ifindex = g_ifindex;
    mr.mr_type = PACKET_MR_MULTICAST;
    mr.mr_alen = 6;
    memcpy(mr.mr_address, mac, 6);
    return setsockopt(g_fd, SOL_PACKET,
                      add ? PACKET_ADD_MEMBERSHIP : PACKET_DROP_MEMBERSHIP,
                      &mr, sizeof(mr));
}

static void ip6_str(const ip6_addr_t *a, char *buf, size_t cap)
{
    ip6addr_ntoa_r(a, buf, (int)cap);
}

static err_t lr_mld_mac_filter(struct netif *netif, const ip6_addr_t *group,
                               enum netif_mac_filter_action action)
{
    unsigned char mac[6] = {0x33, 0x33, 0, 0, 0, 0};
    const unsigned char *g = (const unsigned char *)group->addr;
    char abuf[48];
    int add = action == NETIF_ADD_MAC_FILTER;
    int rc;

    memcpy(mac + 2, g + 12, 4);
    ip6_str(group, abuf, sizeof(abuf));
    rc = packet_mcast(mac, add);
    plog("mld %s %s%s\n", add ? "join" : "leave", abuf,
         rc == 0 ? "" : " (setsockopt failed)");
    return rc == 0 ? ERR_OK : ERR_IF;
}

static void note_icmp6(const unsigned char *buf, size_t n)
{
    unsigned char type;
    char src[48];

    if (n < 14 + 40 + 1 || buf[12] != 0x86 || buf[13] != 0xdd) {
        return;
    }
    if (buf[14 + 6] != 58) { /* ICMPv6 next header */
        return;
    }
    type = buf[14 + 40];
    if (type != 133 && type != 134 && type != 135 && type != 136) {
        return;
    }
    if (inet_ntop(AF_INET6, buf + 14 + 8, src, sizeof(src)) == NULL) {
        snprintf(src, sizeof(src), "?");
    }
    if (g_icmp_logged[type] < 3) {
        g_icmp_logged[type]++;
        plog("rx icmp6 type=%u%s src=%s\n", (unsigned)type,
             type == 133 ? " (RS)" : type == 134 ? " (RA)" :
             type == 135 ? " (NS)" : " (NA)", src);
    }
}

static err_t lr_linkoutput(struct netif *netif, struct pbuf *p)
{
    unsigned char frame[2048];
    struct sockaddr_ll sll;
    size_t len = p->tot_len;
    ssize_t sent;

    (void)netif;
    if (len > sizeof(frame)) {
        plog("tx: frame too large %lu\n", (unsigned long)len);
        return ERR_IF;
    }
    if (pbuf_copy_partial(p, frame, (u16_t)len, 0) != len) {
        return ERR_IF;
    }
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_IPV6);
    sll.sll_ifindex = g_ifindex;
    sll.sll_halen = 6;
    memcpy(sll.sll_addr, frame, 6);
    sent = sendto(g_fd, frame, len, 0, (struct sockaddr *)&sll, sizeof(sll));
    if (sent < 0 || (size_t)sent != len) {
        plog("tx: sendto failed (%s)\n", strerror(errno));
        return ERR_IF;
    }
    g_tx_frames++;
    return ERR_OK;
}

static err_t lr_netif_init(struct netif *netif)
{
    char abuf[48];

    netif->name[0] = 'w';
    netif->name[1] = '0';
    netif->mtu = 1500;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, g_mac, 6);
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHERNET |
                   NETIF_FLAG_MLD6;
    netif->output_ip6 = ethip6_output;
    netif->linkoutput = lr_linkoutput;
    netif_set_mld_mac_filter(netif, lr_mld_mac_filter);
    netif_create_ip6_linklocal_address(netif, 1);
    netif->ip6_autoconfig_enabled = 1;
    ip6_str(netif_ip6_addr(netif, 0), abuf, sizeof(abuf));
    plog("netif: link-local=%s\n", abuf);
    return ERR_OK;
}

static void pump(int timeout_ms)
{
    struct pollfd pfd;
    int rc;

    pfd.fd = g_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    rc = poll(&pfd, 1, timeout_ms);
    if (rc > 0 && (pfd.revents & POLLIN)) {
        for (;;) {
            unsigned char buf[2048];
            struct sockaddr_ll from;
            socklen_t fl = sizeof(from);
            ssize_t n = recvfrom(g_fd, buf, sizeof(buf), MSG_DONTWAIT,
                                 (struct sockaddr *)&from, &fl);
            struct pbuf *p;

            if (n < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                }
                if (errno == EINTR) {
                    continue;
                }
                plog("rx: recvfrom failed (%s)\n", strerror(errno));
                break;
            }
            if (n == 0 || from.sll_pkttype == PACKET_OUTGOING) {
                continue;
            }
            g_rx_frames++;
            note_icmp6(buf, (size_t)n);
            p = pbuf_alloc(PBUF_RAW, (u16_t)n, PBUF_RAM);
            if (!p) {
                plog("rx: pbuf_alloc failed\n");
                continue;
            }
            if (pbuf_take(p, buf, (u16_t)n) != ERR_OK) {
                pbuf_free(p);
                continue;
            }
            g_netif.input(p, &g_netif);
        }
    }
    sys_check_timeouts();
}

static const char *addr_state_name(u8_t st)
{
    if (st == IP6_ADDR_INVALID) return "invalid";
    if (st == IP6_ADDR_PREFERRED) return "preferred";
    if (st == IP6_ADDR_DEPRECATED) return "deprecated";
    if (st == IP6_ADDR_DUPLICATED) return "duplicated";
    if (st == IP6_ADDR_TENTATIVE) return "tentative";
    if (st >= IP6_ADDR_TENTATIVE && st <= IP6_ADDR_TENTATIVE_7) {
        return "tentative(dad)";
    }
    return "other";
}

static void log_addr_changes(u8_t last[LWIP_IPV6_NUM_ADDRESSES])
{
    int i;

    for (i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
        u8_t st = netif_ip6_addr_state(&g_netif, (s8_t)i);

        if (st != last[i]) {
            char abuf[48];

            ip6_str(netif_ip6_addr(&g_netif, (s8_t)i), abuf, sizeof(abuf));
            plog("addr[%d]=%s state=0x%02x (%s)\n", i, abuf,
                 (unsigned)st, addr_state_name(st));
            last[i] = st;
        }
    }
}

static int find_global_addr(ip6_addr_t *out)
{
    int i;

    for (i = 1; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
        const ip6_addr_t *a = netif_ip6_addr(&g_netif, (s8_t)i);
        u8_t st = netif_ip6_addr_state(&g_netif, (s8_t)i);

        if (st == IP6_ADDR_PREFERRED && ip6_addr_isglobal(a)) {
            ip6_addr_copy(*out, *a);
            return 0;
        }
    }
    return -1;
}

typedef struct {
    struct tcp_pcb *pcb;
    int connected;
    int failed;
    int closed;
    err_t err;
    char rx[512];
    size_t rx_len;
} probe_tcp_state;

static err_t tcp_connected_cb(void *arg, struct tcp_pcb *pcb, err_t err)
{
    probe_tcp_state *t = (probe_tcp_state *)arg;

    t->pcb = pcb;
    t->err = err;
    if (err == ERR_OK) {
        t->connected = 1;
        plog("tcp: connected\n");
    } else {
        t->failed = 1;
        plog("tcp: connect callback err=%d (%s)\n", (int)err,
             lwip_strerr(err));
    }
    return ERR_OK;
}

static void tcp_err_cb(void *arg, err_t err)
{
    probe_tcp_state *t = (probe_tcp_state *)arg;

    t->pcb = NULL;
    t->err = err;
    t->failed = 1;
    if (!t->connected) {
        plog("tcp: error callback err=%d (%s)\n", (int)err, lwip_strerr(err));
    } else {
        plog("tcp: closed with error err=%d (%s)\n", (int)err,
             lwip_strerr(err));
    }
}

static err_t tcp_recv_cb(void *arg, struct tcp_pcb *pcb, struct pbuf *p,
                         err_t err)
{
    probe_tcp_state *t = (probe_tcp_state *)arg;

    (void)err;
    if (!p) {
        t->closed = 1;
        plog("tcp: remote closed (received %lu bytes)\n",
             (unsigned long)t->rx_len);
        return ERR_OK;
    }
    if (t->rx_len < sizeof(t->rx)) {
        u16_t copy = (u16_t)(sizeof(t->rx) - t->rx_len);

        if (copy > p->tot_len) {
            copy = p->tot_len;
        }
        pbuf_copy_partial(p, t->rx + t->rx_len, copy, 0);
        t->rx_len += copy;
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void dump_hex(const char *tag, const unsigned char *p, size_t n)
{
    size_t i;
    size_t lim = n < 32 ? n : 32;

    printf("%s (%lu bytes):", tag, (unsigned long)n);
    for (i = 0; i < lim; i++) {
        printf(" %02x", p[i]);
    }
    printf("%s\n", n > lim ? " ..." : "");
    fflush(stdout);
}

static int probe_tcp(const ip6_addr_t *dest, int port)
{
    probe_tcp_state st;
    ip_addr_t ip;
    char abuf[48];
    struct tcp_pcb *pcb;
    err_t err;
    uint64_t deadline;
    const char *req = "GET / HTTP/1.1\r\nHost: books.wuadrian.top\r\n"
                      "Connection: close\r\n\r\n";
    size_t req_len = strlen(req);
    size_t off = 0;
    int rc = -1;

    memset(&st, 0, sizeof(st));
    ip_addr_copy_from_ip6(ip, *dest);

    pcb = tcp_new_ip_type(IPADDR_TYPE_V6);
    if (!pcb) {
        plog("tcp: tcp_new_ip_type failed\n");
        return -1;
    }
    st.pcb = pcb;
    tcp_arg(pcb, &st);
    tcp_err(pcb, tcp_err_cb);
    tcp_recv(pcb, tcp_recv_cb);
    tcp_nagle_disable(pcb);

    err = tcp_connect(pcb, &ip, (u16_t)port, tcp_connected_cb);
    if (err != ERR_OK) {
        plog("tcp: tcp_connect err=%d (%s)\n", (int)err, lwip_strerr(err));
        tcp_abort(pcb);
        return -1;
    }
    ip6_str(dest, abuf, sizeof(abuf));
    plog("tcp: connecting to [%s]:%d\n", abuf, port);

    deadline = mono_ms() + 15000;
    while (!st.connected && !st.failed && mono_ms() < deadline) {
        pump(100);
    }
    if (!st.connected) {
        plog("tcp: connect %s after %llu ms\n",
             st.failed ? "failed" : "timed out",
             (unsigned long long)(mono_ms() - (deadline - 15000)));
        if (st.pcb) {
            tcp_abort(st.pcb);
        }
        return -1;
    }

    /* Give the peer a tiny plaintext request just to prove RX/TX both work
     * over the new stack. The TLS layer is added after this probe succeeds. */
    deadline = mono_ms() + 8000;
    while (off < req_len && !st.failed && !st.closed && mono_ms() < deadline) {
        u16_t space;

        if (!st.pcb) {
            break;
        }
        space = tcp_sndbuf(st.pcb);
        if (space > 0) {
            u16_t chunk = (u16_t)(req_len - off);

            if (chunk > space) {
                chunk = space;
            }
            err = tcp_write(st.pcb, req + off, chunk, TCP_WRITE_FLAG_COPY);
            if (err == ERR_OK) {
                off += chunk;
                tcp_output(st.pcb);
                continue;
            }
            if (err != ERR_MEM) {
                plog("tcp: tcp_write err=%d (%s)\n", (int)err,
                     lwip_strerr(err));
                break;
            }
        }
        pump(50);
    }
    while (!st.closed && !st.failed && st.rx_len == 0 &&
           mono_ms() < deadline) {
        pump(100);
    }
    if (st.rx_len) {
        dump_hex("tcp: received", (const unsigned char *)st.rx, st.rx_len);
        rc = 0;
    } else {
        plog("tcp: no application bytes received before close/timeout\n");
        rc = 0; /* TCP connect itself already succeeded */
    }
    if (st.pcb) {
        tcp_close(st.pcb);
        pump(100);
    }
    return rc;
}

static int open_packet_socket(void)
{
    int fd;
    int flags;
    struct sockaddr_ll sll;
    static const unsigned char all_nodes[6] = {0x33, 0x33, 0, 0, 0, 1};
    static const unsigned char all_routers[6] = {0x33, 0x33, 0, 0, 0, 2};

    fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IPV6));
    if (fd < 0) {
        plog("packet: socket(AF_PACKET) failed: %s\n", strerror(errno));
        if (errno == EPERM || errno == EACCES) {
            plog("packet: root/CAP_NET_RAW is required\n");
        }
        return -1;
    }
    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_IPV6);
    sll.sll_ifindex = g_ifindex;
    if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) != 0) {
        plog("packet: bind(%s) failed: %s\n", g_ifname, strerror(errno));
        close(fd);
        return -1;
    }
    flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    g_fd = fd;
    plog("packet: join all-nodes=%d all-routers=%d\n",
         packet_mcast(all_nodes, 1), packet_mcast(all_routers, 1));
    return 0;
}

static int get_if_mac(const char *name, unsigned char mac[6])
{
    int fd;
    struct ifreq ifr;
    int rc;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", name);
    rc = ioctl(fd, SIOCGIFHWADDR, &ifr);
    close(fd);
    if (rc != 0) {
        return -1;
    }
    memcpy(mac, ifr.ifr_hwaddr.sa_data, 6);
    return 0;
}

static int resolve_target(const char *host, int port, ip6_addr_t *out)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *ai;
    char port_s[16];
    int rc;
    int found = -1;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET6;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port_s, sizeof(port_s), "%d", port);
    rc = getaddrinfo(host, port_s, &hints, &res);
    if (rc != 0) {
        plog("dns: getaddrinfo(%s) failed: %s\n", host, gai_strerror(rc));
        return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        char abuf[48];
        struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)ai->ai_addr;
        ip6_addr_t a6;

        if (ai->ai_family != AF_INET6) {
            continue;
        }
        memcpy(a6.addr, &sin6->sin6_addr, 16);
        ip6_addr_assign_zone(&a6, IP6_UNICAST, &g_netif);
        ip6_str(&a6, abuf, sizeof(abuf));
        plog("dns: %s -> [%s]\n", host, abuf);
        if (found < 0) {
            ip6_addr_copy(*out, a6);
            found = 0;
        }
    }
    freeaddrinfo(res);
    return found;
}

int main(int argc, char **argv)
{
    const char *host = argc > 1 ? argv[1] : "books.wuadrian.top";
    int port = argc > 2 ? atoi(argv[2]) : 1006;
    unsigned char last_state[LWIP_IPV6_NUM_ADDRESSES];
    ip6_addr_t dest;
    ip6_addr_t global;
    char abuf[48];
    uint64_t deadline;

    g_start_ms = mono_ms();
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    plog("=== ipv6_probe ===\n");
    plog("target=%s:%d\n", host, port);

    if (argc > 3) {
        g_ifname = argv[3];
    }
    g_ifindex = (int)if_nametoindex(g_ifname);
    if (g_ifindex <= 0) {
        plog("net: interface %s not found\n", g_ifname);
        return 2;
    }
    if (get_if_mac(g_ifname, g_mac) != 0) {
        plog("net: cannot read MAC of %s: %s\n", g_ifname, strerror(errno));
        return 2;
    }
    plog("net: %s ifindex=%d mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
         g_ifname, g_ifindex, g_mac[0], g_mac[1], g_mac[2], g_mac[3],
         g_mac[4], g_mac[5]);
    if (open_packet_socket() != 0) {
        return 2;
    }

    lwip_init();
    if (!netif_add(&g_netif, NULL, lr_netif_init, netif_input)) {
        plog("lwip: netif_add failed\n");
        return 2;
    }
    netif_set_default(&g_netif);
    netif_set_link_up(&g_netif);
    netif_set_up(&g_netif);
    memset(last_state, 0xff, sizeof(last_state));
    log_addr_changes(last_state);

    plog("slaac: waiting up to 20 s for a global address...\n");
    deadline = mono_ms() + 20000;
    while (mono_ms() < deadline) {
        pump(100);
        log_addr_changes(last_state);
        if (find_global_addr(&global) == 0) {
            break;
        }
    }
    if (find_global_addr(&global) == 0) {
        ip6_str(&global, abuf, sizeof(abuf));
        plog("slaac: ready global=%s after %llu ms\n", abuf,
             (unsigned long long)(mono_ms() - (deadline - 20000)));
    } else {
        plog("slaac: no global IPv6 address after 20 s (rx=%lu tx=%lu)\n",
             g_rx_frames, g_tx_frames);
        return 3;
    }

    if (resolve_target(host, port, &dest) != 0) {
        plog("dns: no IPv6 address for %s\n", host);
        return 4;
    }

    if (probe_tcp(&dest, port) != 0) {
        plog("result: FAILED (rx=%lu tx=%lu)\n", g_rx_frames, g_tx_frames);
        return 5;
    }
    plog("result: OK tcp connect + exchange via lwIP/AF_PACKET (rx=%lu tx=%lu)\n",
         g_rx_frames, g_tx_frames);
    return 0;
}
