/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include "safemodebackupcategories.h"

#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QUrl>

#include <vector>

namespace SafeModeBackup
{
enum class SourceHandlingAfterCommit {
    Keep,
    Delete,
    DeleteAndPruneEmptyDirs,
};

// State for one category's multi-phase staged copy/move operation.
struct CategoryCopyState {
    Category category = -1;
    bool isEntireDir = false;
    QUrl sourceRoot;
    QUrl targetRoot;
    QUrl tempTargetRoot;
    QString tempTargetRootParentPath;
    QSet<QString> relativeSourcePaths;
    bool wasCommitted = false;
    SourceHandlingAfterCommit sourceHandling = SourceHandlingAfterCommit::Delete;
};

// Collected during the copy for later logging.
struct CategoryCopySummary {
    Category category = -1;
    bool wasCommitted = false;
    QStringList movedRelativePaths;
    QStringList notMovedRelativePaths;
};

// Single-use copy/move execution handler.
// Copies each category into a temporary directory tree, moves (commits) that tree to the target,
// and optionally deletes the original source paths after all commits have finished.
class CategoryCopyOperation : public QObject
{
    Q_OBJECT

public:
    explicit CategoryCopyOperation(std::vector<CategoryCopyState> copies, QObject *parent = nullptr);
    ~CategoryCopyOperation() override;

    bool prepare();
    void start();

    QList<CategoryCopySummary> summaries() const;

Q_SIGNALS:
    void categoryFinished(Category category, bool successful);
    void categoryError(Category category, const QString &errorString);
    void finished(bool successful);

private:
    void startCopyPhase();
    void startCommitPhase();
    void startDeletePhase();
    void finishCopy(int copyStateIndex, bool successful);
    void cleanupCopies();

    std::vector<CategoryCopyState> m_copyStates;
    QList<CategoryCopySummary> m_summaries;
    bool m_allSuccessful = true;
};

} // namespace SafeModeBackup
