#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "windivert_np_config_validation.h"

static const char *test_ini = "gamebubble_config_validation_temp.ini";
static int failures = 0;
static int tests_run = 0;

static int write_ini(const char *body)
{
    FILE *fp = fopen(test_ini, "w");
    if (!fp) {
        fprintf(stderr, "FAIL: cannot create %s\n", test_ini);
        return 0;
    }
    fputs(body, fp);
    fclose(fp);
    return 1;
}

static void expect_rejected(const char *name, const char *body,
                            const char *error_part_a,
                            const char *error_part_b)
{
    char error[512];
    ++tests_run;
    if (!write_ini(body)) {
        ++failures;
        return;
    }
    if (NpConfigValidateGameBubbleIni(test_ini, error, sizeof(error))) {
        fprintf(stderr, "FAIL [%s]: invalid profile was accepted\n", name);
        ++failures;
        return;
    }
    if ((error_part_a && !strstr(error, error_part_a)) ||
        (error_part_b && !strstr(error, error_part_b))) {
        fprintf(stderr, "FAIL [%s]: unexpected diagnostic: %s\n", name, error);
        ++failures;
        return;
    }
    printf("PASS reject: %s\n", name);
}

static void expect_accepted(const char *name, const char *body)
{
    char error[512];
    ++tests_run;
    if (!write_ini(body)) {
        ++failures;
        return;
    }
    if (!NpConfigValidateGameBubbleIni(test_ini, error, sizeof(error))) {
        fprintf(stderr, "FAIL [%s]: valid profile rejected: %s\n", name, error);
        ++failures;
        return;
    }
    printf("PASS accept: %s\n", name);
}

static void test_empty_and_missing_paths(void)
{
    char error[512];
    ++tests_run;
    if (NpConfigValidateGameBubbleIni("", error, sizeof(error)) ||
        !strstr(error, "empty")) {
        fprintf(stderr, "FAIL [empty path]: expected rejection, got '%s'\n", error);
        ++failures;
    } else {
        puts("PASS reject: empty path");
    }

    remove(test_ini);
    ++tests_run;
    if (NpConfigValidateGameBubbleIni(test_ini, error, sizeof(error)) ||
        !strstr(error, "cannot open")) {
        fprintf(stderr, "FAIL [missing file]: expected open error, got '%s'\n", error);
        ++failures;
    } else {
        puts("PASS reject: missing file");
    }
}

