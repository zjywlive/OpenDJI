"""离线创建、检查、比较和恢复 OpenDJI schema 1 数据包。"""

import argparse
from collections import defaultdict
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile
import unicodedata
import zipfile

INVENTORY = "inventory.json"
SUMS = "SHA256SUMS.txt"
MAX_METADATA = 16 * 1024 * 1024
DOS_DIRECTORY_OR_REPARSE = 0x10 | 0x400
REPORT_TYPES = {".md", ".txt", ".json", ".csv", ".html", ".png", ".pdf"}
SENSITIVE_NAME = re.compile(
    r"credential|password|passwd|secret|token|cookie|private|privacy|personal|"
    r"api[-_ ]?key|id_(rsa|ed25519|ecdsa|dsa)|keychain|auth[._-]|"
    r"凭据|密码|密钥|令牌|隐私|个人信息|contacts|passport|address[-_ ]?book", re.I)
SENSITIVE_DATA = re.compile(
    rb"-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----|(?:password|passwd|api[-_]?key|"
    rb"access[-_]?token|secret|authorization|cookie|token)[\"']?\s*[:=]", re.I)


def digest(stream, output=None):
    result = hashlib.sha256()
    size = 0
    tail = b""
    for block in iter(lambda: stream.read(1024 * 1024), b""):
        if output is not None:
            if SENSITIVE_DATA.search(tail + block):
                raise ValueError("文件包含疑似凭据信息")
            tail = block[-128:]
            output.write(block)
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


def validate_name(name):
    if name.startswith(".") or SENSITIVE_NAME.search(name):
        raise ValueError(f"拒绝隐藏项或敏感名称 {name!r}")


def write_reports(archive, directory, prefix=""):
    for name in sorted(os.listdir(directory)):
        validate_name(name)
        path = prefix + name
        info = os.stat(name, dir_fd=directory, follow_symlinks=False)
        if stat.S_ISDIR(info.st_mode):
            child = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=directory)
            try:
                yield from write_reports(archive, child, path + "/")
            finally:
                os.close(child)
            continue
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1
                or Path(name).suffix.lower() not in REPORT_TYPES
                or path.casefold() in (INVENTORY.casefold(), SUMS.casefold())):
            raise ValueError(f"不支持的报告文件 {path!r}")
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
        with os.fdopen(fd, "rb") as source:
            if not os.path.samestat(info, os.fstat(fd)):
                raise ValueError(f"文件发生变化 {path!r}")
            member = zipfile.ZipInfo("backup/" + path)
            member.file_size = info.st_size
            with archive.open(member, "w") as output:
                size, sha = digest(source, output)
            if size != info.st_size or os.fstat(fd).st_mtime_ns != info.st_mtime_ns:
                raise ValueError(f"文件发生变化 {path!r}")
        yield dict(path=path, bytes=size, sha256=sha)


def open_source(path):
    # 逐层打开并固定目录，避免检查后路径被替换成链接。
    directory = os.open(path.anchor, os.O_RDONLY | os.O_DIRECTORY)
    try:
        for part in path.parts[1:]:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=directory)
            os.close(directory)
            directory = child
        return directory
    except BaseException:
        os.close(directory)
        raise


def pack(source, target):
    if ".." in source.parts or ".." in target.parts or any(p.is_symlink() for p in target.parents):
        raise ValueError("路径不能包含 .. 或符号链接")
    source = source.absolute()
    if not source.name:
        raise ValueError("拒绝文件系统根目录")
    for part in source.parents:
        if part != Path("/private"):
            validate_name(part.name)
    validate_name(source.name)
    if any(source.samefile(p) for p in target.absolute().parents):
        raise ValueError("输出必须位于源目录外")
    if target.exists() or target.is_symlink():
        raise ValueError("输出已存在")
    with tempfile.NamedTemporaryFile(dir=target.parent) as temp:
        with zipfile.ZipFile(temp, "w", compression=zipfile.ZIP_STORED) as archive:
            directory = open_source(source)
            try:
                entries = list(write_reports(archive, directory))
            finally:
                os.close(directory)
            if not entries:
                raise ValueError("源目录没有报告文件")
            manifest = dict(schema=1, file_count=len(entries), files=entries,
                            total_bytes=sum(item["bytes"] for item in entries))
            raw = json.dumps(manifest, ensure_ascii=False).encode()
            sums = "".join(f"{item['sha256']}  {item['path']}\n" for item in entries)
            sums += f"{hashlib.sha256(raw).hexdigest()}  {INVENTORY}\n"
            archive.writestr("backup/" + INVENTORY, raw)
            archive.writestr("backup/" + SUMS, sums)
        temp.flush()
        with zipfile.ZipFile(temp) as archive:
            check(archive)
        temp.seek(0)
        size, sha = digest(temp)
        os.link(temp.name, target)
    print(f"PASS bytes={size} sha256={sha} files={len(entries)}")


