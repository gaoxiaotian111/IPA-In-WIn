"""Import WebKit resources and standalone usr/lib dylibs from the 21D61 SystemOS APFS image."""
import argparse
import concurrent.futures
import ctypes
import hashlib
from pathlib import Path, PureWindowsPath
import plistlib
import stat
import shutil
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
FRAMEWORKS = [
    Path("System/Library/PrivateFrameworks/WebCore.framework"),
    Path("System/Library/PrivateFrameworks/WebKitLegacy.framework"),
    Path("System/Library/Frameworks/WebKit.framework"),
    Path("System/Library/Frameworks/JavaScriptCore.framework"),
]
CRYPTEX_PATH = "/private/preboot/Cryptexes/OS"


def file_mode(text):
    if len(text) != 10 or text[0] != "-":
        raise ValueError(f"expected a regular APFS file: {text}")
    mode = 0
    for i, char in enumerate(text[1:]):
        expected = "rwx"[i % 3]
        if char == expected or (i % 3 == 2 and char in "st"):
            mode |= 1 << (8 - i)
        if i in (2, 5) and char in "sS":
            mode |= stat.S_ISUID if i == 2 else stat.S_ISGID
        elif i == 8 and char in "tT":
            mode |= stat.S_ISVTX
        elif char not in (expected, "-"):
            raise ValueError(f"invalid APFS permissions: {text}")
    return mode


def unpack_blocks(data, size, decompress):
    # decmpfs ZBM resource fork. The initial little-endian offsets delimit
    # one independently compressed stream per 64 KiB of uncompressed data.
    count = (size + 65535) // 65536
    offsets = struct.unpack_from(f"<{count+1}I", data)
    if offsets[0] != 4*len(offsets) or offsets[-1] != len(data):
        raise ValueError("invalid decmpfs resource fork offset table")
    plain = bytearray()
    for begin, end in zip(offsets, offsets[1:]):
        if end <= begin: raise ValueError("invalid decmpfs block extent")
        block = data[begin:end]
        expected = min(65536, size-len(plain))
        # A decmpfs ZBM resource fork stores incompressible chunks verbatim
        # after a 0xff tag, including any shorter final chunk.
        if block[0] == 0xff:
            if len(block) != expected + 1:
                raise ValueError("invalid raw ZBM chunk length")
            plain.extend(block[1:])
            continue
        dst = ctypes.create_string_buffer(expected)
        actual = ctypes.c_size_t()
        if decompress(dst, expected, block, len(block), ctypes.byref(actual)) or actual.value != expected:
            raise ValueError("incomplete ZBM block")
        plain.extend(dst.raw)
    return plain


