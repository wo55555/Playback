"""Check every versioned Android library against the offline anchor policy."""

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
DEFAULT_BINS = ROOT / "bins"
# These fields are emitted at the top level of the verifier report.
LAYOUTS = {"hasAllPacketLayouts", "hasRemapAllPacketLayouts"}
# New anchor fields mapped to their AnchorReport JSON (section, key) location.
NEW_ANCHOR_REPORT_FIELDS = {
    "biomeGetTemperatureVa": ("rvas", "biomeGetTemperature"),
    "blockSourceGetBiomeVa": ("rvas", "blockSourceGetBiome"),
    "lrpCameraUnderLiquidOff": ("offsets", "lrpCameraUnderLiquidOff"),
    "blockSourceGetDimensionIdSlot": ("slots", "blockSourceGetDimensionId"),
    "blockSourceGetDimensionIdVa": ("rvas", "blockSourceGetDimensionId"),
    "blockSourceDimensionOff": ("offsets", "blockSourceDimensionOff"),
    "blockSourceGetLevelSlot": ("slots", "blockSourceGetLevel"),
    "blockSourceGetLevelVa": ("rvas", "blockSourceGetLevel"),
    "blockSourceLevelOff": ("offsets", "blockSourceLevelOff"),
    "blockSourceGetBlockSlot": ("slots", "blockSourceGetBlock"),
    "blockSourceGetBlockVa": ("rvas", "blockSourceGetBlock"),
    "blockSourceGetExtraBlockSlot": ("slots", "blockSourceGetExtraBlock"),
    "blockSourceGetExtraBlockVa": ("rvas", "blockSourceGetExtraBlock"),
    "levelGetLevelIdSlot": ("slots", "levelGetLevelId"),
    "levelGetLevelIdVa": ("rvas", "levelGetLevelId"),
    "levelIdOff": ("offsets", "levelIdOff"),
    "levelGetBiomeRegistrySlot": ("slots", "levelGetBiomeRegistry"),
    "biomeRegistryLookupByIdVa": ("rvas", "biomeRegistryLookupById"),
    "biomeRegistryVecOff": ("offsets", "biomeRegistryVecOff"),
    "biomeRainOff": ("offsets", "biomeRainOff"),
}
CUSTOM_BLOCK_CORE_FIELDS = {
    "blockPropertyStride": ("offsets", "blockPropertyStride"),
    "blockPropertyTagOff": ("offsets", "blockPropertyTagOff"),
    "levelInitBlockDefsSlot": ("slots", "levelInitBlockDefsSlot"),
    "levelInitBlockDefsVa": ("rvas", "levelInitBlockDefs"),
    "levelInitFromDefsSlot": ("slots", "levelInitFromDefsSlot"),
    "levelInitFromDefsVa": ("rvas", "levelInitFromDefs"),
    "bdgBlockDefsListHeadOff": ("offsets", "bdgBlockDefsListHeadOff"),
    "blockDefNameOff": ("offsets", "blockDefNameOff"),
    "bdgRegisterDataDrivenOneVa": ("rvas", "bdgRegisterDataDrivenOne"),
    "bdgInitFromDefOneVa": ("rvas", "bdgInitFromDefOne"),
    "btrSingletonVa": ("rvas", "btrSingleton"),
    "btrForEachBlockTypeVa": ("rvas", "btrForEachBlockType"),
    "btrLookupByNameVa": ("rvas", "btrLookupByName"),
    "btrLookupReturnsSret": ("top", "btrLookupReturnsSret"),
    "btrFinalizeStorageVa": ("rvas", "btrFinalizeStorage"),
    "blockTypeCreatePermsVa": ("rvas", "blockTypeCreatePerms"),
    "blockTypeNameOff": ("offsets", "blockTypeNameOff"),
    "blockTypePermsOff": ("offsets", "blockTypePermsOff"),
    "levelGetBlockPaletteSlot": ("slots", "levelGetBlockPaletteSlot"),
    "levelGetBlockPaletteVa": ("rvas", "levelGetBlockPalette"),
    "blockPaletteFromRuntimeIdOff": ("offsets", "blockPaletteFromRuntimeIdOff"),
}
CUSTOM_BLOCK_GEOM_FIELDS = {
    "ciGetGeometryGroupSlot": ("slots", "ciGetGeometryGroupSlot"),
    "ciGetResourcePackMgrSlot": ("slots", "ciGetResourcePackMgrSlot"),
    "rpmLoadSlot": ("slots", "rpmLoadSlot"),
    "ciGetGeometryGroupVa": ("rvas", "ciGetGeometryGroup"),
    "ciGetResourcePackMgrVa": ("rvas", "ciGetResourcePackMgr"),
    "rpmLoadVa": ("rvas", "rpmLoad"),
    "geometryLoadModelPackSyncVa": ("rvas", "geometryLoadModelPackSync"),
}
CUSTOM_BLOCK_VISUAL_FIELDS = {
    "rpmStackOff": ("offsets", "rpmStackOff"),
    "packInstanceStride": ("offsets", "packInstanceStride"),
    "packInstancePackOff": ("offsets", "packInstancePackOff"),
    "packInstanceSubpackIdxOff": ("offsets", "packInstanceSubpackIdxOff"),
    "packGetResourceVa": ("rvas", "packGetResource"),
    "packGetResourceUsesStringView": ("top", "packGetResourceUsesStringView"),
    "blockDefBaseComponentsOff": ("offsets", "blockDefBaseComponentsOff"),
    "blockTypeComponentsOff": ("offsets", "blockTypeComponentsOff"),
    "blockComponentsOff": ("offsets", "blockComponentsOff"),
    "bcsAllowModifyingOff": ("offsets", "bcsAllowModifyingOff"),
    "bcsAllowReplacementOff": ("offsets", "bcsAllowReplacementOff"),
    "vtableBlockMatInstDesc": ("vtables", "BlockMatInstDesc"),
    "blockMatInstCtorVa": ("rvas", "blockMatInstCtor"),
    "blockMatInstInitUsesCtx": ("top", "blockMatInstInitUsesCtx"),
    "blockTypeFinalizeVa": ("rvas", "blockTypeFinalize"),
}
CUSTOM_BLOCK_OPTIONAL_FIELDS = {
    "blockPaletteInitFromDefsVa": ("rvas", "blockPaletteInitFromDefs"),
    "blockPaletteCacheCompDataVa": ("rvas", "blockPaletteCacheCompData"),
    "blockCacheCompDataVa": ("rvas", "blockCacheCompData"),
}
IDLE_GUARD_FIELDS = {
    "oreUiRouterPushRouteVa": ("rvas", "oreUiRouterPushRoute"),
    "openPauseMenuVa": ("rvas", "openPauseMenu"),
    "appPlatformGetFocusStateSlot": ("slots", "appPlatformGetFocusStateSlot"),
    "appPlatformGetFocusStateVa": ("rvas", "appPlatformGetFocusState"),
    "appFocusStateFocusedVal": ("top_nonneg_int", "appFocusStateFocusedVal"),
}
ECO_MODE_FIELDS = {
    "optionsSetEcoModeVa": ("rvas", "optionsSetEcoMode"),
    "optionsGetEcoModeVa": ("rvas", "optionsGetEcoMode"),
    "optionsSetEcoModeSlot": ("slots", "optionsSetEcoModeSlot"),
    "optionsGetEcoModeSlot": ("slots", "optionsGetEcoModeSlot"),
    "optionIdEcoMode": ("top_pos_int", "optionIdEcoMode"),
}
# Verified runtime offsets, packet layout fields, and fallback/hook RVAs required on all versions.
# Note: AnchorReport emits mobEquipment*Off at top level of summary.anchors (no anchors.packets table).
REQUIRED_RUNTIME_FIELDS = {
    "startGamePayloadOff": ("offsets", "startGamePayloadOff"),
    "startGameBlockPropertiesOff": ("offsets", "startGameBlockPropertiesOff"),
    "mobEquipmentSelectedSlotOff": ("top_nonneg_int", "mobEquipmentSelectedSlotOff"),
    "mobEquipmentContainerIdOff": ("top_nonneg_int", "mobEquipmentContainerIdOff"),
    "actorSetPosImplVa": ("rvas", "actorSetPosImpl"),
    "actorGetEffectVa": ("rvas", "actorGetEffect"),
    "lrpGetFovVa": ("rvas", "lrpGetFov"),
}
# Runtime anchor fields required only from a verified binary version boundary onward.
# gameTypeComponentReadVa is an outlined ActorGameTypeComponent helper (0xc4 B) in >= 1.26.40
# and is inlined into playerGetGameType/actorIsSpectator in 1.26.10-1.26.33.
VERSIONED_REQUIRED_RUNTIME_FIELDS = {
    "gameTypeComponentReadVa": (("rvas", "gameTypeComponentRead"), (1, 26, 40)),
}
REQUIRED_NEW_PREDICATES = {"hasIdleGuardAnchors", "hasEcoModeAnchors"}
STRICT_RUNTIME_FIELDS = {
    "actorSetNameTagVa": ("rvas", "actorSetNameTag"),
    "sceneStackIsOnSceneStackSlot": ("slots", "sceneStackIsOnSceneStack"),
    "sceneStackIsOnSceneStackVa": ("rvas", "sceneStackIsOnSceneStack"),
    "lcnhPendingChunksSizeOff": ("top_nonneg_int", "lcnhPendingChunksSizeOff"),
    "lcnhDeferredCallbacksSizeOff": ("top_nonneg_int", "lcnhDeferredCallbacksSizeOff"),
    "levelChunkIsEmptyClientChunkOff": ("offsets", "levelChunkIsEmptyClientChunkOff"),
}
STRICT_RUNTIME_PREDICATES = {"hasPendingChunkLoadsAnchors", "hasSceneStackHooks"}


