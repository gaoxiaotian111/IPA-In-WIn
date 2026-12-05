"""Builds the guest-side IPAShim.dylib (arm64, ad-hoc signed) from native/guest/shim/.

Output: .build/native-guest/IPAShim.dylib, install name
/usr/lib/ipaworkbench/IPAShim.dylib (the runner serves it at that path and
sets DYLD_INSERT_LIBRARIES; see `ipa-runner --shim`).
"""
from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_native_samples import ROOT, VARIANTS, clang, run  # noqa: E402

SOURCES = ROOT / "native" / "guest" / "shim"
OUT = ROOT / ".build" / "native-guest" / "IPAShim.dylib"


def build() -> Path:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    sources = sorted(str(p) for p in SOURCES.glob("*.m"))
    run(clang(VARIANTS["legacy"], "-dynamiclib", "-fobjc-arc", "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
              "-install_name", "/usr/lib/ipaworkbench/IPAShim.dylib", "-framework", "Foundation",
              "-framework", "CoreFoundation", "-framework", "CoreGraphics",
              "-framework", "QuartzCore", "-framework", "Metal", "-framework", "IOSurface", "-framework", "AudioToolbox",
              "-framework", "AVFAudio", "-framework", "Security", "-lobjc", "-lMobileGestalt",
              *sources, "-o", str(OUT)))
    return OUT


if __name__ == "__main__":
    print(build())
