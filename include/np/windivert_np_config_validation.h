#ifndef WINDIVERT_NP_CONFIG_VALIDATION_H
#define WINDIVERT_NP_CONFIG_VALIDATION_H

/*
 * Strict validation shared by the production NP config loader and its
 * portable regression test. Only explicitly present GameBubble keys are
 * checked; absent legacy keys retain their documented loader defaults.
 */
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct NpCfgValidationEntry {
    char key[128];
    uint64_t value;
} NpCfgValidationEntry;

static char *npcfgv_trim(char *s)
{
    char *end;
    while (*s && isspace((unsigned char)*s)) ++s;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) --end;
    *end = '\0';
    return s;
}

static int npcfgv_iequals(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
            return 0;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static int npcfgv_ends_with(const char *value, const char *suffix)
{
    size_t value_len = strlen(value);
    size_t suffix_len = strlen(suffix);
    if (value_len < suffix_len) return 0;
    return npcfgv_iequals(value + value_len - suffix_len, suffix);
}

static int npcfgv_parse_u64(const char *text, uint64_t *value)
{
    char *end = NULL;
    unsigned long long parsed;
    errno = 0;
    parsed = strtoull(text, &end, 10);
    if (end == text || errno == ERANGE) return 0;
    while (*end && isspace((unsigned char)*end)) ++end;
    if (*end != '\0' || text[0] == '-') return 0;
    *value = (uint64_t)parsed;
    return 1;
}

static int npcfgv_find(const NpCfgValidationEntry *entries, size_t count,
                       const char *key, uint64_t *value)
{
    size_t i;
    for (i = 0; i < count; ++i) {
        if (npcfgv_iequals(entries[i].key, key)) {
            *value = entries[i].value;
            return 1;
        }
    }
    return 0;
}

static int NpConfigValidateGameBubbleIni(const char *path,
                                         char *error, size_t error_size)
{
    FILE *fp;
    char line[2048];
    NpCfgValidationEntry entries[512];
    size_t count = 0;
    int in_gamebubble = 0;
    unsigned long line_number = 0;

    if (error && error_size) error[0] = '\0';
    if (!path || !*path) {
        if (error && error_size)
            snprintf(error, error_size, "invalid empty GameBubble INI path");
        return 0;
    }
    #if defined(_MSC_VER)
    fp = NULL;
    if (fopen_s(&fp, path, "r") != 0) fp = NULL;
#else
    fp = fopen(path, "r");
#endif
    if (!fp) {
        if (error && error_size)
            snprintf(error, error_size, "cannot open GameBubble INI '%.400s'", path);
        return 0;
    }

    while (fgets(line, sizeof(line), fp)) {
        char *text, *equals, *key, *value_text, *comment;
        uint64_t value;
        unsigned long minimum = 0, maximum = 1000;
        const char *range = "1..1000";

        ++line_number;
        if (!strchr(line, '\n') && !feof(fp)) {
            if (error && error_size)
                snprintf(error, error_size,
                         "%.200s:%lu: INI line exceeds %u characters",
                         path, line_number, (unsigned)(sizeof(line) - 1));
            fclose(fp);
            return 0;
        }
        text = npcfgv_trim(line);
        if (*text == '\0' || *text == ';' || *text == '#') continue;
        if (*text == '[') {
            char *close = strchr(text, ']');
            in_gamebubble = 0;
            if (close) {
                *close = '\0';
                in_gamebubble = npcfgv_iequals(npcfgv_trim(text + 1), "GameBubble");
            }
            continue;
        }
        if (!in_gamebubble || !(equals = strchr(text, '='))) continue;

        *equals = '\0';
        key = npcfgv_trim(text);
        value_text = npcfgv_trim(equals + 1);
        comment = strpbrk(value_text, ";#");
        if (comment) *comment = '\0';
        value_text = npcfgv_trim(value_text);

        if (!(npcfgv_iequals(key, "L3EnableLongTimescaleExpert") ||
              npcfgv_iequals(key, "L3EnableRobustStatistics") ||
              npcfgv_iequals(key, "L3EnableBestExpertOverride") ||
              npcfgv_iequals(key, "L3DeadlineSigmaKPermille") ||
              npcfgv_iequals(key, "L3DeadlineCvReferencePermille") ||
              npcfgv_iequals(key, "L2TechniqueDisableMask") ||
              npcfgv_iequals(key, "TechKalmanInboundMode") ||
              npcfgv_iequals(key, "TechKalmanOutboundMode") ||
              npcfgv_iequals(key, "TechConformalInboundMode") ||
              npcfgv_iequals(key, "TechConformalOutboundMode") ||
              npcfgv_iequals(key, "TechHazardInboundMode") ||
              npcfgv_iequals(key, "TechHazardOutboundMode") ||
              npcfgv_iequals(key, "TechBocpdInboundMode") ||
              npcfgv_iequals(key, "TechBocpdOutboundMode") ||
              npcfgv_iequals(key, "TechFixedShareInboundMode") ||
              npcfgv_iequals(key, "TechFixedShareOutboundMode") ||
              npcfgv_iequals(key, "TechConditionalInboundMode") ||
              npcfgv_iequals(key, "TechConditionalOutboundMode") ||
              npcfgv_iequals(key, "TrafficTraceEnabled") ||
              npcfgv_iequals(key, "PatternMemoryInboundMode") ||
              npcfgv_iequals(key, "PatternMemoryOutboundMode") ||
              npcfgv_iequals(key, "PatternMemoryBlendMode") ||
              npcfgv_iequals(key, "PatternMemoryDriftGuard") ||
              npcfgv_iequals(key, "PatternMemoryColdArm") ||
              npcfgv_iequals(key, "PatternMemoryColdPackets") ||
              npcfgv_iequals(key, "PatternMemoryGapSplitUs") ||
              npcfgv_iequals(key, "PatternMemoryMinBursts") ||
              npcfgv_iequals(key, "PatternMemoryMinSessions") ||
              npcfgv_iequals(key, "PatternMemoryMaxCvPermille") ||
              npcfgv_iequals(key, "PatternMemoryDecayPermille") ||
              npcfgv_ends_with(key, "AlphaPermille") ||
              npcfgv_ends_with(key, "BetaPermille") ||
              npcfgv_ends_with(key, "FloorPermille") ||
              npcfgv_ends_with(key, "Pct") ||
              npcfgv_ends_with(key, "MinIntervalUs") ||
              npcfgv_ends_with(key, "MaxIntervalUs")))
            continue;

        if (!npcfgv_parse_u64(value_text, &value) || value > UINT32_MAX) {
            if (error && error_size)
                snprintf(error, error_size,
                         "%.200s: key '%.120s' has invalid unsigned integer value '%.120s'",
                         path, key, value_text);
            fclose(fp);
            return 0;
        }

        if (npcfgv_iequals(key, "L3EnableLongTimescaleExpert") ||
            npcfgv_iequals(key, "L3EnableRobustStatistics") ||
            npcfgv_iequals(key, "L3EnableBestExpertOverride") ||
            npcfgv_iequals(key, "TrafficTraceEnabled") ||
            npcfgv_iequals(key, "PatternMemoryColdArm") ||
            npcfgv_iequals(key, "PatternMemoryDriftGuard")) {
            minimum = 0;
            maximum = 1;
            range = "0..1";
        } else if (npcfgv_iequals(key, "PatternMemoryInboundMode") ||
                   npcfgv_iequals(key, "PatternMemoryOutboundMode") ||
                   npcfgv_iequals(key, "PatternMemoryBlendMode") ||
                   npcfgv_iequals(key, "TechKalmanInboundMode") ||
                   npcfgv_iequals(key, "TechKalmanOutboundMode") ||
                   npcfgv_iequals(key, "TechConformalInboundMode") ||
                   npcfgv_iequals(key, "TechConformalOutboundMode") ||
                   npcfgv_iequals(key, "TechHazardInboundMode") ||
                   npcfgv_iequals(key, "TechHazardOutboundMode") ||
                   npcfgv_iequals(key, "TechBocpdInboundMode") ||
                   npcfgv_iequals(key, "TechBocpdOutboundMode") ||
                   npcfgv_iequals(key, "TechFixedShareInboundMode") ||
                   npcfgv_iequals(key, "TechFixedShareOutboundMode") ||
                   npcfgv_iequals(key, "TechConditionalInboundMode") ||
                   npcfgv_iequals(key, "TechConditionalOutboundMode")) {
            minimum = 0; maximum = 2; range = "0..2 (Off/Shadow/Active)";
        } else if (npcfgv_iequals(key, "PatternMemoryColdPackets")) {
            minimum = 1; maximum = 8; range = "1..8";
        } else if (npcfgv_iequals(key, "PatternMemoryGapSplitUs")) {
            minimum = 1000; maximum = 20000000; range = "1000..20000000";
        } else if (npcfgv_iequals(key, "PatternMemoryMinBursts")) {
            minimum = 1; maximum = 100000; range = "1..100000";
        } else if (npcfgv_iequals(key, "PatternMemoryMinSessions")) {
            minimum = 1; maximum = 1000; range = "1..1000";
        } else if (npcfgv_iequals(key, "PatternMemoryMaxCvPermille")) {
            minimum = 1; maximum = 1000; range = "1..1000";
        } else if (npcfgv_iequals(key, "PatternMemoryDecayPermille")) {
            minimum = 0; maximum = 1000; range = "0..1000";
        } else if (npcfgv_iequals(key, "L3DeadlineSigmaKPermille")) {
            minimum = 0;
            maximum = 1000;
            range = "0..1000";
        } else if (npcfgv_iequals(key, "L3DeadlineCvReferencePermille")) {
            minimum = 1;
            maximum = 1000;
            range = "1..1000";
        } else if (npcfgv_ends_with(key, "AlphaPermille") ||
            npcfgv_ends_with(key, "BetaPermille") ||
            npcfgv_ends_with(key, "FloorPermille")) {
            minimum = 1;
            maximum = 1000;
        } else if (npcfgv_ends_with(key, "Pct")) {
            minimum = 0;
            maximum = 100;
            range = "0..100";
        } else {
            minimum = 0;
            maximum = UINT32_MAX;
            range = "0..4294967295";
        }

        if (npcfgv_iequals(key, "L2TechniqueDisableMask")) {
            minimum = 0;
            maximum = 0x1FFFFFFFu;
            range = "0..536870911 (bits 0..28)";
        }

        if (value < minimum || value > maximum) {
            if (error && error_size)
                snprintf(error, error_size,
                         "%.200s: key '%.120s' value '%.120s' outside allowed range %s",
                         path, key, value_text, range);
            fclose(fp);
            return 0;
        }

        if (npcfgv_ends_with(key, "MinIntervalUs") ||
            npcfgv_ends_with(key, "MaxIntervalUs")) {
            if (count >= sizeof(entries) / sizeof(entries[0])) {
                if (error && error_size)
                    snprintf(error, error_size,
                             "%.200s: too many GameBubble interval keys", path);
                fclose(fp);
                return 0;
            }
            snprintf(entries[count].key, sizeof(entries[count].key), "%.127s", key);
            entries[count].value = value;
            ++count;
        }
    }
    fclose(fp);

    {
        size_t i;
        for (i = 0; i < count; ++i) {
            char max_key[128];
            size_t key_len;
            uint64_t max_value;
            if (!npcfgv_ends_with(entries[i].key, "MinIntervalUs")) continue;
            key_len = strlen(entries[i].key);
            if (key_len - strlen("MinIntervalUs") + strlen("MaxIntervalUs")
                >= sizeof(max_key)) {
                if (error && error_size)
                    snprintf(error, error_size,
                             "%.200s: interval key '%.120s' is too long",
                             path, entries[i].key);
                return 0;
            }
            memcpy(max_key, entries[i].key,
                   key_len - strlen("MinIntervalUs"));
            memcpy(max_key + key_len - strlen("MinIntervalUs"), "MaxIntervalUs", sizeof("MaxIntervalUs"));
            if (!npcfgv_find(entries, count, max_key, &max_value)) {
                if (error && error_size)
                    snprintf(error, error_size,
                             "%.200s: key '%.120s' value '%llu' has no paired '%.120s'",
                             path, entries[i].key,
                             (unsigned long long)entries[i].value, max_key);
                return 0;
            }
            if (entries[i].value >= max_value) {
                if (error && error_size)
                    snprintf(error, error_size,
                             "%.200s: key '%.120s' value '%llu' must be less than '%s' value '%llu'",
                             path, entries[i].key,
                             (unsigned long long)entries[i].value, max_key,
                             (unsigned long long)max_value);
                return 0;
            }
        }
    }
    return 1;
}

#endif
