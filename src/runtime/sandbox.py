"""Persistent per-app data containers; this is not Windows process isolation."""
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import stat
import tempfile
import uuid
from urllib.parse import quote

from .package import read_ipa_info


def reject_link(path):
    try:
        info = path.lstat()
    except FileNotFoundError:
        return
    if stat.S_ISLNK(info.st_mode) or getattr(info, "st_file_attributes", 0) & getattr(stat, "FILE_ATTRIBUTE_REPARSE_POINT", 0x400):
        raise PermissionError("App data path cannot contain a symlink or reparse point: " + str(path))


def atomic_create(path, data):
    """Install a complete new file without replacing another process's file."""
    temporary = None
    try:
        with tempfile.NamedTemporaryFile("wb", dir=path.parent, prefix=".container-", suffix=".tmp", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        try:
            os.link(temporary, path)
            return True
        except FileExistsError:
            return False
    finally:
        if temporary and temporary.exists():
            temporary.unlink()


class AppSandbox:
    @classmethod
    def for_ipa(cls, app_root, ipa):
        return cls.install(app_root, read_ipa_info(ipa).get("CFBundleIdentifier"))

    @classmethod
    def install(cls, app_root, bundle_id):
        if not isinstance(bundle_id, str) or not bundle_id or "\0" in bundle_id:
            raise ValueError("An installed app needs a non-empty CFBundleIdentifier")
        instance = cls()
        instance.bundle_id = bundle_id
        instance.app_root = Path(app_root).resolve()
        name = re.sub(r"[^A-Za-z0-9_.-]", "_", bundle_id).strip(". ")[:80] or "app"
        # Hash every original identity, including case, to avoid Windows' name
        # normalization causing distinct app identifiers to share data.
        identity = name + "-" + hashlib.sha256(bundle_id.encode()).hexdigest()[:16]
        parent = instance.app_root / "sandboxes"
        reject_link(parent)
        parent.mkdir(parents=True, exist_ok=True)
        instance.root = parent / identity
        reject_link(instance.root)
        instance.root.mkdir(exist_ok=True)
        manifest = instance.root / ".container.json"
        reject_link(manifest)
        proposed = {"version": 1, "bundle_id": bundle_id, "uuid": str(uuid.uuid4()).upper()}
        atomic_create(manifest, json.dumps(proposed, ensure_ascii=False, indent=2).encode("utf-8"))
        metadata = json.loads(manifest.read_text(encoding="utf-8"))
        if not isinstance(metadata, dict) or metadata.get("version") != 1 or metadata.get("bundle_id") != bundle_id:
            raise ValueError("App container manifest identity mismatch: " + str(manifest))
        instance.container_uuid = str(uuid.UUID(metadata["uuid"])).upper()
        instance.guest_home = "/var/mobile/Containers/Data/Application/" + instance.container_uuid
        instance.documents = instance.ensure_directory("Documents")
        instance.library = instance.ensure_directory("Library")
        instance.preferences = instance.ensure_directory("Library/Preferences")
        instance.caches = instance.ensure_directory("Library/Caches")
        instance.tmp = instance.ensure_directory("tmp")
        instance.application_support = instance.resolve_guest("Library/Application Support")
        instance.migrated_legacy = instance.migrate_legacy(instance.app_root / "saves")
        return instance

    def guest_path(self, relative=""):
        relative = str(relative)
        # Share validation with host resolution before returning the guest path.
        host = self.resolve_guest(relative)
        suffix = host.relative_to(self.root).as_posix()
        return self.guest_home if suffix == "." else self.guest_home + "/" + suffix

    def resolve_guest(self, path):
        raw = str(path)
        if "\0" in raw or "\\" in raw or ":" in raw:
            raise PermissionError("Invalid app data path")
        if raw.startswith("/"):
            if raw != self.guest_home and not raw.startswith(self.guest_home + "/"):
                raise PermissionError("Path belongs outside this app data container")
            raw = raw[len(self.guest_home):].lstrip("/")
        reject_link(self.root.parent)
        reject_link(self.root)
        parts = []
        for part in PurePosixPath(raw).parts:
            if part in ("", "."):
                continue
            if part == "..":
                if not parts:
                    raise PermissionError("App data path escapes its container")
                parts.pop()
                continue
            if (any(ord(char) < 32 or char in '<>"|?*' for char in part)
                    or part.endswith((".", " "))
                    or re.fullmatch(r"(?i)(con|prn|aux|nul|com[1-9¹²³]|lpt[1-9¹²³])(?:\..*)?", part)):
                raise PermissionError("Invalid Windows-backed app data filename")
            if not parts and part.casefold() == ".container.json":
                raise PermissionError("App container identity metadata is not guest data")
            parts.append(part)
            # Inspect before a later '..' can remove the component, so a
            # symlink/../path cannot be silently interpreted as a safe path.
            reject_link(self.root.joinpath(*parts))
        candidate = self.root
        for part in parts:
            candidate /= part
            reject_link(candidate)
        if not candidate.resolve().is_relative_to(self.root.resolve()):
            raise PermissionError("App data path escapes its container")
        return candidate

    def ensure_directory(self, relative):
        path = self.resolve_guest(relative)
        path.mkdir(parents=True, exist_ok=True)
        self.resolve_guest(relative)
        return path

    def preference_path(self):
        bundle = re.sub(r"[^A-Za-z0-9_.-]", "_", self.bundle_id)
        return self.resolve_guest("Library/Preferences/" + bundle + ".json")

    def migrate_legacy(self, saves):
        target = self.preference_path()
        if target.exists():
            return False
        saves = Path(saves)
        reject_link(saves)
        source = saves / target.name
        reject_link(source)
        if not source.exists():
            return False
        data = source.read_bytes()
        value = json.loads(data.decode("utf-8"))
        from .defaults import DefaultsBridge
        if not isinstance(value, dict):
            raise ValueError("Legacy preferences must be a dictionary")
        DefaultsBridge.validate(value)
        return atomic_create(target, data)

    def report(self):
        return {"bundle_id": self.bundle_id, "root": str(self.root), "uuid": self.container_uuid,
                "guest_home": self.guest_home, "documents": str(self.documents), "preferences": str(self.preferences),
                "caches": str(self.caches), "tmp": str(self.tmp), "legacy_copied": self.migrated_legacy,
                "scope": "app data paths and guest file API confinement; not Windows process security isolation"}


class SandboxBridge:
    DIRECTORIES = {5: "Library", 9: "Documents", 13: "Library/Caches", 14: "Library/Application Support"}
    CLASS_METHODS = frozenset(("defaultManager",))
    INSTANCE_METHODS = frozenset(("URLsForDirectory:inDomains:", "URLForDirectory:inDomain:appropriateForURL:create:error:"))

    def __init__(self, runtime):
        self.runtime = runtime

    def container(self):
        if not self.runtime.sandbox:
            raise RuntimeError("This guest path API requires an installed app data container")
        return self.runtime.sandbox

    def directory(self, kind, domain):
        if domain != 1 or kind not in self.DIRECTORIES:
            raise RuntimeError("Only user Documents, Library, Caches and Application Support directories are implemented")
        return self.DIRECTORIES[kind]

    def url(self, path):
        runtime = self.runtime
        result = runtime.new_object(runtime.native_class("NSURL"))
        runtime.objects[result]["url"] = "file://" + quote(path, safe="/")
        return result

    def handle_import(self, name, args):
        runtime = self.runtime
        if name == "_NSHomeDirectory":
            result = runtime.string_object(self.container().guest_home)
        elif name == "_NSTemporaryDirectory":
            result = runtime.string_object(self.container().guest_path("tmp") + "/")
        elif name == "_NSSearchPathForDirectoriesInDomains":
            relative = self.directory(args[0], args[1])
            result = runtime.foundation.wrap([self.container().guest_path(relative)])
        else:
            return False
        runtime.return_integer(result)
        return True

    def handle_objc(self, receiver, name, selector, args, is_class):
        if name != "NSFileManager":
            return False
        runtime = self.runtime
        if is_class and selector == "defaultManager":
            if name not in runtime.singleton_objects:
                runtime.singleton_objects[name] = runtime.new_object(receiver)
            result = runtime.singleton_objects[name]
        elif not is_class and selector in ("URLsForDirectory:inDomains:", "URLForDirectory:inDomain:appropriateForURL:create:error:"):
            relative = self.directory(args[2], args[3])
            sandbox = self.container()
            if selector.startswith("URLFor"):
                if args[4]:
                    raise RuntimeError("Appropriate-for-URL replacement directory lookup is not implemented")
                if args[5]:
                    sandbox.ensure_directory(relative)
                if args[6]:
                    runtime.write64(args[6], 0)
                result = self.url(sandbox.guest_path(relative))
            else:
                result = runtime.new_object(runtime.native_class("NSArray"))
                runtime.objects[result]["items"] = [self.url(sandbox.guest_path(relative))]
        else:
            return False
        runtime.return_integer(result)
        return True
