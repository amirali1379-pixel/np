#ifndef WINDIVERT_NP_CONFIG_VALIDATION_H
#define WINDIVERT_NP_CONFIG_VALIDATION_H

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Strict validation for GameBubble predictor configuration.
 * Missing keys are allowed for backwards compatibility; explicitly supplied
 * values are validated before the config loader applies defaults.
 */
static int NpCfgValidateValue(const char *file, const char *key,
                             const char *value, unsigned long min_value,
                             unsigned long max_value, char *error,
                             size_t error_size)
{
    char *end = NULL;
    unsigned long parsed;
    if (!value || !value[0]) return 1;
    parsed = strtoul(value, &end, 10);
    if (end == value || *end != '\0' || parsed < min_value || parsed > max_value) {
        if (error && error_size) {
            _snprintf_s(error, error_size, _TRUNCATE,
                "%s: %s value=%s range=%lu..%lu",
                file, key, value, min_value, max_value);
        }
        return 0;
    }
    return 1;
}

static int NpConfigValidateGameBubbleIni(const char *file, char *error,
                                         size_t error_size)
{
    char section[32768];
    char *entry;
    DWORD length;
    if (error && error_size) error[0] = '\0';
    if (!file || !file[0]) {
        if (error && error_size)
            _snprintf_s(error, error_size, _TRUNCATE, "GameBubble INI path is empty");
        return 0;
    }

    length = GetPrivateProfileSectionA("GameBubble", section,
                                       (DWORD)sizeof(section), file);
    if (length == 0) return 1; /* No GameBubble section / legacy profile. */
    section[sizeof(section) - 1] = '\0';

    for (entry = section; *entry; entry += strlen(entry) + 1) {
        char *equals = strchr(entry, '=');
        char key[256];
        const char *value;
        size_t key_len;
        unsigned long min_value = 0, max_value = 0;
        int validate = 0;
        if (!equals) continue;
        key_len = (size_t)(equals - entry);
        if (key_len == 0 || key_len >= sizeof(key)) continue;
        memcpy(key, entry, key_len);
        key[key_len] = '\0';
        value = equals + 1;

        if (strstr(key, "AlphaPermille") ||
            strstr(key, "BetaPermille") ||
            strstr(key, "FloorPermille")) {
            min_value = 1; max_value = 1000; validate = 1;
        } else if (strstr(key, "Pct")) {
            min_value = 0; max_value = 100; validate = 1;
        }

        if (validate && !NpCfgValidateValue(file, key, value,
                                             min_value, max_value,
                                             error, error_size))
            return 0;
    }

    /* Validate the directional prediction interval pairs when both exist. */
    {
        const char *prefixes[] = { "Inbound", "Outbound", "" };
        size_t i;
        for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
            char min_key[96], max_key[96], min_buf[64], max_buf[64];
            char *end_min = NULL, *end_max = NULL;
            unsigned long min_interval, max_interval;
            _snprintf_s(min_key, sizeof(min_key), _TRUNCATE,
                        "%sPredictionMinIntervalUs", prefixes[i]);
            _snprintf_s(max_key, sizeof(max_key), _TRUNCATE,
                        "%sPredictionMaxIntervalUs", prefixes[i]);
            min_buf[0] = max_buf[0] = '\0';
            if (!GetPrivateProfileStringA("GameBubble", min_key, "",
                    min_buf, (DWORD)sizeof(min_buf), file) ||
                !GetPrivateProfileStringA("GameBubble", max_key, "",
                    max_buf, (DWORD)sizeof(max_buf), file))
                continue;
            min_interval = strtoul(min_buf, &end_min, 10);
            max_interval = strtoul(max_buf, &end_max, 10);
            if (end_min == min_buf || *end_min || end_max == max_buf || *end_max ||
                min_interval >= max_interval) {
                if (error && error_size)
                    _snprintf_s(error, error_size, _TRUNCATE,
                        "%s: %s value=%s range=must be less than %s=%s",
                        file, min_key, min_buf, max_key, max_buf);
                return 0;
            }
        }
    }
    return 1;
}

#endif
