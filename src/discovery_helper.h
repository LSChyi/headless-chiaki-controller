#ifndef DISCOVERY_HELPER_H
#define DISCOVERY_HELPER_H

#include <chiaki/discovery.h>
#include <chiaki/log.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct discovered_console_t {
    ChiakiDiscoveryHostState state;
    ChiakiTarget target;
    char host_addr[256];
    char host_name[128];
    char host_id[64];
    char system_version[32];
} DiscoveredConsole;

/**
 * Discover PS5 consoles on the LAN (or query a specific host if target_host is non-empty).
 * If iface_name is non-empty (e.g. "eth0"), binds/restricts discovery to that network interface.
 * Returns the number of consoles found (up to max_consoles), or -1 on fatal error.
 */
int discover_ps5_consoles(ChiakiLog *log,
                          const char *target_host,
                          const char *iface_name,
                          unsigned int timeout_ms,
                          DiscoveredConsole *out_consoles,
                          size_t max_consoles);

#ifdef __cplusplus
}
#endif

#endif // DISCOVERY_HELPER_H
