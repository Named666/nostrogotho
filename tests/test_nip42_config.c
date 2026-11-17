#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "relay/config.h"

static int g_pass;
static int g_fail;
static char g_log_output[2048];
log_verbosity_t g_log_verbosity = LOG_VERBOSITY_DEBUG;

void log_v(log_level_t level, const char *component, const char *operation,
           const char *fmt, ...) {
    va_list args;
    size_t used = strlen(g_log_output);
    (void)level;
    (void)component;
    (void)operation;
    if (used >= sizeof(g_log_output) - 1) return;
    va_start(args, fmt);
    vsnprintf(g_log_output + used, sizeof(g_log_output) - used, fmt, args);
    va_end(args);
    used = strlen(g_log_output);
    if (used + 1 < sizeof(g_log_output)) {
        g_log_output[used] = '\n';
        g_log_output[used + 1] = '\0';
    }
}

#define CHECK(condition, label)                                      \
    do {                                                              \
        if (condition) {                                              \
            g_pass++;                                                 \
            printf("PASS: %s\n", label);                              \
        } else {                                                      \
            g_fail++;                                                 \
            printf("FAIL: %s\n", label);                              \
        }                                                             \
    } while (0)

static bool write_document(const char *json) {
    const char *path = "test_nip42_config.json";
    FILE *file = fopen(path, "wb");
    bool written;
    if (!file) return false;
    written = fwrite(json, 1, strlen(json), file) == strlen(json);
    if (fclose(file) != 0) written = false;
    if (!written) {
        remove(path);
        return false;
    }
    return true;
}

static bool load_document(const char *json, relay_config_t *config,
                          char *err, size_t errsz) {
    const char *path = "test_nip42_config.json";
    bool loaded;
    if (!write_document(json)) return false;
    relay_config_init(config);
    loaded = relay_config_load(path, config, err, errsz);
    remove(path);
    return loaded;
}

static void test_optional_auth_config(void) {
    relay_config_t config;
    char err[256] = {0};
    bool loaded;

    loaded = load_document("{}", &config, err, sizeof(err));
    CHECK(loaded && !config.nip42_enabled && !config.service_url[0],
          "NIP-42 defaults off and service_url defaults empty");

    loaded = load_document(
        "{\"nip42\":{\"enabled\":true}}",
        &config, err, sizeof(err));
    CHECK(loaded && config.nip42_enabled,
          "nip42.enabled accepts explicit true");

    loaded = load_document(
        "{\"nip42\":{\"enabled\":false}}",
        &config, err, sizeof(err));
    CHECK(loaded && !config.nip42_enabled,
          "nip42.enabled accepts explicit false");

    loaded = load_document(
        "{\"nip42\":{\"other\":1}}",
        &config, err, sizeof(err));
    CHECK(loaded && !config.nip42_enabled,
          "nip42.enabled defaults to false when omitted from nip42");

    {
        static const char *invalid_values[] = {
            "\"true\"", "1", "null", "{}", "[]", "trueish", "false0"
        };
        size_t i;
        int rejected = 1;
        for (i = 0; i < sizeof(invalid_values) / sizeof(invalid_values[0]);
             i++) {
            char json[256];
            snprintf(json, sizeof(json),
                     "{\"nip42\":{\"enabled\":%s}}",
                     invalid_values[i]);
            err[0] = '\0';
            if (load_document(json, &config, err, sizeof(err)) ||
                strstr(err, "nip42.enabled") == NULL) {
                rejected = 0;
                break;
            }
        }
        CHECK(rejected,
              "nip42.enabled rejects non-boolean values with field name");
    }

    {
        static const char *modes[] = {
            "{\"enabled\":true}", "{\"enabled\":false}"
        };
        size_t i;
        int accepted = 1;
        for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
            char json[256];
            snprintf(json, sizeof(json),
                     "{\"nip42\":%s}",
                     modes[i]);
            if (!load_document(json, &config, err, sizeof(err)) ||
                !relay_config_validate(&config, err, sizeof(err))) {
                accepted = 0;
                break;
            }
        }
        CHECK(accepted, "NIP-42 validates in either mode without service_url");
    }

    {
        const char *path = "test_nip42_config_defaults.json";
        FILE *file;
        char output[4096] = {0};
        size_t count = 0;
        char *nip42;
        char *enabled;
        char *nip42_end;
        int written = relay_config_write_defaults(path);
        file = fopen(path, "rb");
        if (file) {
            count = fread(output, 1, sizeof(output) - 1, file);
            fclose(file);
        }
        remove(path);
        nip42 = strstr(output, "\"nip42\": {");
        enabled = nip42 ? strstr(nip42, "\"enabled\": false") : NULL;
        nip42_end = nip42 ? strchr(nip42, '}') : NULL;
        CHECK(written && count > 0 && enabled && nip42_end &&
                  enabled < nip42_end,
              "default config writer emits nip42.enabled false");
    }

    g_log_output[0] = '\0';
    {
        int warning_written = write_document(
            "{\"nip42\":{\"enabled\":true},\"mystery_config_key\":0}");
        if (warning_written)
            relay_config_warn_unknown("test_nip42_config.json");
        CHECK(warning_written &&
                  strstr(g_log_output, "unknown config key ignored: nip42") == NULL,
              "unknown-key reporting recognizes nip42");
        CHECK(warning_written &&
                  strstr(g_log_output,
                         "unknown config key ignored: mystery_config_key") != NULL,
              "unknown-key reporting still reports unrelated unknown keys");
    }
    remove("test_nip42_config.json");
}

int main(void) {
    test_optional_auth_config();
    printf("\nResults: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
