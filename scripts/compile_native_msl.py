"""Compile the extracted MSL inventory with the installed Windows DXC."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import subprocess
from msl_to_hlsl import translate

ROOT = Path(__file__).resolve().parents[1]


def find_dxc():
    release = ROOT / ".build/native-deps/dxc/bin/x64/dxc.exe"
    if release.is_file():
        return release
    sdk = Path(os.environ["ProgramFiles(x86)"]) / "Windows Kits/10/bin"
    installed = sorted(sdk.glob("*/x64/dxc.exe"), key=lambda p: tuple(map(int, p.parents[1].name.split("."))))
    if not installed:
        raise FileNotFoundError("DXC missing from .build/native-deps/dxc and the Windows SDK")
    return installed[-1]


def compile_inventory(directory, output, compiler, jobs):
    inventory = json.loads((directory / "manifest.json").read_text(encoding="utf-8"))
    output.mkdir(parents=True, exist_ok=True)
    (output / "programs").mkdir(exist_ok=True)
    flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    version = subprocess.check_output([str(compiler), "--version"], text=True, timeout=15, creationflags=flags).strip()
    compiler_hash = hashlib.sha256(compiler.with_name("dxcompiler.dll").read_bytes()).hexdigest()
    exe_hash = hashlib.sha256(compiler.read_bytes()).hexdigest()
    def compile_one(item):
        digest, group = item
        key = digest + ("-" + "x".join(map(str, group)) if group else "")
        base = output / "programs" / key
        try:
            msl = (directory / (digest + ".metal")).read_bytes()
            if hashlib.sha256(msl).hexdigest() != digest:
                raise ValueError("extracted MSL differs from its manifest digest")
            hlsl, meta = translate(msl, group)
            hlsl_bytes = hlsl.encode("utf-8")
            stamp = hashlib.sha256(hlsl_bytes + json.dumps(meta, sort_keys=True).encode() + exe_hash.encode() +
                                   compiler_hash.encode() + b"|-HV2021|-enable-16bit-types|-O3|-Ges").hexdigest()
            detail_path = base.with_suffix(".json")
            binary = base.with_suffix(".dxil")
            if detail_path.exists() and binary.exists():
                prior = json.loads(detail_path.read_text(encoding="utf-8"))
                if prior["stamp"] == stamp and hashlib.sha256(binary.read_bytes()).hexdigest() == prior["dxil_sha256"]:
                    return key, True, None
            source = base.with_suffix(".hlsl")
            source.write_bytes(hlsl_bytes)
            proc = subprocess.run([str(compiler), "-HV", "2021", "-enable-16bit-types", "-O3", "-Ges",
                                   "-T", meta["profile"], "-E", meta["entry"], "-Fo", str(binary), str(source)],
                                  capture_output=True, timeout=45, creationflags=flags)
            if proc.returncode:
                diagnostic = proc.stderr.decode("utf-8", "replace")
                base.with_suffix(".log").write_text(diagnostic, encoding="utf-8")
                return key, False, next((line.split("error: ", 1)[-1] for line in diagnostic.splitlines() if "error:" in line),
                                        diagnostic.strip()[:240])
            dxil = binary.read_bytes()
            if not has_dxil(dxil):
                raise ValueError("DXC output lacks an executable DXIL chunk")
            detail_path.write_text(json.dumps(dict(meta, stamp=stamp, dxil_sha256=hashlib.sha256(dxil).hexdigest()),
                                              ensure_ascii=False), encoding="utf-8")
            return key, True, None
        except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
            return key, False, str(exc)
    cases = [(digest, group) for digest in inventory["programs"] for group in inventory["threadgroups"].get(digest, [None])]
    errors, reasons = {}, Counter()
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for key, passed, error in pool.map(compile_one, cases):
            if not passed:
                errors[key] = error
                reasons[error] += 1
    failed_sources = {key.split("-")[0] for key in errors}
    result = dict(total=len(cases), passed=len(cases)-len(errors), unique_sources=len(inventory["programs"]),
                  raw_headers=inventory["raw_headers"], records=inventory["records"],
                  records_passed=sum(len(locs) for digest, locs in inventory["programs"].items() if digest not in failed_sources),
                  compiler=str(compiler), version=version, dxc_exe_sha256=exe_hash, dxcompiler_dll_sha256=compiler_hash,
                  errors=errors, reasons=dict(reasons.most_common()))
    report = ROOT / ".build/reports/msl-dxil.json"
    report.write_text(json.dumps(result, indent=2, ensure_ascii=False), encoding="utf-8")
    print(f"{result['passed']}/{result['total']} -> {report}")
    for message, count in reasons.most_common(12):
        print(count, message)
    return not errors


def has_dxil(data):
    if data[:4] != b"DXBC" or len(data) < 32 or int.from_bytes(data[24:28], "little") != len(data):
        return False
    chunks = int.from_bytes(data[28:32], "little")
    if chunks > (len(data) - 32) // 4:
        return False
    for pos in range(32, 32 + chunks * 4, 4):
        offset = int.from_bytes(data[pos:pos+4], "little")
        if offset + 8 <= len(data) and data[offset:offset+4] == b"DXIL":
            size = int.from_bytes(data[offset+4:offset+8], "little")
            if size >= 24 and offset + 8 + size <= len(data) and data[offset+16:offset+20] == b"DXIL":
                return True
    return False


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sources", type=Path, default=ROOT / ".build/native-shaders")
    parser.add_argument("--out", type=Path, default=ROOT / ".build/native-dxil")
    parser.add_argument("--dxc", type=Path)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()
    raise SystemExit(0 if compile_inventory(args.sources, args.out, args.dxc or find_dxc(), args.jobs) else 1)
