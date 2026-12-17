# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Independent expected trees. No filesystem or client calls in this module."""

from dataclasses import dataclass
from pathlib import PurePosixPath

MOUNT = "sync/Fixture"
DEEP = MOUNT + "/level/deep"
OUT = "outside"
APPEND = b"appended\r\n"
CLIENTS = ("explorer", "powershell", "cmd", "git-bash")
Tree = dict[str, bytes | None]  # None = directory, including empty directories


@dataclass(frozen=True)
class Step:
    action: str
    source: str
    destination: str = ""  # directory for copy/move; new leaf for rename
    batch: tuple[str, ...] = ()

    @property
    def sources(self):
        return [self.source + "/" + leaf for leaf in self.batch] or [self.source]

    def target(self, source):
        path = PurePosixPath(source)
        if self.action == "rename":
            return str(path.with_name(self.destination))
        return self.destination + "/" + path.name

    def apply(self, before: Tree) -> Tree:
        after = before.copy()
        for source in self.sources:
            value = before[source]
            if self.action == "append":
                after[source] = value + APPEND
                continue
            for path in before:
                if path == source or path.startswith(source + "/"):
                    if self.action != "delete":
                        after[self.target(source) + path[len(source):]] = before[path]
                    if self.action != "copy":
                        del after[path]
        return after


def scenarios(client):
    base = {
        MOUNT: None, MOUNT + "/level": None, DEEP: None,
        MOUNT + "/remote.dat": b"KIODrive remote seed\n",
        OUT: None, OUT + "/export": None, OUT + "/guard.dat": b"unchanged",
    }
    # Explorer edits via Replace (CopyHere). The CLI clients also append twice.
    edits = [] if client == "explorer" else [Step("append", MOUNT + "/new.dat")] * 2
    yield "files", base | {OUT + "/new.dat": b"replacement\r\n"}, [
        Step("rename", MOUNT + "/remote.dat", "new.dat"),
        Step("copy", OUT + "/new.dat", MOUNT),
        *edits,
        Step("copy", MOUNT + "/new.dat", DEEP),
        Step("copy", DEEP + "/new.dat", OUT + "/export"),
        Step("move", DEEP + "/new.dat", MOUNT + "/level"),
        Step("rename", MOUNT + "/level/new.dat", "return.dat"),
        Step("move", MOUNT + "/level/return.dat", OUT),
        Step("move", OUT + "/return.dat", DEEP),
    ]
    tree = OUT + "/árvore 01"
    deep_tree = base | {
        tree: None, tree + "/sub": None, tree + "/sub/third": None,
        tree + "/sub/empty": None, tree + "/zero.dat": b"",
        tree + "/sub/third/payload.bin": bytes(range(256)) * 4097 + b"\0end",
        tree + "/sub/third/ação 01.txt": "edição\n".encode(),
    }
    yield "tree-copy", deep_tree, [
        Step("copy", tree, MOUNT),
        Step("rename", MOUNT + "/árvore 01", "renamed tree"),
        Step("move", MOUNT + "/renamed tree", DEEP),
        Step("copy", DEEP + "/renamed tree", OUT + "/export"),
    ]
    yield "tree-move", deep_tree, [
        Step("move", tree, DEEP),
        Step("move", DEEP + "/árvore 01", OUT + "/export"),
    ]
    # Identical sizes, distinct bytes. Each batch must be a single client request.
    names = tuple(f"part-{i:02d}.dat" for i in range(12))
    batch = {OUT + "/" + name: bytes([i]) * 513 for i, name in enumerate(names)}
    yield "batch", base | batch, [
        Step("copy", OUT, MOUNT, names),
        Step("move", MOUNT, DEEP, names),
        Step("copy", DEEP, OUT + "/export", names),
        Step("move", DEEP, MOUNT + "/level", names),
    ]
    if client != "explorer":  # no recycle bin or confirmation UI
        yield "delete", base | {OUT + "/remove.dat": b"local file"}, [
            Step("move", OUT + "/remove.dat", MOUNT),
            Step("delete", MOUNT + "/remove.dat"),
            Step("delete", MOUNT + "/remote.dat"),
        ]
