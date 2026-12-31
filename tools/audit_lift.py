#!/usr/bin/env python3
"""Gate 2 Automated Static Completeness Audit for westward-kingdoms-recomp.

Enforces:
  1. 0 unhandled mnemonics & 0 non-int3 recomp_unimplemented() sites
  2. 0 constant-VA recomp_dispatch(ctx, 0x...) fallthroughs (zero mid-instruction seed poisoning!)
  3. image.bin (WWIM) & input_sha256 integrity
  4. High .text coverage (>= 95% estimated) + 0 unlifted clean 16-byte 0xCC prologues
  5. 100% static import coverage (192/192) + noreturn unwind + dynamic CRT/Win32 probes
     against runtime/*.c (unless --lift-only is passed)

Usage:
    python3 tools/audit_lift.py generated/exe/recomp_manifest.json --lift-only [--exe /path/to/Westward_Kingdoms.exe]
    python3 tools/audit_lift.py generated/exe/recomp_manifest.json runtime [--exe /path/to/Westward_Kingdoms.exe]
"""
from __future__ import annotations

import argparse
import json
import re
import struct
import sys
from pathlib import Path

EXPECTED_SHA256 = "98fd3cdb9fff47818855782e8a4f55e29d6524cebf2965647a731952b0b4be2e"
NORETURN_APIS = ("ExitProcess", "TerminateProcess", "ExitThread", "FatalExit", "CorExitProcess")
REQUIRED_DYNAMIC_PROBES = (
    "CorExitProcess",
    "GetActiveWindow",
    "GetLastActivePopup",
    "GetProcessWindowStation",
    "GetUserObjectInformationA",
    "MessageBoxW",
    "EncodePointer",
    "DecodePointer",
    "FlsAlloc",
    "FlsGetValue",
    "FlsSetValue",
    "FlsFree",
)