def version_key(name):
    if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){2,3}", name):
        raise ValueError(f"invalid version: {name}")
    return tuple(map(int, name.split(".")))


def version_line(name):
    major, minor, patch = version_key(name)[:3]
    return f"{major}.{minor}.{(patch // 10) * 10}"


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def names(values):
    if not isinstance(values, list) or not all(isinstance(v, str) for v in values):
        raise ValueError("expected an array of strings")
    return set(values)


def load_json_strict(text):
    def no_duplicates(pairs):
        obj = {}
        for key, value in pairs:
            if key in obj:
                raise ValueError(f"duplicate JSON key: {key}")
            obj[key] = value
        return obj

    return json.loads(text, object_pairs_hook=no_duplicates)


def load_policy(path):
    policy = load_json_strict(path.read_text(encoding="utf-8"))["android_anchor_policy"]
    if not isinstance(policy, dict):
        raise ValueError("invalid android_anchor_policy")
    lines = names(policy["supported_version_lines"])
    if len(lines) < 6 or any(version_line(line) != line for line in lines):
        raise ValueError("invalid supported_version_lines")
    required = names(policy["required_all_versions"])
    if len(required) < 10:
        raise ValueError("invalid required_all_versions")
    boundaries = {}
    if not isinstance(policy["version_boundaries"], list) or not policy["version_boundaries"]:
        raise ValueError("invalid version_boundaries")
    for rule in policy["version_boundaries"]:
        if not isinstance(rule, dict):
            raise ValueError("invalid version_boundaries entry")
        name = rule["predicate"]
        if not isinstance(name, str) or not name or name in boundaries:
            raise ValueError(f"invalid or duplicate boundary predicate: {name}")
        boundaries[name] = version_key(rule["required_from"])
    return required, boundaries, lines


