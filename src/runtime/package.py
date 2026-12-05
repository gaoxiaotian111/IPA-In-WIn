"""Read IPA metadata without loading the executable during library browsing."""
import plistlib
import re
import zipfile

from .macho import UnsupportedBinary


def _metadata(archive):
    candidates = [name for name in archive.namelist()
                  if re.fullmatch(r"Payload/[^/]+\.app/Info\.plist", name)]
    if len(candidates) != 1:
        raise UnsupportedBinary("需要且只能有一个主 App 的 Info.plist")
    info = plistlib.loads(archive.read(candidates[0]))
    if not isinstance(info, dict):
        raise UnsupportedBinary("Info.plist 不是字典")
    binary = info.get("CFBundleExecutable", "")
    if not isinstance(binary, str) or not binary or "/" in binary or "\\" in binary:
        raise UnsupportedBinary("CFBundleExecutable 无效")
    name = candidates[0].rsplit("/", 1)[0] + "/" + binary
    try:
        archive.getinfo(name)
    except KeyError as exc:
        raise UnsupportedBinary("IPA 中缺少 CFBundleExecutable 指向的程序") from exc
    return info, name


def read_ipa_info(path):
    with zipfile.ZipFile(path) as archive:
        info, _ = _metadata(archive)
        return info


def unity_app_info(path):
    """Recognise Unity players with embedded, renamed, or app-local engine data."""
    with zipfile.ZipFile(path) as archive:
        info, main = _metadata(archive)
        root = main.rsplit("/", 1)[0] + "/"
        names = archive.NameToInfo
        if root + "Frameworks/UnityFramework.framework/UnityFramework" in names:
            return info
        data = re.compile(re.escape(root) + r"(?:Frameworks/[^/]+\.framework/)?Data/globalgamemanagers")
        return info if any(data.fullmatch(name) for name in names) else None


def read_ipa(path):
    with zipfile.ZipFile(path) as archive:
        info, name = _metadata(archive)
        return info, archive.read(name)
