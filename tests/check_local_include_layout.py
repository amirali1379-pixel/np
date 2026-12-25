#!/usr/bin/env python3
"""Validate GitHub-to-local WinDivert layout, quoted includes, and project include inheritance."""
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parents[1]
PROJECT = ROOT / "windivert.vcxproj"
STAGING = ROOT / "tools/build/build_win_divert.ps1"
SOURCE_SUFFIXES = {".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hh", ".inc"}
INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)
FORBIDDEN_INCLUDE = ("dnsm-c/", "qos-c/", "np-c/", "../", "..\\")
FORBIDDEN_PROJECT = ("dnsm-c/", "qos-c/", "np-c/")

LOCAL_ONLY_COMPILE = {
    "mirror_buffer.c", "mirror_pipe.c", "windivert_config.c",
    "windivert_ebpf.c", "windivert_ebpf_engine.c", "windivert_ebpf_runtime.c",
    "windivert_hash.c", "windivert_helper.c", "windivert_l2.c",
    "windivert_l2_capture.c", "windivert_l2_engine.c", "windivert_l2_runtime.c",
    "windivert_parser.c", "windivert_parser_l2.c", "windivert_parser_l3.c",
    "windivert_parser_l4.c", "windivert_plus.c", "windivert_probe.c",
    "windivert_shared.c", "windivert_xdp.c", "windivert_xdp_glue.c",
    "relay/windivert_relay_bridge.c", "relay/windivert_relay_control_hub.c",
}
LOCAL_ONLY_HEADERS = {
    "mirror_buffer.h", "windivert_config.h", "windivert_device.h",
    "windivert_ebpf.h", "windivert_ebpf_internal.h", "windivert_l2.h",
    "windivert_l2_internal.h", "windivert_parser.h",
    "windivert_parser_internal.h", "windivert_xdp.h",
    "windivert_xdp_glue.h", "windivert_xdp_inline.h",
    "relay/windivert_relay_control_hub.h",
}
LOCAL_ONLY_HEADER_NAMES = {Path(x).name.lower() for x in LOCAL_ONLY_HEADERS}


def fail(message):
    violations.append(message)


def local_layout_path(repo_path: str) -> Path:
    p = repo_path.replace("\\", "/")
    suffix = Path(p).suffix.lower()
    # Tests/tools keep their repository-relative paths; they are not DLL project
    # sources and must not be mirrored beneath dll/ or include/.
    if p.startswith("tests/") or p.startswith("tools/"):
        return Path(p)
    if p.startswith("DNSM-C/dns_mux/"):
        tail = p[len("DNSM-C/dns_mux/"):]
        return (Path("dll/config/dns_mux") if suffix in {".c", ".cc", ".cpp", ".cxx", ".inc"}
                else Path("include/config/dns_mux")) / tail
    if p.startswith("DNSM-C/"):
        tail = p[len("DNSM-C/"):]
        return (Path("dll/config") if suffix in {".c", ".cc", ".cpp"}
                else Path("include/config")) / tail
    if p.startswith("QOS-c/qos_engine/"):
        tail = p[len("QOS-c/qos_engine/"):]
        return (Path("dll/relay/qos_engine") if suffix in {".c", ".cc", ".cpp"}
                else Path("include/relay/qos_engine")) / tail
    if p.startswith("QOS-c/"):
        tail = p[len("QOS-c/"):]
        return (Path("dll/relay") if suffix in {".c", ".cc", ".cpp"}
                else Path("include/relay")) / tail
    if p.startswith("np-c/"):
        tail = p[len("np-c/"):]
        return (Path("dll/np") if suffix in {".c", ".cc", ".cpp"}
                else Path("include/np")) / tail
    if p.startswith("include/"):
        return Path(p)
    if p == "windivert_relay_core.c":
        return Path("dll/relay/windivert_relay_core.c")
    if p == "windivert_relay_core.h":
        return Path("include/relay/windivert_relay_core.h")
    if suffix in {".c", ".cc", ".cpp", ".cxx", ".inc"}:
        return Path("dll") / p
    if suffix in {".h", ".hpp", ".hh", ".inc"}:
        return Path("include") / p
    return Path(p)


violations = []
if not PROJECT.is_file():
    fail("windivert.vcxproj is missing")
if not STAGING.is_file():
    fail("tools/build/build_win_divert.ps1 is missing")

