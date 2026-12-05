// SPDX-FileCopyrightText: 2026 Andrii Myronov
// SPDX-License-Identifier: AGPL-3.0-or-later

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

// File transfers with whoever is viewing this desktop (VIV-39).  Lists files
// viewers sent (they land in Downloads) and files sent to them, with progress
// and Cancel.  Non-modal; opened from the "Files" link next to the client
// count.  The transfer list itself lives in Main.qml so it survives closing.
Dialog {
    id: dialog
    modal: false
    closePolicy: Popup.CloseOnEscape
    padding: 16
    width: Math.min(400, parent ? parent.width - 24 : 400)
    height: Math.min(460, parent ? parent.height - 24 : 460)
    anchors.centerIn: Overlay.overlay

    property ListModel transfers
    readonly property bool canSend: (App.sharing || App.serviceLinked) && App.clientCount > 0

    QtObject {
        id: t
        readonly property color bg:        "#fbfaf7"
        readonly property color text:      "#1a1a1f"
        readonly property color textMuted: "#6f6b60"
        readonly property color border:    "#d8d2c2"
        readonly property color accent:    "#3D6BFA"
        readonly property color rowBg:     "#efece3"
        readonly property color red:       "#c8402f"
    }

    function human(b) {
        if (b < 1024) return b + " B"
        if (b < 1048576) return Math.round(b / 1024) + " KB"
        if (b < 1073741824) return (b / 1048576).toFixed(1) + " MB"
        return (b / 1073741824).toFixed(2) + " GB"
    }

    background: Rectangle {
        color: t.bg
        radius: 14
        border.width: 1
        border.color: t.border
    }

    contentItem: ColumnLayout {
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            Label {
                text: "FILES"
                color: t.textMuted
                font.pixelSize: 10
                font.bold: true
                font.letterSpacing: 1.2
                Layout.fillWidth: true
            }
            Label {
                text: "✕"
                color: t.textMuted
                font.pixelSize: 14
                MouseArea {
                    anchors.fill: parent
                    anchors.margins: -6
                    cursorShape: Qt.PointingHandCursor
                    onClicked: dialog.close()
                }
            }
        }

        Label {
            Layout.fillWidth: true
            text: "Files viewers send are saved to " + App.fileReceiveDir()
            color: t.textMuted
            font.pixelSize: 11
            wrapMode: Text.WrapAnywhere
        }

        ListView {
            id: list
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            spacing: 6
            model: dialog.transfers
            Label {
                anchors.centerIn: parent
                visible: list.count === 0
                text: "No transfers yet"
                color: t.textMuted
                font.pixelSize: 12
            }
            delegate: Rectangle {
                id: row
                width: list.width
                height: col.implicitHeight + 16
                radius: 9
                color: t.rowBg
                readonly property bool active: model.state === "offered"
                                               || model.state === "started"
                                               || model.state === "progress"
                ColumnLayout {
                    id: col
                    x: 10; y: 8
                    width: row.width - 20
                    spacing: 4
                    RowLayout {
                        Layout.fillWidth: true
                        Label {
                            Layout.fillWidth: true
                            text: (model.incoming ? "↓ " : "↑ ") + model.name
                            color: t.text
                            font.pixelSize: 13
                            elide: Text.ElideMiddle
                        }
                        Label {
                            visible: row.active || (model.state === "completed" && model.incoming)
                            text: row.active ? "Cancel" : "Show"
                            color: row.active ? t.red : t.accent
                            font.pixelSize: 12
                            font.bold: true
                            MouseArea {
                                anchors.fill: parent
                                anchors.margins: -4
                                cursorShape: Qt.PointingHandCursor
                                onClicked: row.active
                                    ? App.cancelHostFile(model.key, model.id, model.incoming)
                                    : App.showFileInFolder(model.path)
                            }
                        }
                    }
                    Rectangle {
                        Layout.fillWidth: true
                        visible: row.active
                        height: 5
                        radius: 2.5
                        color: "#ddd6c6"
                        Rectangle {
                            width: parent.width * (model.size > 0 ? Math.min(1, model.done / model.size) : 0)
                            height: parent.height
                            radius: 2.5
                            color: t.accent
                        }
                    }
                    Label {
                        Layout.fillWidth: true
                        color: model.state === "failed" ? t.red : t.textMuted
                        font.pixelSize: 11
                        elide: Text.ElideRight
                        text: {
                            var who = model.incoming ? "from " + model.from : "to " + model.from
                            if (model.state === "completed")
                                return (model.incoming ? "Received " : "Sent ") + who + " · " + dialog.human(model.size)
                            if (model.state === "failed" || model.state === "cancelled")
                                return model.error + " · " + who
                            if (model.state === "offered")
                                return "Waiting · " + who
                            return dialog.human(model.done) + " of " + dialog.human(model.size) + " · " + who
                        }
                    }
                }
            }
        }

        Button {
            Layout.fillWidth: true
            text: dialog.canSend ? "Send files to viewers…" : "Nobody is connected"
            enabled: dialog.canSend
            onClicked: App.pickAndSendFiles()
            contentItem: Label {
                text: parent.text
                color: "white"
                font.bold: true
                font.pixelSize: 13
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
            background: Rectangle {
                implicitHeight: 36
                radius: 8
                color: parent.enabled ? t.accent : "#c9c3b4"
            }
        }
    }
}