def find_exe():
    name = "android_anchor_verify" + (".exe" if os.name == "nt" else "")
    xmake_dir = ROOT / ".xmake"
    configured = []
    if xmake_dir.is_dir():
        for conf in xmake_dir.rglob("xmake.conf"):
            try:
                text = conf.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for match in re.finditer(r'\bbuilddir\s*=\s*(?:\[\[(.*?)\]\]|"([^"]*)")', text):
                raw = match.group(1) if match.group(1) is not None else match.group(2).replace("\\\\", "\\")
                path = Path(raw)
                if not path.is_absolute():
                    path = ROOT / path
                if path.is_dir():
                    configured.extend(p for p in path.rglob(name) if p.is_file())
    # A copied xmake.conf can still point at an older worktree's build.
    if os.name == "nt":
        configured.extend(p for p in Path(r"E:\build").glob(f"{ROOT.name}/**/{name}") if p.is_file())
    if configured:
        return max(configured, key=lambda p: p.stat().st_mtime_ns)
    candidates = [p for p in (ROOT / "build").rglob(name) if p.is_file()]
    if os.name == "nt":
        candidates.extend(p for p in Path(r"E:\build").glob(f"pb-arch-unified*/**/{name}") if p.is_file())
    exe = max(candidates, key=lambda p: p.stat().st_mtime_ns, default=None)
    if exe is None:
        raise FileNotFoundError(f"{name} not found; use --build or --exe")
    return exe


def _valid_anchor_value(section, value):
    if section == "top":
        return type(value) is bool
    if section == "top_nonneg_int":
        return type(value) is int and value >= 0
    if section == "top_pos_int":
        return type(value) is int and value > 0
    if section == "slots":
        return type(value) is int and value >= 0
    if not isinstance(value, str) or not re.fullmatch(r"0x[0-9a-fA-F]+", value):
        return False
    return section not in ("rvas", "vtables") or int(value, 16) != 0


