/*
 * SPDX-FileCopyrightText: 2026 KIODrive authors
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * This file is part of KIODrive.
 *
 * KIODrive is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Lesser General Public License as
 * published by the Free Software Foundation, either version 3 of
 * the License, or (at your option) any later version.
 */

#include "operation_journal.h"

#include "common/logging.h"
#include "common/path_utils.h"
#include "kio/kio_backend.h"
#include "mounts/mount_registry.h"

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QUrl>
#include <QUuid>

namespace KIODrive
{

namespace
{
bool safeRemoval(const MountInfo &mount, const QUrl &target)
{
    if (mount.remoteUrl.isLocalFile()) {
        return PathUtils::isSafeRemovalTree(mount.remoteUrl.toLocalFile(), target.toLocalFile());
    }
    return target.path() != mount.remoteUrl.path() && PathUtils::isRemoteSameOrDescendant(mount.remoteUrl, target);
}
}

OperationJournal::OperationJournal(MetadataStore *store,
                                   KioBackend *backend,
                                   MountRegistry *mounts,
                                   QObject *parent)
    : QObject(parent)
    , m_store(store)
    , m_backend(backend)
    , m_mounts(mounts)
{
}

void OperationJournal::enqueue(std::function<void()> mutation)
{
    // KIO *Sync helpers run a nested QEventLoop on this thread and listen to
    // one shared signal per operation type. Another mutation started from
    // that loop would accept this mutation's result, so it waits its turn.
    m_mutations.enqueue(std::move(mutation));
    if (m_draining) {
        return;
    }
    m_draining = true;
    while (!m_mutations.isEmpty()) {
        const auto next = m_mutations.dequeue();
        next();
    }
    m_draining = false;
}

QUuid OperationJournal::beginRename(const QUuid &mountId,
                                    const QUuid &itemId,
                                    const QString &srcPath,
                                    const QString &destPath)
{
    if (m_draining) {
        enqueue([this, mountId, itemId, srcPath, destPath] { renameNow(mountId, itemId, srcPath, destPath); });
        return {};
    }
    QUuid result;
    enqueue([&] { result = renameNow(mountId, itemId, srcPath, destPath); });
    return result;
}

QUuid OperationJournal::beginDelete(const QUuid &mountId, const QUuid &itemId, const QString &remotePath)
{
    if (m_draining) {
        enqueue([this, mountId, itemId, remotePath] { deleteNow(mountId, itemId, remotePath); });
        return {};
    }
    QUuid result;
    enqueue([&] { result = deleteNow(mountId, itemId, remotePath); });
    return result;
}

QUuid OperationJournal::beginUpload(const QUuid &mountId,
                                    const QUuid &itemId,
                                    const QString &localPath,
                                    const QString &remotePath)
{
    if (m_draining) {
        enqueue([this, mountId, itemId, localPath, remotePath] {
            uploadNow(mountId, itemId, localPath, remotePath);
        });
        return {};
    }
    QUuid result;
    enqueue([&] { result = uploadNow(mountId, itemId, localPath, remotePath); });
    return result;
}

QUuid OperationJournal::beginMkdir(const QUuid &mountId, const QUuid &itemId, const QString &remotePath)
{
    if (m_draining) {
        enqueue([this, mountId, itemId, remotePath] { mkdirNow(mountId, itemId, remotePath); });
        return {};
    }
    QUuid result;
    enqueue([&] { result = mkdirNow(mountId, itemId, remotePath); });
    return result;
}

QUuid OperationJournal::renameNow(const QUuid &mountId,
                                    const QUuid &itemId,
                                    const QString &srcPath,
                                    const QString &destPath)
{
    OperationRecord op;
    op.id = QUuid::createUuid();
    op.mountId = mountId;
    op.itemId = itemId;
    op.type = QStringLiteral("rename");
    op.state = OperationState::Prepared;
    op.idempotencyKey = QStringLiteral("rename:%1:%2").arg(srcPath, destPath);
    QJsonObject payload;
    payload.insert(QStringLiteral("src"), srcPath);
    payload.insert(QStringLiteral("dest"), destPath);
    op.payloadJson = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    m_store->insertOperation(op);

    qCInfo(KIODRIVE_SYNC_LOG) << "Remote rename begin" << srcPath << "->" << destPath << "op" << op.id
                              << "itemId" << itemId;

    const auto mount = m_mounts->mount(mountId);
    if (!mount || !m_backend) {
        qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename failed: mount or backend unavailable" << op.id;
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Mount or backend unavailable"));
        return op.id;
    }

    QUrl src = mount->remoteUrl;
    src.setPath(srcPath);
    QUrl dest = mount->remoteUrl;
    dest.setPath(destPath);

    m_backend->setMountId(mountId);
    m_store->updateOperationState(op.id, OperationState::SubmittedRemote);

    if (!ensureRemoteParents(mountId, destPath)) {
        qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename failed: cannot create destination parents" << destPath;
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Cannot create destination parents"));
        return op.id;
    }

    const BackendResult result = m_backend->renameSync(src, dest);
    if (!result.ok) {
        // CREATE-before-REMOVE folder moves may mkdir an empty destination first.
        // Remove the conflicting dest and retry once so the source tree is preserved.
        const BackendResult destStat = m_backend->statSync(dest);
        const BackendResult srcStat = m_backend->statSync(src);
        qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename first attempt failed" << result.errorString
                                     << "srcExists" << srcStat.ok << "destExists" << destStat.ok;
        if (destStat.ok && srcStat.ok) {
            if (!safeRemoval(*mount, dest) || !safeRemoval(*mount, src)) {
                m_store->updateOperationState(op.id, OperationState::Failed);
                Q_EMIT operationFailed(op.id, QStringLiteral("Unsafe rename conflict removal"));
                return op.id;
            }
            const bool destIsDir = destStat.stat.kind == ItemKind::Directory;
            qCWarning(KIODRIVE_SYNC_LOG) << "Rename conflict; removing destination and retrying"
                                         << "destIsDir" << destIsDir << result.errorString;
            const BackendResult delDest = m_backend->delSync(dest, !destIsDir);
            if (delDest.ok) {
                const BackendResult retry = m_backend->renameSync(src, dest);
                if (!retry.ok) {
                    qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename retry failed" << retry.errorString;
                    m_store->updateOperationState(op.id, OperationState::Failed);
                    Q_EMIT operationFailed(op.id, retry.errorString);
                    return op.id;
                }
                qCInfo(KIODRIVE_SYNC_LOG) << "Remote rename retry succeeded" << srcPath << "->" << destPath;
            } else if (!destIsDir) {
                // File race: dest already uploaded; drop source to finish the move.
                qCWarning(KIODRIVE_SYNC_LOG) << "Rename conflict: delete dest failed; deleting source instead"
                                             << delDest.errorString;
                const BackendResult delSrc = m_backend->delSync(src, true);
                if (!delSrc.ok) {
                    qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename fallback delete-source failed"
                                                 << delSrc.errorString;
                    m_store->updateOperationState(op.id, OperationState::Failed);
                    Q_EMIT operationFailed(op.id, delSrc.errorString);
                    return op.id;
                }
            } else {
                qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename conflict: cannot delete dest dir"
                                             << delDest.errorString;
                m_store->updateOperationState(op.id, OperationState::Failed);
                Q_EMIT operationFailed(op.id, delDest.errorString);
                return op.id;
            }
        } else {
            qCWarning(KIODRIVE_SYNC_LOG) << "Remote rename failed without recoverable conflict"
                                         << result.errorString;
            m_store->updateOperationState(op.id, OperationState::Failed);
            Q_EMIT operationFailed(op.id, result.errorString);
            return op.id;
        }
    } else {
        qCInfo(KIODRIVE_SYNC_LOG) << "Remote rename succeeded" << srcPath << "->" << destPath;
    }

    QString oldPrefix = srcPath;
    while (oldPrefix.size() > 1 && oldPrefix.endsWith(QLatin1Char('/'))) {
        oldPrefix.chop(1);
    }
    QString newPrefix = destPath;
    while (newPrefix.size() > 1 && newPrefix.endsWith(QLatin1Char('/'))) {
        newPrefix.chop(1);
    }
    const QVector<ItemRecord> affected = m_store->itemsWithRemotePathPrefix(mountId, oldPrefix);
    int rewritten = 0;
    for (ItemRecord item : affected) {
        const QString before = item.remotePath;
        if (item.remotePath == oldPrefix) {
            item.remotePath = newPrefix;
        } else if (item.remotePath.startsWith(oldPrefix + QLatin1Char('/'))) {
            item.remotePath = newPrefix + item.remotePath.mid(oldPrefix.size());
        } else {
            continue;
        }
        item.remoteName = item.remotePath.section(QLatin1Char('/'), -1);
        item.windowsName = item.remoteName;
        m_store->upsertItem(item);
        ++rewritten;
        qCDebug(KIODRIVE_SYNC_LOG) << "Rewrote child remotePath" << before << "->" << item.remotePath;
    }
    if (affected.isEmpty()) {
        if (auto item = m_store->itemById(itemId)) {
            item->remotePath = destPath;
            item->remoteName = destPath.section(QLatin1Char('/'), -1);
            item->windowsName = item->remoteName;
            m_store->upsertItem(*item);
            rewritten = 1;
            qCInfo(KIODRIVE_SYNC_LOG) << "Rewrote single item remotePath via itemId" << destPath;
        }
    }
    qCInfo(KIODRIVE_SYNC_LOG) << "Remote rename committed" << srcPath << "->" << destPath
                              << "metadataRewrites" << rewritten << "prefixHits" << affected.size();
    m_store->updateOperationState(op.id, OperationState::Committed);
    Q_EMIT operationCompleted(op.id);
    return op.id;
}

QUuid OperationJournal::deleteNow(const QUuid &mountId, const QUuid &itemId, const QString &remotePath)
{
    OperationRecord op;
    op.id = QUuid::createUuid();
    op.mountId = mountId;
    op.itemId = itemId;
    op.type = QStringLiteral("delete");
    op.state = OperationState::Prepared;
    op.idempotencyKey = QStringLiteral("delete:%1").arg(remotePath);
    QJsonObject payload;
    payload.insert(QStringLiteral("path"), remotePath);
    op.payloadJson = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    m_store->insertOperation(op);

    const auto mount = m_mounts->mount(mountId);
    if (!mount || !m_backend) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Mount or backend unavailable"));
        return op.id;
    }

