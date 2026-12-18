// SPDX-FileCopyrightText: 2023 Joshua Goins <josh@redstrate.com>
// SPDX-License-Identifier: GPL-3.0-or-later

#include "patcher.h"

#include <KFormat>
#include <KLocalizedString>
#include <QDir>
#include <QFile>
#include <QFutureSynchronizer>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QtConcurrentRun>
#include <physis.hpp>
#include <qcorofuture.h>

#include "umbra_patcher_log.h"
#include "launchercore.h"
#include "utility.h"

using namespace Qt::StringLiterals;

Patcher::Patcher(LauncherCore &launcher, const QString &baseDirectory, const bool isBoot, QObject *parent)
    : QObject(parent)
    , m_baseDirectory(baseDirectory)
    , m_launcher(launcher)
    , m_isBoot(isBoot)
{
    m_launcher.m_isPatching = true;

    setupDirectories();

    Q_EMIT m_launcher.stageChanged(i18n("Checking %1 version", getBaseString()));
}

Patcher::~Patcher()
{
    m_launcher.m_isPatching = false;
}

QCoro::Task<bool> Patcher::patch(const physis_PatchList &patchList)
{
    if (patchList.num_entries == 0) {
        co_return false;
    }

    // First, let's check if we have enough space to even download the patches
    const qint64 neededSpace = patchList.total_size_downloaded - m_patchesDirStorageInfo.bytesAvailable();
    if (neededSpace > 0) {
        KFormat format;
        QString neededSpaceStr = format.formatByteSize(neededSpace);
        Q_EMIT m_launcher.miscError(
            i18n("There isn't enough space available on disk to update the game. You need %1 more free space to continue.", neededSpaceStr));
        co_return false;
    }

    // If we do, we want to make sure we have enough space for all the repositories we download
    QMap<QString, int64_t> repositorySizes;
    for (int i = 0; i < patchList.num_entries; i++) {
        // Record the largest byte size for the repository
        const auto &patch = patchList.entries[i];
        const auto &key = Utility::repositoryFromPatchUrl(QLatin1String(patch.url));
        repositorySizes[key] = std::max(patch.size_on_disk, repositorySizes.value(Utility::repositoryFromPatchUrl(QLatin1String(patch.url)), 0));
    }

    int64_t requiredInstallSize = 0;
    for (const auto &[_, value] : repositorySizes.asKeyValueRange()) {
        requiredInstallSize += value;
    }
    const qint64 neededInstallSpace = requiredInstallSize - m_baseDirStorageInfo.bytesAvailable();
    if (neededInstallSpace > 0) {
        KFormat format;
        QString neededSpaceStr = format.formatByteSize(neededInstallSpace);
        Q_EMIT m_launcher.miscError(
            i18n("There is not enough space available on disk to update the game. You need %1 more free space to continue.", neededSpaceStr));
        co_return false;
    }

    Q_EMIT m_launcher.stageIndeterminate();
    Q_EMIT m_launcher.stageChanged(i18n("Updating %1", getBaseString()));

    m_remainingPatches = patchList.num_entries;
    m_patchQueue.resize(m_remainingPatches);

    QFutureSynchronizer<void> synchronizer;

    for (int i = 0; i < patchList.num_entries; i++) {
        const auto &patch = patchList.entries[i];

        const QString filename = QStringLiteral("%1.patch").arg(QLatin1String(patch.version));
        const QString tempFilename = QStringLiteral("%1.patch~").arg(QLatin1String(patch.version)); // tilde afterward to hide it easily

        const QString repository = m_isBoot ? QStringLiteral("boot") : QStringLiteral("boot");
        const QDir repositoryDir = m_patchesDir.absoluteFilePath(repository);
        Utility::createPathIfNeeded(repositoryDir);

        const QString patchPath = repositoryDir.absoluteFilePath(filename);
        const QString tempPatchPath = repositoryDir.absoluteFilePath(tempFilename);

        QStringList convertedHashes;
        for (uint64_t j = 0; j < patch.hash_count; j++) {
            convertedHashes.push_back(QLatin1String(patch.hashes[j]));
        }

        const QueuedPatch queuedPatch{.name = QLatin1String(patch.version),
                                      .version = QLatin1String(patch.version),
                                      .path = patchPath,
                                      .hashes = convertedHashes,
                                      .hashBlockSize = patch.hash_block_size,
                                      .length = patch.length,
                                      .isBoot = m_isBoot};

        qDebug(UMBRA_PATCHER) << "Adding a queued patch:";
        qDebug(UMBRA_PATCHER) << "- Is boot:" << m_isBoot;
        qDebug(UMBRA_PATCHER) << "- Version:" << patch.version;
        qDebug(UMBRA_PATCHER) << "- Downloaded Path:" << patchPath;
        qDebug(UMBRA_PATCHER) << "- Hashes:" << patch.hashes;
        qDebug(UMBRA_PATCHER) << "- Hash Block Size:" << patch.hash_block_size;
        qDebug(UMBRA_PATCHER) << "- Length:" << patch.length;

        m_patchQueue[i] = queuedPatch;

        if (!QFile::exists(patchPath)) {
            // make sure to remove any previous attempts
            if (QFile::exists(tempPatchPath)) {
                QFile::remove(tempPatchPath);
            }

            auto patchRequest = QNetworkRequest(QUrl(QLatin1String(patch.url)));
            patchRequest.setTransferTimeout(
                0); // We don't have a timeout set because these are large files, usually parallelized a ton (espcially for new installations)
            Utility::printRequest(QStringLiteral("GET"), patchRequest);

            auto patchReply = m_launcher.mgr()->get(patchRequest);
            connect(patchReply, &QNetworkReply::downloadProgress, this, [this, i](const int received, const int total) {
                Q_UNUSED(total)
                updateDownloadProgress(i, received);
            });

            connect(patchReply, &QNetworkReply::readyRead, this, [tempPatchPath, patchReply] {
                QFile file(tempPatchPath);
                if (file.open(QIODevice::WriteOnly | QIODevice::Append)) {
                    file.write(patchReply->readAll());
                } else {
                    qCWarning(UMBRA_PATCHER) << "Failed to open" << file.fileName() << "for writing:" << file.errorString();
                }
            });

            synchronizer.addFuture(QtFuture::connect(patchReply, &QNetworkReply::finished).then([this, i, patchPath, tempPatchPath, patchReply] {
                if (patchReply->error() == QNetworkReply::NoError) {
                    qDebug(UMBRA_PATCHER) << "Downloaded to" << patchPath;

                    QDir().rename(tempPatchPath, patchPath);

                    QMutexLocker locker(&m_patchesMutex);
                    m_finishedPatches++;
                    m_patchQueue[i].downloaded = true;

                    updateMessage();
                } else {
                    qWarning(UMBRA_PATCHER) << "Failed to download patch" << patchReply->url() << patchReply->errorString();
                    Q_EMIT m_launcher.miscError(i18n("Patch %1 could not be downloaded. Please check the log for more details.", m_patchQueue[i].name));
                }
                patchReply->deleteLater();
            }));
        } else {
            QMutexLocker locker(&m_patchesMutex);
            m_finishedPatches++;
            m_patchQueue[i].downloaded = true;
            qDebug(UMBRA_PATCHER) << "Found existing patch: " << patch.version;
        }
    }

    co_await QtConcurrent::run([&synchronizer] {
        synchronizer.waitForFinished();
    });

    // Exit if a patch failed to download
    for (const auto &patch : m_patchQueue) {
        if (!patch.downloaded) {
            co_return false;
        }
    }

    // This must happen synchronously
    int i = 0;
    for (const auto &patch : m_patchQueue) {
        Q_EMIT m_launcher.stageChanged(i18n("Installing %1 [%2/%3]", patch.getVersion(), i++, m_remainingPatches));
        Q_EMIT m_launcher.stageDeterminate(0, static_cast<int>(m_patchQueue.size()), i);

        co_await QtConcurrent::run([this, patch] {
            processPatch(patch);
        });
    }

    co_return true;
}

