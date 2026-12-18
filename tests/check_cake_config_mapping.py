#!/usr/bin/env python3
"""Guard NP Core -> CAKE config conversion and zero-initialized runtime inputs."""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
CORE = (ROOT / "np-c/windivert_np_core.c").read_text(encoding="utf-8")
NP_CONFIG = (ROOT / "np-c/windivert_np_config.h").read_text(encoding="utf-8")
CAKE_HEADER = (ROOT / "np-c/windivert_np_cake.h").read_text(encoding="utf-8")

def require(condition, message):
    if not condition:
        print(f"FAIL: {message}")
        sys.exit(1)

init_start = CORE.find("BOOL WdnpCoreInit(")
init_end = CORE.find("VOID WdnpCoreDestroy(", init_start)
require(init_start >= 0 and init_end > init_start, "cannot locate WdnpCoreInit")
init = CORE[init_start:init_end]
cake_start = init.find("if (c->Cfg.CakeNpCfg.Enabled)")
cake_end = init.find("if (!WdnpTcpInferInit", cake_start)
require(cake_start >= 0 and cake_end > cake_start, "cannot locate CAKE initialization block")
block = init[cake_start:cake_end]

require("WdnpZero(&cake_cfg, sizeof(cake_cfg));" in block,
        "WDNP_CAKE_CONFIG must be zeroed before field assignment")
require(block.index("WdnpZero(&cake_cfg, sizeof(cake_cfg));") <
        block.index("cake_cfg.MaxFlows"),
        "CAKE runtime atomics must be zero before copying persisted fields")

match = re.search(
    r"typedef\s+struct\s*\{(?P<body>[^{}]*)\}\s*WDNP_CFG_CAKE_NP\s*;",
    NP_CONFIG, re.S
)
require(match is not None, "cannot parse WDNP_CFG_CAKE_NP")
fields = re.findall(r"\b(?:BOOL|UINT8|UINT16|UINT32|UINT64)\s+([A-Za-z_]\w*)\s*;", match.group("body"))
require(fields, "WDNP_CFG_CAKE_NP has no parsed fields")

for field in fields:
    if field == "Enabled":
        require("cake_cfg.Enabled          = TRUE;" in block,
                "CAKE master Enabled must be true only inside enabled init branch")
    else:
        require(re.search(
            rf"\bcake_cfg\.{re.escape(field)}\s*=\s*c->Cfg\.CakeNpCfg\.{re.escape(field)}\s*;",
            block
        ) is not None, f"CAKE config field {field} is not copied from WDNP_CFG_CAKE_NP")

cake_match = re.search(
    r"typedef\s+struct\s*\{(?P<body>[^{}]*)\}\s*WDNP_CAKE_CONFIG\s*;",
    CAKE_HEADER, re.S
)
require(cake_match is not None, "cannot parse WDNP_CAKE_CONFIG")
for runtime_field in ("BbrBtlBwBps", "BufferbloatSeverity"):
    require(re.search(rf"\b{runtime_field}\b", cake_match.group("body")) is not None,
            f"WDNP_CAKE_CONFIG runtime field {runtime_field} disappeared")
    require("WdnpZero(&cake_cfg, sizeof(cake_cfg));" in block,
            f"runtime-only CAKE field {runtime_field} must start at zero")

require("WdnpCakeInit(&c->CakeNp, &cake_cfg)" in block,
        "converted config must reach the production CAKE initializer")
print("PASS: every persisted CAKE field is mapped; runtime coordination state is zero-initialized.")