    QUrl url = mount->remoteUrl;
    url.setPath(remotePath);

    if (!safeRemoval(*mount, url)) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Unsafe local tree or removal outside mount"));
        return op.id;
    }

    bool isFile = true;
    if (const auto item = m_store->itemById(itemId)) {
        isFile = item->kind != ItemKind::Directory;
    }

    m_backend->setMountId(mountId);
    m_store->updateOperationState(op.id, OperationState::SubmittedRemote);
    const BackendResult result = m_backend->delSync(url, isFile);
    if (!result.ok) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, result.errorString);
        return op.id;
    }
    m_store->updateItemSyncState(itemId, ItemSyncState::DeletedRemote);
    if (!isFile) {
        // KIO removes the tree in one job, not one notification per child.
        const auto subtree = m_store->itemsWithRemotePathPrefix(mountId, remotePath);
        const QString childPrefix = remotePath + QLatin1Char('/');
        for (const auto &child : subtree) {
            if (child.remotePath.startsWith(childPrefix)) {
                m_store->updateItemSyncState(child.id, ItemSyncState::DeletedRemote);
            }
        }
    }
    m_store->updateOperationState(op.id, OperationState::Committed);
    Q_EMIT operationCompleted(op.id);
    return op.id;
}

QUuid OperationJournal::uploadNow(const QUuid &mountId,
                                  const QUuid &itemId,
                                  const QString &localPath,
                                  const QString &remotePath)
{
    OperationRecord op;
    op.id = QUuid::createUuid();
    op.mountId = mountId;
    op.itemId = itemId;
    op.type = QStringLiteral("upload");
    op.state = OperationState::Prepared;
    // A second edit to the same item and path is a new operation, not a
    // replay. Retries of this operation must reuse its persisted key.
    op.idempotencyKey = QStringLiteral("upload:%1").arg(op.id.toString(QUuid::WithoutBraces));
    QJsonObject payload;
    payload.insert(QStringLiteral("local"), localPath);
    payload.insert(QStringLiteral("remote"), remotePath);
    op.payloadJson = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    if (!m_store->insertOperation(op)) {
        Q_EMIT operationFailed(op.id, m_store->lastError());
        return op.id;
    }

    QFile file(localPath);
    if (!file.open(QIODevice::ReadOnly)) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Cannot read local file"));
        return op.id;
    }
    const auto mtime = QFileInfo(file).lastModified().toSecsSinceEpoch();
    const QByteArray data = file.readAll();
    if (file.error() != QFileDevice::NoError) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, file.errorString());
        return op.id;
    }
    file.close();

    const auto mount = m_mounts->mount(mountId);
    if (!mount || !m_backend) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Mount or backend unavailable"));
        return op.id;
    }

    QUrl url = mount->remoteUrl;
    url.setPath(remotePath);

    m_backend->setMountId(mountId);
    m_store->updateItemSyncState(itemId, ItemSyncState::Uploading);
    m_store->updateOperationState(op.id, OperationState::SubmittedRemote);

    if (!ensureRemoteParents(mountId, remotePath)) {
        m_store->updateItemSyncState(itemId, ItemSyncState::OutOfSync);
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Cannot create destination parents"));
        return op.id;
    }

    const BackendResult result = m_backend->putSync(url, data);
    if (!result.ok) {
        m_store->updateItemSyncState(itemId, ItemSyncState::OutOfSync);
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, result.errorString);
        return op.id;
    }
    auto item = m_store->itemById(itemId);
    if (!item) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Uploaded item missing from metadata"));
        return op.id;
    }
    item->size = data.size();
    item->mtime = mtime;
    item->syncState = ItemSyncState::InSync;
    if (!m_store->upsertItem(*item)) {
        const auto error = m_store->lastError();
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, error);
        return op.id;
    }
    m_store->updateOperationState(op.id, OperationState::Committed);
    Q_EMIT operationCompleted(op.id);
    return op.id;
}

