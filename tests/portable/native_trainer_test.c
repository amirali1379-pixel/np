#include <windows.h>
#include <stdio.h>
#include "windivert_np_gamebubble_memory_trainer.h"

int wmain(int argc, wchar_t **argv)
{
    WDNP_GBM_TRAINER_CONFIG config = {200000u, 5u, 2u, 500u, 900u};
    WDNP_GBM_TRAINER_RESULT result;
    const WCHAR *previous = argc > 3 ? argv[3] : NULL;
    if (argc != 3 && argc != 4) return 2;
    if (!WdnpGbMemoryTrainerBuildCandidate(argv[1], argv[2], previous,
            &config, NULL, &result)) {
        wprintf(L"FAIL stage=%S reason=%S error=%lu\n",
                result.Stage, result.Reason, result.Win32Error);
        return 3;
    }
    wprintf(L"PASS stage=%S reason=%S nodes=%lu eligible=%lu\n",
            result.Stage, result.Reason, result.NodesWritten,
            result.EligibleNodes);
    return 0;
}