def _missing_fields(data, missing, field_map, strict=False):
    bad = missing & set(field_map)
    anchors = data.get("anchors")
    if not isinstance(anchors, dict):
        anchors = {}
    is_top = lambda s: s in ("top", "top_nonneg_int", "top_pos_int")
    if strict or any(
        (key in anchors if is_top(section) else isinstance(anchors.get(section), dict) and key in anchors[section])
        for section, key in field_map.values()
    ):
        for field, (section, key) in field_map.items():
            table = anchors if is_top(section) else anchors.get(section)
            if not isinstance(table, dict) or not _valid_anchor_value(section, table.get(key)):
                bad.add(field)
            elif field == "levelChunkIsEmptyClientChunkOff" and not 0x1000 <= int(table[key], 16) <= 0x2000:
                bad.add(field)
    return sorted(bad)


def missing_new_anchors(data, missing, strict=False, version=None):
    required_map = {
        **NEW_ANCHOR_REPORT_FIELDS,
        **CUSTOM_BLOCK_CORE_FIELDS,
        **CUSTOM_BLOCK_GEOM_FIELDS,
        **CUSTOM_BLOCK_VISUAL_FIELDS,
        **IDLE_GUARD_FIELDS,
        **ECO_MODE_FIELDS,
        **REQUIRED_RUNTIME_FIELDS,
    }
    if strict:
        required_map.update(STRICT_RUNTIME_FIELDS)
    if version is not None:
        for field, (spec, min_version) in VERSIONED_REQUIRED_RUNTIME_FIELDS.items():
            if version >= min_version:
                required_map[field] = spec
    return _missing_fields(data, missing, required_map, strict)


def missing_optional_anchors(data, missing, version=None):
    optional_map = dict(CUSTOM_BLOCK_OPTIONAL_FIELDS)
    if version is not None:
        for field, (spec, min_version) in VERSIONED_REQUIRED_RUNTIME_FIELDS.items():
            if version < min_version:
                optional_map[field] = spec
    return _missing_fields(data, missing, optional_map, strict=True)


def evaluate(data, version, policy, strict=False):
    required, boundaries, _ = policy
    if strict:
        required = required | STRICT_RUNTIME_PREDICATES
    failures = []
    if data.get("mcpeFound") is not True:
        failures.append("mcpeFound is not true")
    failures.extend(sorted(names(data["errors"])))
    preds = data["predicates"]
    if not isinstance(preds, dict) or not all(isinstance(v, bool) for v in preds.values()):
        raise ValueError("invalid predicates")
    false = {key for key, value in preds.items() if not value} | {key for key in LAYOUTS if not data.get(key)}
    if false != names(data["falsePredicates"]):
        failures.append("falsePredicates disagrees with predicates")
    allowed = {key for key, start in boundaries.items() if version < start} - required - REQUIRED_NEW_PREDICATES
    needed = required | REQUIRED_NEW_PREDICATES | {key for key, start in boundaries.items() if version >= start}
    bad = (false - allowed) | {key for key in needed if (data if key in LAYOUTS else preds).get(key) is not True}
    if bad:
        failures.append("false or missing: " + ", ".join(sorted(bad)))
    if names(data["missingRemapAllGroups"]):
        failures.append("missing remap groups: " + ", ".join(data["missingRemapAllGroups"]))
    resolved, total = data["resolved"], data["total"]
    missing = names(data["missing"])
    if type(total) is not int or type(resolved) is not int or not 0 <= resolved <= total or total <= 0:
        raise ValueError("invalid anchor counts")
    if len(missing) != total - resolved:
        failures.append("missing anchors disagree with counts")
    bad_new = missing_new_anchors(data, missing, strict, version)
    if bad_new:
        failures.append("missing required anchors: " + ", ".join(bad_new))
    opt_missing = missing_optional_anchors(data, missing, version) if strict or isinstance(data.get("anchors"), dict) else []
    return failures, sorted(bad), bad_new, opt_missing


