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

int playos_net_route_file_has_default(const char *route_path,
                                      const char *ifname)
{
    FILE *f;
    char line[256];
    int found = 0;

    if (!route_path || !route_path[0] || !ifname || !ifname[0])
        return 0;
    f = fopen(route_path, "r");
    if (!f)
        return 0;
    if (fgets(line, sizeof(line), f) == NULL) { /* header */
        fclose(f);
        return 0;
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
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

int playos_net_has_default_route(const char *ifname)
{
    return playos_net_route_file_has_default("/proc/net/route", ifname);
}

int playos_net_link_recovered(const char *ifname)
{
    return playos_net_has_ipv4(ifname) && playos_net_has_default_route(ifname);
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