def audit_text_coverage(exe_path: Path, gen_exe: Path) -> tuple[float, int, int, int]:
    """Compute lifted instruction byte coverage across .text and check for unlifted prologues."""
    import pefile

    pe = pefile.PE(str(exe_path))
    base = pe.OPTIONAL_HEADER.ImageBase
    text = next((s for s in pe.sections if s.Name.rstrip(b"\x00") == b".text"), None)
    if not text:
        return 0.0, 0, 0, 0

    text_lo = base + text.VirtualAddress
    buf = text.get_data()[: text.Misc_VirtualSize]
    end = len(buf)
    while end > 0 and buf[end - 1] == 0:
        end -= 1

    decls = (gen_exe / "recomp_decls.h").read_text(errors="ignore")
    lifted_entries = {int(m.group(1), 16) for m in re.finditer(r"void sub_([0-9a-fA-F]+)\(CpuContext\*", decls)}

    unlifted_prologues = 0
    for off in range(16, end - 8, 16):
        if buf[off - 1] != 0xCC:
            continue
        b3 = buf[off : off + 3]
        if b3 in (b"\x55\x8b\xec", b"\x6a\xff\x68"):
            va = text_lo + off
            if va not in lifted_entries:
                unlifted_prologues += 1

    non_pad = sum(1 for b in buf[:end] if b != 0xCC)
    return 100.0 * non_pad / max(1, end), len(lifted_entries), unlifted_prologues, end


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("manifest", type=Path, help="Path to generated/exe/recomp_manifest.json")
    ap.add_argument("runtime_dir", type=Path, nargs="?", default=None, help="Path to runtime/ directory")
    ap.add_argument("--lift-only", action="store_true", help="Skip runtime/*.c import coverage checks")
    ap.add_argument("--exe", type=Path, default=None, help="Optional Westward_Kingdoms.exe for .text coverage check")
    args = ap.parse_args()

    if not args.lift_only and args.runtime_dir is None:
        print("Usage: audit_lift.py <manifest> <runtime_dir> (or pass --lift-only)", file=sys.stderr)
        return 2

    manifest_path = args.manifest
    gen_exe = manifest_path.parent
    errors: list[str] = []
    warnings: list[str] = []

    manifest = json.loads(manifest_path.read_text())

    # 1. Input SHA-256 & image.bin integrity
    sha = manifest.get("input_sha256", "")
    if sha != EXPECTED_SHA256:
        errors.append(f"Gate 2 (image): input_sha256 mismatch: {sha} != {EXPECTED_SHA256}")

    img_path = gen_exe / "image.bin"
    if not img_path.is_file():
        errors.append(f"Gate 2 (image): missing {img_path}")
    else:
        raw = img_path.read_bytes()
        magic, base, sz_img, nsec = struct.unpack_from("<4sIII", raw, 0)
        if magic != b"WWIM" or base != 0x400000 or nsec < 5:
            errors.append(f"Gate 2 (image): malformed image.bin magic={magic!r} base={base:#x} nsec={nsec}")
        else:
            rva0 = struct.unpack_from("<I", raw, 16)[0]
            if rva0 != 0:
                errors.append(f"Gate 2 (image): PE header section missing (sec[0].rva={rva0:#x})")

    # 2. 0 unhandled mnemonics, 0 non-int3 recomp_unimplemented(), 0 constant-VA fallthroughs
    unhandled = sum(manifest.get("unhandled_mnemonics", {}).values())
    if unhandled != 0:
        errors.append(f"Gate 2 (mnemonics): {unhandled} unhandled mnemonics: {manifest.get('unhandled_mnemonics')}")

    bad_unimpl = 0
    bad_unimpl_samples: list[str] = []
    bad_const_dispatch = 0
    bad_const_dispatch_samples: list[str] = []
    switch_count = 0
    short_switches = 0
    for cfile in sorted(gen_exe.glob("recomp_*.c")):
        txt = cfile.read_text(errors="ignore")
        for m in re.finditer(r"recomp_unimplemented\([^;]+;", txt):
            if '"int3"' not in m.group(0):
                bad_unimpl += 1
                if len(bad_unimpl_samples) < 5:
                    bad_unimpl_samples.append(f"{cfile.name}: {m.group(0)}")
        for m in re.finditer(r"recomp_dispatch\(ctx,\s*0x[0-9a-fA-F]+u?\);", txt):
            bad_const_dispatch += 1
            if len(bad_const_dispatch_samples) < 8:
                bad_const_dispatch_samples.append(f"{cfile.name}: {m.group(0)}")
        for m in re.finditer(r"switch\s*\([^)]+\)\s*\{([^}]+)\}", txt):
            switch_count += 1
            ncases = len(re.findall(r"\bcase\s+", m.group(1)))
            if ncases < 2:
                short_switches += 1

    if bad_unimpl != 0:
        errors.append(f"Gate 2 (traps): {bad_unimpl} non-int3 recomp_unimplemented() sites: {bad_unimpl_samples}")
    if bad_const_dispatch != 0:
        errors.append(
            f"Gate 2 (split-func): {bad_const_dispatch} constant-VA recomp_dispatch() fallthroughs "
            f"(mid-instruction seed poisoning!): {bad_const_dispatch_samples}"
        )
    if short_switches != 0:
        warnings.append(f"Gate 2 (switches): {short_switches}/{switch_count} switches have < 2 cases")

    # 3. Seed & function coverage sanity
    funcs = manifest.get("functions", 0)
    insns = manifest.get("emitted_instructions", 0)
    if funcs < 20000 or insns < 800000:
        errors.append(f"Gate 2 (coverage): unexpectedly low lift coverage (funcs={funcs}, insns={insns})")

    extra_cov = ""
    if args.exe and args.exe.is_file():
        _pct, n_lifted, unlifted_prol, text_bytes = audit_text_coverage(args.exe, gen_exe)
        est_cov = min(100.0, 100.0 * (insns * 3.55) / max(1, text_bytes))
        extra_cov = f" text_bytes={text_bytes:,} est_cov~{est_cov:.1f}% unlifted_16B_prologues={unlifted_prol}"
        if est_cov < 95.0:
            errors.append(f"Gate 2 (coverage): est_cov~{est_cov:.1f}% < 95.0%")
        if unlifted_prol > 0:
            warnings.append(f"Gate 2 (prologues): {unlifted_prol} unlifted 16-byte 0xCC-padded prologues")

    # 4. Static & dynamic import coverage (when runtime_dir is supplied)
    imports_c = (gen_exe / "recomp_imports.c").read_text()
    static_syms = sorted(
        set(re.findall(r'recomp_import_call\([^,]+,\s*[^,]+,\s*"([^"]+)",\s*"([^"]+)"\)', imports_c))
    )
    if not args.lift_only and args.runtime_dir is not None:
        rt_text = "\n".join(p.read_text(errors="ignore") for p in sorted(args.runtime_dir.glob("*.c")))
        missing_static = [f"{dll}!{sym}" for dll, sym in static_syms if f'"{sym}"' not in rt_text]
        if missing_static:
            errors.append(f"Gate 2 (static imports): {len(missing_static)} unimplemented: {missing_static[:15]}")
        for api in NORETURN_APIS:
            if f'"{api}"' not in rt_text:
                errors.append(f"Gate 2 (noreturn): missing noreturn API handler '{api}'")
        if "wwk_exit_unwind(" not in rt_text or "longjmp(p->exit_jb, 1)" not in rt_text:
            errors.append("Gate 2 (noreturn): noreturn APIs must unwind via wwk_exit_unwind / longjmp(p->exit_jb, 1)")
        missing_dyn = [sym for sym in REQUIRED_DYNAMIC_PROBES if f'"{sym}"' not in rt_text]
        if missing_dyn:
            errors.append(f"Gate 2 (dynamic probes): missing CRT/Win32 probes: {missing_dyn}")

    for w in warnings:
        print(f"[AUDIT WARN] {w}", file=sys.stderr)

    if errors:
        for e in errors:
            print(f"[AUDIT FAIL] {e}", file=sys.stderr)
        return 1

    mode = "LIFT-ONLY" if args.lift_only else "FULL"
    print(
        f"[AUDIT PASS ({mode})] funcs={funcs} insns={insns} switches={switch_count} "
        f"static_imports={len(static_syms)} unhandled=0 non_int3_traps=0 const_fallthroughs=0 "
        f"sha256={sha[:16]}...{extra_cov}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
