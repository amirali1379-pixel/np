#define _CRT_SECURE_NO_WARNINGS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>
#include "windivert_np_config.h"
#include "windivert_config.h"
#include <stdio.h>
#include <string.h>

BOOL WinDivertConfigLoad(WINDIVERT_CONFIG *config)
{
    if (config) memset(config, 0, sizeof(*config));
    return config ? TRUE : FALSE;
}

BOOL WinDivertPortInRanges(unsigned short port, const void *ranges,
                           unsigned int count)
{
    (void)port;
    (void)ranges;
    (void)count;
    return FALSE;
}

static int write_ini(const char *path, const char *contents)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return 0;
    if (fwrite(contents, 1, strlen(contents), fp) != strlen(contents)) {
        fclose(fp);
        return 0;
    }
    return fclose(fp) == 0;
}

int main(void)
{
    char temp_dir[MAX_PATH];
    char ini_path[MAX_PATH];
    WDNP_CONFIG cfg;
    DWORD error;
    static const char valid_ini[] =
        "[NP]\r\nEnabled=1\r\n"
        "[GameBubble]\r\n"
        "InboundPredictionAlphaPermille=800\r\n"
        "OutboundPredictionAlphaPermille=800\r\n"
        "InboundTrendBetaPermille=250\r\n"
        "OutboundTrendBetaPermille=250\r\n"
        "InboundVarianceEwmaAlphaPermille=200\r\n"
        "OutboundVarianceEwmaAlphaPermille=200\r\n"
        "L3EnableLongTimescaleExpert=0\r\n"
        "L3EnableRobustStatistics=1\r\n"
        "L3EnableBestExpertOverride=1\r\n"
        "L3EnableCycleExpert=0\r\n";
    static const char invalid_ini[] =
        "[NP]\r\nEnabled=1\r\n"
        "[GameBubble]\r\n"
        "InboundPredictionAlphaPermille=1500\r\n"
        "OutboundPredictionAlphaPermille=1500\r\n"
        "InboundTrendBetaPermille=1500\r\n"
        "OutboundTrendBetaPermille=1500\r\n"
        "InboundVarianceEwmaAlphaPermille=1500\r\n"
        "OutboundVarianceEwmaAlphaPermille=1500\r\n";

    if (!GetTempPathA((DWORD)sizeof(temp_dir), temp_dir) ||
        !GetTempFileNameA(temp_dir, "gbv", 0, ini_path)) {
        fprintf(stderr, "FAIL: cannot create temporary INI path (error=%lu)\n",
                (unsigned long)GetLastError());
        return 2;
    }

    if (!write_ini(ini_path, valid_ini)) {
        fprintf(stderr, "FAIL: cannot write valid INI\n");
        DeleteFileA(ini_path);
        return 2;
    }

    memset(&cfg, 0xA5, sizeof(cfg));
    if (!WinDivertNpConfigLoad(&cfg, ini_path) || !cfg.Enabled ||
        !cfg.GameBubble.L3EnableRobustStatistics ||
        !cfg.GameBubble.L3EnableBestExpertOverride ||
        cfg.GameBubble.L3EnableCycleExpert ||
        cfg.GameBubble.EnableStableTickAnchor) {
        fprintf(stderr, "FAIL: production loader rejected valid INI (error=%lu)\n",
                (unsigned long)GetLastError());
        DeleteFileA(ini_path);
        return 1;
    }
    puts("PASS: production loader defaults Cycle and unaccepted T2 anchor OFF");

    {
        static const char cycle_on_ini[] =
            "[NP]\r\nEnabled=1\r\n"
            "[GameBubble]\r\n"
            "L3EnableCycleExpert=1\r\n";
        if (!write_ini(ini_path, cycle_on_ini)) {
            fprintf(stderr, "FAIL: cannot write Cycle-enabled INI\n");
            DeleteFileA(ini_path);
            return 2;
        }
        memset(&cfg, 0xA5, sizeof(cfg));
        if (!WinDivertNpConfigLoad(&cfg, ini_path) ||
            !cfg.GameBubble.L3EnableCycleExpert) {
            fprintf(stderr, "FAIL: production loader did not enable L3 Cycle expert\n");
            DeleteFileA(ini_path);
            return 1;
        }
        puts("PASS: production loader enables L3 Cycle expert from INI");
    }

    {
        static const char stable_anchor_opt_in_ini[] =
            "[NP]\r\nEnabled=1\r\n"
            "[GameBubble]\r\n"
            "EnableStableTickAnchor=1\r\n";
        if (!write_ini(ini_path, stable_anchor_opt_in_ini)) {
            fprintf(stderr, "FAIL: cannot write stable-anchor opt-in INI\n");
            DeleteFileA(ini_path); return 2;
        }
        memset(&cfg, 0xA5, sizeof(cfg));
        if (!WinDivertNpConfigLoad(&cfg, ini_path) || !cfg.GameBubble.EnableStableTickAnchor) {
            fprintf(stderr, "FAIL: production loader rejected explicit stable-anchor opt-in\n");
            DeleteFileA(ini_path); return 1;
        }
        puts("PASS: production loader preserves explicit T2 anchor opt-in");
    }

    if (!write_ini(ini_path, invalid_ini)) {
        fprintf(stderr, "FAIL: cannot write invalid INI\n");
        DeleteFileA(ini_path);
        return 2;
    }

    memset(&cfg, 0xA5, sizeof(cfg));
    SetLastError(ERROR_SUCCESS);
    if (WinDivertNpConfigLoad(&cfg, ini_path)) {
        fprintf(stderr, "FAIL: production loader accepted six 1500-permille values\n");
        DeleteFileA(ini_path);
        return 1;
    }
    error = GetLastError();
    if (error != ERROR_INVALID_DATA) {
        fprintf(stderr, "FAIL: expected ERROR_INVALID_DATA, got %lu\n",
                (unsigned long)error);
        DeleteFileA(ini_path);
        return 1;
    }
    if (cfg.Enabled) {
        fprintf(stderr, "FAIL: output config was not cleared on validation failure\n");
        DeleteFileA(ini_path);
        return 1;
    }

    printf("PASS: production WinDivertNpConfigLoad rejects six 1500 values "
           "(ERROR_INVALID_DATA=%lu)\n", (unsigned long)error);
    DeleteFileA(ini_path);
    puts("GameBubble production loader integration tests: PASS");
    return 0;
}
