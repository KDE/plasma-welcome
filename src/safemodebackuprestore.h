/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

#pragma once

#include "safemodebackupcategories.h"
#include "safemodebackupcopy.h"

#include <QFile>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QUrl>
#include <qqmlintegration.h>

#include <memory>
#include <vector>

class KDirWatch;
class KJob;

class SafeModeBackupRestore : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("access via Private.SafeMode.backupRestore instead")

private:
    Q_PROPERTY(QUrl backupDir READ backupDir WRITE setBackupDir NOTIFY backupDirChanged FINAL)
    Q_PROPERTY(SafeModeBackup::CategoryModel *backupCategories READ backupCategories CONSTANT FINAL)
    Q_PROPERTY(SafeModeBackup::CategoryModel *restoreCategories READ restoreCategories CONSTANT FINAL)
    Q_PROPERTY(bool hasUserLogError READ hasUserLogError NOTIFY userLogErrorChanged FINAL)
    Q_PROPERTY(bool isOperating READ isOperating NOTIFY isOperatingChanged FINAL)

public:
    SafeModeBackupRestore(const QString &homeDir, QObject *parent = nullptr);
    ~SafeModeBackupRestore();

    void setBackupDir(const QUrl &dir);
    QUrl backupDir() const;

    SafeModeBackup::CategoryModel *backupCategories() const;
    SafeModeBackup::CategoryModel *restoreCategories() const;

    Q_INVOKABLE void updateAvailableCategories();

    Q_INVOKABLE void resetSuccessfulBackupCategories();
    Q_INVOKABLE void resetSuccessfulRestoreCategories();

    bool hasUserLogError() const;
    bool isOperating() const;

    Q_SCRIPTABLE bool moveCustomizationsToBackupDir(KJob *previousJob = nullptr);
    Q_SCRIPTABLE void openBackupDirWithHighlightedUserLog();
    Q_SCRIPTABLE void openUserLog();
    Q_SCRIPTABLE bool restoreCustomizationsFromBackupDir();

Q_SIGNALS:
    void backupDirChanged();
    void userLogErrorChanged();
    void isOperatingChanged();

private:
    using Category = SafeModeBackup::Category;
    using CategoryInfo = SafeModeBackup::CategoryInfo;
    using CategoryModel = SafeModeBackup::CategoryModel;
    using Operation = SafeModeBackup::Operation;
    using CategoryCopyState = SafeModeBackup::CategoryCopyState;
    using CategoryCopyOperation = SafeModeBackup::CategoryCopyOperation;
    using CategoryCopySummary = SafeModeBackup::CategoryCopySummary;
    using SourceHandlingAfterCommit = SafeModeBackup::SourceHandlingAfterCommit;

    void updateBackupCategoryRoots();
    bool isBackupDirAllowed(const QUrl &dir) const;

    QList<QUrl> conflictingPathsForCategory(const CategoryInfo &, const QUrl &categoryTargetDir) const;
    void updateConflicts();
    bool prepareCopy(const CategoryInfo &info,
                     const QSet<QString> &relativeSourcePaths,
                     const QUrl &sourceRoot,
                     const QUrl &targetRoot,
                     SourceHandlingAfterCommit sourceHandling);
    bool startCopyOperation(std::vector<CategoryCopyState> copies, Operation operation, CategoryModel *model, CategoryModel *oppositeModel);
    void setOperating(bool operating);

    const CategoryInfo *categoryInfoFor(Category category) const;

    enum class MessageType {
        Intention,
        Progress,
        Warning,
        Error,
        CosmeticSpacing,
        DetailedReport,
    };
    void userLog(MessageType, const QString &msg);
    void resetUserLog(const QString &filepath = QString());
    void appendCopySummaryToLog(const QList<CategoryCopySummary> &summaries, Operation operation);

    void activateDirWatches();
    void suspendDirWatches();

private:
    QUrl m_backupDir;
    SafeModeBackup::CategoryTree m_categoryTree;
    CategoryModel *m_backupCategories = nullptr;
    CategoryModel *m_restoreCategories = nullptr;
    KDirWatch *m_origDirWatch = nullptr;
    KDirWatch *m_backupDirWatch = nullptr;
    QSet<QString> m_origDirWatches;
    QSet<QString> m_backupDirWatches;
    QHash<Category, QSet<QString>> m_availableBackupSourcePaths;
    QHash<Category, QSet<QString>> m_availableRestoreSourcePaths;
    std::vector<CategoryCopyState> m_categoryCopies;
    std::unique_ptr<CategoryCopyOperation> m_copyOperation;
    QFile m_userLogFile;
    bool m_hasUserLogError = false;
    bool m_isOperating = false;
};