bool OperationJournal::ensureRemoteParents(const QUuid &mountId, const QString &remotePath)
{
    const auto mount = m_mounts->mount(mountId);
    if (!mount || !m_backend) {
        return false;
    }

    QString path = remotePath;
    while (path.endsWith(QLatin1Char('/'))) {
        path.chop(1);
    }
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (slash <= 0) {
        return true;
    }
    QString parent = path.left(slash);
    if (parent.isEmpty()) {
        parent = QStringLiteral("/");
    }

    // Walk from mount root down, creating missing directories.
    const QString root = mount->remoteUrl.path();
    QString prefix = root;
    while (prefix.endsWith(QLatin1Char('/'))) {
        prefix.chop(1);
    }

    QString relative = parent;
    if (relative.startsWith(prefix)) {
        relative = relative.mid(prefix.size());
        if (relative.startsWith(QLatin1Char('/'))) {
            relative = relative.mid(1);
        }
    }

    if (relative.isEmpty()) {
        return true;
    }

    QString current = prefix;
    const QStringList parts = relative.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    m_backend->setMountId(mountId);
    for (const QString &part : parts) {
        if (!current.endsWith(QLatin1Char('/'))) {
            current += QLatin1Char('/');
        }
        current += part;

        QUrl url = mount->remoteUrl;
        url.setPath(current);
        if (!createDirectory(url)) {
            qCWarning(KIODRIVE_SYNC_LOG) << "ensureRemoteParents failed" << current;
            return false;
        }
    }
    return true;
}

