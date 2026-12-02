#include "common_config.h"

#include <chiaki/base64.h>
#include <errno.h>
#include <json.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int ensure_parent_dir(const char *file_path) {
    char *copy = strdup(file_path);
    if (!copy) {
        return -1;
    }
    char *dir = dirname(copy);
    if (dir && strcmp(dir, ".") != 0 && strcmp(dir, "/") != 0) {
        struct stat st;
        if (stat(dir, &st) != 0) {
            if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
                fprintf(stderr, "Failed to create directory '%s': %s\n", dir, strerror(errno));
                free(copy);
                return -1;
            }
        }
    }
    free(copy);
    return 0;
}

static int decode_b64_exact(const char *b64, uint8_t *out, size_t expected_len, const char *field_name) {
    if (!b64 || b64[0] == '\0') {
        fprintf(stderr, "Missing '%s' in config\n", field_name);
        return -1;
    }
    size_t out_len = expected_len;
    ChiakiErrorCode err = chiaki_base64_decode(b64, strlen(b64), out, &out_len);
    if (err != CHIAKI_ERR_SUCCESS || out_len != expected_len) {
        fprintf(stderr, "Invalid base64 for '%s' (expected %zu bytes, got %zu, err=%d)\n",
                field_name, expected_len, out_len, (int)err);
        return -1;
    }
    return 0;
}

int app_config_load(const char *path, AppConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->ps5 = true;

    json_object *root = json_object_from_file(path);
    if (!root) {
        fprintf(stderr, "Failed to read config file '%s': %s\n", path, json_util_get_last_err());
        return -1;
    }

    json_object *obj = NULL;
    if (json_object_object_get_ex(root, "ps5", &obj)) {
        cfg->ps5 = json_object_get_boolean(obj);
    }
    if (json_object_object_get_ex(root, "host", &obj)) {
        const char *s = json_object_get_string(obj);
        if (s) {
            snprintf(cfg->host, sizeof(cfg->host), "%s", s);
        }
    }
    if (json_object_object_get_ex(root, "interface", &obj)) {
        const char *s = json_object_get_string(obj);
        if (s) {
            snprintf(cfg->iface, sizeof(cfg->iface), "%s", s);
        }
    }
    if (json_object_object_get_ex(root, "server_nickname", &obj)) {
        const char *s = json_object_get_string(obj);
        if (s) {
            snprintf(cfg->server_nickname, sizeof(cfg->server_nickname), "%s", s);
        }
    }

    const char *psn_b64 = NULL;
    const char *regist_b64 = NULL;
    const char *rp_key_b64 = NULL;

    if (json_object_object_get_ex(root, "psn_account_id", &obj)) {
        psn_b64 = json_object_get_string(obj);
    }
    if (json_object_object_get_ex(root, "regist_key", &obj)) {
        regist_b64 = json_object_get_string(obj);
    }
    if (json_object_object_get_ex(root, "rp_key", &obj)) {
        rp_key_b64 = json_object_get_string(obj);
    }

    int rc = 0;
    if (decode_b64_exact(psn_b64, cfg->psn_account_id, sizeof(cfg->psn_account_id), "psn_account_id") != 0 ||
        decode_b64_exact(regist_b64, (uint8_t *)cfg->regist_key, sizeof(cfg->regist_key), "regist_key") != 0 ||
        decode_b64_exact(rp_key_b64, cfg->rp_key, sizeof(cfg->rp_key), "rp_key") != 0) {
        rc = -1;
    }

    json_object_put(root);
    return rc;
}

int app_config_save(const char *path, const AppConfig *cfg) {
    if (ensure_parent_dir(path) != 0) {
        return -1;
    }

    char psn_b64[64] = {0};
    char regist_b64[64] = {0};
    char rp_key_b64[64] = {0};

    if (chiaki_base64_encode(cfg->psn_account_id, sizeof(cfg->psn_account_id), psn_b64, sizeof(psn_b64)) != CHIAKI_ERR_SUCCESS ||
        chiaki_base64_encode((const uint8_t *)cfg->regist_key, sizeof(cfg->regist_key), regist_b64, sizeof(regist_b64)) != CHIAKI_ERR_SUCCESS ||
        chiaki_base64_encode(cfg->rp_key, sizeof(cfg->rp_key), rp_key_b64, sizeof(rp_key_b64)) != CHIAKI_ERR_SUCCESS) {
        fprintf(stderr, "Failed to base64-encode credentials\n");
        return -1;
    }

    json_object *root = json_object_new_object();
    json_object_object_add(root, "ps5", json_object_new_boolean(cfg->ps5));
    json_object_object_add(root, "host", json_object_new_string(cfg->host));
    json_object_object_add(root, "interface", json_object_new_string(cfg->iface));
    json_object_object_add(root, "server_nickname", json_object_new_string(cfg->server_nickname));
    json_object_object_add(root, "psn_account_id", json_object_new_string(psn_b64));
    json_object_object_add(root, "regist_key", json_object_new_string(regist_b64));
    json_object_object_add(root, "rp_key", json_object_new_string(rp_key_b64));

    int flags = JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED;
    if (json_object_to_file_ext(path, root, flags) != 0) {
        fprintf(stderr, "Failed to write config file '%s': %s\n", path, json_util_get_last_err());
        json_object_put(root);
        return -1;
    }

    json_object_put(root);
    chmod(path, 0600);
    return 0;
}
