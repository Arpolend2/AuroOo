import QtQuick 2.0
import Sailfish.Silica 1.0

Dialog {
    id: page
    objectName: "syncReviewPage"
    allowedOrientations: Orientation.All
    forwardNavigation: false
    backNavigation: !attachedToClient || !nextcloudClient.syncing

    property var changes: []
    property bool attachedToClient: false
    readonly property int changeCount: changes ? changes.length : 0
    readonly property bool actionAvailable:
        changeCount > 0
        && (!attachedToClient || (!nextcloudClient.sharedScanBusy
                                  && !nextcloudClient.syncing
                                  && !nextcloudClient.backgroundSyncing
                                  && nextcloudClient.sharedSyncChanges.length > 0))
    canAccept: actionAvailable
    signal closeRequested()

    onAccepted: if (attachedToClient) nextcloudClient.confirmSharedSync()
    onRejected: {
        if (attachedToClient) nextcloudClient.cancelSharedReview()
        closeRequested()
    }
    Connections {
        target: page.attachedToClient ? nextcloudClient : null
        onSharedReviewReady: page.changes = nextcloudClient.sharedSyncChanges
        onSharedSyncApplied: page.closeRequested()
    }
    function actionLabel(change) {
        switch (String(change.action || "")) {
        case "create-placeholder":
        case "create-local-directory": return qsTr("Create on device")
        case "create-remote-directory": return qsTr("Create on server")
        case "download-pinned":
        case "download": return qsTr("Download")
        case "upload": return qsTr("Upload")
        case "update-placeholder": return qsTr("Update")
        case "delete-local":
        case "delete-local-directory": return qsTr("Delete from device")
        case "delete-remote":
        case "delete-remote-directory": return qsTr("Delete from server")
        case "remove-missing-record":
        case "remove-missing-directory-record": return qsTr("Remove record")
        case "adopt-placeholder":
        case "adopt-directory": return qsTr("Record")
        case "restore-remote-conflict": return qsTr("Restore on device")
        case "restore-local-conflict": return qsTr("Restore on server")
        case "preserve-both-conflict": return qsTr("Keep both")
        case "conflict":
            if (change.replaceLocalFolder) return qsTr("Replace on device")
            if (change.restoreMissingOpenedFile) return qsTr("Restore on server")
            return qsTr("Conflict")
        default: return qsTr("Unknown")
        }
    }
    function actionColor(change) {
        var action = String(change.action || "")
        if (action === "conflict" || action === "preserve-both-conflict")
            return "#ffcc00"
        if (action.indexOf("delete-") === 0)
            return Theme.errorColor
        if (action.indexOf("create-") === 0 || action.indexOf("restore-") === 0)
            return "#35c759"
        if (action.indexOf("adopt-") === 0 || action.indexOf("remove-") === 0)
            return Theme.secondaryColor
        if (action === "upload")
            return "#0a84ff"
        if (action === "download" || action === "download-pinned")
            return "#64d2ff"
        if (action === "update-placeholder")
            return "#bf8aff"
        return Theme.highlightColor
    }
    Item {
        id: actions
        objectName: "syncReviewActions"
        width: parent.width
        height: Theme.itemSizeMedium

        BackgroundItem {
            objectName: "cancelSyncReview"
            width: parent.width / 2
            height: parent.height
            enabled: !page.attachedToClient || !nextcloudClient.syncing
            onClicked: page.rejected()
            Label {
                anchors.left: parent.left
                anchors.leftMargin: Theme.horizontalPageMargin
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - Theme.horizontalPageMargin
                text: qsTr("Cancel")
                color: Theme.highlightColor
                opacity: parent.enabled ? 1 : Theme.opacityLow
                truncationMode: TruncationMode.Fade
            }
        }
        BackgroundItem {
            objectName: "confirmSyncChanges"
            x: parent.width / 2
            width: parent.width / 2
            height: parent.height
            enabled: page.actionAvailable
            onClicked: page.accepted()
            Label {
                objectName: "confirmSyncChangesLabel"
                anchors.right: parent.right
                anchors.rightMargin: Theme.horizontalPageMargin
                anchors.verticalCenter: parent.verticalCenter
                width: parent.width - Theme.horizontalPageMargin
                horizontalAlignment: Text.AlignRight
                text: qsTr("Apply")
                color: Theme.highlightColor
                opacity: parent.enabled ? 1 : Theme.opacityLow
                truncationMode: TruncationMode.Fade
            }
        }
    }

    SilicaListView {
        id: changesList
        objectName: "syncChangesList"
        anchors.top: actions.bottom
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        clip: true
        model: page.changes
        header: Item {
            width: changesList.width
            height: errorLabel.visible ? errorLabel.height + 2 * Theme.paddingSmall : 0
            Label {
                id: errorLabel
                x: Theme.horizontalPageMargin
                y: Theme.paddingSmall
                width: parent.width - 2 * x
                visible: page.attachedToClient && nextcloudClient.errorMessage.length > 0
                wrapMode: Text.Wrap
                color: Theme.errorColor
                text: page.attachedToClient ? nextcloudClient.errorMessage : ""
            }
        }
        delegate: Item {
            id: changeItem
            property var change: modelData
            property int changeIndex: index
            objectName: "syncChange:" + index
            width: changesList.width
            height: content.height + 2 * Theme.paddingSmall
            Column {
                id: content
                x: Theme.horizontalPageMargin
                y: Theme.paddingSmall
                width: parent.width - 2 * x
                spacing: Theme.paddingSmall
                Item {
                    width: parent.width
                    height: Math.max(changePath.height, changeAction.height)
                    Label {
                        id: changePath
                        objectName: "syncChangePath:" + changeItem.changeIndex
                        width: parent.width * 0.6 - Theme.paddingSmall
                        elide: Text.ElideRight
                        wrapMode: Text.NoWrap
                        font.pixelSize: Theme.fontSizeSmall
                        textFormat: Text.PlainText
                        text: changeItem.change.path
                    }
                    Label {
                        id: changeAction
                        objectName: "syncChangeAction:" + changeItem.changeIndex
                        anchors.right: parent.right
                        width: parent.width * 0.4
                        horizontalAlignment: Text.AlignRight
                        wrapMode: Text.Wrap
                        font.pixelSize: Theme.fontSizeSmall
                        color: page.actionColor(changeItem.change)
                        text: page.actionLabel(changeItem.change)
                    }
                }
                Repeater {
                    model: changeItem.change.copyLocations || []
                    Item {
                        width: content.width
                        height: Math.max(copyPath.height, copyAction.height)
                        Label {
                            id: copyPath
                            objectName: "syncCopyPath:" + changeItem.changeIndex + ":" + index
                            width: parent.width * 0.6 - Theme.paddingSmall
                            elide: Text.ElideRight
                            wrapMode: Text.NoWrap
                            font.pixelSize: Theme.fontSizeSmall
                            textFormat: Text.PlainText
                            text: modelData
                        }
                        Label {
                            id: copyAction
                            anchors.right: parent.right
                            width: parent.width * 0.4
                            horizontalAlignment: Text.AlignRight
                            wrapMode: Text.Wrap
                            font.pixelSize: Theme.fontSizeSmall
                            color: "#ffcc00"
                            text: qsTr("Copy")
                        }
                    }
                }
            }
        }
        VerticalScrollDecorator {}
    }
}