void Patcher::processPatch(const QueuedPatch &patch) const
{
    // Perform hash checking
    if (!patch.hashes.isEmpty()) {
        QFile f(patch.path);
        if (!f.open(QIODevice::ReadOnly)) {
            qCWarning(UMBRA_PATCHER) << "Failed to open" << f.fileName() << "for reading:" << f.errorString();
            Q_EMIT m_launcher.miscError(i18n("Patch %1 could not be read. Please check the log for more details.", patch.name));
            return;
        }

        qDebug(UMBRA_PATCHER) << "Installing" << patch.path;

        if (patch.length != f.size()) {
            qCritical(UMBRA_PATCHER) << patch.path << "has the wrong size. Expecting" << patch.length << "and got" << f.size();
            Q_EMIT m_launcher.miscError(i18n("Patch %1 is the wrong size. The downloaded patch has been discarded, please log in again.", patch.name));
            if (!f.remove()) {
                qCritical(UMBRA_PATCHER) << "Invalid patch" << patch.path << "could not be removed:" << f.errorString() << "it needs to be dealt with manually";
            }
            return;
        }

        const int parts = std::ceil(static_cast<double>(patch.length) / static_cast<double>(patch.hashBlockSize));

        QByteArray block;
        block.resize(patch.hashBlockSize);

        for (int i = 0; i < parts; i++) {
            const auto read = f.read(patch.hashBlockSize);

            if (read.length() <= patch.hashBlockSize) {
                block = read;
            }

            QCryptographicHash hash(QCryptographicHash::Sha1);
            hash.addData(block);

            if (QString::fromUtf8(hash.result().toHex()) != patch.hashes[i]) {
                qCritical(UMBRA_PATCHER) << patch.path << "failed the hash check.";
                Q_EMIT m_launcher.miscError(i18n("Patch %1 failed the hash check. The downloaded patch has been discarded, please log in again.", patch.name));
                if (!f.remove()) {
                    qCritical(UMBRA_PATCHER) << "Invalid patch" << patch.path << "could not be removed:" << f.errorString()
                                             << "it needs to be dealt with manually";
                }
                return;
            }
        }
    }

    const bool res = physis_patch_apply(m_baseDirectory.toStdString().c_str(), patch.path.toStdString().c_str());
    if (!res) {
        qCritical(UMBRA_PATCHER) << "Failed to install" << patch.path;
        Q_EMIT m_launcher.miscError(i18n("Patch %1 failed to apply. The game is now in an invalid state and must be immediately repaired.", patch.name));
        return;
    }

    qDebug(UMBRA_PATCHER) << "Installed" << patch.path;

    QString verFilePath;
    if (m_isBoot) {
        verFilePath = QDir(m_baseDirectory).absoluteFilePath(QStringLiteral("boot.ver"));
    } else {
        verFilePath = QDir(m_baseDirectory).absoluteFilePath(QStringLiteral("game.ver"));
    }

    Utility::writeVersion(verFilePath, patch.version);

    if (!m_launcher.config()->keepPatches()) {
        QFile::remove(patch.path);
    }
}

