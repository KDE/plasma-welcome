/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#include "safemodebackupcopy.h"

#include <KCompositeJob>
#include <KIO/CopyJob>
#include <KIO/DeleteJob>
#include <KIO/JobUiDelegate>
#include <KIO/JobUiDelegateFactory>
#include <KJob>
#include <KJobUiDelegate>
#include <KLocalizedString>

#include <QDir>
#include <QDirListing>
#include <QFileInfo>
#include <QList>
#include <QStringList>
#include <QTemporaryDir>

#include <algorithm> // std::ranges::sort
#include <ranges> // std::views::enumerate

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

class SequentialCompositeJob : public KCompositeJob
{
    Q_OBJECT

public:
    bool addSubjob(KJob *job) override; // original addSubjob() is protected, so we can't use it directly
    void start() override;
    QString errorString() const override;

    void setAbortOnError(bool abortOnError);

public Q_SLOTS:
    void setSubJobError(const KJob *subjob, const QString &customString = QString());

protected Q_SLOTS:
    void slotResult(KJob *job) override;

private:
    bool m_abortOnError = true;
};

bool SequentialCompositeJob::addSubjob(KJob *job)
{
    return KCompositeJob::addSubjob(job);
}

void SequentialCompositeJob::start()
{
    if (hasSubjobs()) {
        subjobs().first()->start();
    } else {
        emitResult();
    }
}

QString SequentialCompositeJob::errorString() const
{
    return errorText();
}

void SequentialCompositeJob::setAbortOnError(bool shouldAbort)
{
    m_abortOnError = shouldAbort;
}

void SequentialCompositeJob::setSubJobError(const KJob *subjob, const QString &customString)
{
    if (error()) {
        // Store only the first set error.
        // A subjob can choose to set it first with a custom string, before slotResult() gets to it.
        return;
    }
    setError(subjob->error());
    setErrorText(customString.isEmpty() ? subjob->errorString() : customString);
}

void SequentialCompositeJob::slotResult(KJob *job)
{
    if (job->error()) {
        setSubJobError(job);

        if (m_abortOnError) {
            emitResult();
            return;
        }
    }
    removeSubjob(job);
    start(); // a.k.a. continue/finish
}

void addCopySubJob(SequentialCompositeJob *compositeJob, const QUrl &source, const QUrl &target)
{
    std::unique_ptr<KJob> copyJob(KIO::copyAs(source, target));

    QObject::connect(copyJob.get(), &KJob::infoMessage, compositeJob, &KJob::infoMessage);
    QObject::connect(copyJob.get(), &KJob::result, compositeJob, [compositeJob](KJob *copyJob) {
        if (copyJob->error()) {
            compositeJob->setSubJobError(copyJob);
        }
    });

    compositeJob->addSubjob(copyJob.release());
}

void addDeleteSubJob(SequentialCompositeJob *compositeJob, const QUrl &url)
{
    std::unique_ptr<KJob> deleteJob(KIO::del(url));

    QObject::connect(deleteJob.get(), &KJob::infoMessage, compositeJob, &KJob::infoMessage);
    QObject::connect(deleteJob.get(), &KJob::result, compositeJob, [compositeJob](KJob *deleteJob) {
        if (deleteJob->error()) {
            compositeJob->setSubJobError(deleteJob);
        }
    });

    compositeJob->addSubjob(deleteJob.release());
}

bool filesExistInTemporaryDirectory(const QString &path)
{
    const QDir dir(path);
    return dir.exists() && !dir.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot).isEmpty();
}

QStringList relativeFilesInDirectory(const QString &rootPath)
{
    QStringList files;
    if (rootPath.isEmpty() || !QFileInfo(rootPath).isDir()) {
        return files;
    }

    using F = QDirListing::IteratorFlag;
    const auto flags = F::FilesOnly | F::Recursive | F::IncludeHidden | F::IncludeBrokenSymlinks;
    for (const QDirListing::DirEntry &entry : QDirListing(rootPath, flags)) {
        files.append(QDir(rootPath).relativeFilePath(entry.filePath()));
    }

    files.sort();
    return files;
}

