# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Native clients. Paths are passed as data, never interpolated into commands."""

import os
from pathlib import Path
import shutil
import subprocess

PS = {
    "copy": "Copy-Item -LiteralPath $items -Destination $env:KD_DEST -Recurse -Force",
    "move": "Move-Item -LiteralPath $items -Destination $env:KD_DEST",
    "rename": "Rename-Item -LiteralPath $env:KD_SRC -NewName $env:KD_DEST",
    "append": "Add-Content -LiteralPath $env:KD_SRC -Value appended -Encoding Ascii",
    "delete": "Remove-Item -LiteralPath $env:KD_SRC",
}
CMD = {
    "copy": 'copy /y /b "%KD_SRC%" "%KD_DEST%\\"',
    "tree": 'xcopy /e /i /y "%KD_SRC%" "%KD_DEST%\\%KD_LEAF%"',
    "move": 'move /y "%KD_SRC%" "%KD_DEST%\\"',
    "rename": 'ren "%KD_SRC%" "%KD_DEST%"',
    "append": '>>"%KD_SRC%" echo appended',
    "delete": 'del /q "%KD_SRC%"',
}
BASH = {
    "copy": 'cp -R -- "$@" "$KD_DEST/"',
    "move": 'mv -- "$@" "$KD_DEST/"',
    "rename": 'mv -- "$KD_SRC" "${KD_SRC%/*}/$KD_DEST"',
    "append": r"""printf 'appended\r\n' >> "$KD_SRC" """,
    "delete": 'rm -- "$KD_SRC"',
}


def git_bash():
    git = shutil.which("git.exe")
    if not git or ".windows." not in subprocess.check_output([git, "--version"], text=True, timeout=10):
        raise RuntimeError("Git for Windows is required")
    for parent in Path(git).parents:
        bash = parent / "usr/bin/bash.exe"
        if bash.is_file() and (parent / "usr/bin/msys-2.0.dll").is_file():
            return bash
    raise RuntimeError("Git for Windows usr/bin/bash.exe not found (WSL is not Git Bash)")


def execute(client, cwd, step, is_dir):
    env = os.environ.copy()
    src = Path(step.source)
    env.update(KD_SRC=str(src), KD_DEST=str(Path(step.destination)) if step.destination else "",
               KD_LEAF=src.name, KD_ACTION=step.action, KD_BATCH=";".join(step.batch))
    # Windows os.environ is case-insensitive; dict.copy() is not.
    system = Path(os.environ["SYSTEMROOT"]) / "System32"
    if client == "cmd":
        action = "tree" if step.action == "copy" and is_dir and not step.batch else step.action
        if step.batch:
            env["KD_SRC"] += "\\part-*.dat"
        # cmd parses its own quoting, not CommandLineToArgvW.
        command = f'"{system / "cmd.exe"}" /d /v:off /c ' + CMD[action]
    elif client == "git-bash":
        bash = git_bash()
        env.pop("BASH_ENV", None)
        env.pop("ENV", None)
        env["PATH"] = str(bash.parent) + os.pathsep + str(system)
        env.update(KD_SRC=step.source, KD_DEST=step.destination, LANG="C.UTF-8")
        command = [bash, "--noprofile", "--norc", "-ec", BASH[step.action], "kiodrive", *step.sources]
    elif client in ("powershell", "explorer"):
        command = [system / "WindowsPowerShell/v1.0/powershell.exe", "-NoProfile", "-NonInteractive", "-STA"]
        if client == "explorer":
            command += ["-File", Path(__file__).with_name("explorer.ps1").resolve()]
        else:
            command += ["-Command", """
                $ErrorActionPreference = 'Stop'
                $items = if ($env:KD_BATCH) {
                    $env:KD_BATCH.Split(';') | ForEach-Object { Join-Path $env:KD_SRC $_ }
                } else { $env:KD_SRC }
            """ + PS[step.action]]
    else:
        raise ValueError(client)
    subprocess.run(command, env=env, cwd=cwd, check=True, timeout=60, stdin=subprocess.DEVNULL)
