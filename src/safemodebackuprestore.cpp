/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "safemodebackuprestore.h"

#include <KIO/MkpathJob>
#include <KIO/OpenUrlJob>
#include <KJob>

#include <QDir>
#include <QFileInfo>

#include <algorithm>

#include "welcome_debug.h"

using namespace Qt::StringLiterals;
using namespace SafeModeBackup;

namespace
{
QString subPath(const QString &path, const QString &relativePath)
{
    return path + (path.endsWith('/') ? QString() : u"/"_s) + relativePath;
}

QUrl subPathUrl(const QUrl &url, const QString &subdirname)
{
    if (!url.isValid()) {
        return QUrl();
    }
    QUrl newUrl = url;
    newUrl.setPath(subPath(url.path(), subdirname));
    return newUrl;
}
} // anonymous namespace

SafeModeBackupRestore::SafeModeBackupRestore(const QString &homeDir, QObject *parent)
    : QObject(parent)
    , m_backupDir(homeDir.isEmpty() ? QUrl() : QUrl::fromLocalFile(homeDir + "/Customizations Backup"_L1))
    , m_categoryInfo(SafeModeBackup::makeCategoryInfo())
    , m_backupCategories(new CategoryModel(m_categoryInfo, this))
    , m_restoreCategories(new CategoryModel(m_categoryInfo, this))
{
    updateBackupCategoryRoots();
    updateAvailableCategories();
}

SafeModeBackupRestore::~SafeModeBackupRestore()
{
}

void SafeModeBackupRestore::setBackupDir(const QUrl &dir)
{
    if (m_backupDir == dir) {
        return;
    }
    resetSuccessfulBackupCategories();
    resetSuccessfulRestoreCategories();

    m_backupDir = dir;
    updateBackupCategoryRoots();
    updateAvailableCategories();
    Q_EMIT backupDirChanged();
}

QUrl SafeModeBackupRestore::backupDir() const
{
    return m_backupDir;
}

void SafeModeBackupRestore::updateBackupCategoryRoots()
{
    for (auto &info : m_categoryInfo) {
        info.backupCategoryRoot = m_backupDir.isLocalFile() ? subPath(m_backupDir.toLocalFile(), info.backupSubDirName) : QString();
    }
}

CategoryModel *SafeModeBackupRestore::backupCategories() const
{
    return m_backupCategories;
}

CategoryModel *SafeModeBackupRestore::restoreCategories() const
{
    return m_restoreCategories;
}

void SafeModeBackupRestore::resetSuccessfulBackupCategories()
{
    m_backupCategories->resetSuccessful();
}

void SafeModeBackupRestore::resetSuccessfulRestoreCategories()
{
    m_restoreCategories->resetSuccessful();
}

QList<QUrl> SafeModeBackupRestore::conflictingPathsForCategory(const CategoryInfo &categoryInfo, const QUrl &categoryTargetDir) const
{
    if (!categoryTargetDir.isValid()) {
        return {};
    }

    const auto intersectionAsUrls = [](const QSet<QString> &relativePathsA, const QSet<QString> &relativePathsB, const QUrl &rootDirForUrl) -> QList<QUrl> {
        QList<QUrl> result;
        for (const QString &relativePathB : relativePathsB) {
            if (relativePathsA.contains(relativePathB)) {
                result.append(subPathUrl(rootDirForUrl, relativePathB));
            }
        }
        std::ranges::sort(result);
        return result;
    };

    if (categoryInfo.isEntireDir()) {
        return QFileInfo(categoryTargetDir.toLocalFile()).exists() ? QList<QUrl>{categoryTargetDir} : QList<QUrl>{};
    } else {
        return intersectionAsUrls(m_availableRestoreSourcePaths.value(categoryInfo.category),
                                  m_availableBackupSourcePaths.value(categoryInfo.category),
                                  categoryTargetDir);
    }
}

void SafeModeBackupRestore::updateConflicts()
{
    for (const auto &info : m_categoryInfo) {
        m_backupCategories->setConflictingPaths(info.category, conflictingPathsForCategory(info, QUrl::fromLocalFile(info.backupCategoryRoot)));
        m_restoreCategories->setConflictingPaths(info.category, conflictingPathsForCategory(info, QUrl::fromLocalFile(info.origDirRoot)));
    }
}

void SafeModeBackupRestore::updateAvailableCategories()
{
    for (const auto &info : m_categoryInfo) {
        auto &sources = m_availableBackupSourcePaths[info.category];
        sources = info.existingSourcePaths(info.origDirRoot);
        m_backupCategories->setAvailable(info.category, !sources.isEmpty());
    }

    for (const auto &info : m_categoryInfo) {
        auto &sources = m_availableRestoreSourcePaths[info.category];
        sources = info.existingSourcePaths(info.backupCategoryRoot);
        m_restoreCategories->setAvailable(info.category, !sources.isEmpty());
    }

    updateConflicts();
}

bool SafeModeBackupRestore::prepareCopy(const CategoryInfo &info,
                                        const QSet<QString> &relativeSourcePaths,
                                        const QUrl &sourceRoot,
                                        const QUrl &targetRoot,
                                        SourceHandlingAfterCommit sourceHandling)
{
    if (relativeSourcePaths.isEmpty()) {
        return true;
    }
    if (!sourceRoot.isLocalFile() || !targetRoot.isLocalFile()) {
        qCWarning(WELCOME_LOG) << "Could not prepare customization copy - invalid source or target directory:" << sourceRoot << targetRoot;
        return false;
    }

    CategoryCopyState copy;
    copy.category = info.category;
    copy.isEntireDir = info.isEntireDir();
    copy.sourceRoot = sourceRoot;
    copy.targetRoot = targetRoot;
    copy.relativeSourcePaths = relativeSourcePaths;
    copy.sourceHandling = sourceHandling;
    m_categoryCopies.push_back(std::move(copy));
    return true;
}