def import_frameworks(image, manifest_path, cache, sevenzip, library):
    manifest = plistlib.loads(manifest_path.read_bytes())
    if manifest["ProductBuildVersion"] != "21D61" or "iPhone16,2" not in manifest["SupportedProductTypes"]:
        raise ValueError("expected iPhone16,2 build 21D61")
    if not (cache/"dyld_shared_cache_arm64e").is_file():
        raise ValueError("select the local 21D61 cache directory")
    expected = {b["Manifest"]["Cryptex1,SystemOS"]["Digest"] for b in manifest["BuildIdentities"]
                if "Cryptex1,SystemOS" in b["Manifest"]}
    with image.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha384").digest()
    if digest not in expected: raise ValueError("SystemOS SHA-384 differs from BuildManifest")
    print("Verified SystemOS SHA-384", digest.hex(), flush=True)
    decompress = ctypes.CDLL(str(library.resolve())).zbm_decompress
    decompress.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t,
                           ctypes.POINTER(ctypes.c_size_t)]
    decompress.restype = ctypes.c_int
    def archive(*args):
        return subprocess.run([str(sevenzip), *args], capture_output=True, check=True, timeout=60,
                              creationflags=subprocess.CREATE_NO_WINDOW).stdout
    listing = archive("l", "-tAPFS", "-slt", "-sccUTF-8", image).decode("utf8").splitlines()
    records = []
    libraries = []
    links = {}
    for item in "\n".join(listing).split("\n\n"):
        fields = dict(line.split(" = ", 1) for line in item.splitlines() if " = " in line)
        member = PureWindowsPath(fields.get("Path", ""))
        if member.is_absolute() or member.drive or ".." in member.parts: continue
        if member.parent == PureWindowsPath("usr/lib") and member.suffix == ".dylib":
            target = fields.get("Symbolic Link")
            if target:
                if target in (".", "..") or any(c in target for c in "/\\:\t\r\n") or PureWindowsPath(target).suffix != ".dylib":
                    raise ValueError(f"unexpected system library symlink {member} -> {target}")
                links[member.name] = target
            elif fields.get("Mode", "").startswith("-"):
                libraries.append((Path(member), fields))
            else:
                raise ValueError(f"unexpected system library entry {member}")
            continue
        if not any(member.is_relative_to(base) for base in FRAMEWORKS): continue
        if fields.get("Symbolic Link"): raise ValueError(f"unexpected resource symlink {member}")
        if fields.get("Mode", "").startswith("-"): records.append((Path(member), fields))

    library_names = {member.name for member, _ in libraries}
    for alias in links:
        name = alias
        seen = set()
        while name in links and name not in seen:
            seen.add(name)
            name = links[name]
        if name not in library_names:
            raise ValueError(f"system library symlink {alias} has no regular target")

    mount = cache/"root"/CRYPTEX_PATH.lstrip("/")
    mount.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=cache, prefix="import-cryptex-") as scratch:
        stage = Path(scratch)
        def extract(record):
            member, fields = record
            method = fields.get("Method")
            size = int(fields["Size"])
            if method == "ZBM-rsrc":
                data = archive("x", "-so", "-sns", "-tAPFS", image, str(member)+":com.apple.ResourceFork")
                data = unpack_blocks(data, size, decompress)
            elif method in ("", "COPY-attr"):
                data = archive("x", "-so", "-tAPFS", image, member)
            else: raise ValueError(f"unsupported APFS compression {method} in {member}")
            if len(data) != size: raise ValueError(f"incomplete resource {member}")
            out = stage/member
            out.parent.mkdir(parents=True, exist_ok=True)
            out.write_bytes(data)
        # Windows does not require host symlink privileges to preserve the
        # guest's readlink/lstat semantics. Publish the aliases after the files.
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            list(pool.map(extract, libraries))
        symlinks = stage/"cryptex-symlinks.tsv"
        with symlinks.open("w", encoding="utf-8", newline="\n") as stream:
            for name, target in sorted(links.items()):
                stream.write(f"{CRYPTEX_PATH}/usr/lib/{name}\t{target}\n")
        outputs = [(stage/member, mount/member) for member, _ in libraries]
        outputs.append((symlinks, cache/symlinks.name))
        for source, dest in outputs:
            if dest.exists() and dest.read_bytes() != source.read_bytes():
                raise ValueError(f"existing system library import differs: {dest}")
        for source, dest in outputs:
            if not dest.exists():
                dest.parent.mkdir(parents=True, exist_ok=True)
                source.rename(dest)
        print(f"Imported {len(libraries)} Cryptex libraries and {len(links)} symlinks", flush=True)
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            list(pool.map(extract, records))
        for fw in FRAMEWORKS:
            source, dest = stage/fw, mount/fw
            info = plistlib.loads((source/"Info.plist").read_bytes())
            if info.get("CFBundleIdentifier") != "com.apple."+fw.stem:
                raise ValueError(f"unexpected bundle identity in {fw}")
            if dest.exists():
                for file in source.rglob("*"):
                    if file.is_file() and (dest/file.relative_to(source)).read_bytes() != file.read_bytes():
                        raise ValueError(f"existing resource differs: {dest/file.relative_to(source)}")
            else:
                dest.parent.mkdir(parents=True, exist_ok=True)
                source.rename(dest)
            print(info["CFBundleIdentifier"], info["CFBundleVersion"], flush=True)
        # Publish only after verifying the extracted file bytes against the import.
        permissions = stage/"cryptex-modes.tsv"
        with permissions.open("w", encoding="utf-8", newline="\n") as stream:
            for member, fields in sorted(records + libraries, key=lambda entry: entry[0]):
                path = f"{CRYPTEX_PATH}/{member.as_posix()}"
                if any(c in path for c in "\t\r\n"):
                    raise ValueError(f"invalid metadata path {path!r}")
                mode = file_mode(fields["Mode"])
                stream.write(f"{mode:o}\t{int(fields['User ID'])}\t{int(fields['Group ID'])}\t{path}\n")
        permissions.replace(cache/permissions.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path, help="Cryptex1,SystemOS DMG extracted from the original IPSW")
    parser.add_argument("manifest", type=Path, help="BuildManifest.plist from the same IPSW")
    parser.add_argument("--zbitmap", type=Path, required=True, help="libzbitmap DLL exporting zbm_decompress")
    parser.add_argument("--sevenzip", type=Path, default=Path("C:/Program Files/7-Zip/7z.exe"))
    parser.add_argument("--cache", type=Path, default=ROOT/".build/dyld-cache/iPhone16,2-21D61")
    args = parser.parse_args()
    import_frameworks(args.image, args.manifest, args.cache, args.sevenzip, args.zbitmap)