def verify(exe, binary, policy, strict=False):
    version = binary.parent.name
    row = {"version": version, "binary": str(binary), "failures": []}
    try:
        # --summary-only omits the anchor tables needed for strict validation.
        command = [exe, binary, "--report-only"]
        if not strict:
            command.append("--summary-only")
        result = subprocess.run(command, capture_output=True, timeout=180)
        if result.returncode:
            detail = result.stderr.decode(errors="replace").strip()
            row["failures"].append(f"verifier exited {result.returncode}: {detail}".rstrip(": "))
        data = load_json_strict(result.stdout.decode("utf-8"))
        if not isinstance(data, dict):
            raise ValueError("expected a JSON object")
        failures, bad, bad_new, opt_missing = evaluate(data, version_key(version), policy, strict)
        row.update(summary=data, errors=len(data["errors"]), missing_required=len(bad) + len(bad_new),
                   false_required_preds=bad, optional_missing=opt_missing)
        row["failures"].extend(failures)
    except (OSError, subprocess.TimeoutExpired, ValueError, KeyError, TypeError) as exc:
        row["failures"].append(f"invalid verifier result: {exc}")
    row["status"] = "FAIL" if row["failures"] else "PASS"
    return row


def run(args, report):
    policy = load_policy(args.contract)
    if args.build:
        env = dict(os.environ, GIT_NO_LAZY_FETCH="1", PLAYBACK_ANCHOR_VERIFY_ONLY="1")
        subprocess.run(["xmake", "build", "android_anchor_verify"], cwd=ROOT, env=env, check=True)
    binaries = sorted(p for p in args.bins_dir.glob("*/libminecraftpe.so") if p.is_file())
    if len(binaries) < args.min_binaries:
        report["failures"].append(f"found {len(binaries)} binaries in {args.bins_dir}; need {args.min_binaries}")
    if args.strict:
        seen = {}
        covered = set()
        for binary in binaries:
            version = binary.parent.name
            digest = sha256(binary)
            if digest in seen:
                report["failures"].append(f"duplicate binaries: {seen[digest]} and {version} (SHA-256 {digest})")
            else:
                seen[digest] = version
            try:
                covered.add(version_line(version))
            except ValueError as exc:
                report["failures"].append(str(exc))
        for line in sorted(policy[2] - covered):
            report["failures"].append(f"missing version line {line}")
    if not binaries:
        return
    exe = args.exe.resolve() if args.exe else find_exe()
    if not exe.is_file():
        raise FileNotFoundError(f"verifier not found: {exe}")
    report["exe"] = str(exe)
    # Each process holds an entire library and its resolver indexes in memory.
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        report["results"] = list(pool.map(lambda p: verify(exe, p, policy, args.strict), binaries))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--build", action="store_true")
    parser.add_argument("--bins-dir", type=Path, default=os.getenv("PLAYBACK_ANDROID_BINS_DIR", DEFAULT_BINS))
    parser.add_argument("--contract", type=Path, default=ROOT / "targets/parity_contract.json")
    parser.add_argument("--min-binaries", type=int)
    parser.add_argument("--strict", action="store_true")
    parser.add_argument("--json-out", type=Path)
    args = parser.parse_args()
    if args.min_binaries is None:
        args.min_binaries = 13 if args.strict else 1
    if args.min_binaries < 1:
        parser.error("--min-binaries must be positive")
    report = {"strict": args.strict, "min_binaries": args.min_binaries, "results": [], "failures": []}
    try:
        run(args, report)
    except (OSError, ValueError, KeyError, TypeError, subprocess.CalledProcessError) as exc:
        report["failures"].append(str(exc))
    print("Version    | Resolved/Total | Errors | ReqFail | AllFalsePreds | Status")
    for row in report["results"]:
        data = row.get("summary", {})
        counts = f"{data.get('resolved', '-')}/{data.get('total', '-')}"
        req_fail = row.get("missing_required", "-")
        false = len(data["falsePredicates"]) if data else "-"
        print(f"{row['version']:10} | {counts:14} | {row.get('errors', '-'):6} | {req_fail:7} | {false:13} | {row['status']}")
        if row.get("optional_missing"):
            print(f"  optional_missing ({row['version']}): {', '.join(row['optional_missing'])}")
        report["failures"].extend(f"{row['version']}: {msg}" for msg in row["failures"])
    print("Note: Resolved/Total counts mutually-exclusive version-specific/inlined anchors; Status == PASS and ReqFail == 0 is the gate.")
    for failure in report["failures"]:
        print(f"FAIL: {failure}", file=sys.stderr)
    report["status"] = "FAIL" if report["failures"] else "PASS"
    if args.json_out:
        try:
            args.json_out.parent.mkdir(parents=True, exist_ok=True)
            args.json_out.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        except OSError as exc:
            print(f"FAIL: {exc}", file=sys.stderr)
            return 1
    return int(bool(report["failures"]))


if __name__ == "__main__":
    sys.exit(main())
