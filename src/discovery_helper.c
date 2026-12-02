#define _DEFAULT_SOURCE

#include "discovery_helper.h"

#include <arpa/inet.h>
#include <chiaki/thread.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct discovery_ctx_t {
    ChiakiMutex mutex;
    DiscoveredConsole *consoles;
    size_t max_consoles;
    size_t count;
} DiscoveryCtx;

static void on_host_discovered(ChiakiDiscoveryHost *host, void *user) {
    DiscoveryCtx *ctx = (DiscoveryCtx *)user;
    if (!host || !chiaki_discovery_host_is_ps5(host)) {
        return;
    }

    chiaki_mutex_lock(&ctx->mutex);
    for (size_t i = 0; i < ctx->count; i++) {
        if (host->host_addr && strcmp(ctx->consoles[i].host_addr, host->host_addr) == 0) {
            chiaki_mutex_unlock(&ctx->mutex);
            return;
        }
    }

    if (ctx->count < ctx->max_consoles) {
        DiscoveredConsole *dst = &ctx->consoles[ctx->count++];
        memset(dst, 0, sizeof(*dst));
        dst->state = host->state;
        dst->target = chiaki_discovery_host_system_version_target(host);
        if (dst->target == CHIAKI_TARGET_PS5_UNKNOWN) {
            dst->target = CHIAKI_TARGET_PS5_1;
        }
        if (host->host_addr) {
            snprintf(dst->host_addr, sizeof(dst->host_addr), "%s", host->host_addr);
        }
        if (host->host_name) {
            snprintf(dst->host_name, sizeof(dst->host_name), "%s", host->host_name);
        }
        if (host->host_id) {
            snprintf(dst->host_id, sizeof(dst->host_id), "%s", host->host_id);
        }
        if (host->system_version) {
            snprintf(dst->system_version, sizeof(dst->system_version), "%s", host->system_version);
        }
    }
    chiaki_mutex_unlock(&ctx->mutex);
}

static void send_broadcast_to_ifaces(ChiakiDiscovery *discovery, ChiakiDiscoveryPacket *pkt, const char *iface_name, ChiakiLog *log) {
    bool has_iface_filter = (iface_name && iface_name[0] != '\0');
    bool matched_iface = false;

    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == 0) {
        for (struct ifaddrs *ifa = ifaddr; ifa != NULL; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) {
                continue;
            }
            if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) {
                continue;
            }
            if (has_iface_filter && (!ifa->ifa_name || strcmp(ifa->ifa_name, iface_name) != 0)) {
                continue;
            }
            if ((ifa->ifa_flags & IFF_BROADCAST) && ifa->ifa_broadaddr && ifa->ifa_broadaddr->sa_family == AF_INET) {
                struct sockaddr_in bcast_addr;
                memcpy(&bcast_addr, ifa->ifa_broadaddr, sizeof(bcast_addr));
                bcast_addr.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
                ChiakiErrorCode err = chiaki_discovery_send(discovery, pkt, (struct sockaddr *)&bcast_addr, sizeof(bcast_addr));
                if (err != CHIAKI_ERR_SUCCESS) {
                    CHIAKI_LOGV(log, "Broadcast send on %s failed: %s", ifa->ifa_name, chiaki_error_string(err));
                } else {
                    matched_iface = true;
                }
            }
        }
        freeifaddrs(ifaddr);
    }

    if (has_iface_filter && !matched_iface) {
        CHIAKI_LOGW(log, "Interface '%s' not found or has no IPv4 broadcast address", iface_name);
    }

    // Also send to global 255.255.255.255 as fallback (bound to iface_name if SO_BINDTODEVICE succeeded)
    struct sockaddr_in global_bcast = {0};
    global_bcast.sin_family = AF_INET;
    global_bcast.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
    global_bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    chiaki_discovery_send(discovery, pkt, (struct sockaddr *)&global_bcast, sizeof(global_bcast));
}

int discover_ps5_consoles(ChiakiLog *log,
                          const char *target_host,
                          const char *iface_name,
                          unsigned int timeout_ms,
                          DiscoveredConsole *out_consoles,
                          size_t max_consoles) {
    if (!out_consoles || max_consoles == 0) {
        return 0;
    }

    ChiakiDiscovery discovery;
    if (chiaki_discovery_init(&discovery, log, AF_INET) != CHIAKI_ERR_SUCCESS) {
        CHIAKI_LOGE(log, "chiaki_discovery_init failed");
        return -1;
    }

    int bcast = 1;
    setsockopt(discovery.socket, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));

    if (iface_name && iface_name[0] != '\0') {
        if (setsockopt(discovery.socket, SOL_SOCKET, SO_BINDTODEVICE, iface_name, (socklen_t)(strlen(iface_name) + 1)) != 0) {
            CHIAKI_LOGW(log, "SO_BINDTODEVICE(%s) failed (non-fatal)", iface_name);
        }
    }

    DiscoveryCtx ctx = {0};
    ctx.consoles = out_consoles;
    ctx.max_consoles = max_consoles;
    chiaki_mutex_init(&ctx.mutex, false);

    ChiakiDiscoveryThread thread;
    if (chiaki_discovery_thread_start(&thread, &discovery, on_host_discovered, &ctx) != CHIAKI_ERR_SUCCESS) {
        CHIAKI_LOGE(log, "chiaki_discovery_thread_start failed");
        chiaki_mutex_fini(&ctx.mutex);
        chiaki_discovery_fini(&discovery);
        return -1;
    }

    ChiakiDiscoveryPacket pkt = {0};
    pkt.cmd = CHIAKI_DISCOVERY_CMD_SRCH;
    pkt.protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5;

    if (target_host && target_host[0] != '\0') {
        struct addrinfo hints = {0};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        struct addrinfo *res = NULL;
        if (getaddrinfo(target_host, NULL, &hints, &res) == 0 && res) {
            struct sockaddr_in dest_addr;
            memcpy(&dest_addr, res->ai_addr, sizeof(dest_addr));
            dest_addr.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
            freeaddrinfo(res);
            ChiakiErrorCode err = chiaki_discovery_send(&discovery, &pkt, (struct sockaddr *)&dest_addr, sizeof(dest_addr));
            if (err != CHIAKI_ERR_SUCCESS) {
                CHIAKI_LOGW(log, "chiaki_discovery_send(%s) failed: %s", target_host, chiaki_error_string(err));
            }
        } else {
            CHIAKI_LOGE(log, "Failed to resolve discovery target '%s'", target_host);
        }
    } else {
        send_broadcast_to_ifaces(&discovery, &pkt, iface_name, log);
    }

    usleep((useconds_t)timeout_ms * 1000);

    chiaki_discovery_thread_stop(&thread);
    chiaki_discovery_fini(&discovery);

    size_t count = ctx.count;
    chiaki_mutex_fini(&ctx.mutex);
    return (int)count;
}
