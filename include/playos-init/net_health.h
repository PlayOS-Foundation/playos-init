/* SPDX-License-Identifier: MIT */
/*
 * playos-init/net_health.h — link/lease health probes (Sprint 97)
 *
 * Used by the post-resume network recovery tick: after s2idle the MT7921e
 * station can reassociate while dhcpcd never leases, so init restarts DHCP
 * only once the carrier is back and verifies the result with an address and
 * default-route check.
 */
#ifndef PLAYOS_INIT_NET_HEALTH_H
#define PLAYOS_INIT_NET_HEALTH_H

#include <stdint.h>

/* 1 when the file at `path` starts with '1' (e.g. sysfs carrier), else 0. */
int playos_net_read_flag_file(const char *path);

/* 1 when /sys/class/net/<ifname>/carrier reads "1". */
int playos_net_carrier_is_up(const char *ifname);

/* 1 when <ifname> currently has an IPv4 address assigned. */
int playos_net_has_ipv4(const char *ifname);

/* 1 when the routing table read from `route_path` (proc/net/route format)
 * contains a default gateway route on <ifname>. The path is a parameter so
 * host tests can drive it with a fixture. */
int playos_net_route_file_has_default(const char *route_path,
                                      const char *ifname);

/* Same check against /proc/net/route. */
int playos_net_has_default_route(const char *ifname);

/* Extract the default gateway for <ifname> from a route file in
 * /proc/net/route format. The gateway is stored in network byte order bytes
 * (ready for sockaddr_in / ARP packets). Returns 0 on success, -1 if absent. */
int playos_net_route_file_default_gateway(const char *route_path,
                                          const char *ifname,
                                          uint32_t *gateway);

/* ARP-probe the default gateway on <ifname> (L2 health check for a station
 * that may be TX-only after a warm reboot). Returns 1 when an ARP reply from
 * the gateway arrives, 0 on timeout, -1 when probing is unavailable
 * (no interface/gateway/raw-socket permission). */
int playos_net_probe_gateway_arp(const char *ifname, int timeout_ms);

/* 1 when the interface has both an IPv4 address and a default route. */
int playos_net_link_recovered(const char *ifname);

/* Remove the interface's IPv4 address so stale state cannot masquerade as a
 * live lease while post-resume recovery waits for DHCP. */
void playos_net_flush_ipv4(const char *ifname);

#endif /* PLAYOS_INIT_NET_HEALTH_H */
