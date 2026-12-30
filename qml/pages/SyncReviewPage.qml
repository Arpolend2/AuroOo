import QtQuick 2.0
import Sailfish.Silica 1.0
import Aurora.Controls 1.0

Page {
    id: page
    objectName: "syncReviewPage"
    allowedOrientations: Orientation.All
    backNavigation: reviewSplitView.count === 0

    property var changes: []
    property bool attachedToClient: false
    property int selectedIndex: changes.length > 0 ? 0 : -1
    readonly property int changeCount: changes ? changes.length : 0
    readonly property bool confirmationAvailable:
        changeCount > 0 && conflictCount === 0
        && (!attachedToClient || (!nextcloudClient.sharedScanBusy
                                  && nextcloudClient.sharedSyncChanges.length > 0))
    readonly property int conflictCount: {
        var count = 0
        for (var i = 0; i < page.changeCount; ++i) {
            if (page.changes[i].action === "conflict")
                ++count
        }
        return count
    }
    readonly property var selectedChange: selectedIndex >= 0
                                          && selectedIndex < changeCount
                                          ? changes[selectedIndex] : null

    signal accepted()
    signal rejected()

    onAccepted: {
        if (attachedToClient)
            nextcloudClient.confirmSharedSync()
    }
    onRejected: {
        if (attachedToClient) {
            nextcloudClient.cancelSharedReview()
            pageStack.pop()
        }
    }

    Connections {
        target: page.attachedToClient ? nextcloudClient : null
        onSharedReviewReady: page.changes = nextcloudClient.sharedSyncChanges
        onSharedSyncApplied: {
            if (pageStack.currentPage === page)
                pageStack.pop()
        }
    }

    onChangesChanged: {
        if (changeCount === 0)
            selectedIndex = -1
        else if (selectedIndex < 0 || selectedIndex >= changeCount)
            selectedIndex = 0
    }

    function actionLabel(action) {
        switch (String(action || "")) {
        case "create-placeholder": return qsTr("Create placeholder on device")
        case "download-pinned": return qsTr("Download pinned file to device")
        case "adopt-placeholder": return qsTr("Restore placeholder sync record")
        case "update-placeholder": return qsTr("Update local placeholder")
        case "download": return qsTr("Download to device")
        case "upload": return qsTr("Upload to server")
        case "delete-local": return qsTr("Delete from device")
        case "delete-remote": return qsTr("Delete from server")
        case "remove-missing-record": return qsTr("Remove deleted file's sync record")
        case "restore-remote-conflict": return qsTr("Keep changed server file")
        case "restore-local-conflict": return qsTr("Keep changed device file")
        case "preserve-both-conflict": return qsTr("Keep both changed versions")
        case "conflict": return qsTr("Conflicting changes")
        case "create-local-directory": return qsTr("Create folder on device")
        case "adopt-directory": return qsTr("Record existing folder")
        case "create-remote-directory": return qsTr("Create folder on server")
        case "delete-local-directory": return qsTr("Delete folder from device")
        case "delete-remote-directory": return qsTr("Delete folder from server")
        case "remove-missing-directory-record": return qsTr("Remove deleted folder's sync record")
        default: return qsTr("Unknown change type: %1").arg(String(action))
        }
    }

    function actionDescription(action) {
        switch (String(action || "")) {
        case "create-placeholder":
            return qsTr("Creates a local placeholder without downloading file contents.")
        case "download-pinned":
            return qsTr("Downloads this pinned file to the shared folder.")
        case "adopt-placeholder":
            return qsTr("Records an existing verified placeholder for synchronization.")
        case "update-placeholder":
            return qsTr("Refreshes the local placeholder using server metadata.")
        case "download":
            return qsTr("Downloads the server copy to this device.")
        case "upload":
            return qsTr("Uploads this device's copy to the server.")
        case "delete-local":
            return qsTr("Removes the file from the shared folder and keeps a copy in the app's recovery storage.")
        case "delete-remote":
            return qsTr("Deletes the remote copy from the server.")
        case "remove-missing-record":
            return qsTr("Both copies are absent. Removes the outdated synchronization record.")
        case "restore-remote-conflict":
            return qsTr("The local copy was deleted while the server copy changed. Restores the server file as a placeholder.")
        case "restore-local-conflict":
            return qsTr("The server copy was deleted while the local copy changed. Restores the local file on the server.")
        case "preserve-both-conflict":
            return qsTr("Keeps the changed local version as a separate file and downloads the server version. The separate file is offered for upload during the next review.")
        case "conflict":
            return qsTr("The local and server versions differ. This conflict is not resolved automatically.")
        case "create-local-directory":
            return qsTr("Creates this folder on the device.")
        case "adopt-directory":
            return qsTr("Records the existing folder on both sides for synchronization.")
        case "create-remote-directory":
            return qsTr("Creates this folder on the server.")
        case "delete-local-directory":
            return qsTr("Deletes this folder from the device.")
        case "delete-remote-directory":
            return qsTr("Deletes this folder from the server after checking that it is empty. Server-side deletion is recursive.")
        case "remove-missing-directory-record":
            return qsTr("Both folders are absent. Removes the outdated synchronization record.")
        default:
            return qsTr("Unknown change. Review it before proceeding.")
        }
    }

    function isConflict(action) {
        return String(action || "") === "conflict"
    }

    function selectChange(index) {
        selectedIndex = index
        if (!reviewSplitView.multiPanel && reviewSplitView.count === 1)
            reviewSplitView.push(detailsPanel, {}, 4, SplitView.Animated)
    }

    function returnToChanges() {
        if (reviewSplitView.count > 1)
            reviewSplitView.pop(reviewSplitView.get(0), SplitView.Animated)
    }

    SplitView {
        id: reviewSplitView
        objectName: "syncReviewSplitView"
        anchors.fill: parent

        readonly property bool multiPanel:
            (page.orientation & Orientation.LandscapeMask) !== 0

        function updateDisplayMode() {
            setMinActiveItems(1, SplitView.Immediate)
            setMaxActiveItems(multiPanel ? 2 : 1, SplitView.Immediate)
        }

        onMultiPanelChanged: {
            updateDisplayMode()
            if (multiPanel && count === 1)
                push(detailsPanel, {}, 4, SplitView.Immediate)
        }

        Component.onCompleted: {
            updateDisplayMode()
            push(changesPanel, {}, 4, SplitView.Immediate)
            if (multiPanel)
                push(detailsPanel, {}, 4, SplitView.Immediate)
        }

        Component {
            id: changesPanel

            Item {
                objectName: "syncChangesPanel"

                Column {
                    id: changesHeader
                    x: Theme.horizontalPageMargin
                    y: Theme.paddingLarge
                    width: parent.width - 2 * Theme.horizontalPageMargin
                    spacing: Theme.paddingSmall

                    Label {
                        width: parent.width
                        font.pixelSize: Theme.fontSizeLarge
                        text: qsTr("Review synchronization changes")
                    }

                    Label {
                        width: parent.width
                        font.pixelSize: Theme.fontSizeSmall
                        color: Theme.secondaryColor
                        text: qsTr("Changes to review: %1").arg(page.changeCount)
                    }

                    Label {
                        width: parent.width
                        visible: page.conflictCount > 0
                        font.pixelSize: Theme.fontSizeSmall
                        color: Theme.errorColor
                        text: qsTr("Conflicts: %1").arg(page.conflictCount)
                    }

                    Label {
                        width: parent.width
                        visible: page.attachedToClient && nextcloudClient.errorMessage.length > 0
                        wrapMode: Text.Wrap
                        color: Theme.errorColor
                        text: page.attachedToClient ? nextcloudClient.errorMessage : ""
                    }
                }

                SilicaListView {
                    id: changesList
                    objectName: "syncChangesList"
                    anchors {
                        top: changesHeader.bottom
                        topMargin: Theme.paddingMedium
                        left: parent.left
                        right: parent.right
                        bottom: listActions.top
                    }
                    clip: true
                    model: page.changes

                    delegate: ListItem {
                        objectName: "syncChange:" + index
                        width: changesList.width
                        contentHeight: actionLabel.implicitHeight
                                       + pathLabel.implicitHeight
                                       + 3 * Theme.paddingSmall
                        highlighted: index === page.selectedIndex
                        onClicked: page.selectChange(index)

                        Column {
                            anchors {
                                left: parent.left
                                right: parent.right
                                verticalCenter: parent.verticalCenter
                                leftMargin: Theme.horizontalPageMargin
                                rightMargin: Theme.horizontalPageMargin
                            }
                            spacing: Theme.paddingSmall

                            Label {
                                id: actionLabel
                                width: parent.width
                                wrapMode: Text.Wrap
                                color: page.isConflict(modelData.action)
                                       ? Theme.errorColor : Theme.highlightColor
                                text: page.actionLabel(modelData.action)
                            }

                            Label {
                                id: pathLabel
                                width: parent.width
                                wrapMode: Text.Wrap
                                font.pixelSize: Theme.fontSizeExtraSmall
                                color: Theme.secondaryColor
                                text: modelData.path
                            }
                        }
                    }

                    Label {
                        anchors.centerIn: parent
                        width: parent.width - 2 * Theme.horizontalPageMargin
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.Wrap
                        color: Theme.secondaryColor
                        visible: page.changeCount === 0
                        text: qsTr("No changes to review.")
                    }

                    VerticalScrollDecorator {}
                }

                Row {
                    id: listActions
                    objectName: "syncReviewListActions"
                    visible: !reviewSplitView.multiPanel && reviewSplitView.count === 1
                    anchors {
                        left: parent.left
                        right: parent.right
                        bottom: parent.bottom
                        leftMargin: Theme.horizontalPageMargin
                        rightMargin: Theme.horizontalPageMargin
                        bottomMargin: Theme.paddingMedium
                    }
                    spacing: Theme.paddingSmall
                    height: visible ? Math.max(cancelButton.height, confirmButton.height) : 0

                    Button {
                        id: cancelButton
                        objectName: "cancelSyncReviewFromList"
                        width: (parent.width - parent.spacing) / 2
                        text: qsTr("Cancel")
                        onClicked: page.rejected()
                    }

                    Button {
                        id: confirmButton
                        objectName: "confirmSyncChanges"
                        width: (parent.width - parent.spacing) / 2
                        text: qsTr("Confirm changes")
                        enabled: page.confirmationAvailable
                        onClicked: page.accepted()
                    }
                }
            }
        }

        Component {
            id: detailsPanel

            Item {
                objectName: "syncChangeDetailsPanel"

                Row {
                    id: detailsHeader
                    anchors {
                        top: parent.top
                        left: parent.left
                        right: parent.right
                        topMargin: Theme.paddingSmall
                        leftMargin: Theme.horizontalPageMargin
                        rightMargin: Theme.horizontalPageMargin
                    }
                    height: Theme.itemSizeMedium
                    spacing: Theme.paddingSmall

                    IconButton {
                        id: backToChangesButton
                        objectName: "backToChanges"
                        width: visible ? Theme.iconSizeMedium : 0
                        visible: !reviewSplitView.multiPanel
                                 && reviewSplitView.count > 1
                        icon.source: "image://theme/icon-m-back"
                        Accessible.name: qsTr("Back to changes")
                        onClicked: page.returnToChanges()
                    }

                    Label {
                        width: parent.width - (backToChangesButton.visible
                                               ? backToChangesButton.width
                                                 + detailsHeader.spacing : 0)
                        anchors.verticalCenter: parent.verticalCenter
                        font.pixelSize: Theme.fontSizeLarge
                        text: qsTr("Change details")
                    }
                }

                SilicaFlickable {
                    id: detailsFlickable
                    anchors {
                        top: detailsHeader.bottom
                        left: parent.left
                        right: parent.right
                        bottom: detailActions.top
                    }
                    contentHeight: detailsContent.height
                    clip: true

                    Column {
                        id: detailsContent
                        x: Theme.horizontalPageMargin
                        width: parent.width - 2 * Theme.horizontalPageMargin
                        spacing: Theme.paddingMedium

                        Label {
                            width: parent.width
                            visible: page.selectedChange !== null
                            wrapMode: Text.Wrap
                            color: page.selectedChange
                                   && page.isConflict(page.selectedChange.action)
                                   ? Theme.errorColor : Theme.highlightColor
                            font.pixelSize: Theme.fontSizeMedium
                            text: page.selectedChange
                                  ? page.actionLabel(page.selectedChange.action) : ""
                        }

                        Label {
                            width: parent.width
                            visible: page.selectedChange !== null
                            wrapMode: Text.Wrap
                            font.pixelSize: Theme.fontSizeSmall
                            text: page.selectedChange ? page.selectedChange.path : ""
                        }

                        Label {
                            width: parent.width
                            visible: page.selectedChange !== null
                            wrapMode: Text.Wrap
                            color: Theme.secondaryColor
                            text: page.selectedChange
                                  ? page.actionDescription(page.selectedChange.action) : ""
                        }

                        Label {
                            width: parent.width
                            visible: page.selectedChange === null
                            wrapMode: Text.Wrap
                            color: Theme.secondaryColor
                            text: qsTr("Choose a change to view details.")
                        }

                        Label {
                            objectName: "syncConflictWarning"
                            width: parent.width
                            visible: page.selectedChange !== null
                                     && page.isConflict(page.selectedChange.action)
                            wrapMode: Text.Wrap
                            color: Theme.errorColor
                            text: qsTr("The local and server versions differ. This conflict is not resolved automatically.")
                        }
                    }

                    VerticalScrollDecorator {}
                }

                Row {
                    id: detailActions
                    objectName: "syncReviewDetailActions"
                    anchors {
                        left: parent.left
                        right: parent.right
                        bottom: parent.bottom
                        leftMargin: Theme.horizontalPageMargin
                        rightMargin: Theme.horizontalPageMargin
                        bottomMargin: Theme.paddingMedium
                    }
                    spacing: Theme.paddingSmall
                    height: Math.max(detailCancelButton.height, detailConfirmButton.height)

                    Button {
                        id: detailCancelButton
                        objectName: "cancelSyncReviewFromDetails"
                        width: (parent.width - parent.spacing) / 2
                        text: qsTr("Cancel")
                        onClicked: page.rejected()
                    }

                    Button {
                        id: detailConfirmButton
                        objectName: "confirmSyncChangesFromDetails"
                        width: (parent.width - parent.spacing) / 2
                        text: qsTr("Confirm changes")
                        enabled: page.confirmationAvailable
                        onClicked: page.accepted()
                    }
                }
            }
        }
    }
}
