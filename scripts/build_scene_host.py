"""Builds the guest scene host App (arm64, ad-hoc signed) from native/guest/scenehost/.

Output: .build/native-guest/SceneHost.app. Its Info.plist declares the
FrontBoard service domain the same way SpringBoard.app/Info.plist does
(BSServiceDomains), so the real BoardServices in the host vends the
application-support and workspace services on
com.apple.frontboard.systemappservices. Run it as the job of a pair launch:

    ipa-runner SceneHost.app --client-app <App> --dyld-cache ... --dyld-start \
        --launchd-service com.apple.frontboard.systemappservices --shim IPAShim.dylib -- <App bundle id>
"""
from __future__ import annotations

import plistlib
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_native_samples import ROOT, VARIANTS, clang, run  # noqa: E402

SOURCES = ROOT / "native" / "guest" / "scenehost"
APP = ROOT / ".build" / "native-guest" / "SceneHost.app"
MACH_NAME = "com.apple.frontboard.systemappservices"
INPUT_UI = "com.apple.inputservice.input-ui-host"


def build(app: Path = APP) -> Path:
    app.mkdir(parents=True, exist_ok=True)
    sources = sorted(str(p) for p in SOURCES.glob("*.m"))
    run(clang(VARIANTS["legacy"], "-fobjc-arc", "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
              "-framework", "Foundation", "-framework", "CoreGraphics", "-lobjc",
              *sources, "-o", str(app / "SceneHost")))
    info = {
        "CFBundleExecutable": "SceneHost",
        "CFBundleIdentifier": "dev.ipaworkbench.scenehost",
        "CFBundleName": "SceneHost",
        "CFBundleVersion": "1",
        "CFBundleShortVersionString": "1.0",
        "MinimumOSVersion": "14.0",
        "BSServiceDomains": {
            "com.apple.frontboard": {
                "MachName": MACH_NAME,
                "Services": {
                    "com.apple.frontboard.workspace-service": {},
                    "com.apple.uis.applicationSupportService": {},
                },
            },
            # InputUI.app, /System/Library/LaunchAngels/com.apple.InputUI.plist
            INPUT_UI: {"MachName": INPUT_UI, "Services": {"com.apple.inputservice.ui": {}, "com.apple.rti-autofill": {}}},
        },
        "IPAMachServices": [INPUT_UI, "com.apple.UIKit.KeyboardManagement", "com.apple.UIKit.KeyboardManagement.hosted"],
    }
    (app / "Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
    return app


if __name__ == "__main__":
    print(build())
