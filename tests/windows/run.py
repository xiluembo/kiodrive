# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Windows-only client runner; --adapters explicitly excludes KIODrive."""

import argparse
import contextlib
import ctypes
import os
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import time

from clients import execute
from oracle import check_path, placeholder, verify
from scenarios import CLIENTS, MOUNT, OUT, scenarios


def windows_temp():
    if sys.platform != "win32" or sys.version_info < (3, 11):
        raise RuntimeError("Windows and Python 3.11+ required; no clients executed")
    path = Path(os.environ["LOCALAPPDATA"]) / "Temp"
    if not path.is_absolute() or len(path.drive) != 2 or ".." in path.parts or not path.is_dir():
        raise RuntimeError("Expected local LocalAppData/Temp")
    if path.is_relative_to(Path.home() / "KIO"):
        raise RuntimeError("Refusing production root")
    for ancestor in [*reversed(path.parents), path]:
        check_path(ancestor)
    fs = ctypes.create_unicode_buffer(32)
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    if (kernel.GetDriveTypeW(path.anchor) != 3 or not kernel.GetVolumeInformationW(
            path.anchor, None, 0, None, None, None, fs, len(fs)) or fs.value != "NTFS"):
        raise RuntimeError("A local, fixed NTFS volume is required")
    return path


def seed(root, initial, adapters):
    # No write by the harness to the projection or KIO endpoint during E2E.
    for key, content in initial.items():
        if not adapters and key != OUT and not key.startswith(OUT + "/"):
            continue
        path = root / key
        if content is None:
            if not adapters and key == OUT:
                check_path(path)
            else:
                path.mkdir()
        else:
            with path.open("xb") as stream:
                stream.write(content)


@contextlib.contextmanager
def sandbox(parent, provider):
    home = Path(tempfile.mkdtemp(prefix="kiodrive-e2e-", dir=parent))
    identity = home.stat()
    print("Sandbox:", home, flush=True)
    process = None
    try:
        if provider is None:
            root = home / ("state-" + secrets.token_hex(3))
            root.mkdir()
            (root / "sync").mkdir()
            (root / "ready").touch(exist_ok=False)
        else:
            process = subprocess.Popen([provider], cwd=home, stdin=subprocess.PIPE)
            deadline = time.monotonic() + 40
            while True:
                if process.poll() is not None:
                    raise RuntimeError(f"Provider startup failed: {process.returncode}")
                ready = list(home.glob("state-??????/ready"))
                if len(ready) == 1:
                    root = ready[0].parent
                    break
                if time.monotonic() > deadline:
                    raise TimeoutError("Provider not ready")
                time.sleep(0.1)
        check_path(root)
        yield root, process
    finally:
        if process:
            process.stdin.close()
            if process.wait(timeout=30) != 0:
                raise RuntimeError(f"Provider failed; check CFAPI registration before removing {home}")
        if not os.path.samestat(identity, check_path(home)):
            raise RuntimeError(f"Refusing to clean changed sandbox: {home}")
        # At this point CFAPI must be disconnected and unregistered. Refuse
        # links or junctions during cleanup, even on a failed test.
        for folder, dirs, files in os.walk(home, onerror=raise_error):
            for name in dirs + files:
                check_path(Path(folder) / name)
        shutil.rmtree(home)


def raise_error(error):
    raise error


def run_case(parent, provider, client, initial, steps):
    with sandbox(parent, provider) as (root, process):
        seed(root, initial, provider is None)
        if process:
            placeholder(root / MOUNT)
            placeholder(root / MOUNT / "remote.dat")
        tree = initial
        count = verify(root, tree, process)
        for step in steps:
            print(" ", step, flush=True)
            expected = step.apply(tree)
            execute(client, root, step, tree[step.source] is None)
            changed = any(tree.get(k, False) != expected.get(k, False)
                          for k in tree.keys() | expected.keys() if k.startswith(MOUNT + "/"))
            count = verify(root, expected, process, count if changed else None)
            tree = expected
            print("  PASS", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_mutually_exclusive_group(required=True)
    modes.add_argument("--adapters", action="store_true", help="Real clients on plain NTFS only (no sync)")
    modes.add_argument("--e2e", action="store_true", help="Require the compiled CFAPI provider")
    parser.add_argument("--client", choices=CLIENTS, action="append")
    parser.add_argument("--case", choices=sorted({n for c in CLIENTS for n, _, _ in scenarios(c)}))
    args = parser.parse_args()
    mode = "ADAPTERS ONLY - NO KIODRIVE / NO SYNC" if args.adapters else "E2E CFAPI + KIO"
    print(mode, flush=True)
    provider = None if args.adapters else Path(__file__).resolve().parents[2] / "build/bin/KIODrive.E2EProvider.exe"
    try:
        parent = windows_temp()
        if provider and not provider.is_file():
            raise RuntimeError(f"Build {provider} first")
    except (KeyError, OSError, RuntimeError) as exc:
        print(f"BLOCKED: {exc}", file=sys.stderr)
        return 2

    failed = False
    for client in args.client or CLIENTS:
        cases = [(name, initial, steps) for name, initial, steps in scenarios(client)
                 if args.case is None or args.case == name]
        if not cases:
            parser.error(f"No {args.case} scenario for {client}")
        passed = 0
        for name, initial, steps in cases:
            print(f"{mode} | {client} | {name}", flush=True)
            try:
                run_case(parent, provider, client, initial, steps)
            except Exception as exc:
                print(f"FAIL {client}/{name}: {type(exc).__name__}: {exc}", file=sys.stderr, flush=True)
                failed = True
            else:
                passed += 1
        print(f"{mode} | {client}: {passed}/{len(cases)} cases passed", flush=True)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
