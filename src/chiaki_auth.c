#include "common_config.h"
#include "discovery_helper.h"

#include <chiaki/base64.h>
#include <chiaki/common.h>
#include <chiaki/log.h>
#include <chiaki/regist.h>
#include <chiaki/thread.h>
#include <curl/curl.h>
#include <getopt.h>
#include <json.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PSN_CLIENT_ID     "ba495a24-818c-472b-b12d-ff231c1b5745"
#define PSN_CLIENT_SECRET "mvaiZkRsAsI1IBkY"
#define PSN_REDIRECT_URI  "https://remoteplay.dl.playstation.net/remoteplay/redirect"
#define PSN_LOGIN_URL     "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/authorize?service_entity=urn:service-entity:psn&response_type=code&client_id=" PSN_CLIENT_ID "&redirect_uri=" PSN_REDIRECT_URI "&scope=psn:clientapp&request_locale=en_US&ui=pr&service_logo=ps&layout_type=popup&smcid=remoteplay&prompt=always&PlatformPrivacyWs1=minimal&"
#define PSN_TOKEN_URL     "https://auth.api.sonyentertainmentnetwork.com/2.0/oauth/token"

typedef struct curl_buf_t {
    char *data;
    size_t size;
} CurlBuf;

static size_t curl_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t total = size * nmemb;
    CurlBuf *buf = (CurlBuf *)userp;
    char *ptr = realloc(buf->data, buf->size + total + 1);
    if (!ptr) {
        return 0;
    }
    buf->data = ptr;
    memcpy(buf->data + buf->size, contents, total);
    buf->size += total;
    buf->data[buf->size] = '\0';
    return total;
}

static void trim_line(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static int read_line_prompt(const char *prompt, char *out, size_t out_size) {
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(out, (int)out_size, stdin)) {
        return -1;
    }
    trim_line(out);
    return 0;
}

static int extract_oauth_code(const char *input, char *code_out, size_t code_out_size) {
    const char *p = strstr(input, "code=");
    if (p) {
        p += 5;
        const char *end = strpbrk(p, "&# \t\r\n");
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len == 0 || len >= code_out_size) {
            return -1;
        }
        memcpy(code_out, p, len);
        code_out[len] = '\0';
        return 0;
    }
    // Allow raw code if no URL scheme is present
    if (strstr(input, "://") == NULL && strlen(input) > 0 && strlen(input) < code_out_size) {
        snprintf(code_out, code_out_size, "%s", input);
        return 0;
    }
    return -1;
}