bool SafeModeBackupRestore::moveCustomizationsToBackupDir(KJob *previousJob)
{
    if (previousJob && previousJob->error()) {
        return false;
    }

    if (!m_backupDir.isLocalFile()) {
        qCWarning(WELCOME_LOG) << "Didn't move customization dirs - invalid backup directory:" << m_backupDir;
        return false;
    }

    QFileInfo backupDirInfo(m_backupDir.toLocalFile());
    if (!backupDirInfo.exists()) {
        auto createBackupDirJob = KIO::mkpath(m_backupDir);
        QObject::connect(createBackupDirJob, &KJob::result, this, &SafeModeBackupRestore::moveCustomizationsToBackupDir);
        createBackupDirJob->start();
        return true;
    } else if (!backupDirInfo.isDir()) {
        qCWarning(WELCOME_LOG) << "Didn't move customization dirs - backup directory exists but is not a directory:" << m_backupDir;
        return false;
    }
    updateAvailableCategories();

    m_categoryCopies.clear();
    m_categoryCopies.reserve(m_categoryInfo.size());

    for (const auto &info : m_categoryInfo) {
        const QSet<QString> &relativeSourcePaths = m_availableBackupSourcePaths.value(info.category);
        if (relativeSourcePaths.isEmpty()) {
            continue;
        }
        if (!prepareCopy(info,
                         relativeSourcePaths,
                         QUrl::fromLocalFile(info.origDirRoot),
                         QUrl::fromLocalFile(info.backupCategoryRoot),
                         SourceHandlingAfterCommit::Delete)) {
            m_categoryCopies.clear();
            return false;
        }
    }

    std::vector<CategoryCopyState> copies = std::move(m_categoryCopies);
    m_categoryCopies = {};
    return startCopyOperation(std::move(copies), m_backupCategories, m_restoreCategories);
}

bool SafeModeBackupRestore::restoreCustomizationsFromBackupDir()
{
    if (!m_backupDir.isLocalFile()) {
        qCWarning(WELCOME_LOG) << "Didn't restore customization dirs - invalid backup directory:" << m_backupDir;
        return false;
    }

    QDir backupDir(m_backupDir.toLocalFile());
    if (!backupDir.exists()) {
        qCWarning(WELCOME_LOG) << "Didn't restore customization dirs - backup directory is not a directory:" << m_backupDir;
        return false;
    }
    updateAvailableCategories();

    m_categoryCopies.clear();
    m_categoryCopies.reserve(m_categoryInfo.size());

    for (const auto &info : m_categoryInfo) {
        const QSet<QString> &relativeSourcePaths = m_availableRestoreSourcePaths.value(info.category);
        if (relativeSourcePaths.isEmpty()) {
            continue;
        }
        if (!prepareCopy(info,
                         relativeSourcePaths,
                         QUrl::fromLocalFile(info.backupCategoryRoot),
                         QUrl::fromLocalFile(info.origDirRoot),
                         SourceHandlingAfterCommit::DeleteAndPruneEmptyDirs)) {
            m_categoryCopies.clear();
            return false;
        }
    }

    std::vector<CategoryCopyState> copies = std::move(m_categoryCopies);
    m_categoryCopies = {};
    return startCopyOperation(std::move(copies), m_restoreCategories, m_backupCategories);
}

bool SafeModeBackupRestore::startCopyOperation(std::vector<CategoryCopyState> copies, CategoryModel *model, CategoryModel *oppositeModel)
{
    if (copies.empty()) {
        qCWarning(WELCOME_LOG) << "No customization categories with source files were selected";
        return false;
    }

    m_copyOperation = std::make_unique<CategoryCopyOperation>(std::move(copies));
    CategoryCopyOperation *operation = m_copyOperation.get();

    QObject::connect(operation, &CategoryCopyOperation::categoryFinished, this, [model, oppositeModel](Category category, bool successful) {
        model->setSuccessful(category, successful);
        if (successful) {
            oppositeModel->setAvailable(category, true);
        }
    });
    QObject::connect(operation, &CategoryCopyOperation::finished, this, [this](bool successful) {
        qCDebug(WELCOME_LOG) << "CategoryCopyOperation finished, successful:" << successful;
        if (!successful) {
            qCWarning(WELCOME_LOG) << "Could not complete customization copy operation";
        }
        updateAvailableCategories();
        m_copyOperation.release()->deleteLater(); // make sure any leftover temp directories get cleaned up right away
    });

    if (!operation->prepare()) {
        m_copyOperation.reset();
        return false;
    }

    operation->start();
    return true;
}

void SafeModeBackupRestore::openBackupDir()
{
    auto job = new KIO::OpenUrlJob(m_backupDir);
    QObject::connect(job, &KJob::result, this, [](KJob *openJob) {
        if (openJob->error()) {
            qCWarning(WELCOME_LOG) << "Could not open backup dir:" << openJob->errorString();
        }
    });
    job->start();
}

#include "moc_safemodebackuprestore.cpp"