void insertParentDirs(const QString &sourceRoot, const QString &relativePath, QSet<QString> &dirs)
{
    if (sourceRoot.isEmpty()) {
        return;
    }
    dirs.insert(sourceRoot);

    QString relativeDir = QFileInfo(relativePath).path();
    while (!relativeDir.isEmpty() && relativeDir != u"."_s) {
        const QString absoluteDir = subPath(sourceRoot, relativeDir);
        if (dirs.contains(absoluteDir)) {
            // This directory and all of its ancestors are already queued.
            break;
        }
        dirs.insert(absoluteDir);
        relativeDir = QFileInfo(relativeDir).path();
    }
}
} // anonymous namespace

CategoryCopyOperation::CategoryCopyOperation(std::vector<CategoryCopyState> copies, QObject *parent)
    : QObject(parent)
    , m_copyStates(std::move(copies))
{
    m_summaries.reserve(m_copyStates.size());
    for (const CategoryCopyState &copy : m_copyStates) {
        m_summaries.emplace_back();
        m_summaries.last().category = copy.category;
    }
}

CategoryCopyOperation::~CategoryCopyOperation()
{
    cleanupCopies();
}

QList<CategoryCopySummary> CategoryCopyOperation::summaries() const
{
    return m_summaries;
}

bool CategoryCopyOperation::prepare()
{
    for (CategoryCopyState &copy : m_copyStates) {
        const QString targetRootPath = copy.targetRoot.toLocalFile();
        const QString targetRootParentPath = QFileInfo(targetRootPath).absolutePath();

        if (targetRootParentPath.isEmpty() || !QDir().mkpath(targetRootParentPath)) {
            qCWarning(WELCOME_LOG) << "Could not create target parent directory:" << targetRootParentPath;
            cleanupCopies();
            return false;
        }

        QTemporaryDir tempTargetRootParent(targetRootParentPath + "/.plasma-welcome-XXXXXX"_L1);
        if (!tempTargetRootParent.isValid()) {
            qCWarning(WELCOME_LOG) << "Could not create temporary target directory in:" << targetRootParentPath;
            cleanupCopies();
            return false;
        }
        tempTargetRootParent.setAutoRemove(false);

        const QString tempTargetRootPath = tempTargetRootParent.filePath(QFileInfo(targetRootPath).fileName());
        if (!copy.isEntireDir) {
            if (!QDir().mkpath(tempTargetRootPath)) {
                qCWarning(WELCOME_LOG) << "Could not create temporary target directory:" << tempTargetRootPath;
                QDir(tempTargetRootParent.path()).removeRecursively();
                cleanupCopies();
                return false;
            }

            for (const QString &relativePath : copy.relativeSourcePaths) {
                const QString tempTargetParent = QFileInfo(QDir(tempTargetRootPath).filePath(relativePath)).absolutePath();
                if (!QDir().mkpath(tempTargetParent)) {
                    qCWarning(WELCOME_LOG) << "Could not create temporary target parent directory:" << tempTargetParent;
                    QDir(tempTargetRootParent.path()).removeRecursively();
                    cleanupCopies();
                    return false;
                }
            }
        }

        copy.tempTargetRoot = QUrl::fromLocalFile(tempTargetRootPath);
        copy.tempTargetRootParentPath = tempTargetRootParent.path();
    }

    return true;
}

void CategoryCopyOperation::start()
{
    startCopyPhase();
}