static int fetch_psn_account_id(uint8_t out_account_id[CHIAKI_PSN_ACCOUNT_ID_SIZE]) {
    printf("\n=== Step 1: PSN Account Login ===\n");
    printf("NOTE: To use this device as a SECOND controller, log in with your\n");
    printf("      SECONDARY PSN account (the one that will be Player 2 on PS5).\n\n");
    printf("Open this URL in a browser and log in:\n\n%s\n\n", PSN_LOGIN_URL);

    char input[2048];
    if (read_line_prompt("After login (page shows \"redirect\"), paste the full URL here:\n> ", input, sizeof(input)) != 0) {
        return -1;
    }

    char code[512];
    if (extract_oauth_code(input, code, sizeof(code)) != 0) {
        fprintf(stderr, "Error: Could not find 'code=' parameter in pasted URL.\n");
        return -1;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        fprintf(stderr, "Error: curl_easy_init failed\n");
        return -1;
    }

    char *escaped_code = curl_easy_escape(curl, code, 0);
    if (!escaped_code) {
        curl_easy_cleanup(curl);
        return -1;
    }

    char post_fields[1024];
    snprintf(post_fields, sizeof(post_fields),
             "grant_type=authorization_code&code=%s&redirect_uri=%s&",
             escaped_code, PSN_REDIRECT_URI);
    curl_free(escaped_code);

    CurlBuf resp = {0};
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");

    curl_easy_setopt(curl, CURLOPT_URL, PSN_TOKEN_URL);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
    curl_easy_setopt(curl, CURLOPT_USERNAME, PSN_CLIENT_ID);
    curl_easy_setopt(curl, CURLOPT_PASSWORD, PSN_CLIENT_SECRET);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_fields);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);

    printf("Requesting OAuth token...\n");
    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_slist_free_all(headers);

    if (res != CURLE_OK || http_code != 200) {
        fprintf(stderr, "OAuth token request failed (curl=%d, http=%ld): %s\n",
                (int)res, http_code, resp.data ? resp.data : "");
        free(resp.data);
        curl_easy_cleanup(curl);
        return -1;
    }

    json_object *token_json = json_tokener_parse(resp.data);
    free(resp.data);
    if (!token_json) {
        fprintf(stderr, "Failed to parse OAuth token JSON\n");
        curl_easy_cleanup(curl);
        return -1;
    }

    json_object *access_token_obj = NULL;
    if (!json_object_object_get_ex(token_json, "access_token", &access_token_obj)) {
        fprintf(stderr, "Missing 'access_token' in OAuth response\n");
        json_object_put(token_json);
        curl_easy_cleanup(curl);
        return -1;
    }

    const char *access_token = json_object_get_string(access_token_obj);
    char *escaped_token = curl_easy_escape(curl, access_token, 0);
    json_object_put(token_json);

    char account_url[1024];
    snprintf(account_url, sizeof(account_url), "%s/%s", PSN_TOKEN_URL, escaped_token);
    curl_free(escaped_token);

    // Reset curl for GET request
    curl_easy_reset(curl);
    CurlBuf acct_resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, account_url);
    curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
    curl_easy_setopt(curl, CURLOPT_USERNAME, PSN_CLIENT_ID);
    curl_easy_setopt(curl, CURLOPT_PASSWORD, PSN_CLIENT_SECRET);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &acct_resp);

    printf("Requesting PSN account info...\n");
    res = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || http_code != 200) {
        fprintf(stderr, "Account info request failed (curl=%d, http=%ld): %s\n",
                (int)res, http_code, acct_resp.data ? acct_resp.data : "");
        free(acct_resp.data);
        return -1;
    }

    json_object *acct_json = json_tokener_parse(acct_resp.data);
    free(acct_resp.data);
    if (!acct_json) {
        fprintf(stderr, "Failed to parse account info JSON\n");
        return -1;
    }

    json_object *user_id_obj = NULL;
    if (!json_object_object_get_ex(acct_json, "user_id", &user_id_obj)) {
        fprintf(stderr, "Missing 'user_id' in account info JSON\n");
        json_object_put(acct_json);
        return -1;
    }

    const char *user_id_str = json_object_get_string(user_id_obj);
    uint64_t user_id = strtoull(user_id_str, NULL, 10);
    json_object_put(acct_json);

    // Encode user_id as 8-byte little-endian (matching psn-account-id.py)
    for (int i = 0; i < CHIAKI_PSN_ACCOUNT_ID_SIZE; i++) {
        out_account_id[i] = (uint8_t)((user_id >> (8 * i)) & 0xff);
    }

    char b64[64] = {0};
    chiaki_base64_encode(out_account_id, CHIAKI_PSN_ACCOUNT_ID_SIZE, b64, sizeof(b64));
    printf("Obtained PSN Account ID (base64): %s\n", b64);
    return 0;
}

typedef struct regist_wait_ctx_t {
    ChiakiMutex mutex;
    ChiakiCond cond;
    bool done;
    ChiakiRegistEventType result;
    ChiakiRegisteredHost host;
} RegistWaitCtx;

static void on_regist_event(ChiakiRegistEvent *event, void *user) {
    RegistWaitCtx *ctx = (RegistWaitCtx *)user;
    chiaki_mutex_lock(&ctx->mutex);
    ctx->result = event->type;
    if (event->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS && event->registered_host) {
        ctx->host = *event->registered_host;
    }
    ctx->done = true;
    chiaki_mutex_unlock(&ctx->mutex);
    chiaki_cond_signal(&ctx->cond);
}