static void test_numeric_ranges(void)
{
    expect_accepted("Pattern Memory decay disabled",
        "[GameBubble]\nPatternMemoryDecayPermille=0\n");
    expect_accepted("Pattern Memory decay default",
        "[GameBubble]\nPatternMemoryDecayPermille=900\n");
    expect_accepted("Pattern Memory decay maximum",
        "[GameBubble]\nPatternMemoryDecayPermille=1000\n");
    expect_accepted("Pattern Memory blend Off",
        "[GameBubble]\nPatternMemoryBlendMode=0\n");
    expect_accepted("Pattern Memory blend Shadow",
        "[GameBubble]\nPatternMemoryBlendMode=1\n");
    expect_accepted("Pattern Memory blend Active",
        "[GameBubble]\nPatternMemoryBlendMode=2\n");
    expect_rejected("Pattern Memory blend above mode range",
        "[GameBubble]\nPatternMemoryBlendMode=3\n",
        "PatternMemoryBlendMode", "0..2");
    expect_accepted("Pattern Memory drift guard disabled",
        "[GameBubble]\nPatternMemoryDriftGuard=0\n");
    expect_accepted("Pattern Memory drift guard enabled",
        "[GameBubble]\nPatternMemoryDriftGuard=1\n");
    expect_rejected("Pattern Memory drift guard above boolean range",
        "[GameBubble]\nPatternMemoryDriftGuard=2\n",
        "PatternMemoryDriftGuard", "0..1");
    expect_rejected("Pattern Memory decay above maximum",
        "[GameBubble]\nPatternMemoryDecayPermille=1001\n",
        "PatternMemoryDecayPermille", "0..1000");
    expect_rejected("Pattern Memory decay negative",
        "[GameBubble]\nPatternMemoryDecayPermille=-1\n",
        "PatternMemoryDecayPermille", "invalid unsigned integer");
    expect_rejected("Pattern Memory decay malformed",
        "[GameBubble]\nPatternMemoryDecayPermille=9x0\n",
        "PatternMemoryDecayPermille", "invalid unsigned integer");
    expect_rejected("L3 best-expert override above boolean range",
        "[GameBubble]\nL3EnableBestExpertOverride=2\n",
        "L3EnableBestExpertOverride", "0..1");
    expect_accepted("L3 best-expert override enabled",
        "[GameBubble]\nL3EnableBestExpertOverride=1\n");
    expect_rejected("L3 robust statistics flag above boolean range",
        "[GameBubble]\nL3EnableRobustStatistics=2\n",
        "L3EnableRobustStatistics", "0..1");
    expect_accepted("L3 robust statistics flag enabled",
        "[GameBubble]\nL3EnableRobustStatistics=1\n");
    expect_rejected("L3 long-timescale flag above boolean range",
        "[GameBubble]\nL3EnableLongTimescaleExpert=2\n",
        "L3EnableLongTimescaleExpert", "0..1");
    expect_rejected("L3 long-timescale flag malformed",
        "[GameBubble]\nL3EnableLongTimescaleExpert=true\n",
        "L3EnableLongTimescaleExpert", "invalid unsigned integer");
    expect_accepted("L3 long-timescale flag disabled",
        "[GameBubble]\nL3EnableLongTimescaleExpert=0\n");
    expect_accepted("L3 long-timescale flag enabled",
        "[GameBubble]\nL3EnableLongTimescaleExpert=1\n");
    expect_accepted("Logic 2 mask all techniques enabled",
        "[GameBubble]\nL2TechniqueDisableMask=0\n");
    expect_accepted("Logic 2 mask all documented bits",
        "[GameBubble]\nL2TechniqueDisableMask=536870911\n");
    expect_accepted("Logic 2 mask accepts bit 28 memory expert",
        "[GameBubble]\nL2TechniqueDisableMask=268435456\n");
    expect_accepted("Logic 2 mask accepts bit 21 gate bypass disable",
        "[GameBubble]\nL2TechniqueDisableMask=2097152\n");
    expect_rejected("Logic 2 mask rejects bit 29",
        "[GameBubble]\nL2TechniqueDisableMask=536870912\n",
        "L2TechniqueDisableMask", "0..536870911");
    expect_rejected("Logic 2 mask malformed",
        "[GameBubble]\nL2TechniqueDisableMask=0x10\n",
        "L2TechniqueDisableMask", "invalid unsigned integer");
    expect_rejected("Logic 2 mask negative",
        "[GameBubble]\nL2TechniqueDisableMask=-1\n",
        "L2TechniqueDisableMask", "invalid unsigned integer");
    expect_rejected("alpha below minimum",
        "[GameBubble]\nOutboundPredictionAlphaPermille=0\n",
        "OutboundPredictionAlphaPermille", "1..1000");
    expect_rejected("alpha above maximum",
        "[GameBubble]\nOutboundPredictionAlphaPermille=1001\n",
        "OutboundPredictionAlphaPermille", "1..1000");
    expect_rejected("outbound prediction alpha 1500",
        "[GameBubble]\nOutboundPredictionAlphaPermille=1500\n",
        "OutboundPredictionAlphaPermille", "1..1000");
    expect_rejected("inbound prediction alpha 1500",
        "[GameBubble]\nInboundPredictionAlphaPermille=1500\n",
        "InboundPredictionAlphaPermille", "1..1000");
    expect_rejected("outbound trend beta 1500",
        "[GameBubble]\nOutboundTrendBetaPermille=1500\n",
        "OutboundTrendBetaPermille", "1..1000");
    expect_rejected("inbound trend beta 1500",
        "[GameBubble]\nInboundTrendBetaPermille=1500\n",
        "InboundTrendBetaPermille", "1..1000");
    expect_rejected("outbound variance alpha 1500",
        "[GameBubble]\nOutboundVarianceEwmaAlphaPermille=1500\n",
        "OutboundVarianceEwmaAlphaPermille", "1..1000");
    expect_rejected("inbound variance alpha 1500",
        "[GameBubble]\nInboundVarianceEwmaAlphaPermille=1500\n",
        "InboundVarianceEwmaAlphaPermille", "1..1000");
    expect_rejected("beta above maximum",
        "[GameBubble]\nInboundTrendBetaPermille=1001\n",
        "InboundTrendBetaPermille", "1..1000");
    expect_rejected("floor below minimum",
        "[GameBubble]\nOutboundFastEwmaAlphaFloorPermille=0\n",
        "OutboundFastEwmaAlphaFloorPermille", "1..1000");
    expect_rejected("percentage below minimum",
        "[GameBubble]\nOutboundMinConfidencePct=-1\n",
        "OutboundMinConfidencePct", "invalid unsigned integer");
    expect_rejected("percentage above maximum",
        "[GameBubble]\nOutboundMinConfidencePct=101\n",
        "OutboundMinConfidencePct", "0..100");
    expect_rejected("malformed integer",
        "[GameBubble]\nOutboundPredictionAlphaPermille=12x\n",
        "OutboundPredictionAlphaPermille", "invalid unsigned integer");
    expect_rejected("unsigned overflow",
        "[GameBubble]\nOutboundPredictionAlphaPermille=999999999999999999999999\n",
        "OutboundPredictionAlphaPermille", "invalid unsigned integer");
    expect_rejected("value exceeds uint32",
        "[GameBubble]\nOutboundPredictionMinIntervalUs=4294967296\n",
        "OutboundPredictionMinIntervalUs", "invalid unsigned integer");
}

