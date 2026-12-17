/*
 * SPDX-FileCopyrightText: 2026 KIODrive authors
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "common/path_utils.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>

#include <filesystem>

using namespace KIODrive;

namespace
{
std::filesystem::path fsPath(const QString &path)
{
    return QFileInfo(path).filesystemFilePath();
}

QString linkTo(const QString &target, const QString &link)
{
    std::error_code error;
    if (QFileInfo(target).isDir()) {
        std::filesystem::create_directory_symlink(fsPath(target), fsPath(link), error);
    } else {
        std::filesystem::create_symlink(fsPath(target), fsPath(link), error);
    }
    return error ? QString::fromStdString(error.message()) : QString();
}
}

class TestPathSafety : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void importsStayInsideAndRemovalsRejectLinks()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString root = dir.filePath(QStringLiteral("mount"));
        QVERIFY(QDir().mkpath(root + QStringLiteral("/tree")));
        QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("outside"))));
        QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("mount-copy"))));
        QFile sibling(dir.filePath(QStringLiteral("mount-copy/ok.dat")));
        QVERIFY(sibling.open(QIODevice::WriteOnly));
        QCOMPARE(sibling.write("sibling"), qint64(7));
        sibling.close();

        QFile inside(root + QStringLiteral("/tree/ok.dat"));
        QVERIFY(inside.open(QIODevice::WriteOnly));
        QVERIFY(inside.write("ok") == 2);
        inside.close();
        QFile outside(dir.filePath(QStringLiteral("outside/secret.dat")));
        QVERIFY(outside.open(QIODevice::WriteOnly));
        QVERIFY(outside.write("secret") == 6);
        outside.close();

        const QString fileLink = linkTo(outside.fileName(), root + QStringLiteral("/tree/escape.dat"));
        const QString dirLink = linkTo(dir.filePath(QStringLiteral("outside")), root + QStringLiteral("/tree/junction"));
        QVERIFY2(fileLink.isEmpty(), qPrintable(fileLink));
        QVERIFY2(dirLink.isEmpty(), qPrintable(dirLink));

        QVERIFY(PathUtils::isSafeImportPath(root, inside.fileName()));
        QVERIFY(PathUtils::isSafeRemovalTree(root, inside.fileName()));
        QVERIFY(!PathUtils::isSafeImportPath(root, root + QStringLiteral("/tree/escape.dat")));
        QVERIFY(!PathUtils::isSafeImportPath(root, root + QStringLiteral("/tree/junction")));
        QVERIFY(!PathUtils::isSafeRemovalTree(root, root + QStringLiteral("/tree")));
        QVERIFY(!PathUtils::isSafeImportPath(root, dir.filePath(QStringLiteral("mount-copy/ok.dat"))));
        QVERIFY(!PathUtils::isSafeImportPath(root, root + QStringLiteral("/tree/../../outside/secret.dat")));
        QVERIFY(outside.open(QIODevice::ReadOnly));
        QCOMPARE(outside.readAll(), QByteArray("secret"));
    }
};

QTEST_GUILESS_MAIN(TestPathSafety)
#include "test_path_safety.moc"
