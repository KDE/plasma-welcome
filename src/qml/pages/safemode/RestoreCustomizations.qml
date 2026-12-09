/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import QtQuick.Dialogs as Dialogs

import org.kde.kirigami as Kirigami

import org.kde.plasma.welcome.private as Private

Kirigami.ScrollablePage {
    id: root

    readonly property Private.SafeModeBackupRestore backupRestore: Private.SafeMode.backupRestore
    readonly property bool hasBackupDir: root.backupRestore.backupDir.toString() !== ""
    readonly property string backupDirPath: new URL(root.backupRestore.backupDir).pathname

    title: i18nc("@title", "Restore Customizations")

    function initPage() {
        root.backupRestore.resetSuccessfulRestoreCategories();
    }
    onVisibleChanged: visible && initPage()
    Component.onCompleted: initPage()

    ColumnLayout {
        width: root.availableWidth
        spacing: Kirigami.Units.largeSpacing * 2

        QQC2.Label {
            Layout.fillWidth: true
            text: xi18nc("@info:usagetip", "Restore files previously backed up through the <interface>Reset Customizations and Restore Default Settings</interface> page.")
            wrapMode: Text.Wrap
        }

        Kirigami.Form {
            Layout.alignment: Qt.AlignTop | Qt.AlignVCenter
            Layout.fillWidth: true

            Kirigami.FormGroup {
                Layout.fillWidth: true

                Kirigami.FormEntry {
                    subtitle: i18nc("@info:usagetip backup location",
                                    "Customizations will be restored back from this folder.")
                    fullWidth: true

                    contentItem: QQC2.Label {
                        Layout.fillWidth: true
                        text: root.hasBackupDir
                              ? xi18nc("@label", "Backup location: <filename>%1</filename>", root.backupDirPath)
                              : i18nc("@label", "No backup location selected.")
                        wrapMode: Text.WordWrap
                    }
                    trailingItems: QQC2.Button {
                        icon.name: "document-open-folder-symbolic"
                        enabled: !root.backupRestore.isOperating
                                 && !root.backupRestore.restoreCategories.hasSuccessfulCategories
                        text: i18nc("@action:button change backup folder for user customizations", "&Change…")
                        onClicked: backupDirDialog.open()
                    }
                }
            }

            Kirigami.FormGroup {
                Layout.fillWidth: true

                Repeater {
                    model: root.backupRestore.restoreCategories

                    delegate: Kirigami.FormEntry {
                        id: delegate

                        required property int categoryGroup
                        required property string title
                        required property string successTitle
                        required property string description
                        required property bool isAvailable
                        required property int selectionState
                        required property bool wasSuccessful

                        subtitle: (isAvailable || wasSuccessful) ? description : i18nc("@info can't back up files that don't exist", "Not present in your backup.")

                        contentItem: QQC2.CheckBox {
                            text: delegate.wasSuccessful ? delegate.successTitle : delegate.title
                            enabled: delegate.isAvailable && !delegate.wasSuccessful && !root.backupRestore.isOperating
                            tristate: true
                            checkState: delegate.wasSuccessful ? Qt.Checked : delegate.selectionState
                            nextCheckState: () => checkState == Qt.Checked ? Qt.Unchecked : Qt.Checked
                            onToggled: {
                                root.backupRestore.restoreCategories.setGroupSelected(delegate.categoryGroup, checkState);
                            }
                        }
                    }
                }
            }
        }

        QQC2.Button {
            Layout.alignment: Qt.AlignHCenter
            enabled: root.hasBackupDir
                     && !root.backupRestore.isOperating
                     && root.backupRestore.restoreCategories.hasSelectedCategories
            icon.name: "edit-reset"
            text: xi18nc("@action:button", "&Restore Customizations")

            onClicked: root.backupRestore.restoreCustomizationsFromBackupDir()
        }
    }

    Dialogs.FolderDialog {
        id: backupDirDialog
        currentFolder: root.backupRestore.backupDir
        onAccepted: root.backupRestore.backupDir = selectedFolder
    }

    ConflictPathsDialog {
        id: conflictPathsDialog
        categoryModel: root.backupRestore.restoreCategories
        backupRestore: root.backupRestore
    }

    footer: ColumnLayout {
        spacing: 0

        Kirigami.InlineMessage {
            visible: root.backupRestore.restoreCategories.conflictingPaths.length > 0
            Layout.fillWidth: true
            text: i18ncp("@info",
                         "One restore destination already exists. You can continue and choose whether to overwrite it.",
                         "%1 restore destinations already exist. You can continue and choose whether to overwrite them.",
                         root.backupRestore.restoreCategories.conflictingPaths.length)
            position: Kirigami.InlineMessage.Position.Footer
            type: Kirigami.MessageType.Warning
            actions: [
                Kirigami.Action {
                    text: xi18nc("@action:button", "Show &Details…")
                    icon.name: "view-list-details-symbolic"
                    onTriggered: conflictPathsDialog.open()
                },
                Kirigami.Action {
                    text: xi18nc("@action:button", "Check &Again")
                    icon.name: "view-refresh-symbolic"
                    enabled: !root.backupRestore.isOperating
                    onTriggered: root.backupRestore.updateAvailableCategories()
                }
            ]
        }

        Kirigami.InlineMessage {
            visible: root.backupRestore.restoreCategories.hasSuccessfulCategories && !root.backupRestore.hasUserLogError
            Layout.fillWidth: true
            text: i18nc("@info", "User customizations were successfully restored.")
            actions: [
                Kirigami.Action {
                    icon.name: "document-open-symbolic"
                    text: i18nc("@action:button", "Open Restoration &Log")
                    onTriggered: root.backupRestore.openUserLog()
                },
                Kirigami.Action {
                    icon.name: Qt.application.layoutDirection === Qt.RightToLeft ? "system-log-out-rtl-symbolic" : "system-log-out-symbolic"
                    text: i18nc("@action:button", "E&xit Safe Mode")
                    onTriggered: Private.SafeMode.requestLogoutPrompt()
                }
            ]
            position: Kirigami.InlineMessage.Position.Footer
            type: Kirigami.MessageType.Positive
        }

        Kirigami.InlineMessage {
            visible: root.backupRestore.hasUserLogError
            Layout.fillWidth: true
            text: i18nc("@info", "There were errors while restoring user customizations.")
            actions: [
                Kirigami.Action {
                    icon.name: "document-open-folder-symbolic"
                    text: i18nc("@action:button", "Open Restoration &Log")
                    onTriggered: root.backupRestore.openUserLog()
                }
            ]
            position: Kirigami.InlineMessage.Position.Footer
            type: Kirigami.MessageType.Error
        }
    }
}