static void test_new_expert_mode_ranges(void)
{
    static const char *keys[] = {
        "TechKalmanInboundMode", "TechKalmanOutboundMode",
        "TechConformalInboundMode", "TechConformalOutboundMode",
        "TechHazardInboundMode", "TechHazardOutboundMode",
        "TechBocpdInboundMode", "TechBocpdOutboundMode",
        "TechFixedShareInboundMode", "TechFixedShareOutboundMode",
        "TechConditionalInboundMode", "TechConditionalOutboundMode"
    };
    char body[160];
    char test_name[160];
    size_t i;
    unsigned value;
    for (i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        for (value = 0; value <= 2u; ++value) {
            snprintf(body, sizeof(body), "[GameBubble]\n%s=%u\n",
                     keys[i], value);
            snprintf(test_name, sizeof(test_name), "%s accepts %u",
                     keys[i], value);
            expect_accepted(test_name, body);
        }
        snprintf(body, sizeof(body), "[GameBubble]\n%s=3\n", keys[i]);
        snprintf(test_name, sizeof(test_name), "%s rejects 3", keys[i]);
        expect_rejected(test_name, body, keys[i], "0..2");
    }
}

static void test_interval_pairs(void)
{
    expect_rejected("outbound interval equality",
        "[GameBubble]\nOutboundPredictionMinIntervalUs=2000\nOutboundPredictionMaxIntervalUs=2000\n",
        "OutboundPredictionMinIntervalUs", "must be less than");
    expect_rejected("outbound interval reversed",
        "[GameBubble]\nOutboundPredictionMinIntervalUs=3000\nOutboundPredictionMaxIntervalUs=2000\n",
        "OutboundPredictionMinIntervalUs", "must be less than");
    expect_rejected("inbound interval missing maximum",
        "[GameBubble]\nInboundPredictionMinIntervalUs=500\n",
        "InboundPredictionMinIntervalUs", "no paired");
    expect_rejected("unprefixed interval missing maximum",
        "[GameBubble]\nPredictionMinIntervalUs=500\n",
        "PredictionMinIntervalUs", "no paired");
    expect_accepted("outbound interval valid",
        "[GameBubble]\nOutboundPredictionMinIntervalUs=500\nOutboundPredictionMaxIntervalUs=2000\n");
    expect_accepted("inbound interval valid",
        "[GameBubble]\nInboundPredictionMinIntervalUs=1\nInboundPredictionMaxIntervalUs=4294967295\n");
    expect_accepted("unprefixed interval valid",
        "[GameBubble]\nPredictionMinIntervalUs=0\nPredictionMaxIntervalUs=1\n");
    expect_accepted("maximum without minimum is permitted",
        "[GameBubble]\nOutboundPredictionMaxIntervalUs=2000\n");
}

static void test_ini_parsing_and_compatibility(void)
{
    expect_accepted("selector 2 accepted for both directions",
        "[GameBubble]\nInboundUseResetBasedModelLogic=2\nOutboundUseResetBasedModelLogic=2\n");
    expect_accepted("empty legacy profile", "");
    expect_accepted("missing GameBubble section",
        "[Other]\nOutboundPredictionAlphaPermille=9999\n");
    expect_accepted("validation ignores keys outside GameBubble",
        "[Other]\nOutboundPredictionAlphaPermille=9999\n[GameBubble]\nOutboundPredictionAlphaPermille=500\n");
    expect_accepted("case-insensitive section and key suffix",
        "[gamebubble]\noutboundPredictionAlphaPermille=500\n");
    expect_accepted("whitespace and inline comments",
        "  [ GameBubble ]\nOutboundPredictionAlphaPermille = 500 ; comment\nOutboundMinConfidencePct = 50 # comment\n");
    expect_accepted("unrelated keys remain compatible",
        "[GameBubble]\nEnabled=1\nSpinMode=3\nPredictionMaxIntervalUs=7000000\n");
    expect_accepted("valid boundary values",
        "[GameBubble]\nOutboundPredictionAlphaPermille=1\nInboundTrendBetaPermille=1000\nOutboundFastEwmaAlphaFloorPermille=1000\nOutboundMinConfidencePct=0\nInboundMinConfidencePct=100\nOutboundPredictionMinIntervalUs=0\nOutboundPredictionMaxIntervalUs=4294967295\n");
}

int main(void)
{
    test_empty_and_missing_paths();
    test_numeric_ranges();
    test_new_expert_mode_ranges();
    test_interval_pairs();
    test_ini_parsing_and_compatibility();
    remove(test_ini);

    if (failures) {
        fprintf(stderr, "GameBubble config validation tests: FAIL (%d/%d failed)\n",
                failures, tests_run);
        return 1;
    }
    printf("GameBubble config validation tests: PASS (%d tests)\n", tests_run);
    return 0;
}