@contextmanager
def verified_archive(path, size, checksum):
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"{path} 必须是普通文件")
    with path.open("rb") as stream:
        if digest(stream) != (size, checksum.lower()):
            raise ValueError(f"{path} ZIP 大小或 SHA-256 不符")
        with zipfile.ZipFile(stream) as archive:
            yield archive, *check(archive)


def verify(path, size, checksum, target=None):
    with verified_archive(path, size, checksum) as (archive, files, expected, total):
        if target is not None:
            restore(archive, files, expected, target)
    del expected[INVENTORY], expected[SUMS]
    return expected, total


def scope_sources(scope):
    if (not isinstance(scope, dict) or type(scope.get("schema")) is not int
            or scope["schema"] != 1 or scope.get("status") != "scope_only"):
        raise ValueError("范围登记表版本或状态错误")
    sources = {}
    for key, host, prefix in (("repositories", "github.com", ""),
                              ("alternate_sources", "codeberg.org", "codeberg/")):
        rows = scope.get(key)
        if not isinstance(rows, list):
            raise ValueError("范围登记表缺少来源列表")
        for row in rows:
            repo = row.get("repo") if isinstance(row, dict) else None
            if not isinstance(repo, str) or not re.fullmatch(r"[A-Za-z0-9_-]+/[A-Za-z0-9_-][A-Za-z0-9_.-]*", repo):
                raise ValueError("范围登记表来源名称无效")
            slug = repo.replace("/", "_")
            path = f"{prefix}bundles/{slug}.bundle"
            if (row.get("url") != f"https://{host}/{repo}.git"
                    or row.get("id") != ("codeberg_" if prefix else "") + slug
                    or path.casefold() in sources):
                raise ValueError("范围登记表来源冲突或重复")
            sources[path.casefold()] = (row, path, host)
    if not sources:
        raise ValueError("范围登记表为空")
    return sources.values()


def coverage(args):
    info = args.scope.lstat()
    if not stat.S_ISREG(info.st_mode):
        raise ValueError("范围登记表必须是普通文件")
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0) | getattr(os, "O_NONBLOCK", 0)
    with os.fdopen(os.open(args.scope, flags), "rb") as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise ValueError("范围登记表打开时已变化")
        raw = stream.read(MAX_METADATA + 1)
    if len(raw) > MAX_METADATA:
        raise ValueError("范围登记表过大")
    sources = scope_sources(json.loads(raw))
    counts = dict(present=0, absent=0, unknown=0)
    results = []
    with verified_archive(args.archive, args.bytes, args.sha256) as (archive, files, expected, _):
        def summary(name):
            if name not in files:
                return {}
            if files[name].file_size > MAX_METADATA:
                raise ValueError("捕获摘要过大")
            data = json.loads(archive.read(files[name]))
            if not isinstance(data, dict):
                raise ValueError("捕获摘要格式无效")
            return data

        root = files[INVENTORY].filename.split("/", 1)[0]
        github = summary("git-capture-summary.json").get("repositories", [])
        if not isinstance(github, list) or not all(isinstance(row, dict) for row in github):
            raise ValueError("GitHub 捕获记录无效")
        codeberg = summary("codeberg/codeberg-summary.json")
        for source, path, host in sources:
            state = "absent"
            if path in expected:
                size = files[path].file_size
                if host == "github.com":
                    location = f"outputs/{root}/{path}"
                    matches = [row for row in github if row.get("url") == source["url"]
                               or row.get("repo") == source["repo"]
                               or row.get("id") == source["id"] or row.get("bundle") == location]
                    record = matches[0] if len(matches) == 1 else {}
                    valid = (all(record.get(k) == source[k] for k in ("id", "repo", "url"))
                             and record.get("bundle") == location
                             and type(record.get("bundle_bytes")) is int and record["bundle_bytes"] == size
                             and record.get("bundle_sha256") == expected[path])
                else:
                    bundle = codeberg.get("bundle")
                    valid = (codeberg.get("source") == source["url"] and isinstance(bundle, dict)
                             and bundle.get("path") == path.removeprefix("codeberg/").replace("/", "\\")
                             and type(bundle.get("size")) is int and bundle["size"] == size
                             and bundle.get("sha256") == expected[path])
                state = "present" if size and valid else "unknown"
            counts[state] += 1
            results.append(dict(host=host, repo=source["repo"], path=path, status=state,
                                sha256=expected.get(path) if state == "present" else None))
    return dict(schema=1, archive_sha256=args.sha256.lower(), scope_sha256=hashlib.sha256(raw).hexdigest(),
                counts=counts, sources=results)


