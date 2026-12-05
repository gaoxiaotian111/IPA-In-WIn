"""Build the independent App used to test the real dyld/libSystem startup."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

from build_air_library import build as build_air, build_cpu_object
from build_native_samples import ROOT, THEOS, VARIANTS, build_hello, clang, info_plist, run


def build() -> Path:
    app = ROOT / ".build/native-tests/signed/NativeDyld.app"
    app.mkdir(parents=True, exist_ok=True)
    # Link using the original SDK's libSystem export metadata. The runtime
    # resolves these imports from the user's untouched shared cache.
    run(clang(VARIANTS["legacy"], "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
              str(ROOT / "samples/native/dyld_probe.c"), "-o", str(app / "NativeDyld")))
    info_plist(app, "NativeDyld")
    return app


def build_signed_hello(*, dual_hash: bool = False) -> Path:
    variant = "signed-dual" if dual_hash else "signed"
    app = build_hello(ROOT / ".build/native-tests" / variant, VARIANTS["legacy"], ("-Wl,-adhoc_codesign",))
    # Fresh local test identity shared by this App and its embedded framework.
    # No certificate-store changes. Only the public certificate enters the CMS.
    with tempfile.TemporaryDirectory(prefix="native-signer-") as directory:
        key = Path(directory) / "fixture.p12"
        environment = dict(os.environ, NATIVE_TEST_IDENTITY=str(key))
        command = """
$ErrorActionPreference = 'Stop'
$rsa = [Security.Cryptography.RSA]::Create(2048)
$req = [Security.Cryptography.X509Certificates.CertificateRequest]::new(
    'CN=IPA Workbench Test, OU=TESTLOCAL1, O=IPA Workbench', $rsa,
    [Security.Cryptography.HashAlgorithmName]::SHA256, [Security.Cryptography.RSASignaturePadding]::Pkcs1)
$cert = $req.CreateSelfSigned([DateTimeOffset]::UtcNow.AddHours(-1), [DateTimeOffset]::UtcNow.AddDays(2))
[IO.File]::WriteAllBytes($env:NATIVE_TEST_IDENTITY, $cert.Export([Security.Cryptography.X509Certificates.X509ContentType]::Pfx, ''))
$cert.Dispose()
$rsa.Dispose()
"""
        # PowerShell 7 when installed, otherwise Windows PowerShell 5.1 (.NET Framework 4.8
        # also provides CertificateRequest); both create the same throwaway identity.
        shell = shutil.which("pwsh") or shutil.which("powershell") or "powershell"
        subprocess.run([shell, "-NoProfile", "-NonInteractive", "-Command", command],
                       env=environment, check=True, capture_output=True, timeout=30)
        hashes = ["-Hsha1", "-Hsha256"] if dual_hash else ["-Hsha256"]
        for file in ("Frameworks/ProbeNative.framework/ProbeNative", "NativeHello"):
            proc = subprocess.run([str(THEOS / "bin/ldid.exe"), "-S", *hashes, "-U", "-K" + str(key), file],
                                  cwd=app, input=b"\n", capture_output=True, timeout=20,
                                  creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if proc.returncode:
                raise RuntimeError(f"signing {file} failed: {proc.stderr.decode(errors='replace')}")
    return app


def build_system_sample(name: str, source: str, *flags: str) -> Path:
    app = ROOT / ".build/native-tests/signed" / (name + ".app")
    app.mkdir(parents=True, exist_ok=True)
    run(clang(VARIANTS["legacy"], "-Wl,-no_fixup_chains", "-Wl,-adhoc_codesign",
              str(ROOT / "samples/native" / source), *flags, "-o", str(app / name)))
    info_plist(app, name)
    return app


def build_metal_air() -> Path:
    """The App with a precompiled shader library and the same algorithms for the CPU."""
    work = ROOT / ".build/native-tests/air"
    work.mkdir(parents=True, exist_ok=True)
    cpu = build_cpu_object(work / "probe_cpu.o")
    app = build_system_sample("NativeMetalAir", "metal_air.m", str(cpu), "-framework", "Metal", "-framework", "Foundation", "-fobjc-arc")
    build_air(app / "default.metallib", work)
    return app


def build_display_probes() -> list[Path]:
    return [
        build_system_sample("NativeScreen", "display_probe.m", "-DPROBE_SCREEN", "-framework", "UIKit", "-lobjc"),
        build_system_sample("NativeScreenClients", "display_probe.m", "-DPROBE_SCREEN_CLIENTS",
                            "-framework", "UIKit", "-framework", "QuartzCore", "-framework", "Foundation", "-lobjc"),
        build_system_sample("NativeLayer", "display_probe.m", "-DPROBE_LAYER", "-framework", "QuartzCore",
                            "-framework", "CoreGraphics", "-lobjc"),
        build_system_sample("NativeMetal", "display_probe.m", "-DPROBE_METAL", "-framework", "Metal",
                            "-framework", "Foundation", "-lobjc"),
    ]


if __name__ == "__main__":
    print(build())
    print(build_signed_hello())
    print(build_system_sample("NativeThreads", "threads.c"))
    print(build_system_sample("NativeConditions", "conditions.c"))
    print(build_system_sample("NativeRwlocks", "rwlocks.c"))
    print(build_system_sample("NativeCancellation", "cancellation.c"))
    print(build_system_sample("NativeWorkqueue", "workqueue.c"))
    print(build_system_sample("NativeEvents", "events.c"))
    print(build_system_sample("NativeMachEvents", "mach_events.c"))
    print(build_system_sample("NativeBoundEvents", "bound_events.c"))
    print(build_system_sample("NativeDispatchTimer", "dispatch_timer.c"))
    print(build_system_sample("NativeFoundation", "foundation.m", "-framework", "Foundation"))
    print(build_system_sample("NativePreferences", "preferences.m", "-framework", "Foundation"))
