/* SPDX-License-Identifier: MIT */
/*
 * playos-init/src/net_health.c — link/lease health probes (Sprint 97)
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <ifaddrs.h>
#include <stdint.h>
#include <arpa/inet.h>
#include <poll.h>
#include <sys/time.h>
#include <linux/if_packet.h>
#include <linux/if_ether.h>

#include "playos-init/net_health.h"

int playos_net_read_flag_file(const char *path)
{
    char buf[32];
    ssize_t n;
    int fd;

    if (!path || !path[0])
        return 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    return buf[0] == '1';
}

int playos_net_carrier_is_up(const char *ifname)
{
    char path[128];
    int n;

    if (!ifname || !ifname[0])
        return 0;
    n = snprintf(path, sizeof(path), "/sys/class/net/%s/carrier", ifname);
    if (n <= 0 || (size_t)n >= sizeof(path))
        return 0;
    return playos_net_read_flag_file(path);
}

int playos_net_has_ipv4(const char *ifname)
{
    struct ifaddrs *ifas, *ifa;
    int found = 0;

    if (!ifname || !ifname[0])
        return 0;
    if (getifaddrs(&ifas) != 0)
        return 0;
    for (ifa = ifas; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (strcmp(ifa->ifa_name, ifname) == 0) {
            found = 1;
            break;
        }
    }
    freeifaddrs(ifas);
    return found;
}

int playos_net_route_file_default_gateway(const char *route_path,
                                          const char *ifname,
                                          uint32_t *gateway)
{
    FILE *f;
    char line[256];
    int found = -1;

    if (!route_path || !route_path[0] || !ifname || !ifname[0])
        return -1;
    f = fopen(route_path, "r");
    if (!f)
        return -1;
    if (fgets(line, sizeof(line), f) == NULL) { /* header */
        fclose(f);
        return -1;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char name[64];
        unsigned long dest = 0, gw = 0;
        unsigned int flags = 0;

        if (sscanf(line, "%63s %lx %lx %x", name, &dest, &gw, &flags) != 4)
            continue;
        if (dest != 0)
            continue;
        if (!(flags & 0x2u)) /* RTF_GATEWAY */
            continue;
        if (strcmp(name, ifname) == 0) {
            if (gateway)
                *gateway = (uint32_t)gw;
            found = 0;
            break;
        }
    }
    fclose(f);
    return found;
}

int playos_net_route_file_has_default(const char *route_path,
                                      const char *ifname)
{
    return playos_net_route_file_default_gateway(route_path, ifname, NULL) == 0;
}

int playos_net_has_default_route(const char *ifname)
{
    return playos_net_route_file_has_default("/proc/net/route", ifname);
}

int playos_net_link_recovered(const char *ifname)
{
    return playos_net_has_ipv4(ifname) && playos_net_has_default_route(ifname);
}

/* ── Sprint 114: L2 gateway probe (warm-reboot TX-only detection) ── */

int playos_net_probe_gateway_arp(const char *ifname, int timeout_ms)
{
    unsigned char pkt[42];
    unsigned char rbuf[128];
    struct sockaddr_ll sll;
    struct sockaddr_in *sin;
    struct ifreq ifr;
    uint32_t gateway = 0;
    unsigned char our_ip[4], gw_bytes[4];
    int sock, arp_sock;
    unsigned int ifindex;
    int reply = 0;

    if (!ifname || !ifname[0] || timeout_ms <= 0)
        return -1;
    ifindex = if_nametoindex(ifname);
    if (ifindex == 0)
        return -1;
    if (playos_net_route_file_default_gateway("/proc/net/route", ifname,
                                              &gateway) != 0)
        return -1;

    sock = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (sock < 0)
        return -1;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    if (ioctl(sock, SIOCGIFADDR, &ifr) != 0) {
        close(sock);
        return -1;
    }
    sin = (struct sockaddr_in *)&ifr.ifr_addr;
    memcpy(our_ip, &sin->sin_addr.s_addr, 4);

    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    if (ioctl(sock, SIOCGIFHWADDR, &ifr) != 0) {
        close(sock);
        return -1;
    }
    close(sock);

    memcpy(gw_bytes, &gateway, 4);

    memset(pkt, 0, sizeof(pkt));
    memset(pkt, 0xff, 6);
    memcpy(pkt + 6, ifr.ifr_hwaddr.sa_data, 6);
    pkt[12] = 0x08; pkt[13] = 0x06;               /* ARP */
    pkt[14] = 0x00; pkt[15] = 0x01;               /* Ethernet */
    pkt[16] = 0x08; pkt[17] = 0x00;               /* IPv4 */
    pkt[18] = 6; pkt[19] = 4;
    pkt[20] = 0x00; pkt[21] = 0x01;               /* request */
    memcpy(pkt + 22, ifr.ifr_hwaddr.sa_data, 6);
    memcpy(pkt + 28, our_ip, 4);
    /* target MAC zero (32..37) */
    memcpy(pkt + 38, gw_bytes, 4);

    arp_sock = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ARP));
    if (arp_sock < 0)
        return -1;

    memset(&sll, 0, sizeof(sll));
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ARP);
    sll.sll_ifindex = (int)ifindex;
    sll.sll_halen = 6;
    memset(sll.sll_addr, 0xff, 6);
    if (sendto(arp_sock, pkt, sizeof(pkt), 0,
               (struct sockaddr *)&sll, sizeof(sll)) != (ssize_t)sizeof(pkt)) {
        close(arp_sock);
        return -1;
    }

    for (;;) {
        struct pollfd pfd;
        struct sockaddr_ll from;
        socklen_t from_len = sizeof(from);
        ssize_t n;

        pfd.fd = arp_sock;
        pfd.events = POLLIN;
        pfd.revents = 0;
        {
            int pr = poll(&pfd, 1, timeout_ms);
            if (pr <= 0)
                break;   /* timeout or error */
        }
        n = recvfrom(arp_sock, rbuf, sizeof(rbuf), 0,
                     (struct sockaddr *)&from, &from_len);
        if (n < 42)
            continue;
        if (rbuf[12] != 0x08 || rbuf[13] != 0x06)
            continue;
        if (rbuf[20] != 0x00 || rbuf[21] != 0x02)   /* reply */
            continue;
        if (memcmp(rbuf + 28, gw_bytes, 4) != 0)    /* sender is gateway */
            continue;
        reply = 1;
        break;
    }
    close(arp_sock);
    return reply;
}

void playos_net_flush_ipv4(const char *ifname)
{
    struct ifreq ifr;
    struct sockaddr_in *sin;
    int fd;

    if (!ifname || !ifname[0])
        return;
    fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return;
    memset(&ifr, 0, sizeof(ifr));
    strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    sin = (struct sockaddr_in *)&ifr.ifr_addr;
    sin->sin_family = AF_INET;
    sin->sin_addr.s_addr = htonl(INADDR_ANY);
    (void)ioctl(fd, SIOCSIFADDR, &ifr);
    close(fd);
}
