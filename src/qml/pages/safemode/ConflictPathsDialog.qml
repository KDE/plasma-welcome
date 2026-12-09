/*
 *  SPDX-FileCopyrightText: 2026 Jakob Petsovits <jpetso@petsovits.com>
 *
 *  SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
 */

import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts

import org.kde.kirigami as Kirigami
import org.kde.plasma.welcome.private as Private

Kirigami.Dialog {
    id: root

    required property Private.CategoryModel categoryModel
    required property Private.SafeModeBackupRestore backupRestore

    readonly property int conflictCount: categoryModel.conflictingPaths.length

    title: i18ncp("@title:window", "Conflicting path", "Conflicting paths", root.conflictCount)
    preferredWidth: Kirigami.Units.gridUnit * 32
    padding: 0

    contentItem: ListView {
        id: conflictList

        model: root.categoryModel
        clip: true
        implicitWidth: Kirigami.Units.gridUnit * 30
        implicitHeight: Math.min(contentHeight, Kirigami.Units.gridUnit * 20)

        delegate: ColumnLayout {
            id: categoryConflicts

            required property string title
            required property var conflictingPaths

            width: ListView.view.width
            visible: conflictingPaths.length > 0
            height: visible ? implicitHeight : 0
            spacing: 0

            Kirigami.ListSectionHeader {
                Layout.fillWidth: true
                text: categoryConflicts.title
            }

            Repeater {
                model: categoryConflicts.conflictingPaths

                delegate: Rectangle {
                    id: pathRow

                    required property url modelData
                    required property int index

                    Layout.fillWidth: true
                    implicitHeight: pathLabel.implicitHeight + Kirigami.Units.largeSpacing * 2

                    color: index % 2 === 0 ? "transparent" : Kirigami.Theme.alternateBackgroundColor

                    Kirigami.SelectableLabel {
                        id: pathLabel

                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.margins: Kirigami.Units.largeSpacing

                        text: new URL(pathRow.modelData).pathname
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                    }
                }
            }
        }
    }

    customFooterActions: [
        Kirigami.Action {
            text: xi18nc("@action:button", "Check &Again")
            icon.name: "view-refresh-symbolic"
            enabled: !root.backupRestore.isOperating
            onTriggered: root.backupRestore.updateAvailableCategories()
        },
        Kirigami.Action {
            text: i18nc("@action:button", "&Close")
            onTriggered: root.close()
        }
    ]
}
