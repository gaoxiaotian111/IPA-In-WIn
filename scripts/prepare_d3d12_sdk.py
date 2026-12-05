"""Extract the pinned Microsoft Direct3D 12 and WARP runtimes for Windows x64."""
import hashlib
from pathlib import Path
import tempfile
import urllib.request
import zipfile

ROOT = Path(__file__).resolve().parents[1]
VERSION = "1.614.1"
PACKAGE_HASH = "9880aa91602dd51dd6cf7911a2bca7a2323513b15338573cde014b3356eeaff2"
URL = f"https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.d3d12/{VERSION}/microsoft.direct3d.d3d12.{VERSION}.nupkg"
FILES = ("build/native/bin/x64/D3D12Core.dll", "build/native/bin/x64/d3d12SDKLayers.dll",
         "LICENSE.txt", "LICENSE-CODE.txt")


def extract_package(directory, url, package_hash, files):
    directory.mkdir(parents=True, exist_ok=True)
    package = directory / "sdk.nupkg"
    if not package.is_file():
        with urllib.request.urlopen(url, timeout=45) as response:
            data = response.read()
        if hashlib.sha256(data).hexdigest() != package_hash:
            raise ValueError(f"{directory.name} download digest mismatch")
        with tempfile.NamedTemporaryFile(dir=directory, delete=False) as tmp:
            tmp.write(data)
        Path(tmp.name).replace(package)
    with package.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != package_hash:
            raise ValueError(f"{directory.name} cached package digest mismatch")
        stream.seek(0)
        with zipfile.ZipFile(stream) as archive:
            for name in files:
                target = directory / Path(name).name
                data = archive.read(name)
                if target.is_file() and target.read_bytes() == data:
                    continue
                with tempfile.NamedTemporaryFile(dir=directory, delete=False) as tmp:
                    tmp.write(data)
                Path(tmp.name).replace(target)


def prepare():
    deps = ROOT / ".build/native-deps"
    extract_package(deps / ("agility-" + VERSION), URL, PACKAGE_HASH, FILES)
    version = "1.0.23"
    url = f"https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.warp/{version}/microsoft.direct3d.warp.{version}.nupkg"
    extract_package(deps / ("warp-" + version), url, "700769c2beeea43561f0a0e4337532fbd712be37db8a005ab72f17823f34f3f5",
                    ("build/native/bin/x64/d3d10warp.dll", "LICENSE.TXT", "distributable files.txt"))


if __name__ == "__main__":
    prepare()
