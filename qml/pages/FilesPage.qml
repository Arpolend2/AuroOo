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

    function formatSize(bytes) {
        var units = ["B", "KB", "MB", "GB", "TB"]
        var size = Number(bytes)
        var unit = 0
        while (size >= 1024 && unit < units.length - 1) {
            size /= 1024
            unit += 1
        }
        return (unit === 0 ? size : size.toFixed(1)) + " " + units[unit]
    }

    function storageQuotaText() {
        var quota = nextcloudClient.storageQuota
        if (quota.used === undefined)
            return qsTr("Storage information unavailable")
        if (quota.unlimited) {
            if (quota.available !== undefined)
                return qsTr("Storage: %1 used, %2 available (unlimited quota)")
                        .arg(formatSize(quota.used))
                        .arg(formatSize(quota.available))
            return qsTr("Storage: %1 used (unlimited quota)")
                    .arg(formatSize(quota.used))
        }
        return qsTr("Storage: %1 used / %2 total (%3 available)")
                .arg(formatSize(quota.used))
                .arg(formatSize(quota.total))
                .arg(formatSize(quota.available))
    }

    function syncStatusContext() {
        var lastSyncText = nextcloudClient.lastSync.length > 0
                ? qsTr("Last synced: %1").arg(
                      Qt.formatDateTime(new Date(nextcloudClient.lastSync),
                                        "yyyy-MM-dd hh:mm"))
                : qsTr("Not synced yet")
        return qsTr("Sync now") + "\n" + lastSyncText
    }

    Connections {
        target: nextcloudClient
        onListingRefreshRequested: nextcloudClient.refreshQuota()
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

    Column {
        id: statusMessages
        anchors.top: parent.top
        width: parent.width
        height: childrenRect.height

        Rectangle {
            objectName: "sessionNoticeBanner"
            width: parent.width
            height: visible ? sessionNoticeLabel.implicitHeight + 2 * Theme.paddingSmall : 0
            visible: nextcloudClient.sessionNotice.length > 0
            color: Theme.highlightBackgroundColor

            Label {
                id: sessionNoticeLabel
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * Theme.horizontalPageMargin
                anchors.verticalCenter: parent.verticalCenter
                wrapMode: Text.Wrap
                font.pixelSize: Theme.fontSizeExtraSmall
                text: nextcloudClient.sessionNotice
            }
        }

        Label {
            id: syncStatusLabel
            x: Theme.horizontalPageMargin
            width: parent.width - 2 * Theme.horizontalPageMargin
            height: visible ? implicitHeight : 0
            visible: nextcloudClient.syncStatus.length > 0
            wrapMode: Text.Wrap
            font.pixelSize: Theme.fontSizeExtraSmall
            color: Theme.secondaryColor
            text: nextcloudClient.syncStatus
        }

        Label {
            id: storageWarningLabel
            x: Theme.horizontalPageMargin
            width: parent.width - 2 * Theme.horizontalPageMargin
            height: visible ? implicitHeight : 0
            visible: nextcloudClient.secureStorageWarning.length > 0
            wrapMode: Text.Wrap
            font.pixelSize: Theme.fontSizeExtraSmall
            color: Theme.secondaryColor
            text: nextcloudClient.secureStorageWarning
        }

        Label {
            id: errorLabel
            x: Theme.horizontalPageMargin
            width: parent.width - 2 * Theme.horizontalPageMargin
            height: visible ? implicitHeight : 0
            visible: nextcloudClient.errorMessage.length > 0
            wrapMode: Text.Wrap
            font.pixelSize: Theme.fontSizeExtraSmall
            color: Theme.errorColor
            text: nextcloudClient.errorMessage
        }
    }

    AppBar {
        id: filesAppBar
        objectName: "filesAppBar"
        anchors.top: statusMessages.bottom
        width: parent.width
        headerText: page.activePath.length > 0 ? page.activePath : qsTr("Files")
        maximumHeaderWidth: Theme.dp(180)

        AppBarButton {
            id: storageAction
            objectName: "storageAction"
            preferredWidth: Theme.dp(80)
            context: page.storageQuotaText()
            Accessible.name: context

            readonly property var quota: nextcloudClient.storageQuota
            readonly property bool hasLimit: quota.used !== undefined
                                             && !quota.unlimited
                                             && quota.total !== undefined
                                             && Number(quota.total) > 0
            readonly property real fraction: hasLimit
                                             ? Math.max(0, Math.min(1, Number(quota.used) / Number(quota.total)))
                                             : 0

            Column {
                anchors.centerIn: parent
                width: Theme.dp(64)
                spacing: Theme.paddingSmall

                Label {
                    objectName: "storageUsageLabel"
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    font.pixelSize: Theme.fontSizeExtraSmall
                    text: storageAction.hasLimit ? Math.round(storageAction.fraction * 100) + "%"
                          : storageAction.quota.unlimited ? "∞" : "—"
                }

                Rectangle {
                    objectName: "storageProgressTrack"
                    width: parent.width
                    height: Theme.dp(4)
                    radius: height / 2
                    color: Theme.secondaryColor
                    visible: storageAction.hasLimit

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
            icon.source: "image://theme/icon-m-refresh"
            visible: !nextcloudClient.onlineReady
            enabled: !nextcloudClient.busy
            onClicked: nextcloudClient.retryConnection()
        }
        AppBarButton {
            objectName: "uploadAction"
            context: qsTr("Upload")
            icon.source: "image://theme/icon-m-upload"
            enabled: nextcloudClient.onlineReady && !nextcloudClient.fileOperationInProgress
            onClicked: pageStack.push(Qt.resolvedUrl("UploadPicker.qml"),
                                      { "uploadDestination": page.activePath })
        }
        AppBarButton {
            objectName: "syncNowAction"
            context: page.syncStatusContext()
            icon.source: "image://theme/icon-m-refresh"
            visible: nextcloudClient.onlineReady
            enabled: nextcloudClient.persistentFeaturesAvailable
                     && !nextcloudClient.syncing
                     && !nextcloudClient.backgroundSyncing
                     && !nextcloudClient.fileOperationInProgress
            onClicked: nextcloudClient.syncNow()
        }
        AppBarButton {
            objectName: "moreAction"
            context: qsTr("More")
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
