# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later

import contextlib
import ctypes
from ctypes import wintypes
from hashlib import sha256
from pathlib import Path
import sqlite3
import stat
import time
from urllib.parse import unquote, urlsplit
from uuid import UUID

from scenarios import MOUNT, OUT


def check_path(path, cloud=False):
    """Reject link traversal, including junctions. Only CFAPI tags may be in the mount."""
    info = path.lstat()
    if stat.S_ISLNK(info.st_mode):
        raise RuntimeError(f"Unexpected link: {path}")
    if getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT:
        tag = info.st_reparse_tag
        if not cloud or tag & 0xFFFF0FFF != 0x9000001A:
            raise RuntimeError(f"Unexpected reparse point: {path} (0x{tag:x})")
    if stat.S_ISREG(info.st_mode) and info.st_nlink > 1:
        raise RuntimeError(f"Unexpected hard link: {path}")
    return info


class BasicInfo(ctypes.Structure):
    # CF_PLACEHOLDER_BASIC_INFO with space for the maximum opaque identity.
    _fields_ = [("pin", wintypes.DWORD), ("sync", wintypes.DWORD),
                ("file_id", ctypes.c_int64), ("root_id", ctypes.c_int64),
                ("length", wintypes.DWORD), ("identity", ctypes.c_ubyte * 4096)]