void CategoryCopyOperation::startCopyPhase()
{
    auto compositeJob = std::make_unique<SequentialCompositeJob>();
    SequentialCompositeJob *compositeJobPtr = compositeJob.get();

    qCDebug(WELCOME_LOG) << "CategoryCopyOperation: Starting copy phase for" << m_copyStates.size() << "categories";

    for (const CategoryCopyState &copy : m_copyStates) {
        auto categoryJob = std::make_unique<SequentialCompositeJob>();

        if (copy.isEntireDir) {
            addCopySubJob(categoryJob.get(), copy.sourceRoot, copy.tempTargetRoot);
        } else {
            for (const QString &relativePath : copy.relativeSourcePaths) {
                addCopySubJob(categoryJob.get(), subPathUrl(copy.sourceRoot, relativePath), subPathUrl(copy.tempTargetRoot, relativePath));
            }
        }

        QObject::connect(categoryJob.get(), &KJob::result, this, [this, category = copy.category](KJob *job) {
            if (job->error()) {
                Q_EMIT categoryError(category, job->errorString());
                Q_EMIT categoryFinished(category, false);
            }
        });

        compositeJob->addSubjob(categoryJob.release());
    }

    QObject::connect(compositeJobPtr, &KJob::result, this, [this](KJob *job) {
        if (job->error()) {
            qCWarning(WELCOME_LOG) << "Could not stage customization files:" << job->errorString();
            cleanupCopies();
            Q_EMIT finished(false);
            return;
        }
        startCommitPhase();
    });

    compositeJob->start();
    compositeJob.release();
}

void CategoryCopyOperation::startCommitPhase()
{
    auto compositeJob = std::make_unique<SequentialCompositeJob>();
    compositeJob->setAbortOnError(false);
    SequentialCompositeJob *compositeJobPtr = compositeJob.get();

    qCDebug(WELCOME_LOG) << "CategoryCopyOperation: Starting commit phase for" << m_copyStates.size() << "categories";

    for (auto [i, copy] : m_copyStates | std::views::enumerate) {
        KIO::CopyJob *moveJob = KIO::moveAs(copy.tempTargetRoot, copy.targetRoot);
        moveJob->setWriteIntoExistingDirectories(true);

        if (KJobUiDelegate *delegate = KIO::createDefaultJobUiDelegate(KJobUiDelegate::AutoHandlingEnabled, nullptr)) {
            moveJob->setUiDelegate(delegate);
        }

        QObject::connect(moveJob, &KJob::infoMessage, compositeJobPtr, &KJob::infoMessage);
        QObject::connect(moveJob, &KJob::result, this, [this, i, category = copy.category](KJob *job) {
            CategoryCopyState &committedCopy = m_copyStates[i];
            CategoryCopySummary &summary = m_summaries[i];

            // If all files were moved out of tempTargetRoot, no files were skipped and we consider the commit successful.
            committedCopy.wasCommitted = !job->error() && !filesExistInTemporaryDirectory(committedCopy.tempTargetRoot.toLocalFile());
            summary.wasCommitted = committedCopy.wasCommitted;

            // Collect file listings for the log summary.
            const QStringList remainingFiles = relativeFilesInDirectory(committedCopy.tempTargetRoot.toLocalFile());
            for (const QString &relativePath : remainingFiles) {
                summary.notMovedRelativePaths.append(relativePath);
            }

            if (!committedCopy.isEntireDir) {
                QSet<QString> remainingPaths;
                for (const QString &relativePath : remainingFiles) {
                    remainingPaths.insert(relativePath);
                }

                const auto hasRemainingChild = [&remainingPaths](const QString &relativePath) {
                    return std::ranges::any_of(remainingPaths, [childPrefix = relativePath + '/'](const QString &remainingPath) {
                        return remainingPath.startsWith(childPrefix);
                    });
                };

                for (const QString &relativePath : committedCopy.relativeSourcePaths) {
                    if (!remainingPaths.contains(relativePath) && !hasRemainingChild(relativePath)) {
                        summary.movedRelativePaths.append(relativePath);
                    }
                }
            }

            summary.movedRelativePaths.sort();
            summary.notMovedRelativePaths.sort();

            if (!committedCopy.wasCommitted) {
                qCWarning(WELCOME_LOG) << "Could not fully commit temporary target directory:" << committedCopy.tempTargetRootParentPath;
                m_allSuccessful = false;
                Q_EMIT categoryError(category, job->error() ? job->errorString() : i18nc("@info:status backup/restore log error", "Some files were not moved"));
                Q_EMIT categoryFinished(category, false);
            }
        });
        QObject::connect(moveJob, &KJob::result, compositeJobPtr, [compositeJobPtr](KJob *job) {
            if (job->error()) {
                compositeJobPtr->setSubJobError(job);
            }
        });

        compositeJob->addSubjob(moveJob);
    }

    QObject::connect(compositeJobPtr, &KJob::result, this, [this] {
        startDeletePhase();
    });

    compositeJob->start();
    compositeJob.release();
}