static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n"
           "Options:\n"
           "  -c, --config <path>      Output config path (default: %s or $CHIAKI_CONFIG)\n"
           "  -H, --host <ip>          PS5 IP address (optional; auto-discovers on LAN if omitted)\n"
           "  -i, --interface <name>   Network interface for PS5 discovery (e.g. eth0, or $CHIAKI_INTERFACE)\n"
           "  -a, --account-id <b64>   Base64 PSN Account ID (optional; skips OAuth login)\n"
           "  -s, --save-host          Save static PS5 IP in config instead of LAN auto-discovery\n"
           "      --help               Show this help\n",
           prog, DEFAULT_CONFIG_PATH);
}

int main(int argc, char *argv[]) {
    const char *config_path = getenv("CHIAKI_CONFIG");
    if (!config_path || config_path[0] == '\0') {
        config_path = DEFAULT_CONFIG_PATH;
    }
    const char *host_opt = NULL;
    const char *iface_opt = getenv("CHIAKI_INTERFACE");
    const char *account_b64_opt = NULL;
    bool save_host = false;

    static struct option long_opts[] = {
        { "config", required_argument, 0, 'c' },
        { "host", required_argument, 0, 'H' },
        { "interface", required_argument, 0, 'i' },
        { "account-id", required_argument, 0, 'a' },
        { "save-host", no_argument, 0, 's' },
        { "help", no_argument, 0, '?' },
        { 0, 0, 0, 0 }
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "c:H:i:a:s", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'c':
                config_path = optarg;
                break;
            case 'H':
                host_opt = optarg;
                break;
            case 'i':
                iface_opt = optarg;
                break;
            case 'a':
                account_b64_opt = optarg;
                break;
            case 's':
                save_host = true;
                break;
            default:
                print_usage(argv[0]);
                return (opt == '?') ? 0 : 1;
        }
    }

    if (chiaki_lib_init() != CHIAKI_ERR_SUCCESS) {
        fprintf(stderr, "chiaki_lib_init failed\n");
        return 1;
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);

    ChiakiLog log;
    chiaki_log_init(&log, CHIAKI_LOG_INFO | CHIAKI_LOG_WARNING | CHIAKI_LOG_ERROR, chiaki_log_cb_print, NULL);

    AppConfig cfg = {0};
    cfg.ps5 = true;

    if (account_b64_opt) {
        size_t out_len = sizeof(cfg.psn_account_id);
        if (chiaki_base64_decode(account_b64_opt, strlen(account_b64_opt), cfg.psn_account_id, &out_len) != CHIAKI_ERR_SUCCESS ||
            out_len != sizeof(cfg.psn_account_id)) {
            fprintf(stderr, "Invalid base64 PSN Account ID provided via --account-id\n");
            curl_global_cleanup();
            return 1;
        }
    } else {
        if (fetch_psn_account_id(cfg.psn_account_id) != 0) {
            curl_global_cleanup();
            return 1;
        }
    }

    printf("\n=== Step 2: Locate PS5 Console ===\n");
    DiscoveredConsole consoles[8];
    int found = discover_ps5_consoles(&log, host_opt, iface_opt, 2000, consoles, 8);
    char target_ip[256] = {0};
    ChiakiTarget target_version = CHIAKI_TARGET_PS5_1;

    if (found > 0) {
        int chosen = 0;
        if (found > 1) {
            printf("Found %d PS5 consoles:\n", found);
            for (int i = 0; i < found; i++) {
                printf("  [%d] %s (%s) - %s\n", i + 1,
                       consoles[i].host_name[0] ? consoles[i].host_name : "PS5",
                       consoles[i].host_addr,
                       chiaki_discovery_host_state_string(consoles[i].state));
            }
            char sel[32];
            if (read_line_prompt("Select console number: ", sel, sizeof(sel)) == 0) {
                int idx = atoi(sel) - 1;
                if (idx >= 0 && idx < found) {
                    chosen = idx;
                }
            }
        }
        snprintf(target_ip, sizeof(target_ip), "%s", consoles[chosen].host_addr);
        target_version = consoles[chosen].target;
        printf("Selected PS5: %s at %s (state: %s)\n",
               consoles[chosen].host_name[0] ? consoles[chosen].host_name : "PS5",
               target_ip,
               chiaki_discovery_host_state_string(consoles[chosen].state));
        if (consoles[chosen].state != CHIAKI_DISCOVERY_HOST_STATE_READY) {
            printf("WARNING: PS5 does not appear to be awake (READY). Turn it on before entering the PIN.\n");
        }
    } else if (host_opt && host_opt[0] != '\0') {
        snprintf(target_ip, sizeof(target_ip), "%s", host_opt);
        printf("Discovery got no response; proceeding with specified host %s\n", target_ip);
    } else {
        if (read_line_prompt("No PS5 discovered on LAN. Enter PS5 IP address manually: ", target_ip, sizeof(target_ip)) != 0 ||
            target_ip[0] == '\0') {
            fprintf(stderr, "No PS5 IP provided.\n");
            curl_global_cleanup();
            return 1;
        }
    }

    printf("\n=== Step 3: PS5 PIN Registration ===\n");
    printf("On your PS5, go to:\n");
    printf("  Settings -> System -> Remote Play -> Link Device\n");
    char pin_str[32];
    if (read_line_prompt("Enter the 8-digit PIN shown on PS5: ", pin_str, sizeof(pin_str)) != 0) {
        curl_global_cleanup();
        return 1;
    }
    uint32_t pin = (uint32_t)strtoul(pin_str, NULL, 10);

    ChiakiRegistInfo regist_info = {0};
    regist_info.target = target_version;
    regist_info.host = target_ip;
    regist_info.broadcast = false;
    memcpy(regist_info.psn_account_id, cfg.psn_account_id, sizeof(cfg.psn_account_id));
    regist_info.pin = pin;

    RegistWaitCtx wait_ctx = {0};
    chiaki_mutex_init(&wait_ctx.mutex, false);
    chiaki_cond_init(&wait_ctx.cond);

    ChiakiRegist regist;
    if (chiaki_regist_start(&regist, &log, &regist_info, on_regist_event, &wait_ctx) != CHIAKI_ERR_SUCCESS) {
        fprintf(stderr, "Failed to start registration\n");
        chiaki_cond_fini(&wait_ctx.cond);
        chiaki_mutex_fini(&wait_ctx.mutex);
        curl_global_cleanup();
        return 1;
    }

    chiaki_mutex_lock(&wait_ctx.mutex);
    while (!wait_ctx.done) {
        chiaki_cond_wait(&wait_ctx.cond, &wait_ctx.mutex);
    }
    chiaki_mutex_unlock(&wait_ctx.mutex);

    chiaki_regist_fini(&regist);
    chiaki_cond_fini(&wait_ctx.cond);
    chiaki_mutex_fini(&wait_ctx.mutex);

    if (wait_ctx.result != CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS) {
        fprintf(stderr, "PS5 registration failed (result=%d). Make sure PS5 is awake, PIN is fresh, and Account ID matches the signed-in PS5 user.\n",
                (int)wait_ctx.result);
        curl_global_cleanup();
        return 1;
    }

    memcpy(cfg.regist_key, wait_ctx.host.rp_regist_key, sizeof(cfg.regist_key));
    memcpy(cfg.rp_key, wait_ctx.host.rp_key, sizeof(cfg.rp_key));
    snprintf(cfg.server_nickname, sizeof(cfg.server_nickname), "%s", wait_ctx.host.server_nickname);
    snprintf(cfg.host, sizeof(cfg.host), "%s", target_ip);
    if (iface_opt && iface_opt[0] != '\0') {
        snprintf(cfg.iface, sizeof(cfg.iface), "%s", iface_opt);
    }
    (void)save_host;

    if (app_config_save(config_path, &cfg) != 0) {
        curl_global_cleanup();
        return 1;
    }

    printf("\nRegistration succeeded for console '%s'!\n", cfg.server_nickname);
    printf("Credentials saved to: %s\n", config_path);
    printf("You can now start the headless controller service with Docker Compose.\n");

    curl_global_cleanup();
    return 0;
}