void Patcher::setupDirectories()
{
    const QDir dataDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);

    m_patchesDir = dataDir.absoluteFilePath(QStringLiteral("patch"));
    Utility::createPathIfNeeded(m_patchesDir);

    m_patchesDirStorageInfo = QStorageInfo(m_patchesDir);
    m_baseDirStorageInfo = QStorageInfo(m_baseDirectory);
}

QString Patcher::getBaseString() const
{
    return i18n("FINAL FANTASY XIV Update/Launcher");
}

void Patcher::updateDownloadProgress(const int index, const int received)
{
    QMutexLocker locker(&m_patchesMutex);

    m_patchQueue[index].bytesDownloaded = received;

    updateMessage();
}

void Patcher::updateMessage()
{
    // Find first not-downloaded patch
    for (const auto &patch : m_patchQueue) {
        if (!patch.downloaded) {
            const float progress = static_cast<float>(patch.bytesDownloaded) / static_cast<float>(patch.length) * 100.0f;
            const QString progressStr = QStringLiteral("%1").arg(progress, 1, 'f', 1, QLatin1Char('0'));

            Q_EMIT m_launcher.stageChanged(i18n("Downloading %1 [%2/%3]", patch.getVersion(), m_finishedPatches, m_remainingPatches),
                                           i18n("%1%", progressStr));
            Q_EMIT m_launcher.stageDeterminate(0, static_cast<int>(patch.length), static_cast<int>(patch.bytesDownloaded));
            return;
        }
    }
}

#include "moc_patcher.cpp"
