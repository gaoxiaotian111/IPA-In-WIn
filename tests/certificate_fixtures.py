"""A private root, intermediate and server certificate, made by .NET in memory.

Nothing is written to a Windows certificate store. Every run gives new keys.
"""
import base64
import json
import subprocess

SCRIPT = r"""
$ErrorActionPreference = 'Stop'
$ns = 'System.Security.Cryptography.X509Certificates'
$from = [DateTimeOffset]::FromUnixTimeSeconds([DateTimeOffset]::UtcNow.ToUnixTimeSeconds()).AddDays(-1)
$to = $from.AddDays(300)
function New-Node($name, $issuer, $ca, $dns) {
    $key = [Security.Cryptography.RSA]::Create(2048)
    $request = New-Object "$ns.CertificateRequest" "CN=$name", $key, ([Security.Cryptography.HashAlgorithmName]::SHA256), ([Security.Cryptography.RSASignaturePadding]::Pkcs1)
    $request.CertificateExtensions.Add((New-Object "$ns.X509BasicConstraintsExtension" $ca, $false, 0, $true))
    $request.CertificateExtensions.Add((New-Object "$ns.X509SubjectKeyIdentifierExtension" $request.PublicKey, $false))
    if ($dns) {
        $names = New-Object "$ns.SubjectAlternativeNameBuilder"; $names.AddDnsName($dns)
        $request.CertificateExtensions.Add($names.Build())
        $usages = New-Object Security.Cryptography.OidCollection; [void]$usages.Add((New-Object Security.Cryptography.Oid '1.3.6.1.5.5.7.3.1'))
        $request.CertificateExtensions.Add((New-Object "$ns.X509EnhancedKeyUsageExtension" $usages, $false))
    }
    if ($issuer) {
        $public = $request.Create($issuer, $from, $to, [Guid]::NewGuid().ToByteArray())
        return [Security.Cryptography.X509Certificates.RSACertificateExtensions]::CopyWithPrivateKey($public, $key)
    }
    $request.CreateSelfSigned($from, $to)
}
$root = New-Node 'IPA Test Root' $null $true $null
$middle = New-Node 'IPA Test Intermediate' $root $true $null
$leaf = New-Node 'server.test' $middle $false 'server.test'
@($leaf, $middle, $root) | ForEach-Object { [Convert]::ToBase64String($_.RawData) } | ConvertTo-Json -Compress
"""


def private_chain() -> list[str]:
    """Base64 DER of the leaf for server.test, its issuer and the root."""
    result = subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-EncodedCommand",
                             base64.b64encode(SCRIPT.encode("utf-16-le")).decode()], capture_output=True,
                            text=True, check=True, creationflags=subprocess.CREATE_NO_WINDOW)
    return json.loads(result.stdout)


if __name__ == "__main__":
    print(private_chain())
