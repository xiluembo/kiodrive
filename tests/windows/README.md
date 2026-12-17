<!--
SPDX-FileCopyrightText: 2026 KIODrive authors
SPDX-License-Identifier: CC0-1.0
-->

# Windows client integration tests

Run on a **disposable Windows VM and account**, in an unlocked interactive
Explorer session. Do not use a personal desktop, an existing KIODrive mapping,
a shared folder, a redirected profile or a machine with other providers in
the temp tree. Leave the test windows alone. Do not start KIODrive.Gui or
KIODrive.SyncEngine. Do not run suites concurrently.

Prerequisites: local fixed NTFS `%LOCALAPPDATA%\Temp`, Python 3.11+ (standard
library), Windows PowerShell 5.1 with local scripts allowed, cmd and xcopy,
Git for Windows (`git.exe` on PATH, bundled `usr/bin/bash.exe` and MSYS tools).
Use Windows 10/11 or Windows Server with Desktop Experience. E2E additionally
requires functional Cloud Files (`cldflt`), a Windows SDK with CFAPI, MSVC
C++20, CMake/Ninja, Craft with ECM 6, Qt 6.5+ including QSQLITE, KF6 and
the KIO `file` worker.

## Run from the checkout root

```powershell
# No build required. Real clients, ordinary NTFS, NO provider/sync coverage.
python -B tests/windows/run.py --adapters
if ($LASTEXITCODE) { throw "Client checks failed" }

# Adjust the Craft installation path.
. D:\Craft\craft\craftenv.ps1
$env:CRAFT_ROOT = 'D:\Craft'
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_TESTING=ON
if ($LASTEXITCODE) { throw "Configure failed" }
cmake --build build --target KIODrive.E2EProvider
if ($LASTEXITCODE) { throw "Build failed" }
python -B tests/windows/run.py --e2e
if ($LASTEXITCODE) { throw "KIODrive E2E failed" }
```

Run either mode independently. To diagnose a single failure append e.g.
`--client explorer --case tree-move`. Client names: `explorer`, `powershell`,
`cmd`, `git-bash`. Repeat `--client` to select multiple. A filtered run is
not a complete pass. `--e2e` never falls back to `--adapters`. Exit 0 means
all selected cases passed; 1 means failure; 2 indicates a blocked run or bad
arguments. Missing clients fail. Each case stops on the first error and the
runner continues with separate fixtures; later steps of that case are not
counted as passes. Capture both output streams for diagnosis.

The separate portable command `python -B -m unittest discover -s tests/windows -v`
tests the fixture model, cleanup guards and comparison logic only. Neither the
portable tests nor `--adapters` are evidence of working synchronization.
Interactive tests are intentionally outside default CTest runs.

## Coverage and checks

The complete run has 19 independent cases: four Explorer and five per CLI.

* `files`: rename a seeded item, replace its contents, append twice (CLI),
  copy inside and out, move up, rename, move out and back in several levels deep.
* `tree-copy`: copy in, rename and move a populated directory under a deeper
  parent, then export it. Includes Unicode, spaces, empty files and directories,
  and a binary payload larger than 1 MiB with a non-aligned tail.
* `tree-move`: import and export a populated directory via move on one volume.
* `batch`: copy and move 12 equal-sized, distinct files in a single selection
  per step. Check source preservation/removal and unrelated guard files.
* `delete` (CLI only): delete an imported file and a seeded file. Explorer
  uses replacement for content changes and move-out for removal; no text
  editor, Recycle Bin or destructive confirmation dialogs are automated.

Explorer uses Shell automation on newly opened `explorer.exe` windows, selects
actual view items and calls `CopyHere`, `MoveHere` or `FolderItem.Name`.
This tests Explorer views, not physical drag-and-drop. No global keystrokes or
clipboard. CLI operations use their own programs and commands; no client is
replaced by Python filesystem operations.

For E2E, the test-only executable starts the real SyncEngineCore, watcher and
CFAPI callbacks with a new `sync/Fixture` mount, SQLite database, memory-only
credential broker and independent `file://` endpoint. This exercises real
KIO writes and local file hydration, **not** SFTP/WebDAV or network failures.
The runner requires Cloud Files placeholders for the mount and remote seed.
It checks all names, file/directory types, sizes and SHA-256 digests against
an independent expected tree after each step. E2E also compares the backing
tree, reads the isolated SQLite database read-only, rejects conflicts and
failed/pending operations, requires new journal commits for local mutations
and waits for three seconds of stable results (45-second convergence budget).

Each case creates a fresh `kiodrive-e2e-*` temporary directory. There is no
option for an existing root, database or URL. The runner closes its provider
pipe on exit; the provider disconnects and unregisters only its own new root.
Cleanup checks directory identity and rejects unexpected links or reparse
points. If shutdown, unregistration or cleanup fails, inspect the reported
sandbox path and logs and revert the disposable VM snapshot. Never remove an
unrelated sync root or run recursive cleanup against a profile.