# The repository-specific directory names must never leak into source includes
# or Visual Studio project items.
tracked_source_files = []
for path in ROOT.rglob("*"):
    if not path.is_file() or path.suffix.lower() not in SOURCE_SUFFIXES:
        continue
    rel = path.relative_to(ROOT)
    if any(part in {".git", ".vs", "build", "out", "__pycache__"} for part in rel.parts):
        continue
    tracked_source_files.append((rel.as_posix(), path))
    try:
        source = path.read_text(encoding="utf-8", errors="replace")
    except OSError as exc:
        fail(f"cannot read {rel}: {exc}")
        continue
    for match in INCLUDE_RE.finditer(source):
        target = match.group(1).replace("\\", "/")
        if any(token in target.lower() for token in FORBIDDEN_INCLUDE):
            line = source.count("\n", 0, match.start()) + 1
            fail(f"{rel}:{line}: forbidden include path {match.group(1)}")

# Explicit exceptions are Linux-only stubs and are ignored only when guarded
# by #ifndef _WIN32 / #if !defined(_WIN32).
def active_quoted_includes(source: str):
    # Preserve nested preprocessor depth (e.g. #ifndef WIN32_LEAN_AND_MEAN
    # inside #ifdef _WIN32) while identifying only non-Windows shim branches.
    branch_stack = []
    for number, line in enumerate(source.splitlines(), 1):
        stripped = line.strip()
        if re.match(r"#\s*ifdef\s+_WIN32\b", stripped) or re.match(
            r"#\s*if\s+defined\s*\(\s*_WIN32\s*\)", stripped
        ):
            branch_stack.append(False)
            continue
        if re.match(r"#\s*ifndef\s+_WIN32\b", stripped) or re.match(
            r"#\s*if\s*!defined\s*\(\s*_WIN32\s*\)", stripped
        ):
            branch_stack.append(True)
            continue
        if re.match(r"#\s*(if|ifdef|ifndef)\b", stripped):
            branch_stack.append(None)
            continue
        if re.match(r"#\s*else\b", stripped):
            if branch_stack and branch_stack[-1] is not None:
                branch_stack[-1] = not branch_stack[-1]
            continue
        if re.match(r"#\s*endif\b", stripped):
            if branch_stack:
                branch_stack.pop()
            continue
        match = re.match(r'#\s*include\s*"([^"]+)"', stripped)
        if match:
            target = match.group(1)
            if target.lower() in {"nm_stubs.h", "nm_compat.h"} and True in branch_stack:
                continue
            yield number, target

# Model the local directory tree and all documented local-only placeholders.
virtual_files = {local_layout_path(rel).as_posix().lower() for rel, _ in tracked_source_files}
for rel in LOCAL_ONLY_COMPILE:
    virtual_files.add((Path("dll") / Path(rel)).as_posix().lower())
for rel in LOCAL_ONLY_HEADERS:
    virtual_files.add((Path("include") / Path(rel)).as_posix().lower())

include_roots = [
    Path("dll"), Path("include"), Path("include/np"),
    Path("include/relay"), Path("include/config"),
    Path("include/relay/qos_engine"), Path("include/config/dns_mux"),
    Path("tests/portable"), Path("tests/portable/win32-stubs"),
]
unresolved = []
for repo_rel, path in tracked_source_files:
    local_source = local_layout_path(repo_rel)
    try:
        source = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        continue
    for line, include in active_quoted_includes(source):
        normalized = include.replace("\\", "/")
        candidates = [(local_source.parent / normalized).as_posix().lower()]
        candidates.extend((root / normalized).as_posix().lower() for root in include_roots)
        if not any(candidate in virtual_files for candidate in candidates):
            unresolved.append(f"{repo_rel}:{line}: {include}")
if unresolved:
    fail("unresolved quoted includes in local-layout model:\n" + "\n".join(unresolved))

# Parse the actual project metadata. The inherited ItemDefinitionGroup roots
# must survive every item-level AdditionalIncludeDirectories override.
try:
    xml = ET.parse(PROJECT).getroot()
    ns = {"m": "http://schemas.microsoft.com/developer/msbuild/2003"}
    default_node = xml.find(".//m:ItemDefinitionGroup/m:ClCompile/m:AdditionalIncludeDirectories", ns)
    default_includes = default_node.text or "" if default_node is not None else ""
    for required in (r"..\include\np", r"..\include\relay", r"..\include\config"):
        if required.lower() not in default_includes.lower():
            fail(f"project default include roots missing {required}")
    compile_items = {}
    for item in xml.findall(".//m:ClCompile", ns):
        name = (item.get("Include") or "").replace("/", "\\").lower()
        compile_items[name] = item
        for value in item.attrib.values():
            if any(token in value.lower().replace("\\", "/") for token in FORBIDDEN_PROJECT):
                fail(f"project item uses GitHub-only path: {value}")
        include_node = item.find("m:AdditionalIncludeDirectories", ns)
        if include_node is not None and "%(AdditionalIncludeDirectories)" not in (include_node.text or ""):
            fail(f"{name}: item-level AdditionalIncludeDirectories drops inherited defaults")
    for item_path, required_dir in (
        ("windivert_mt_runtime.c", r"..\include\relay"),
        (r"relay\qos_engine\wqe_core.c", r"..\include\np"),
        (r"np\windivert_np_udp_engine.c", r"..\include\np"),
        (r"np\windivert_np_mtu_activator.c", r"..\include\np"),
    ):
        item = compile_items.get(item_path.lower())
        if item is None:
            fail(f"project ClCompile item missing: {item_path}")
            continue
        node = item.find("m:AdditionalIncludeDirectories", ns)
        item_dirs = node.text or "" if node is not None else ""
        effective = item_dirs.replace("%(AdditionalIncludeDirectories)", default_includes)
        if required_dir.lower() not in effective.lower():
            fail(f"{item_path}: effective include directories do not contain {required_dir}")
