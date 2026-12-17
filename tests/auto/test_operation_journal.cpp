/*
 * SPDX-FileCopyrightText: 2026 KIODrive authors
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */

#include "kio/mock_kio_backend.h"
#include "metadata/metadata_store.h"
#include "mounts/mount_registry.h"
#include "sync/operation_journal.h"

#include <KIO/Global>

#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>

using namespace KIODrive;

namespace
{
class DenyMkdir final : public MockKioBackend
{
public:
    using MockKioBackend::MockKioBackend;

    void mkdir(const QUrl &url) override
    {
        Q_UNUSED(url);
        QTimer::singleShot(0, this, [this] {
            Q_EMIT mkdirFinished(BackendResult::failure(KIO::ERR_CANNOT_MKDIR, QStringLiteral("denied")));
        });
    }
};

class CountingBackend final : public MockKioBackend
{
public:
    using MockKioBackend::MockKioBackend;
    int inFlight = 0;
    bool overlapped = false;

    void stat(const QUrl &url) override
    {
        overlapped = overlapped || inFlight > 0;
        ++inFlight;
        MockKioBackend::stat(url);
    }

    void mkdir(const QUrl &url) override
    {
        overlapped = overlapped || inFlight > 0;
        ++inFlight;
        MockKioBackend::mkdir(url);
    }
};

struct Env {
    QTemporaryDir dir;
    MetadataStore store;
    MountRegistry mounts;
    MockKioBackend backend;
    OperationJournal journal;
    MountInfo mount;

    Env()
        : store(dir.filePath(QStringLiteral("meta.sqlite")))
        , mounts(&store, dir.path())
        , journal(&store, &backend, &mounts)
    {
        Q_ASSERT(dir.isValid());
        Q_ASSERT(store.open());
        mount.name = QStringLiteral("Fixture");
        mount.localRelativePath = QStringLiteral("Fixture");
        mount.remoteUrl = QUrl(QStringLiteral("mock://fixture/home"));
        mount.protocol = QStringLiteral("mock");
        mount.state = MountState::Online;
        const auto created = mounts.createMount(mount);
        Q_ASSERT(created.has_value());
        mount = *created;
    }

    QString root() const
    {
        return mount.remoteUrl.path();
    }

    QUrl at(const QString &path) const
    {
        QUrl url = mount.remoteUrl;
        url.setPath(path);
        return url;
    }
};
}

class TestOperationJournal : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void racedMkdirAcceptsAnExistingDirectory();
    void existingFileIsNotTreatedAsDirectory();
    void mkdirFailureStaysFailed();
    void nestedMutationCannotConsumeAnotherResult();
};

void TestOperationJournal::racedMkdirAcceptsAnExistingDirectory()
{
    Env env;
    const QString tree = env.root() + QStringLiteral("/árvore 01");
    env.backend.seedDirectory(env.at(tree));
    env.backend.injectError(KIO::ERR_DOES_NOT_EXIST, QStringLiteral("stat raced"));

    QVERIFY(env.journal.ensureRemoteParents(env.mount.id, tree + QStringLiteral("/ação 01.txt")));
    QVERIFY(env.backend.exists(env.at(tree)));
}

void TestOperationJournal::existingFileIsNotTreatedAsDirectory()
{
    Env env;
    const QString tree = env.root() + QStringLiteral("/árvore 01");
    env.backend.seedFile(env.at(tree), QByteArrayLiteral("blocked"));

    QVERIFY(!env.journal.ensureRemoteParents(env.mount.id, tree + QStringLiteral("/ação 01.txt")));
    QCOMPARE(env.backend.fileContent(env.at(tree)), QByteArrayLiteral("blocked"));
}

void TestOperationJournal::mkdirFailureStaysFailed()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    MetadataStore store(dir.filePath(QStringLiteral("meta.sqlite")));
    QVERIFY(store.open());
    MountRegistry mounts(&store, dir.path());
    DenyMkdir backend;
    OperationJournal journal(&store, &backend, &mounts);
    MountInfo mount;
    mount.name = QStringLiteral("Fixture");
    mount.localRelativePath = QStringLiteral("Fixture");
    mount.remoteUrl = QUrl(QStringLiteral("mock://fixture/home"));
    mount.protocol = QStringLiteral("mock");
    const auto created = mounts.createMount(mount);
    QVERIFY(created.has_value());

    const QString tree = created->remoteUrl.path() + QStringLiteral("/árvore 01");
    QVERIFY(!journal.ensureRemoteParents(created->id, tree + QStringLiteral("/ação 01.txt")));
    QUrl url = created->remoteUrl;
    url.setPath(tree);
    QVERIFY(!backend.exists(url));
}

void TestOperationJournal::nestedMutationCannotConsumeAnotherResult()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    MetadataStore store(dir.filePath(QStringLiteral("meta.sqlite")));
    QVERIFY(store.open());
    MountRegistry mounts(&store, dir.path());
    CountingBackend backend;
    OperationJournal journal(&store, &backend, &mounts);
    connect(&backend, &KioBackend::statFinished, &backend, [&backend] { --backend.inFlight; });
    connect(&backend, &KioBackend::mkdirFinished, &backend, [&backend] { --backend.inFlight; });

    MountInfo mount;
    mount.name = QStringLiteral("Fixture");
    mount.localRelativePath = QStringLiteral("Fixture");
    mount.remoteUrl = QUrl(QStringLiteral("mock://fixture/home"));
    mount.protocol = QStringLiteral("mock");
    const auto created = mounts.createMount(mount);
    QVERIFY(created.has_value());
    const QString root = created->remoteUrl.path();
    const QString tree = root + QStringLiteral("/árvore 01");
    const QString other = root + QStringLiteral("/other");
    QUrl seeded = created->remoteUrl;
    seeded.setPath(tree);
    backend.seedDirectory(seeded);
    backend.setLatencyMs(0);

    QSignalSpy completed(&journal, &OperationJournal::operationCompleted);
    QSignalSpy failed(&journal, &OperationJournal::operationFailed);
    // Fired inside the first stat's event loop. It must not share that result.
    QTimer::singleShot(0, &journal, [&journal, created, other] {
        journal.beginMkdir(created->id, QUuid::createUuid(), other);
    });
    journal.beginMkdir(created->id, QUuid::createUuid(), tree + QStringLiteral("/sub"));

    QCOMPARE(completed.count(), 2);
    QCOMPARE(failed.count(), 0);
    QVERIFY(!backend.overlapped);
    QUrl createdUrl = created->remoteUrl;
    createdUrl.setPath(tree + QStringLiteral("/sub"));
    QVERIFY(backend.exists(createdUrl));
    createdUrl.setPath(other);
    QVERIFY(backend.exists(createdUrl));
}

QTEST_GUILESS_MAIN(TestOperationJournal)
#include "test_operation_journal.moc"
