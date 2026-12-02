#ifndef COMMON_CONFIG_H
#define COMMON_CONFIG_H

#include <chiaki/regist.h>
#include <chiaki/session.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEFAULT_CONFIG_PATH "/data/config.json"

typedef struct app_config_t {
    bool ps5;
    char host[256];            // Optional static IP/hostname; empty = auto-discover on LAN
    char iface[64];            // Optional network interface name (e.g. "eth0"); empty = any
    char server_nickname[64];  // Console nickname from registration
    uint8_t psn_account_id[CHIAKI_PSN_ACCOUNT_ID_SIZE];
    char regist_key[CHIAKI_SESSION_AUTH_SIZE];
    uint8_t rp_key[0x10];      // "morning" key in ChiakiConnectInfo
} AppConfig;

/**
 * Load AppConfig from a JSON file.
 * Returns 0 on success, -1 on error (prints diagnostic to stderr).
 */
int app_config_load(const char *path, AppConfig *cfg);

/**
 * Save AppConfig to a JSON file (creating parent directory if needed).
 * Returns 0 on success, -1 on error (prints diagnostic to stderr).
 */
int app_config_save(const char *path, const AppConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif // COMMON_CONFIG_H