def placeholder(path):
    # FindFirstFile can hide the cloud reparse tag from a non-provider process.
    # Ask CFAPI directly and compare the opaque identity with SQLite instead.
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                   wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel.CreateFileW.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    info = BasicInfo()
    query = ctypes.WinDLL("cldapi").CfGetPlaceholderInfo
    query.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.POINTER(BasicInfo), wintypes.DWORD,
                      ctypes.POINTER(wintypes.DWORD)]
    query.restype = ctypes.c_long
    # READ_ATTRIBUTES, share read/write/delete, OPEN_EXISTING, BACKUP_SEMANTICS | OPEN_REPARSE_POINT
    handle = kernel.CreateFileW(str(path), 0x80, 7, None, 3, 0x02200000, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        hr = query(handle, 0, ctypes.byref(info), ctypes.sizeof(info), None)
        if hr != 0 or info.length != 42 or info.identity[0] != 1:
            raise AssertionError(f"CfGetPlaceholderInfo {path}: hr=0x{hr & 0xffffffff:x} identity={info.length}")
        return info.root_id, UUID(bytes=bytes(info.identity[2:18])), UUID(bytes=bytes(info.identity[18:34]))
    finally:
        kernel.CloseHandle(handle)


def check_mapping(root):
    mount = root / MOUNT
    mount_identity = placeholder(mount)
    # Enumerate the directory to trigger FETCH_PLACEHOLDERS before opening the seed.
    if "remote.dat" not in {entry.name for entry in mount.iterdir()}:
        raise AssertionError("CFAPI did not project the backend seed")
    seed_identity = placeholder(mount / "remote.dat")
    with contextlib.closing(sqlite3.connect((root / "metadata.sqlite").as_uri() + "?mode=ro", uri=True)) as db:
        mount_id, = db.execute("SELECT id FROM mounts").fetchone()
        seed_id, = db.execute("SELECT id FROM items WHERE windows_name='remote.dat'").fetchone()
    mount_uuid = UUID(mount_id)
    if (mount_identity[1:] != (mount_uuid, mount_uuid)
            or seed_identity != (mount_identity[0], mount_uuid, UUID(seed_id))):
        raise AssertionError(f"CFAPI/SQLite identity mismatch: {mount_identity}, {seed_identity}")


def digest(data):
    return None if data is None else (len(data), sha256(data).hexdigest())


def snapshot(directory: Path, cloud=False):
    check_path(directory, cloud)
    result = {}

    def visit(path):
        info = check_path(path, cloud)
        key = path.relative_to(directory).as_posix()
        if stat.S_ISDIR(info.st_mode):
            result[key] = None
            for child in path.iterdir():
                visit(child)
        elif stat.S_ISREG(info.st_mode):
            with path.open("rb") as file:
                result[key] = (info.st_size, sha256(file.read()).hexdigest())
        else:
            raise RuntimeError(f"Unexpected fixture type: {path}")

    for child in directory.iterdir():
        visit(child)
    return result


def compare(label, actual, expected):
    if actual != expected:
        missing = sorted(expected.keys() - actual.keys())
        extra = sorted(actual.keys() - expected.keys())
        wrong = {key: (actual[key], expected[key]) for key in actual.keys() & expected.keys()
                 if actual[key] != expected[key]}
        raise AssertionError(f"{label}: missing={missing} extra={extra} actual/expected={wrong}")


def metadata(db, backend, expected):
    mounts = db.execute("SELECT id,local_relpath,remote_url_canonical,protocol,state FROM mounts").fetchall()
    if len(mounts) != 1:
        raise AssertionError(f"Unexpected mounts: {mounts}")
    mount_id, name, url, protocol, state = mounts[0]
    parsed = urlsplit(url)
    prefix = unquote(parsed.path)
    if (name, protocol, state, parsed.scheme, parsed.netloc, prefix) != (
            "Fixture", "file", "Online", "file", "", unquote(urlsplit(backend.as_uri()).path)):
        raise AssertionError(f"Unexpected mount: {mounts}")
    rows = db.execute("SELECT mount_id, remote_path, windows_name, kind, size, sync_state FROM items")
    actual = {}
    for owner, path, leaf, kind, size, status in rows:
        if owner != mount_id or not path.startswith(prefix + "/"):
            raise AssertionError(f"Unexpected item: {path}")
        key = path[len(prefix) + 1:]
        if status == "DeletedRemote" and key not in expected:
            continue
        if leaf != key.split("/")[-1] or status not in ("InSync", "OnlineOnly"):
            raise AssertionError(f"Unexpected metadata: {key} {leaf} {status}")
        actual[key] = (kind, None if kind == "directory" else size)
    compare("SQLite items", actual, {k: ("directory", None) if v is None else ("file", v[0])
                                    for k, v in expected.items()})
    bad = db.execute("SELECT type,state FROM operations WHERE state != 'Committed' OR mount_id IS NOT ?", (mount_id,)).fetchall()
    if bad or db.execute("SELECT count(*) FROM conflicts").fetchone()[0]:
        raise AssertionError(f"Conflicts or uncommitted operations: {bad}")
    return db.execute("SELECT count(*) FROM operations").fetchone()[0]


def verify(root, tree, provider, previous=None):
    mounted = {k[len(MOUNT)+1:]: digest(v) for k, v in tree.items() if k.startswith(MOUNT + "/")}
    outside = {k[len(OUT)+1:]: digest(v) for k, v in tree.items() if k.startswith(OUT + "/")}
    projected = {"Fixture": None} | {"Fixture/" + k: v for k, v in mounted.items()}
    deadline = time.monotonic() + (45 if provider else 20)
    stable = None
    count = None
    error = "State did not stabilize"
    while time.monotonic() < deadline:
        if provider and provider.poll() is not None:
            raise RuntimeError(f"Provider stopped: {provider.returncode}")
        try:
            compare("projection", snapshot(root / "sync", cloud=bool(provider)), projected)
            compare("outside", snapshot(root / OUT), outside)
            if provider:
                compare("KIO endpoint", snapshot(root / "backend"), mounted)
                uri = (root / "metadata.sqlite").as_uri() + "?mode=ro"
                with contextlib.closing(sqlite3.connect(uri, uri=True, timeout=1)) as db:
                    current = metadata(db, root / "backend", mounted)
                if previous is not None and current <= previous:
                    raise AssertionError("No new committed journal entry")
                if current != count:
                    stable = None
                    count = current
            now = time.monotonic()
            if stable is None:
                stable = now
            # Cover watcher debounce + delayed mkdir/remove and rename suppression.
            if now - stable >= (3 if provider else 0.4):
                return count
        except (AssertionError, OSError, sqlite3.OperationalError) as exc:
            stable = None
            error = str(exc)
        time.sleep(0.2)
    raise TimeoutError(error)
