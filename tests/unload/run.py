"""Turn the mod off at bad moments, as Windhawk does, in a stand-in for Explorer: requests under way, cleanup that fails, a taskbar restart."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import sys
import tempfile

sys.dont_write_bytecode = True

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "settings"))
import run as settings  # noqa: E402  The settings suite's phases and summary

# XAML islands need the process to declare the Windows version it was tested on; comctl32 6 as Explorer has.
MANIFEST = """<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <dependency><dependentAssembly><assemblyIdentity type="win32" name="Microsoft.Windows.Common-Controls"
    version="6.0.0.0" processorArchitecture="*" publicKeyToken="6595b64144ccf1df" language="*"/></dependentAssembly></dependency>
  <compatibility xmlns="urn:schemas-microsoft-com:compatibility.v1"><application>
    <maxversiontested Id="10.0.18362.0"/><supportedOS Id="{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a}"/>
  </application></compatibility>
</assembly>
"""
WINDOWS = ["-DWINVER=0x0A00", "-D_WIN32_WINNT=0x0A00", "-D_WIN32_IE=0x0A00", "-DNTDDI_VERSION=0x0A000008"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="*", help="Only the scenarios with one of these in their name")
    parser.add_argument("--source", type=Path, default=settings.DEFAULT_SOURCE,
                        help="Mod file to test; the default generated file is first checked against src/")
    parser.add_argument("--compiler", type=Path, default=settings.DEFAULT_COMPILER, help="Windhawk-compatible clang++ executable")
    parser.add_argument("--output", type=Path, default=HERE / ".out", help="Parent for a new unique run directory (never cleaned)")
    args = parser.parse_args()
    if os.name != "nt":
        parser.error("Windows is required")
    source, compiler = args.source.resolve(), args.compiler.resolve()
    parent = args.output.resolve()
    parent.mkdir(parents=True, exist_ok=True)
    root = Path(tempfile.mkdtemp(prefix=datetime.now(timezone.utc).strftime("run-%Y%m%dT%H%M%SZ-"), dir=parent))
    print(f"Output: {root}", flush=True)
    common = [str(compiler), "--target=x86_64-w64-mingw32", "-std=c++23", "-O0", "-g", "-static", "-DUNICODE", "-D_UNICODE", *WINDOWS,
              "-D__USE_MINGW_ANSI_STDIO=0", f"-I{compiler.parents[1] / 'include'}"]
    # The mod's own options, then Windhawk's (check-mod.ps1 -Link), with a mod ID of the suite's own.
    options = re.search(r"(?m)^// @compilerOptions (.+)$", source.read_text(encoding="utf-8")).group(1).split()
    host, mod = root / "host.exe", root / "mod.dll"
    builds = {
        "host-compile": [*common, "-municode", "-Wall", "-DWIN32_LEAN_AND_MEAN", str(HERE / "host.cpp"), "-o", str(host),
                         "-luser32", "-lws2_32", "-ladvapi32", "-lole32", "-loleaut32", "-lruntimeobject", "-lwindowsapp"],
        "mod-compile": [*common, "-shared", "-DWH_MOD", '-DWH_MOD_ID=L"unload-test"', '-DWH_MOD_VERSION=L"0.0.0"',
                        f'-DMOD_SOURCE="{source.as_posix()}"', str(HERE / "mod.cpp"), "-o", str(mod), *options],
    }
    Path(f"{host}.manifest").write_text(MANIFEST, encoding="utf-8")
    results = {"source": str(source), "output": str(root), "phases": [], "ok": False,
               "scope": "the mod's own code in a test process; not Windhawk's engine, Explorer's taskbar or real servers"}

    def show(step, text):
        print(f"\n=== {step['name']} ===", flush=True)
        print(text.encode(sys.stdout.encoding or "utf-8", errors="replace").decode(sys.stdout.encoding or "utf-8"), end="", flush=True)
        results["phases"].append(step)
        return step["ok"]

    ok = True
    if source == settings.DEFAULT_SOURCE.resolve():
        ok = show(*settings.phase(root, "freshness", ["pwsh", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                                                      str(settings.REPO / "generate-mod.ps1"), "-Check"]))
    if ok:
        with ThreadPoolExecutor() as pool:
            built = list(pool.map(lambda build: settings.phase(root, *build, timeout=600), builds.items()))
        ok = all([show(*step) for step in built])
    if ok:
        step, text = settings.phase(root, "tests", [str(host), str(root / "work"), str(mod), *args.names], timeout=3600)
        ok = show(step, text)
        try:
            step["tests"] = settings.summary("tests", text)
        except ValueError as error:
            step.update(ok=False, evidence_error=str(error))
            print(error, flush=True)
            ok = False
    results["ok"] = ok
    (root / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    print(f"\n{'PASS' if ok else 'FAIL'}: {root / 'results.json'}", flush=True)
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