bool OperationJournal::createDirectory(const QUrl &url)
{
    if (!m_backend) {
        return false;
    }
    const BackendResult existing = m_backend->statSync(url);
    if (existing.ok) {
        if (existing.stat.kind == ItemKind::Directory) {
            return true;
        }
        qCWarning(KIODRIVE_SYNC_LOG) << "Remote path exists but is not a directory"
                                     << url.toDisplayString(QUrl::PreferLocalFile);
        return false;
    }

    const BackendResult created = m_backend->mkdirSync(url);
    if (created.ok) {
        qCInfo(KIODRIVE_SYNC_LOG) << "Created remote directory" << url.toDisplayString(QUrl::PreferLocalFile);
        return true;
    }

    // A concurrent creator can win between the miss and mkdir. Accept only a directory.
    const BackendResult raced = m_backend->statSync(url);
    if (raced.ok && raced.stat.kind == ItemKind::Directory) {
        qCInfo(KIODRIVE_SYNC_LOG) << "Remote directory already exists" << url.toDisplayString(QUrl::PreferLocalFile)
                                  << created.errorString;
        return true;
    }
    qCWarning(KIODRIVE_SYNC_LOG) << "Remote mkdir failed" << url.toDisplayString(QUrl::PreferLocalFile)
                                 << created.errorString << "recheckOk" << raced.ok << raced.errorString
                                 << "recheckKind" << static_cast<int>(raced.stat.kind);
    return false;
}

