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


def placeholder(path):
    # Require actual Cloud Files state on the seed before the oracle hydrates it.
    find = ctypes.WinDLL("kernel32", use_last_error=True)
    find.FindFirstFileW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.WIN32_FIND_DATAW)]
    find.FindFirstFileW.restype = wintypes.HANDLE
    find.FindClose.argtypes = [wintypes.HANDLE]
    data = wintypes.WIN32_FIND_DATAW()
    handle = find.FindFirstFileW(str(path), ctypes.byref(data))
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    find.FindClose(handle)
    state = ctypes.WinDLL("cldapi").CfGetPlaceholderStateFromFindData
    state.argtypes = [ctypes.POINTER(wintypes.WIN32_FIND_DATAW)]
    state.restype = wintypes.DWORD
    flags = state(ctypes.byref(data))
    if flags == 0xFFFFFFFF or not flags & 1:  # CF_PLACEHOLDER_STATE_PLACEHOLDER
        raise AssertionError(f"Not a CFAPI placeholder: {path} (state={flags:x})")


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
