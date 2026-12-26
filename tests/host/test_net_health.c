/*
 * tests/host/test_net_health.c — Sprint 97 post-resume network health probes.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "playos-init/net_health.h"

int main(void)
{
    char dir[] = "/tmp/pl-net-health-XXXXXX";
    char path[512];
    char buf[512];
    FILE *f;

    assert(mkdtemp(dir) != NULL);

    /* Flag/carrier file reader */
    snprintf(path, sizeof(path), "%s/carrier", dir);
    f = fopen(path, "w");
    assert(f != NULL);
    fputs("1\n", f);
    fclose(f);
    assert(playos_net_read_flag_file(path) == 1);

    f = fopen(path, "w");
    assert(f != NULL);
    fputs("0\n", f);
    fclose(f);
    assert(playos_net_read_flag_file(path) == 0);

    f = fopen(path, "w");
    assert(f != NULL);
    fclose(f);
    assert(playos_net_read_flag_file(path) == 0);

    assert(playos_net_read_flag_file("/nonexistent/pl-carrier") == 0);
    assert(playos_net_read_flag_file(NULL) == 0);
    assert(playos_net_carrier_is_up("no-such-if") == 0);
    assert(playos_net_carrier_is_up(NULL) == 0);

    /* Routing table parsing (proc/net/route format) */
    snprintf(path, sizeof(path), "%s/route", dir);
    f = fopen(path, "w");
    assert(f != NULL);
    fprintf(f,
            "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
            "wlp6s0\t00000000\t0100A8C0\t0003\t0\t0\t1000\t00000000\t0\t0\t0\n"
            "wlp6s0\t0000A8C0\t00000000\t0001\t0\t0\t1000\t00FFFFFF\t0\t0\t0\n"
            "enp0s3\t00000000\t0100A8C0\t0003\t0\t0\t0\t00000000\t0\t0\t0\n");
    fclose(f);
    assert(playos_net_route_file_has_default(path, "wlp6s0") == 1);
    assert(playos_net_route_file_has_default(path, "enp0s3") == 1);
    assert(playos_net_route_file_has_default(path, "wlan0") == 0);
    assert(playos_net_route_file_has_default(path, NULL) == 0);
    assert(playos_net_route_file_has_default(NULL, "wlp6s0") == 0);
    assert(playos_net_route_file_has_default("/nonexistent/pl-route",
                                             "wlp6s0") == 0);

    /* Subnet route and non-gateway default must not count as a default route */
    f = fopen(path, "w");
    assert(f != NULL);
    fprintf(f,
            "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
            "wlp6s0\t0000A8C0\t00000000\t0001\t0\t0\t1000\t00FFFFFF\t0\t0\t0\n"
            "wlp6s0\t00000000\t00000000\t0001\t0\t0\t1000\t00000000\t0\t0\t0\n");
    fclose(f);
    assert(playos_net_route_file_has_default(path, "wlp6s0") == 0);

    /* Header-only and empty fixtures */
    f = fopen(path, "w");
    assert(f != NULL);
    fputs("Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n",
          f);
    fclose(f);
    assert(playos_net_route_file_has_default(path, "wlp6s0") == 0);

    f = fopen(path, "w");
    assert(f != NULL);
    fclose(f);
    assert(playos_net_route_file_has_default(path, "wlp6s0") == 0);

    /* Live probes on the host: missing interface never looks recovered */
    assert(playos_net_has_ipv4("no-such-if") == 0);
    assert(playos_net_has_default_route("no-such-if") == 0);
    assert(playos_net_link_recovered("no-such-if") == 0);
    playos_net_flush_ipv4("no-such-if");
    playos_net_flush_ipv4(NULL);

    /* Clear a fixture address check: buf/path still valid, no leaks expected */
    snprintf(buf, sizeof(buf), "%s/route", dir);
    assert(strcmp(buf, path) == 0);

    unlink(path);
    snprintf(path, sizeof(path), "%s/carrier", dir);
    unlink(path);
    rmdir(dir);
    puts("net_health: OK");
    return 0;
}