QUuid OperationJournal::mkdirNow(const QUuid &mountId, const QUuid &itemId, const QString &remotePath)
{
    OperationRecord op;
    op.id = QUuid::createUuid();
    op.mountId = mountId;
    op.itemId = itemId;
    op.type = QStringLiteral("mkdir");
    op.state = OperationState::Prepared;
    op.idempotencyKey = QStringLiteral("mkdir:%1").arg(remotePath);
    QJsonObject payload;
    payload.insert(QStringLiteral("path"), remotePath);
    op.payloadJson = QString::fromUtf8(QJsonDocument(payload).toJson(QJsonDocument::Compact));
    m_store->insertOperation(op);

    if (!ensureRemoteParents(mountId, remotePath)) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Cannot create parent directories"));
        return op.id;
    }

    const auto mount = m_mounts->mount(mountId);
    if (!mount || !m_backend) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Mount or backend unavailable"));
        return op.id;
    }

    QUrl url = mount->remoteUrl;
    url.setPath(remotePath);

    m_backend->setMountId(mountId);
    m_store->updateOperationState(op.id, OperationState::SubmittedRemote);
    if (!createDirectory(url)) {
        m_store->updateOperationState(op.id, OperationState::Failed);
        Q_EMIT operationFailed(op.id, QStringLiteral("Cannot create directory"));
        return op.id;
    }
    m_store->updateItemSyncState(itemId, ItemSyncState::InSync);
    m_store->updateOperationState(op.id, OperationState::Committed);
    Q_EMIT operationCompleted(op.id);
    return op.id;
}

void OperationJournal::recoverIncomplete()
{
    if (!m_store) {
        return;
    }
    const QVector<OperationRecord> ops = m_store->incompleteOperations();
    for (const OperationRecord &op : ops) {
        qCWarning(KIODRIVE_SYNC_LOG) << "Incomplete operation after crash" << op.id << op.type
                                     << static_cast<int>(op.state)
                                     << "- marking for retry, not assuming remote success";
        if (op.state == OperationState::SubmittedRemote) {
            // Safe default: mark failed so UI can retry after verifying remote state.
            m_store->updateOperationState(op.id, OperationState::Failed);
        }
    }
}

} // namespace KIODrive
