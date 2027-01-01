#!/usr/bin/env bash
set -euo pipefail

python3 - "$@" <<'PY'
import argparse
import pathlib
import struct
import sys

MAGIC = 0x214B5054
HEADER_SIZE = 8
ENTRY_SIZE = 264
NAME_SIZE = 256
UINT32_MAX = (1 << 32) - 1


def read_archive(path):
    raw = pathlib.Path(path).read_bytes()
    if len(raw) < HEADER_SIZE:
        raise ValueError("archive is shorter than its header")
    magic, count = struct.unpack_from("<II", raw)
    if magic != MAGIC:
        raise ValueError(f"bad TPK magic: 0x{magic:08X}")
    table_end = HEADER_SIZE + count * ENTRY_SIZE
    if table_end > len(raw):
        raise ValueError("entry table is truncated")

    entries = []
    for i in range(count):
        pos = HEADER_SIZE + i * ENTRY_SIZE
        field = raw[pos:pos + NAME_SIZE]
        name = field.split(b"\0", 1)[0].decode("utf-8")
        if not name or pathlib.PurePath(name).name != name or "/" in name or "\\" in name:
            raise ValueError(f"entry {i} has an unsafe filename")
        offset, size = struct.unpack_from("<II", raw, pos + NAME_SIZE)
        if offset < table_end or offset + size > len(raw):
            raise ValueError(f"entry {name!r} has an invalid data range")
        entries.append((name, offset, size))
    return raw, entries


def pack_archive(output, paths):
    items = []
    seen = set()
    for value in paths:
        path = pathlib.Path(value)
        name = path.name
        encoded = name.encode("utf-8")
        if not name or len(encoded) >= NAME_SIZE:
            raise ValueError(f"filename is empty or too long: {name!r}")
        if name in seen:
            raise ValueError(f"duplicate archive filename: {name}")
        seen.add(name)
        data = path.read_bytes()
        items.append((name, data))

    data_offset = HEADER_SIZE + len(items) * ENTRY_SIZE
    total_size = data_offset + sum(len(data) for _, data in items)
    if len(items) > UINT32_MAX:
        raise ValueError("too many TPK entries")
    if total_size > UINT32_MAX:
        raise ValueError("TPK format cannot address archives larger than 4 GiB")

    out = bytearray(struct.pack("<II", MAGIC, len(items)))
    cursor = data_offset
    for name, data in items:
        encoded = name.encode("utf-8")
        out.extend(encoded + bytes(NAME_SIZE - len(encoded)))
        out.extend(struct.pack("<II", cursor, len(data)))
        cursor += len(data)
    for _, data in items:
        out.extend(data)

    destination = pathlib.Path(output)
    destination.parent.mkdir(parents=True, exist_ok=True)
    destination.write_bytes(out)
    print(f"Packed {len(items)} file(s) -> {destination} ({len(out):,} bytes)")


def files_from_list(list_path, module_dir):
    root = pathlib.Path(module_dir)
    paths = []
    for line_no, line in enumerate(pathlib.Path(list_path).read_text(encoding="utf-8").splitlines(), 1):
        item = line.split("#", 1)[0].strip()
        if not item:
            continue
        relative = pathlib.PurePosixPath(item.replace("\\", "/"))
        if relative.is_absolute() or any(part in ("", ".", "..") for part in relative.parts):
            raise ValueError(f"{list_path}:{line_no}: invalid module path {item!r}")
        filename = relative.name
        if not filename.endswith(".sqrm"):
            filename += ".sqrm"
        path = root.joinpath(*relative.parts[:-1], filename)
        if not path.is_file():
            raise ValueError(f"{list_path}:{line_no}: module not found: {path}")
        paths.append(path)
    if not paths:
        raise ValueError(f"module list is empty: {list_path}")
    return paths


def main():
    parser = argparse.ArgumentParser(description="Pack, inspect, and extract ModuOS TPK archives")
    commands = parser.add_subparsers(dest="command", required=True)

    pack = commands.add_parser("pack", help="pack files into an archive")
    pack.add_argument("archive")
    pack.add_argument("files", nargs="+")

    listed = commands.add_parser("list", help="list archive entries")
    listed.add_argument("archive")

    extract = commands.add_parser("extract", help="extract entries")
    extract.add_argument("archive")
    extract.add_argument("destination")
    extract.add_argument("names", nargs="*")

    from_list = commands.add_parser("pack-list", help="pack modules named by a text list")
    from_list.add_argument("list_file")
    from_list.add_argument("module_dir")
    from_list.add_argument("archive")

    args = parser.parse_args()
    if args.command == "pack":
        pack_archive(args.archive, args.files)
    elif args.command == "pack-list":
        pack_archive(args.archive, files_from_list(args.list_file, args.module_dir))
    elif args.command == "list":
        raw, entries = read_archive(args.archive)
        for name, offset, size in entries:
            print(f"{name:32} {size:>10,} bytes  offset 0x{offset:08X}")
        print(f"{len(entries)} file(s), {len(raw):,} bytes")
    else:
        raw, entries = read_archive(args.archive)
        wanted = set(args.names)
        known = {name for name, _, _ in entries}
        missing = wanted - known
        if missing:
            raise ValueError("entry not found: " + ", ".join(sorted(missing)))
        destination = pathlib.Path(args.destination)
        destination.mkdir(parents=True, exist_ok=True)
        count = 0
        for name, offset, size in entries:
            if wanted and name not in wanted:
                continue
            (destination / name).write_bytes(raw[offset:offset + size])
            count += 1
        print(f"Extracted {count} file(s) -> {destination}")


try:
    main()
except (OSError, UnicodeError, ValueError) as exc:
    print(f"tpkcli: {exc}", file=sys.stderr)
    sys.exit(1)
PY
