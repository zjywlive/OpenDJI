"""离线检查 OpenDJI schema 1 灾备包，可选恢复到新目录。"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import stat
import sys
import unicodedata
import zipfile

INVENTORY = "inventory.json"
SUMS = "SHA256SUMS.txt"
MAX_METADATA = 16 * 1024 * 1024
DOS_DIRECTORY_OR_REPARSE = 0x10 | 0x400


def digest(stream):
    result = hashlib.sha256()
    size = 0
    for block in iter(lambda: stream.read(1024 * 1024), b""):
        size += len(block)
        result.update(block)
    return size, result.hexdigest()


def members(archive):
    files = {}
    names = set()
    root = None
    for info in archive.infolist():
        name = info.orig_filename
        parts = name.split("/")
        if (name != info.filename or len(parts) < 2 or ":" in name or "\\" in name
                or any(p in ("", ".", "..") or p.endswith((" ", ".")) for p in parts)
                or any(ord(c) < 32 for c in name)):
            raise ValueError(f"不安全的路径 {name!r}")
        if (stat.S_IFMT(info.external_attr >> 16) not in (0, stat.S_IFREG)
                or info.external_attr & DOS_DIRECTORY_OR_REPARSE or info.flag_bits & 1
                or info.compress_type != zipfile.ZIP_STORED
                or info.compress_size != info.file_size):
            raise ValueError(f"仅支持未加密、未压缩的普通文件 {name!r}")
        if root is None:
            root = parts[0]
        key = unicodedata.normalize("NFC", name).casefold()
        if parts[0] != root or key in names:
            raise ValueError(f"根目录不一致或路径重复 {name!r}")
        names.add(key)
        files[name.split("/", 1)[1]] = info
    for name in names:
        parent = name.rpartition("/")[0]
        while parent:
            if parent in names:
                raise ValueError(f"文件和目录冲突 {name!r}")
            parent = parent.rpartition("/")[0]
    return files


def check(archive):
    files = members(archive)
    if any(n not in files or files[n].file_size > MAX_METADATA for n in (INVENTORY, SUMS)):
        raise ValueError("清单缺失或过大")
    raw = archive.read(files[INVENTORY])
    manifest = json.loads(raw.decode("utf-8"))
    if (not isinstance(manifest, dict)
            or any(type(manifest.get(k)) is not int for k in ("schema", "file_count", "total_bytes"))
            or manifest["schema"] != 1):
        raise ValueError("清单版本错误")
    entries = manifest.get("files")
    if not isinstance(entries, list) or manifest.get("file_count") != len(entries):
        raise ValueError("清单文件数错误")
    expected = {}
    total = 0
    for item in entries:
        if not isinstance(item, dict):
            raise ValueError("清单记录无效")
        path, size, sha = (item.get(k) for k in ("path", "bytes", "sha256"))
        if (not isinstance(path, str) or path in expected or path in (INVENTORY, SUMS)
                or path not in files or type(size) is not int or size != files[path].file_size
                or not isinstance(sha, str) or not re.fullmatch("[0-9a-f]{64}", sha)):
            raise ValueError(f"清单记录无效或大小不符 {path!r}")
        expected[path] = sha
        total += size
    if manifest.get("total_bytes") != total or len(files) != len(entries) + 2:
        raise ValueError("清单总大小或文件集合不符")
    expected[INVENTORY] = hashlib.sha256(raw).hexdigest()
    sums = archive.read(files[SUMS])
    lines = sums.decode("utf-8").replace("\r\n", "\n")
    if lines != "".join(f"{sha}  {path}\n" for path, sha in expected.items()):
        raise ValueError("SHA256SUMS.txt 与清单不符")
    expected[SUMS] = hashlib.sha256(sums).hexdigest()
    for path, info in files.items():
        with archive.open(info) as source:
            if digest(source) != (info.file_size, expected[path]):
                raise ValueError(f"文件大小或 SHA-256 不符 {path!r}")
    return files, expected, total


def restore(archive, files, expected, target):
    if ".." in target.parts or any(p.is_symlink() for p in target.parents):
        raise ValueError("恢复路径不能包含 .. 或符号链接")
    target.mkdir(mode=0o700)
    try:
        for path, info in files.items():
            output = target / path
            output.parent.mkdir(parents=True, exist_ok=True)
            with archive.open(info) as source, output.open("xb") as dest:
                shutil.copyfileobj(source, dest)
            with output.open("rb") as saved:
                if digest(saved) != (info.file_size, expected[path]):
                    raise ValueError(f"恢复后复核失败 {path!r}")
    except BaseException:
        shutil.rmtree(target)
        raise


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(required=True)
    for name in ("verify", "restore"):
        command = commands.add_parser(name)
        command.add_argument("archive", type=Path)
        if name == "restore":
            command.add_argument("target", type=Path)
        command.add_argument("--bytes", type=int, required=True)
        command.add_argument("--sha256", required=True)
    args = parser.parse_args(argv)
    try:
        if not stat.S_ISREG(args.archive.lstat().st_mode):
            raise ValueError("备份必须是普通文件")
        with args.archive.open("rb") as stream:
            if digest(stream) != (args.bytes, args.sha256.lower()):
                raise ValueError("ZIP 大小或 SHA-256 不符")
            with zipfile.ZipFile(stream) as archive:
                files, expected, total = check(archive)
                if hasattr(args, "target"):
                    restore(archive, files, expected, args.target)
        print(f"PASS 清单文件 {len(files) - 2} 个，合计 {total} 字节")
        return 0
    except (OSError, ValueError, RuntimeError, zipfile.BadZipFile, EOFError) as error:
        print(f"FAIL {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
