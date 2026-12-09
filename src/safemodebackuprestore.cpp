/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "safemodebackuprestore.h"

#include <KDirWatch>
#include <KIO/MkpathJob>
#include <KIO/OpenFileManagerWindowJob>
#include <KIO/OpenUrlJob>
#include <KJob>
#include <KLocalizedString>

#include <QDateTime>
#include <QDir>
#include <QDirListing>
#include <QFileInfo>
#include <QScopeGuard>
#include <QTextStream>

#include <algorithm>

#include "safemodebackupcategories.h"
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

bool isSameOrInside(const QString &path, const QString &containingDir)
{
    if (path.isEmpty() || containingDir.isEmpty()) {
        return false;
    }
    if (path == containingDir) {
        return true;
    }
    return path.startsWith(containingDir.endsWith(u'/') ? containingDir : (containingDir + u"/"_s));
}
} // anonymous namespace

SafeModeBackupRestore::SafeModeBackupRestore(const QString &homeDir, QObject *parent)
    : QObject(parent)
    , m_backupDir(homeDir.isEmpty() ? QUrl() : QUrl::fromLocalFile(homeDir + "/Customizations Backup"_L1))
    , m_categoryTree(SafeModeBackup::makeCategoryTree(homeDir))
    , m_backupCategories(new CategoryModel(m_categoryTree, Operation::Backup, this))
    , m_restoreCategories(new CategoryModel(m_categoryTree, Operation::Restore, this))
    , m_origDirWatch(new KDirWatch(this))
    , m_backupDirWatch(new KDirWatch(this))
{
    updateBackupCategoryRoots();

    // watch the user's original XDG home directories (plus selected subdirectories)
    QObject::connect(m_origDirWatch, &KDirWatch::created, this, &SafeModeBackupRestore::updateAvailableCategories);
    QObject::connect(m_origDirWatch, &KDirWatch::deleted, this, &SafeModeBackupRestore::updateAvailableCategories);
    QObject::connect(m_origDirWatch, &KDirWatch::dirty, this, &SafeModeBackupRestore::updateAvailableCategories);

    // inside the selected backup directory, watch directories for each backup category (plus selected subdirectories)
    QObject::connect(m_backupDirWatch, &KDirWatch::created, this, &SafeModeBackupRestore::updateAvailableCategories);
    QObject::connect(m_backupDirWatch, &KDirWatch::deleted, this, &SafeModeBackupRestore::updateAvailableCategories);
    QObject::connect(m_backupDirWatch, &KDirWatch::dirty, this, &SafeModeBackupRestore::updateAvailableCategories);

    activateDirWatches();

    // set sensible selections based on available sources that were initialized by activateDirWatches()
    m_backupCategories->selectDefaultCategories();
    m_restoreCategories->selectDefaultCategories();
}

SafeModeBackupRestore::~SafeModeBackupRestore()
{
}

bool SafeModeBackupRestore::isBackupDirAllowed(const QUrl &dir) const
{
    if (!dir.isLocalFile()) {
        return false;
    }

    return std::ranges::none_of(m_categoryTree.categories, [backupDir = QDir::cleanPath(dir.toLocalFile())](const CategoryInfo &info) {
        const QString sourceRoot = QDir::cleanPath(info.origDirRoot);
        return isSameOrInside(backupDir, sourceRoot) || isSameOrInside(sourceRoot, backupDir);
    });
}

void SafeModeBackupRestore::setBackupDir(const QUrl &dir)
{
    if (m_isOperating || m_backupDir == dir) {
        return;
    }
    if (!isBackupDirAllowed(dir)) {
        qCWarning(WELCOME_LOG) << "Not setting backup directory - must be located where it can't overlap customization folders:" << dir;
        return;
    }
    resetSuccessfulBackupCategories();
    resetSuccessfulRestoreCategories();

    suspendDirWatches();
    m_backupDir = dir;
    updateBackupCategoryRoots();
    activateDirWatches();
    Q_EMIT backupDirChanged();
}

QUrl SafeModeBackupRestore::backupDir() const
{
    return m_backupDir;
}

