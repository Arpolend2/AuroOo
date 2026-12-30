import QtQuick 2.0
import Sailfish.Silica 1.0
import Aurora.Controls 1.0

// SplitView layout adapted from Open Mobile Platform's UI Component Gallery.
// Copyright 2023-2024 Open Mobile Platform LLC; see LICENSES/UIComponentGallery-BSD-3-Clause.txt.
Page {
    id: page

    allowedOrientations: Orientation.All
    backNavigation: splitView.count === 0
    property string activePath: ""
    property var navigationHistory: [""]
    property int historyIndex: 0
    property bool updatingNavigation: false
    readonly property bool showAppBarLabels: width >= Theme.dp(560)
    onActivePathChanged: nextcloudClient.setLastActiveDirectory(activePath)
    Component.onCompleted: nextcloudClient.refreshQuota()

    function recordVisit(path) {
        if (navigationHistory[historyIndex] === path)
            return
        var history = navigationHistory.slice(0, historyIndex + 1)
        history.push(path)
        navigationHistory = history
        historyIndex = history.length - 1
    }

    function navigateToPath(path) {
        var paths = [""]
        var segments = path.length ? path.split("/") : []
        var current = ""
        for (var i = 0; i < segments.length; ++i) {
            current = current.length ? current + "/" + segments[i] : segments[i]
            paths.push(current)
        }

        updatingNavigation = true
        var common = 0
        while (common + 1 < paths.length && common + 1 < splitView.count
               && splitView.get(common + 1).path === paths[common + 1])
            ++common
        splitView.pop(splitView.get(common), SplitView.Immediate)
        for (var j = common + 1; j < paths.length; ++j)
            splitView.push(browserPanel, { path: paths[j] }, 4, SplitView.Immediate)
        activePath = path
        updatingNavigation = false
    }

    function navigateHistory(direction) {
        var next = historyIndex + direction
        if (next < 0 || next >= navigationHistory.length)
            return
        historyIndex = next
        navigateToPath(navigationHistory[next])
    }

    function formatGigabytes(bytes) {
        return (Number(bytes) / (1024 * 1024 * 1024)).toFixed(1)
    }

    function storageUsageLabelText() {
        var quota = nextcloudClient.storageQuota
        if (quota.used === undefined || !isFinite(Number(quota.used)))
            return "—"
        var used = formatGigabytes(quota.used)
        if (quota.unlimited || quota.total === undefined
                || !isFinite(Number(quota.total)) || Number(quota.total) <= 0)
            return qsTr("%1 GB used").arg(used)
        return qsTr("%1/%2 GB used").arg(used).arg(formatGigabytes(quota.total))
    }

    function storageUsageContextText() {
        var quota = nextcloudClient.storageQuota
        if (quota.used === undefined)
            return qsTr("Storage information unavailable")
        return storageUsageLabelText()
    }

    function syncStatusContext() {
        var lastSyncText = nextcloudClient.sharedLastSync.length > 0
                ? qsTr("Last synced: %1").arg(
                      Qt.formatDateTime(new Date(nextcloudClient.sharedLastSync),
                                        "yyyy-MM-dd hh:mm"))
                : qsTr("Not synced yet")
        return qsTr("Sync now") + "\n" + lastSyncText
    }

    Connections {
        target: nextcloudClient
        onListingRefreshRequested: nextcloudClient.refreshQuota()
        onSharedReviewReady: {
            if (!pageStack.currentPage || pageStack.currentPage.objectName !== "syncReviewPage")
                pageStack.push(Qt.resolvedUrl("SyncReviewPage.qml"), {
                    "changes": nextcloudClient.sharedSyncChanges,
                    "attachedToClient": true
                })
        }
    }

    StatusNotification {
        objectName: "sessionNoticeNotification"
        hostPage: page
        summary: qsTr("Session status")
        text: nextcloudClient.sessionNotice
    }
    StatusNotification {
        objectName: "syncStatusNotification"
        hostPage: page
        summary: qsTr("Synchronization")
        text: nextcloudClient.syncStatus
    }
    StatusNotification {
        objectName: "storageWarningNotification"
        hostPage: page
        summary: qsTr("Storage warning")
        text: nextcloudClient.secureStorageWarning
    }
    StatusNotification {
        objectName: "errorNotification"
        hostPage: page
        summary: qsTr("Error")
        text: nextcloudClient.errorMessage
    }

    MouseArea {
        objectName: "historyButtons"
        anchors.fill: parent
        z: 100
        acceptedButtons: Qt.BackButton | Qt.ForwardButton
        onClicked: {
            if (mouse.button === Qt.BackButton)
                page.navigateHistory(-1)
            else if (mouse.button === Qt.ForwardButton)
                page.navigateHistory(1)
        }
    }

    Image {
        objectName: "appBarBackgroundPattern"
        anchors.top: parent.top
        width: parent.width
        height: filesAppBar.height
        fillMode: Image.Tile
        source: Qt.resolvedUrl("../icons/appbar-pattern.png")
        opacity: 0.45
    }

    AppBar {
        id: filesAppBar
        objectName: "filesAppBar"
        anchors.top: parent.top
        width: parent.width

        AppBarButton {
            id: storageAction
            objectName: "storageAction"
            preferredWidth: page.showAppBarLabels ? Theme.dp(160) : Theme.dp(80)
            context: page.storageUsageContextText()
            Accessible.name: context

            readonly property var quota: nextcloudClient.storageQuota
            readonly property bool hasLimit: quota.used !== undefined
                                             && isFinite(Number(quota.used))
                                             && !quota.unlimited
                                             && quota.total !== undefined
                                             && isFinite(Number(quota.total))
                                             && Number(quota.total) > 0
            readonly property real fraction: hasLimit
                                             ? Math.max(0, Math.min(1, Number(quota.used) / Number(quota.total)))
                                             : 0

            Column {
                anchors.centerIn: parent
                width: page.showAppBarLabels ? parent.width - 2 * Theme.paddingSmall : Theme.dp(64)
                spacing: Theme.paddingSmall

                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: parent.width
                    spacing: Theme.paddingSmall

                    Item {
                        objectName: "storageDiskIcon"
                        width: Theme.dp(18)
                        height: Theme.dp(14)
                        anchors.verticalCenter: storageUsageLabel.verticalCenter

                        Rectangle {
                            anchors.fill: parent
                            radius: Theme.dp(2)
                            color: "transparent"
                            border.width: Theme.dp(1)
                            border.color: Theme.primaryColor

                            Rectangle {
                                anchors.left: parent.left
                                anchors.right: parent.right
                                anchors.bottom: parent.bottom
                                anchors.leftMargin: Theme.dp(2)
                                anchors.rightMargin: Theme.dp(2)
                                anchors.bottomMargin: Theme.dp(3)
                                height: Theme.dp(1)
                                color: Theme.primaryColor
                            }

                            Rectangle {
                                anchors.right: parent.right
                                anchors.rightMargin: Theme.dp(2)
                                anchors.bottom: parent.bottom
                                anchors.bottomMargin: Theme.dp(1)
                                width: Theme.dp(2)
                                height: width
                                radius: width / 2
                                color: Theme.primaryColor
                            }
                        }
                    }

                    Label {
                        id: storageUsageLabel
                        objectName: "storageUsageLabel"
                        width: parent.width - storageDiskIcon.width - parent.spacing
                        anchors.verticalCenter: parent.verticalCenter
                        font.pixelSize: Theme.fontSizeExtraSmall
                        text: page.showAppBarLabels ? page.storageUsageLabelText()
                              : storageAction.hasLimit ? Math.round(storageAction.fraction * 100) + "%"
                              : storageAction.quota.unlimited ? "∞" : "—"
                        wrapMode: Text.NoWrap
                        elide: Text.ElideRight
                    }
                }

                Rectangle {
                    objectName: "storageProgressTrack"
                    width: parent.width
                    height: visible ? Theme.dp(4) : 0
                    radius: height / 2
                    color: Theme.secondaryColor
                    visible: !page.showAppBarLabels && storageAction.hasLimit

                    Rectangle {
                        objectName: "storageProgressFill"
                        width: parent.width * storageAction.fraction
                        height: parent.height
                        radius: height / 2
                        color: Theme.highlightColor
                    }
                }
            }
        }

        AppBarButton {
            objectName: "reconnectAction"
            context: nextcloudClient.busy ? qsTr("Connecting…") : qsTr("Retry connection")
            text: page.showAppBarLabels
                  ? (nextcloudClient.busy ? qsTr("Connecting…") : qsTr("Retry")) : ""
            icon.source: "image://theme/icon-m-refresh"
            visible: !nextcloudClient.onlineReady
            enabled: !nextcloudClient.busy
            onClicked: nextcloudClient.retryConnection()
        }
        AppBarButton {
            objectName: "uploadAction"
            context: qsTr("Upload")
            text: page.showAppBarLabels ? qsTr("Upload") : ""
            icon.source: "image://theme/icon-m-upload"
            enabled: nextcloudClient.onlineReady && !nextcloudClient.fileOperationInProgress
            onClicked: pageStack.push(Qt.resolvedUrl("UploadPicker.qml"),
                                      { "uploadDestination": page.activePath })
        }
        AppBarButton {
            objectName: "syncNowAction"
            context: page.syncStatusContext()
            text: page.showAppBarLabels ? qsTr("Sync now") : ""
            icon.source: "image://theme/icon-m-refresh"
            visible: nextcloudClient.onlineReady
            enabled: nextcloudClient.persistentFeaturesAvailable
                     && !nextcloudClient.syncing
                     && !nextcloudClient.backgroundSyncing
                     && !nextcloudClient.fileOperationInProgress
                     && !nextcloudClient.sharedScanBusy
            onClicked: nextcloudClient.previewSharedSync()
        }
        AppBarButton {
            objectName: "moreAction"
            context: qsTr("More")
            text: page.showAppBarLabels ? qsTr("More") : ""
            Accessible.name: context
            icon.source: "image://theme/icon-m-menu"
            onClicked: morePopup.open()

            PopupMenu {
                id: morePopup
                objectName: "morePopup"
                preferredWidth: Math.min(page.width - 2 * Theme.horizontalPageMargin, Theme.dp(420))
                headerBackground: PopupMenuHeader.SolidBackground
                headerText: qsTr("More")

                PopupMenuItem {
                    objectName: "signOutAction"
                    text: qsTr("Sign out")
                    enabled: !nextcloudClient.fileOperationInProgress
                    onClicked: {
                        nextcloudClient.logout()
                        if (!nextcloudClient.authenticated)
                            pageStack.replace(Qt.resolvedUrl("LoginPage.qml"))
                    }
                }
            }
        }
    }

    SplitView {
        id: splitView
        objectName: "fileBrowserSplitView"
        anchors {
            top: filesAppBar.bottom
            left: parent.left
            right: parent.right
            bottom: parent.bottom
        }

        readonly property bool multiPanel:
            (page.orientation & Orientation.LandscapeMask) !== 0

        function updateDisplayMode() {
            setMinActiveItems(1, SplitView.Immediate)
            setMaxActiveItems(multiPanel ? 2 : 1, SplitView.Immediate)
        }

        onCountChanged: {
            updateDisplayMode()
            if (count > 0 && !page.updatingNavigation) {
                page.activePath = get(count - 1).path
                page.recordVisit(page.activePath)
            }
        }
        onMultiPanelChanged: updateDisplayMode()
        Component.onCompleted: {
            updateDisplayMode()
            push(browserPanel, { path: "" }, 4, SplitView.Immediate)
        }

        Component {
            id: browserPanel

            FileBrowserPanel {
                id: browserFolderPanel
                openChildPath: {
                    if (!splitView.multiPanel)
                        return ""
                    for (var i = 0; i + 1 < splitView.count; ++i) {
                        if (splitView.get(i) === browserFolderPanel)
                            return splitView.get(i + 1).path
                    }
                    return ""
                }
                onPanelActivated: {
                    if (page.activePath !== folderPath) {
                        page.activePath = folderPath
                        page.recordVisit(folderPath)
                    }
                }
                onFolderActivated: {
                    page.recordVisit(parentPath)
                    page.updatingNavigation = true
                    var parentPanel = null
                    for (var i = 0; i < splitView.count; ++i) {
                        var candidate = splitView.get(i)
                        if (candidate && candidate.path === parentPath) {
                            parentPanel = candidate
                            break
                        }
                    }
                    if (parentPanel)
                        splitView.pop(parentPanel, SplitView.Immediate)
                    splitView.push(browserPanel,
                                   { path: folderPath },
                                   4,
                                   SplitView.Animated)
                    page.activePath = folderPath
                    page.updatingNavigation = false
                    page.recordVisit(folderPath)
                }
            }
        }
    }
}