def diff(args):
    old, _ = verify(args.old, args.old_bytes, args.old_sha256)
    new, _ = verify(args.new, args.new_bytes, args.new_sha256)
    counts = dict(added=0, removed=0, modified=0, unchanged=0)
    by_directory = defaultdict(lambda: dict.fromkeys(counts, 0))
    changes = []
    for path in sorted(old.keys() | new.keys()):
        before, after = old.get(path), new.get(path)
        if before == after:
            kind = "unchanged"
        elif before is None:
            kind = "added"
        elif after is None:
            kind = "removed"
        else:
            kind = "modified"
        counts[kind] += 1
        directory = path.split("/", 1)[0] if "/" in path else "."
        by_directory[directory][kind] += 1
        if kind != "unchanged":
            changes.append(dict(path=path, change=kind, old_sha256=before, new_sha256=after))
    groups = []
    for directory, subtotal in sorted(by_directory.items()):
        total = sum(subtotal.values())
        if subtotal["added"] == total:
            presence = "new_only"
        elif subtotal["removed"] == total:
            presence = "old_only"
        else:
            presence = "both"
        groups.append(dict(directory=directory, presence=presence, counts=subtotal))
    return dict(schema=1, status="PASS",
                old=dict(name=args.old.name, bytes=args.old_bytes, sha256=args.old_sha256.lower()),
                new=dict(name=args.new.name, bytes=args.new_bytes, sha256=args.new_sha256.lower()),
                counts=counts, changes=changes, groups=groups)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    command = commands.add_parser("pack")
    command.add_argument("source", type=Path)
    command.add_argument("archive", type=Path)
    command = commands.add_parser("diff", help="校验两份备份并输出文件差异 JSON")
    for side in ("old", "new"):
        command.add_argument(side, type=Path)
        command.add_argument(f"--{side}-bytes", type=int, required=True)
        command.add_argument(f"--{side}-sha256", required=True)
    for name in ("verify", "restore", "coverage"):
        command = commands.add_parser(name)
        command.add_argument("archive", type=Path)
        if name == "restore":
            command.add_argument("target", type=Path)
        if name == "coverage":
            command.add_argument("--scope", type=Path, required=True, help="项目范围登记表 JSON")
        command.add_argument("--bytes", type=int, required=True)
        command.add_argument("--sha256", required=True)
    args = parser.parse_args(argv)
    try:
        if args.command == "pack":
            pack(args.source, args.archive)
        elif args.command == "diff":
            print(json.dumps(diff(args), ensure_ascii=False, indent=2))
        elif args.command == "coverage":
            print(json.dumps(coverage(args), ensure_ascii=False, indent=2))
        else:
            expected, total = verify(args.archive, args.bytes, args.sha256, getattr(args, "target", None))
            print(f"PASS 清单文件 {len(expected)} 个，合计 {total} 字节")
        return 0
    except (OSError, ValueError, RuntimeError, zipfile.BadZipFile, EOFError) as error:
        print(f"FAIL {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