void SafeModeBackupRestore::updateBackupCategoryRoots()
{
    for (auto &info : m_categoryTree.categories) {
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
    if (m_isOperating) {
        return;
    }
    resetUserLog();
    m_backupCategories->resetCategoryResults();
}

void SafeModeBackupRestore::resetSuccessfulRestoreCategories()
{
    if (m_isOperating) {
        return;
    }
    resetUserLog();
    m_restoreCategories->resetCategoryResults();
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
    for (const auto &info : m_categoryTree.categories) {
        m_backupCategories->setCategoryConflictingPaths(info.category, conflictingPathsForCategory(info, QUrl::fromLocalFile(info.backupCategoryRoot)));
        m_restoreCategories->setCategoryConflictingPaths(info.category, conflictingPathsForCategory(info, QUrl::fromLocalFile(info.origDirRoot)));
    }
}

void SafeModeBackupRestore::updateAvailableCategories()
{
    for (const auto &info : m_categoryTree.categories) {
        auto &sources = m_availableBackupSourcePaths[info.category];
        sources = info.existingSourcePaths(info.origDirRoot);
        m_backupCategories->setCategoryAvailable(info.category, !sources.isEmpty());
    }

    for (const auto &info : m_categoryTree.categories) {
        auto &sources = m_availableRestoreSourcePaths[info.category];
        sources = info.existingSourcePaths(info.backupCategoryRoot);
        m_restoreCategories->setCategoryAvailable(info.category, !sources.isEmpty());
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
    if (m_isOperating && !previousJob) {
        return false;
    }
    auto operatingGuard = qScopeGuard([this] {
        setOperating(false);
    });

    if (previousJob && previousJob->error()) {
        return false;
    }
    setOperating(true);

    if (!m_backupDir.isLocalFile()) {
        qCWarning(WELCOME_LOG) << "Didn't move customization dirs - invalid backup directory:" << m_backupDir;
        return false;
    }

    QFileInfo backupDirInfo(m_backupDir.toLocalFile());
    if (!backupDirInfo.exists()) {
        auto createBackupDirJob = KIO::mkpath(m_backupDir);
        QObject::connect(createBackupDirJob, &KJob::result, this, &SafeModeBackupRestore::moveCustomizationsToBackupDir);
        createBackupDirJob->start();
        operatingGuard.dismiss();
        return true;
    } else if (!backupDirInfo.isDir()) {
        qCWarning(WELCOME_LOG) << "Didn't move customization dirs - backup directory exists but is not a directory:" << m_backupDir;
        return false;
    }
    updateAvailableCategories();

    QDir backupDir(backupDirInfo.filePath());

    resetUserLog(backupDir.filePath(QDateTime::currentDateTime().toString(u"yyyy-MM-dd hhmm.ss 'Customizations Backup Log.txt'")));

    userLog(MessageType::Intention,
            i18nc("@info:status restore log - %1 is a folder path", "Resetting customizations and creating backup in `%1`", backupDir.path()));
    userLog(MessageType::CosmeticSpacing, "=====\n"_L1);

    m_categoryCopies.clear();
    m_categoryCopies.reserve(m_categoryTree.categories.size());

    m_backupCategories->resetCategoryResultsOf({Result::Failed});

    for (const auto &info : m_categoryTree.categories) {
        if (!m_backupCategories->isCategorySelected(info.category)) {
            continue;
        }

        userLog(MessageType::Intention,
                i18nc("@info:status backup log - %1 is a backup category, %2 is a folder path",
                      "%1: Backing up files to `%2`",
                      info.logTitle,
                      info.backupCategoryRoot));

        const QSet<QString> &relativeSourcePaths = m_availableBackupSourcePaths.value(info.category);

        if (!prepareCopy(info,
                         relativeSourcePaths,
                         QUrl::fromLocalFile(info.origDirRoot),
                         QUrl::fromLocalFile(info.backupCategoryRoot),
                         SourceHandlingAfterCommit::Delete)) {
            m_backupCategories->setCategoryResult(info.category, Result::Failed);
            m_categoryCopies.clear();
            return false;
        }
    }

    userLog(MessageType::CosmeticSpacing, ""_L1);

    std::vector<CategoryCopyState> copies = std::move(m_categoryCopies);
    m_categoryCopies = {};
    operatingGuard.dismiss();
    return startCopyOperation(std::move(copies), Operation::Backup, m_backupCategories, m_restoreCategories);
}

bool SafeModeBackupRestore::restoreCustomizationsFromBackupDir()
{
    if (m_isOperating) {
        return false;
    }

    if (!m_backupDir.isLocalFile()) {
        qCWarning(WELCOME_LOG) << "Didn't restore customization dirs - invalid backup directory:" << m_backupDir;
        return false;
    }

    QDir backupDir(m_backupDir.toLocalFile());
    if (!backupDir.exists()) {
        qCWarning(WELCOME_LOG) << "Didn't restore customization dirs - backup directory is not a directory:" << m_backupDir;
        return false;
    }

    auto operatingGuard = qScopeGuard([this] {
        setOperating(false);
    });
    setOperating(true);

    updateAvailableCategories();

    resetUserLog(backupDir.filePath(QDateTime::currentDateTime().toString(u"yyyy-MM-dd hhmm.ss 'Customizations Restore Log.txt'")));

    userLog(MessageType::Intention, i18nc("@info:status restore log - %1 is a folder path", "Restoring customizations backup from `%1`", backupDir.path()));
    userLog(MessageType::CosmeticSpacing, "=====\n"_L1);

    m_categoryCopies.clear();
    m_categoryCopies.reserve(m_categoryTree.categories.size());

    m_restoreCategories->resetCategoryResultsOf({Result::Failed});

    for (const auto &info : m_categoryTree.categories) {
        if (!m_restoreCategories->isCategorySelected(info.category)) {
            continue;
        }

        userLog(MessageType::Intention,
                i18nc("@info:status restore log - %1 is a backup category, %2 is a folder path",
                      "%1: Restoring backup files from `%2`",
                      info.logTitle,
                      info.backupCategoryRoot));

        const QSet<QString> &relativeSourcePaths = m_availableRestoreSourcePaths.value(info.category);

        if (!prepareCopy(info,
                         relativeSourcePaths,
                         QUrl::fromLocalFile(info.backupCategoryRoot),
                         QUrl::fromLocalFile(info.origDirRoot),
                         SourceHandlingAfterCommit::DeleteAndPruneEmptyDirs)) {
            m_restoreCategories->setCategoryResult(info.category, Result::Failed);
            m_categoryCopies.clear();
            return false;
        }
    }

    userLog(MessageType::CosmeticSpacing, ""_L1);

    std::vector<CategoryCopyState> copies = std::move(m_categoryCopies);
    m_categoryCopies = {};
    operatingGuard.dismiss();
    return startCopyOperation(std::move(copies), Operation::Restore, m_restoreCategories, m_backupCategories);
}

bool SafeModeBackupRestore::startCopyOperation(std::vector<CategoryCopyState> copies, Operation operation, CategoryModel *model, CategoryModel *oppositeModel)
{
    if (copies.empty()) {
        userLog(MessageType::Error, i18nc("@info:status backup/restore log", "No customization categories were selected; nothing to do."));
        setOperating(false);
        return false;
    }

    for (const auto &copy : copies) {
        model->setCategoryResult(copy.category, Result::Operating);
    }

    m_copyOperation = std::make_unique<CategoryCopyOperation>(std::move(copies));
    CategoryCopyOperation *copyOperation = m_copyOperation.get();

    QObject::connect(copyOperation, &CategoryCopyOperation::categoryFinished, this, [this, operation, model, oppositeModel](Category category, bool success) {
        model->setCategoryResult(category, success ? Result::Succeeded : Result::Failed);

        if (success) {
            oppositeModel->setCategoryAvailable(category, true);

            // Pre-select for restoring, in case the user wants to move it back right away.
            oppositeModel->setCategorySelected(category, true);

            const auto *info = categoryInfoFor(category);
            const QString categoryTitle = info ? info->logTitle : "<error>"_L1;

            switch (operation) {
            case Operation::Backup:
                userLog(MessageType::Progress,
                        i18nc("@info:status successful backup/restore log - %1 is a backup category", "%1: Successfully reset and backed up.", categoryTitle));
                break;
            case Operation::Restore:
                userLog(MessageType::Progress,
                        i18nc("@info:status successful backup/restore log - %1 is a backup category", "%1: Successfully restored.", categoryTitle));
                break;
            }
        }
    });
    QObject::connect(copyOperation, &CategoryCopyOperation::categoryError, this, [this](Category category, const QString &errorString) {
        const auto *info = categoryInfoFor(category);
        const QString categoryTitle = info ? info->logTitle : "<error>"_L1;
        userLog(MessageType::Error,
                i18nc("@info:status backup/restore log error - %1 is a backup category, %2 is the error message", "%1: %2", categoryTitle, errorString));
    });
    QObject::connect(copyOperation, &CategoryCopyOperation::finished, this, [this, operation, model, copyOperation](bool successful) {
        qCDebug(WELCOME_LOG) << "CategoryCopyOperation finished, successful:" << successful;

        // Any category that still has an Operating result didn't report back. Reset it to NotAttempted.
        model->resetCategoryResultsOf({Result::Operating});

        userLog(MessageType::CosmeticSpacing, ""_L1);

        const bool isBackup = operation == Operation::Backup;
        if (successful) {
            userLog(MessageType::Progress,
                    isBackup ? i18nc("@info:status backup log", "Customizations were successfully backed up.")
                             : i18nc("@info:status restore log", "Customizations were successfully restored."));
        } else {
            qCWarning(WELCOME_LOG) << "Could not complete customization copy operation";
            userLog(MessageType::Error,
                    isBackup ? i18nc("@info:status backup log", "Errors encountered while backing up customizations, see above.")
                             : i18nc("@info:status restore log", "Errors encountered while restoring customizations, see above."));
        }

        appendCopySummaryToLog(copyOperation->summaries(), operation);

        activateDirWatches();
        setOperating(false);
        m_copyOperation.release()->deleteLater(); // make sure any leftover temp directories get cleaned up right away
    });

    suspendDirWatches();

    if (!copyOperation->prepare()) {
        model->resetCategoryResultsOf({Result::Operating});
        userLog(MessageType::Error,
                i18nc("@info:status backup/restore log error", "Could not prepare temporary directories for the backup/restore operation."));
        m_copyOperation.reset();
        activateDirWatches();
        setOperating(false);
        return false;
    }

    copyOperation->start();
    return true;
}

void SafeModeBackupRestore::appendCopySummaryToLog(const QList<CategoryCopySummary> &summaries, Operation operation)
{
    if (summaries.isEmpty()) {
        return;
    }

    const bool isBackup = operation == Operation::Backup;
    const QString notMovedLabel = isBackup ? i18nc("@info:status backup log", "Not backed up:") : i18nc("@info:status restore log", "Not restored:");
    const QString movedLabel = isBackup ? i18nc("@info:status backup log", "Backed up:") : i18nc("@info:status restore log", "Restored:");
    const QString notMovedEntireDirStatus = isBackup ? i18nc("@info:status backup log", "Not backed up.") : i18nc("@info:status restore log", "Not restored.");
    const QString movedEntireDirStatus =
        isBackup ? i18nc("@info:status backup log", "Backed up whole directory.") : i18nc("@info:status restore log", "Restored whole directory.");

    userLog(MessageType::CosmeticSpacing, ""_L1);
    userLog(MessageType::DetailedReport, i18nc("@info:status backup/restore log", "File details:"));

    const auto logRelativePaths = [this](const QString &label, const QStringList &relativePaths, const QString &iconEmoji) {
        userLog(MessageType::DetailedReport, u"  "_s + label);
        for (const QString &path : relativePaths) {
            userLog(MessageType::DetailedReport, u"    %1 ./%2"_s.arg(iconEmoji, path));
        }
    };
    const auto logSummary = [&, this](const CategoryCopySummary &summary) {
        const auto *info = categoryInfoFor(summary.category);
        if (!info) {
            return;
        }
        const QString sourceRoot = isBackup ? info->origDirRoot : info->backupCategoryRoot;
        const QString targetRoot = isBackup ? info->backupCategoryRoot : info->origDirRoot;

        userLog(MessageType::CosmeticSpacing, ""_L1);
        userLog(MessageType::DetailedReport, info->logTitle);
        userLog(MessageType::DetailedReport, u"  "_s + i18nc("@info:status backup/restore log - %1 is a folder path", "Source: `%1`", sourceRoot));
        userLog(MessageType::DetailedReport, u"  "_s + i18nc("@info:status backup/restore log - %1 is a folder path", "Target: `%1`", targetRoot));

        if (!summary.notMovedRelativePaths.isEmpty()) {
            logRelativePaths(notMovedLabel, summary.notMovedRelativePaths, u"🗙"_s);
        }
        if (!summary.movedRelativePaths.isEmpty()) {
            logRelativePaths(movedLabel, summary.movedRelativePaths, u"✓"_s);
        }
        if (summary.notMovedRelativePaths.isEmpty() && summary.movedRelativePaths.isEmpty()) {
            userLog(MessageType::DetailedReport,
                    u"  %1 %2"_s.arg(summary.wasCommitted ? u"✓"_s : u"🗙"_s, summary.wasCommitted ? movedEntireDirStatus : notMovedEntireDirStatus));
        }
    };

    // Log categories that were not fully committed first, those are most actionable.
    for (const CategoryCopySummary &summary : summaries) {
        if (!summary.wasCommitted) {
            logSummary(summary);
        }
    }
    for (const CategoryCopySummary &summary : summaries) {
        if (summary.wasCommitted) {
            logSummary(summary);
        }
    }
}

const CategoryInfo *SafeModeBackupRestore::categoryInfoFor(Category category) const
{
    for (const auto &info : m_categoryTree.categories) {
        if (info.category == category) {
            return &info;
        }
    }
    return nullptr;
}

void SafeModeBackupRestore::userLog(MessageType msgType, const QString &msg)
{
    if (m_userLogFile.isOpen()) {
        QTextStream out(&m_userLogFile);

        if (msgType == MessageType::Error) {
            out << "🗙 ";
        } else if (msgType == MessageType::Warning) {
            out << "❗ ";
        } else if (msgType == MessageType::Progress) {
            out << "✓ ";
        }

        out << msg << "\n";

        if (msgType == MessageType::Error) {
            qCCritical(WELCOME_LOG) << msg;
            if (!m_hasUserLogError) {
                m_hasUserLogError = true;
                Q_EMIT userLogErrorChanged();
            }
        } else if (msgType != MessageType::CosmeticSpacing) {
            qCInfo(WELCOME_LOG) << msg;
        }
    }
}

void SafeModeBackupRestore::resetUserLog(const QString &filepath)
{
    if (m_hasUserLogError) {
        m_hasUserLogError = false;
        Q_EMIT userLogErrorChanged();
    }

    if (m_userLogFile.isOpen()) {
        m_userLogFile.close();
    }

    if (!filepath.isEmpty()) {
        m_userLogFile.setFileName(filepath);

        if (!m_userLogFile.open(QIODeviceBase::Append | QIODevice::Text)) {
            m_hasUserLogError = true;
            Q_EMIT userLogErrorChanged();
            return;
        }
    }
}

bool SafeModeBackupRestore::hasUserLogError() const
{
    return m_hasUserLogError;
}

bool SafeModeBackupRestore::isOperating() const
{
    return m_isOperating;
}

void SafeModeBackupRestore::setOperating(bool operating)
{
    if (m_isOperating == operating) {
        return;
    }
    m_isOperating = operating;
    Q_EMIT isOperatingChanged();
}

void SafeModeBackupRestore::openUserLog()
{
    auto job = new KIO::OpenUrlJob(QUrl::fromLocalFile(m_userLogFile.fileName()));
    QObject::connect(job, &KJob::result, this, [this](KJob *openJob) {
        if (openJob->error()) {
            qCWarning(WELCOME_LOG) << openJob->errorString();
        }
    });
    job->start();
}

void SafeModeBackupRestore::openBackupDirWithHighlightedUserLog()
{
    auto job = KIO::highlightInFileManager({QUrl::fromLocalFile(m_userLogFile.fileName())});
    QObject::connect(job, &KJob::result, this, [this, fileName = m_userLogFile.fileName()](KJob *openJob) {
        if (openJob->error()) {
            qCWarning(WELCOME_LOG) << "Could not open backup dir (with user log" << fileName << "highlighted):" << openJob->errorString();
        }
    });
    // highlightInFileManager() starts the job automatically
}

static void collectWatchDirsForSource(const CategoryInfo &info, const QString &categorySourceDir, QSet<QString> &watchDirs)
{
    if (categorySourceDir.isEmpty()) {
        return;
    }

    const QSet<QString> knownPaths = info.knownRelativePaths();

    if (info.isEntireDir() || knownPaths.isEmpty()) {
        watchDirs.insert(categorySourceDir);
    } else {
        for (const QString &relPath : knownPaths) {
            const QString absolutePath = subPath(categorySourceDir, relPath);
            watchDirs.insert(QFileInfo(absolutePath).path());
        }
    }
}

static void collectWatchDirsForTarget(const CategoryInfo &info,
                                      const QString &categoryTargetDir,
                                      QSet<QString> &targetWatchDirs,
                                      const QString &categorySourceDir,
                                      QSet<QString> &sourceWatchDirs)
{
    using F = QDirListing::IteratorFlag;

    if (categoryTargetDir.isEmpty()) {
        return;
    }

    targetWatchDirs.insert(categoryTargetDir);

    if (info.isEntireDir()) {
        return;
    }

    // We want to detect when a source file can't be moved due to the corresponding target path already existing.
    // Watch directories that exist inside the target directory and *may* include files on the source side.
    QStringList recursedDirs{categoryTargetDir};
    QStringList nextRecursedDirs;

    while (!recursedDirs.isEmpty()) {
        nextRecursedDirs.clear();

        for (const auto &dir : recursedDirs) {
            for (const QDirListing::DirEntry &entry : QDirListing(dir, F::DirsOnly | F::IncludeHidden)) {
                const QString relativeDir = QDir(categoryTargetDir).relativeFilePath(entry.filePath());

                if (info.containsPartsOfRelativeDir(relativeDir)) {
                    targetWatchDirs.insert(entry.filePath());
                    nextRecursedDirs.append(entry.filePath());

                    if (!categorySourceDir.isEmpty()) {
                        const QString correspondingSourcePath = subPath(categorySourceDir, relativeDir);
                        sourceWatchDirs.insert(correspondingSourcePath);
                    }
                }
            }
        }
        recursedDirs = nextRecursedDirs;
    }
}

void SafeModeBackupRestore::activateDirWatches()
{
    QSet<QString> origDirWatches;
    QSet<QString> backupSubDirWatches;

    for (const auto &info : m_categoryTree.categories) {
        QString backupSubDir = info.backupCategoryRoot;

        collectWatchDirsForSource(info, info.origDirRoot, origDirWatches);
        collectWatchDirsForTarget(info, backupSubDir, backupSubDirWatches, info.origDirRoot, origDirWatches);
        collectWatchDirsForSource(info, backupSubDir, backupSubDirWatches);
        collectWatchDirsForTarget(info, info.origDirRoot, origDirWatches, backupSubDir, backupSubDirWatches);
    }

    m_origDirWatches = origDirWatches;
    for (const QString &dir : m_origDirWatches) {
        m_origDirWatch->addDir(dir);
    }

    m_backupDirWatches = backupSubDirWatches;
    for (const QString &dir : m_backupDirWatches) {
        m_backupDirWatch->addDir(dir);
    }

    updateAvailableCategories();
}

void SafeModeBackupRestore::suspendDirWatches()
{
    for (const auto &dir : m_origDirWatches) {
        m_origDirWatch->removeDir(dir);
    }
    m_origDirWatches.clear();

    for (const auto &dir : m_backupDirWatches) {
        m_backupDirWatch->removeDir(dir);
    }
    m_backupDirWatches.clear();
}
#include "moc_safemodebackuprestore.cpp"
