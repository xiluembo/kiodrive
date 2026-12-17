// SPDX-FileCopyrightText: 2026 KIODrive authors
// SPDX-License-Identifier: LGPL-3.0-or-later

#include "cloudfiles/sync_root_manager.h"
#include "mounts/mount_registry.h"
#include "sync/sync_engine_core.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTimer>

using namespace KIODrive;

namespace
{
int serve(QCoreApplication &app, SyncEngineCore &engine, const QTemporaryDir &sandbox, HANDLE input)
{
    if (!engine.startIsolated(sandbox) || !engine.syncRootManager()->isRegistered()
        || !engine.syncRootManager()->isConnected() || !engine.mountRegistry()->listMounts().isEmpty()) {
        return 1;
    }

    // Seed only the independent KIO endpoint, before publishing the mount.
    QDir dir(sandbox.path());
    if (!dir.mkdir(QStringLiteral("backend")) || !dir.mkdir(QStringLiteral("outside"))
        || !dir.mkpath(QStringLiteral("backend/level/deep"))) {
        return 1;
    }
    QFile seed(dir.filePath(QStringLiteral("backend/remote.dat")));
    const QByteArray payload("KIODrive remote seed\n");
    if (!seed.open(QIODevice::WriteOnly | QIODevice::NewOnly) || seed.write(payload) != payload.size() || !seed.flush()) {
        return 1;
    }
    seed.close();

    MountInfo mount;
    mount.name = QStringLiteral("Fixture");
    mount.localRelativePath = mount.name;
    mount.remoteUrl = QUrl::fromLocalFile(dir.filePath(QStringLiteral("backend")));
    mount.state = MountState::Online;
    const auto created = engine.mountRegistry()->createMount(mount);
    if (!created || !engine.placeholderManager()->ensureMountRootPlaceholder(*created)) {
        return 1;
    }

    // The runner owns the write end. EOF (including runner death) ends the
    // provider without relying on a global PID, window or named event.
    QTimer watchdog;
    QObject::connect(&watchdog, &QTimer::timeout, &app, [input, &app]() {
        DWORD available = 0;
        if (!PeekNamedPipe(input, nullptr, 0, nullptr, &available, nullptr) || available) {
            app.quit();
        }
    });
    watchdog.start(200);
    QFile ready(dir.filePath(QStringLiteral("ready")));
    if (!ready.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        return 1;
    }
    ready.close();
    return app.exec();
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    // A completed KIO job may release the last QEventLoopLocker. The
    // provider's lifetime belongs to the runner pipe, not the set of jobs.
    QCoreApplication::setQuitLockEnabled(false);
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (argc != 1 || GetFileType(input) != FILE_TYPE_PIPE) {
        qCritical("Run via tests/windows/run.py");
        return 1;
    }
    const auto craft = qEnvironmentVariable("CRAFT_ROOT");
    if (!craft.isEmpty()) {
        app.addLibraryPath(craft + QStringLiteral("/plugins"));
        app.addLibraryPath(craft + QStringLiteral("/bin"));
    }

    QTemporaryDir sandbox(QDir::current().filePath(QStringLiteral("state-XXXXXX")));
    // Only the runner removes this tree, after successful unregistration.
    sandbox.setAutoRemove(false);
    SyncEngineCore engine;
    const int result = serve(app, engine, sandbox, input);
    engine.stop();
    auto *root = engine.syncRootManager();
    if (root && root->isRegistered() && !root->unregisterSyncRoot()) {
        return 2;
    }
    return result;
}
