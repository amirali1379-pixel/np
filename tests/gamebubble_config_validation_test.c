#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <string.h>
#include "../include/np/windivert_np_config_validation.h"

static int write_profile(const char *path, const char *body)
{
    FILE *fp = fopen(path, "w");
    if (!fp) return 0;
    fputs("[GameBubble]\n", fp);
    fputs(body, fp);
    fclose(fp);
    return 1;
}

static int expect_rejected(const char *path, const char *body,
                           const char *key, const char *value,
                           const char *range)
{
    char error[512];
    if (!write_profile(path, body)) {
        fprintf(stderr, "FAIL: cannot create temporary INI '%s'\n", path);
        return 0;
    }
    if (NpConfigValidateGameBubbleIni(path, error, sizeof(error))) {
        fprintf(stderr, "FAIL: parser accepted invalid INI '%s'\n", path);
        return 0;
    }
    if (!strstr(error, path) || !strstr(error, key) ||
        !strstr(error, value) || (range && !strstr(error, range))) {
        fprintf(stderr, "FAIL: validation error lacks required context: %s\n", error);
        return 0;
    }
    printf("REJECT PASS: %s value=%s range=%s\n", key, value,
           range ? range : "paired interval");
    return 1;
}

int main(void)
{
    const char *path = "gamebubble_config_validation_temp.ini";
    char error[512];
    int ok = 1;

    ok &= expect_rejected(path,
        "OutboundPredictionAlphaPermille = 1500\n",
        "OutboundPredictionAlphaPermille", "1500", "1..1000");

    ok &= expect_rejected(path,
        "OutboundMinConfidencePct = 101\n",
        "OutboundMinConfidencePct", "101", "0..100");

    ok &= expect_rejected(path,
        "OutboundPredictionMinIntervalUs = 2000\n"
        "OutboundPredictionMaxIntervalUs = 2000\n",
        "OutboundPredictionMinIntervalUs", "2000", NULL);

    if (!write_profile(path,
        "OutboundPredictionAlphaPermille = 1000\n"
        "OutboundTrendBetaPermille = 1\n"
        "OutboundFastEwmaAlphaFloorPermille = 500\n"
        "OutboundMinConfidencePct = 100\n"
        "OutboundPredictionMinIntervalUs = 500\n"
        "OutboundPredictionMaxIntervalUs = 2000\n")) {
        fprintf(stderr, "FAIL: cannot create valid temporary INI '%s'\n", path);
        ok = 0;
    } else if (!NpConfigValidateGameBubbleIni(path, error, sizeof(error))) {
        fprintf(stderr, "FAIL: valid INI rejected: %s\n", error);
        ok = 0;
    } else {
        printf("ACCEPT PASS: valid GameBubble boundary values\n");
    }

    remove(path);
    if (!ok) return 1;
    puts("GameBubble config validation tests: PASS");
    return 0;
}