except (ET.ParseError, OSError) as exc:
    fail(f"cannot parse Visual Studio project: {exc}")

# Verify exact source include spellings for the four reported local-layout failures.
required_source_includes = {
    "windivert_mt_runtime.c": {'"windivert_relay_core.h"'},
    "QOS-c/qos_engine/wqe_core.c": {'"windivert_np.h"'},
    "np-c/windivert_np_udp_engine.c": {'"windivert_np_udp_engine.h"'},
    "np-c/windivert_np_mtu_activator.c": {'"windivert_np_mtu_activator.h"'},
}
source_lookup = dict(tracked_source_files)
for rel, expected in required_source_includes.items():
    path = source_lookup.get(rel)
    if path is None:
        fail(f"source required for include regression test is absent: {rel}")
        continue
    source = path.read_text(encoding="utf-8", errors="replace")
    for include in expected:
        if include not in source:
            fail(f"{rel}: expected original include spelling {include} not found")

# Keep the user's local-only inventory explicit and exact in both the gate and
# staging script. These are placeholders only; never add them to the repo.
if STAGING.is_file():
    staging = STAGING.read_text(encoding="utf-8", errors="replace")
    compile_match = re.search(r"\$localOnlyCompile\s*=\s*@\((.*?)\)", staging, re.S)
    header_match = re.search(r"\$localOnlyHeaders\s*=\s*@\((.*?)\)", staging, re.S)
    if not compile_match or not header_match:
        fail("staging script must declare explicit local-only source and header arrays")
    else:
        actual_compile = set(re.findall(r'"([^"]+)"', compile_match.group(1)))
        actual_headers = set(re.findall(r'"([^"]+)"', header_match.group(1)))
        if actual_compile != LOCAL_ONLY_COMPILE:
            fail(f"local-only source manifest differs: expected {len(LOCAL_ONLY_COMPILE)}, got {len(actual_compile)}")
        if actual_headers != LOCAL_ONLY_HEADERS:
            fail(f"local-only header manifest differs: expected {len(LOCAL_ONLY_HEADERS)}, got {len(actual_headers)}")
        if len(actual_compile) + len(actual_headers) != 36:
            fail("local-only manifest must contain exactly 36 unique files")
    for token in ("DNSM-C/dns_mux/", "DNSM-C/", "QOS-c/qos_engine/", "np-c/"):
        if token not in staging:
            fail(f"staging script missing repository-to-local mapping {token}")
    if "itemIncludeNode" not in staging or '"/Zs"' not in staging:
        fail("staging script must use per-ClCompile include paths and MSVC /Zs")
    for name in LOCAL_ONLY_COMPILE | LOCAL_ONLY_HEADERS:
        if f'"{name}"' not in staging:
            fail(f"staging script local-only manifest is missing {name}")

# include/np is the authoritative Logic 3 validation header. The stale copy
# in np-c would win quoted-include lookup from np-c source files.
authoritative = ROOT / "include/np/windivert_np_config_validation.h"
stale = ROOT / "np-c/windivert_np_config_validation.h"
if stale.exists():
    fail("stale duplicate np-c/windivert_np_config_validation.h must be removed")
if authoritative.is_file():
    text = authoritative.read_text(encoding="utf-8", errors="replace")
    for marker in ("L3EnableLongTimescaleExpert", "MinIntervalUs", "MaxIntervalUs"):
        if marker not in text:
            fail(f"authoritative include/np validation header lacks {marker}")

if violations:
    print("Local-layout contract failures:")
    print("\n".join(violations))
    sys.exit(1)

print("PASS: local include path gate; 36-file local-only manifest; four include regressions;")
print("PASS: per-ClCompile inherited include roots; quoted-include resolution; authoritative Logic 3 header.")
