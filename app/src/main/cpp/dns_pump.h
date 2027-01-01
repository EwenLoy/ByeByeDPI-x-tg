/*
    dns_pump.h — DNS interception pump for ByeByeDPI x TG.

    The pump owns the TUN file descriptor, intercepts DNS traffic on port 53
    (UDP and TCP, IPv4) and forwards it to a local DNSCrypt resolver. All
    other packets are relayed to hev-socks5-tunnel through a socketpair,
    leaving the tunnel itself untouched.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.
*/
#ifndef DNS_PUMP_H
#define DNS_PUMP_H

#define DNS_ADDR_MAX 64
#define DNS_PATH_MAX 256

typedef struct dns_pump_config {
    char resolver_address[DNS_ADDR_MAX]; /* IPv4 address in dotted-quad notation */
    int resolver_port;                   /* UDP port of the DNSCrypt resolver */
    int logging;                         /* non-zero: append DNS log lines to log_path */
    char log_path[DNS_PATH_MAX];         /* absolute path of the DNS log file */
} dns_pump_config;

/*
 * Starts the DNS pump thread. The pump owns tun_fd, intercepts DNS traffic
 * (UDP and TCP port 53, IPv4 only), forwards it to the configured resolver
 * and relays every other packet to/from *tunnel_fd_out. The caller must pass
 * *tunnel_fd_out to the tunnel as its tun fd. The pump never closes tun_fd;
 * the socketpair ends are closed by dns_pump_stop().
 *
 * Returns 0 on success, -1 on failure (nothing is left running).
 */
int dns_pump_start(int tun_fd, const dns_pump_config *config, int *tunnel_fd_out);

/*
 * Signals the pump to stop and waits for its thread. No-op when the pump is
 * not running. Must be called after the tunnel thread has exited, because
 * the tunnel still uses one socketpair end as its tun fd.
 */
void dns_pump_stop(void);

/* Non-zero while the pump thread is running. */
int dns_pump_active(void);

#endif /* DNS_PUMP_H */