void CategoryCopyOperation::startDeletePhase()
{
    auto compositeJob = std::make_unique<SequentialCompositeJob>();
    compositeJob->setAbortOnError(false);
    SequentialCompositeJob *compositeJobPtr = compositeJob.get();
    bool hasDeleteJobs = false;

    qCDebug(WELCOME_LOG) << "CategoryCopyOperation: Starting source deletion phase for" << m_copyStates.size() << "categories";

    for (auto [i, copy] : m_copyStates | std::views::enumerate) {
        if (!copy.wasCommitted) {
            continue;
        }

        if (copy.sourceHandling == SourceHandlingAfterCommit::Keep) {
            finishCopy(static_cast<int>(i), true);
            continue;
        }
        Q_ASSERT(copy.sourceHandling == SourceHandlingAfterCommit::Delete || copy.sourceHandling == SourceHandlingAfterCommit::DeleteAndPruneEmptyDirs);

        auto categoryDeleteJob = std::make_unique<SequentialCompositeJob>();
        categoryDeleteJob->setAbortOnError(false);

        if (copy.isEntireDir) {
            addDeleteSubJob(categoryDeleteJob.get(), copy.sourceRoot);
        } else {
            for (const QString &relativePath : copy.relativeSourcePaths) {
                addDeleteSubJob(categoryDeleteJob.get(), subPathUrl(copy.sourceRoot, relativePath));
            }
        }

        QObject::connect(categoryDeleteJob.get(), &KJob::result, this, [this, i, category = copy.category](KJob *job) {
            if (job->error()) {
                Q_EMIT categoryError(category, job->errorString());
            }
            finishCopy(static_cast<int>(i), !job->error());
        });

        compositeJob->addSubjob(categoryDeleteJob.release());
        hasDeleteJobs = true;
    }

    if (!hasDeleteJobs) {
        Q_EMIT finished(m_allSuccessful);
        return;
    }

    QObject::connect(compositeJobPtr, &KJob::result, this, [this] {
        Q_EMIT finished(m_allSuccessful);
    });

    compositeJob->start();
    compositeJob.release();
}

void CategoryCopyOperation::finishCopy(int copyStateIndex, bool successful)
{
    CategoryCopyState &copy = m_copyStates[copyStateIndex];
    if (!successful) {
        m_allSuccessful = false;
    }

    QDir(copy.tempTargetRootParentPath).removeRecursively();

    if (copy.sourceHandling == SourceHandlingAfterCommit::DeleteAndPruneEmptyDirs) {
        QSet<QString> dirsToPrune;
        for (const QString &relativePath : copy.relativeSourcePaths) {
            insertParentDirs(copy.sourceRoot.toLocalFile(), relativePath, dirsToPrune);
        }

        // Children sort after their parents, so remove in reverse order.
        QList<QString> dirs = dirsToPrune.values();
        std::ranges::sort(dirs);
        for (auto it = dirs.crbegin(); it != dirs.crend(); ++it) {
            QDir().rmdir(*it);
        }
    }

    Q_EMIT categoryFinished(copy.category, successful);
}

void CategoryCopyOperation::cleanupCopies()
{
    for (const CategoryCopyState &copy : m_copyStates) {
        if (!copy.tempTargetRootParentPath.isEmpty()) {
            QDir(copy.tempTargetRootParentPath).removeRecursively();
        }
    }
}

#include "moc_safemodebackupcopy.cpp"
#include "safemodebackupcopy.moc" // SequentialCompositeJob
