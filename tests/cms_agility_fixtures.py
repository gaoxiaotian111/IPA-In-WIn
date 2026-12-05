"""Signed, non-runnable Mach-O fixtures for the Route B integrity checks."""
import base64
import hashlib
import json
from pathlib import Path
import plistlib
import struct
import shutil
import subprocess


def der(tag, data):
    n = len(data)
    size = n.to_bytes((n.bit_length() + 7) // 8, "big")
    length = bytes([n]) if n < 128 else bytes([128 | len(size)]) + size
    return bytes([tag]) + length + data


def build(directory: Path):
    limit, capacity = 4096, 8192
    segment = struct.pack("<II16s4Q4I", 0x19, 72, b"__TEXT", 0x100000000, 16384, 0, limit, 5, 5, 0, 0)
    commands = segment + struct.pack("<4I", 0x1d, 16, limit, capacity)
    header = struct.pack("<8I", 0xfeedfacf, 0x100000c, 0, 2, 2, len(commands), 0, 0)
    code = (header + commands).ljust(limit, b"\0")
    cds, hashes = [], []
    for kind, algorithm in ((1, hashlib.sha1), (2, hashlib.sha256)):
        page = algorithm(code).digest()
        cd = struct.pack(">9I4BI", 0xfade0c02, 48 + len(page), 0x20001, 0, 48, 44, 0, 1,
                         limit, len(page), kind, 0, 12, 0) + b"cds\0" + page
        cds.append(cd)
        hashes.append(algorithm(cd).digest())

    def b64(data):
        return base64.b64encode(data).decode("ascii")

    # Each CMS authentically signs the primary directory. Both directories
    # contain the correct page digest. Only the indicated signed attribute fails.
    cases = {}
    v1 = plistlib.dumps({"cdhashes": [hashes[0], bytes(20)]})
    sha1 = der(6, bytes.fromhex("2b0e03021a"))
    sha256 = der(6, bytes.fromhex("608648016503040201"))
    cases["bad-v1"] = {"1.2.840.113635.100.9.1": [b64(der(4, v1))]}
    cases["bad-v2"] = {"1.2.840.113635.100.9.2": [
        b64(der(48, sha1 + der(4, hashes[0]))), b64(der(48, sha256 + der(4, bytes(32))))]}
    cases["missing"] = {}
    make_cms = """
$ErrorActionPreference = 'Stop'
$data = [Console]::In.ReadToEnd() | ConvertFrom-Json -AsHashtable
$rsa = [Security.Cryptography.RSA]::Create(2048)
$request = [Security.Cryptography.X509Certificates.CertificateRequest]::new(
    'CN=CMS Fixture', $rsa, 'SHA256', [Security.Cryptography.RSASignaturePadding]::Pkcs1)
$cert = $request.CreateSelfSigned([DateTimeOffset]::UtcNow.AddDays(-1), [DateTimeOffset]::UtcNow.AddDays(1))
$results = @{}
foreach ($name in $data.cases.Keys) {
    $content = [Security.Cryptography.Pkcs.ContentInfo]::new([Convert]::FromBase64String($data.primary))
    $cms = [Security.Cryptography.Pkcs.SignedCms]::new($content, $true)
    $signer = [Security.Cryptography.Pkcs.CmsSigner]::new($cert)
    $signer.IncludeOption = [Security.Cryptography.X509Certificates.X509IncludeOption]::EndCertOnly
    foreach ($oid in $data.cases[$name].Keys) {
        $values = [Security.Cryptography.AsnEncodedDataCollection]::new()
        foreach ($value in $data.cases[$name][$oid]) {
            $null = $values.Add([Security.Cryptography.AsnEncodedData]::new($oid, [Convert]::FromBase64String($value)))
        }
        $null = $signer.SignedAttributes.Add([Security.Cryptography.CryptographicAttributeObject]::new($oid, $values))
    }
    $cms.ComputeSignature($signer)
    $results[$name] = [Convert]::ToBase64String($cms.Encode())
}
$results | ConvertTo-Json -Compress
$cert.Dispose()
$rsa.Dispose()
"""
    # PowerShell 7 when installed, otherwise Windows PowerShell 5.1.
    shell = shutil.which("pwsh") or shutil.which("powershell") or "powershell"
    proc = subprocess.run([shell, "-NoProfile", "-NonInteractive", "-Command", make_cms],
                          input=json.dumps({"primary": b64(cds[0]), "cases": cases}), text=True,
                          capture_output=True, timeout=30, check=True)
    for name, encoded in json.loads(proc.stdout).items():
        cms = base64.b64decode(encoded)
        wrapper = struct.pack(">II", 0xfade0b01, 8 + len(cms)) + cms
        cursor = 36
        index = b""
        for slot, blob in zip((0, 0x1000, 0x10000), (*cds, wrapper)):
            index += struct.pack(">II", slot, cursor)
            cursor += len(blob)
        signature = struct.pack(">III", 0xfade0cc0, cursor, 3) + index + b"".join(cds) + wrapper
        assert len(signature) <= capacity
        app = directory / (name + ".app")
        app.mkdir()
        (app / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": "DigestProbe"}))
        (app / "DigestProbe").write_bytes(code + signature.ljust(capacity, b"\0"))
        yield name, app
