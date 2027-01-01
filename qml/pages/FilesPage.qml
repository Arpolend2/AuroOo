import QtQuick 2.0
import QtGraphicalEffects 1.0
import Sailfish.Silica 1.0
import Aurora.Controls 1.0

// SplitView layout adapted from Open Mobile Platform's UI Component Gallery.
// Copyright 2023-2024 Open Mobile Platform LLC; see LICENSES/UIComponentGallery-BSD-3-Clause.txt.
Page {
    id: page
    objectName: "filesPage"

    allowedOrientations: Orientation.All
    backNavigation: splitView.count === 0
    property string activePath: ""
    property var navigationHistory: [""]
    property int historyIndex: 0
    property bool updatingNavigation: false
    property var reviewPane: null
    readonly property bool restoringConnection: !nextcloudClient.onlineReady && nextcloudClient.busy
    readonly property bool showAppBarLabels: filesAppBar.width >= appBarMeasurements.requiredWidth
    readonly property string syncIndicatorState: {
        if (!nextcloudClient.onlineReady && nextcloudClient.busy)
            return "working"
        if (!nextcloudClient.onlineReady || !nextcloudClient.serverConnected
                || !nextcloudClient.persistentFeaturesAvailable
                || nextcloudClient.offlineSyncFailed
                || nextcloudClient.sharedSyncError.length
                || nextcloudClient.errorMessage.length)
            return "error"
        if (nextcloudClient.syncing || nextcloudClient.backgroundSyncing
                || nextcloudClient.sharedScanBusy)
            return "working"
        if (nextcloudClient.sharedReviewRequired || nextcloudClient.sharedSyncChanges.length)
            return "review"
        if (!nextcloudClient.offlineListSynced)
            return "pending"
        return "ready"
    }
    readonly property color syncIndicatorColor: syncIndicatorState === "ready" ? "#35c759"
                                               : syncIndicatorState === "error" ? "#ff453a"
                                               : "#ffcc00"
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
            splitView.push(browserPanel, { path: paths[j] }, 6, SplitView.Immediate)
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

    Connections {
        target: nextcloudClient
        onListingRefreshRequested: nextcloudClient.refreshQuota()
        onSharedReviewReady: {
            if (!page.reviewPane) {
                var previous = splitView.get(splitView.count - 1)
                if (previous && previous.path !== undefined)
                    previous.SplitView.setColumnSpan(8)
                page.reviewPane = splitView.push(reviewPanel, { returnPage: previous },
                                                 4, SplitView.Animated)
            }
        }
        onSyncStatusNotificationRequested: syncNotification.show(message)
        onNoticeNotificationRequested: noticeNotification.show(message)
    }

    StatusNotification {
        id: syncNotification
        objectName: "syncStatusNotification"
        hostPage: page
        summary: qsTr("Synchronization")
    }
    StatusNotification {
        id: noticeNotification
        hostPage: page
        summary: qsTr("Warning")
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

    Item {
        objectName: "appBarBackgroundPattern"
        // AppBar's content is a Row inside the clipped panel; keep the pattern behind that Row.
        parent: storageAction.parent ? storageAction.parent.parent : null
        width: parent ? parent.width : 0
        height: parent ? parent.height : 0
        z: -1
        clip: true

        Image {
            objectName: "cloudTile"
            source: Qt.resolvedUrl("../icons/appbar-pattern.png")
            fillMode: Image.Tile
            transformOrigin: Item.TopLeft
            scale: implicitHeight > 0 ? 2 * parent.height / implicitHeight : 1
            y: -parent.height / 2
            width: scale > 0 ? parent.width / scale : 0
            height: implicitHeight
        }
    }

    Item {
        id: appBarMeasurements
        visible: false
        readonly property real requiredWidth:
            Math.max(Theme.dp(160), storageMeasure.implicitWidth + Theme.dp(18)
                     + 3 * Theme.paddingSmall)
            + Theme.dp(72) + uploadMeasure.implicitWidth + Theme.horizontalPageMargin / 2
            + Theme.dp(72) + connectionMeasure.implicitWidth + Theme.horizontalPageMargin / 2
            + Theme.dp(72) + profileMeasure.implicitWidth + Theme.horizontalPageMargin / 2
            + 2 * Theme.horizontalPageMargin
        Label {
            id: storageMeasure
            font.pixelSize: Theme.fontSizeExtraSmall
            text: page.storageUsageLabelText()
        }
        Label {
            id: uploadMeasure
            font.pixelSize: Theme.fontSizeSmall
            text: qsTr("Upload")
        }
        Label {
            id: connectionMeasure
            font.pixelSize: Theme.fontSizeSmall
            text: nextcloudClient.onlineReady || page.restoringConnection
                  ? qsTr("Sync now") : qsTr("Retry")
        }
        Label {
            id: profileMeasure
            font.pixelSize: Theme.fontSizeSmall
            text: profileAction.displayName
        }
    }

    AppBar {
        id: filesAppBar
        objectName: "filesAppBar"
        anchors.top: parent.top
        z: 1
        width: !page.reviewPane ? page.width
               : splitView.multiPanel ? Math.max(0, page.width - page.reviewPane.width) : 0
        visible: width > 0

        AppBarButton {
            id: storageAction
            objectName: "storageAction"
            preferredWidth: page.showAppBarLabels
                            ? Math.max(Theme.dp(160), storageUsageLabel.implicitWidth
                                       + storageDiskIcon.width + Theme.paddingSmall
                                       + 2 * Theme.paddingSmall)
                            : Math.max(Theme.dp(80), storageUsageLabel.implicitWidth
                                       + storageDiskIcon.width + 3 * Theme.paddingSmall)
            context: page.showAppBarLabels ? "" : page.storageUsageContextText()
            Accessible.name: page.storageUsageContextText()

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
                width: Math.max(0, parent.width - 2 * Theme.paddingSmall)
                spacing: Theme.paddingSmall

                Row {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: parent.width
                    spacing: Theme.paddingSmall

                    Item {
                        id: storageDiskIcon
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
            id: reconnectAction
            objectName: "reconnectAction"
            context: page.showAppBarLabels ? "" : qsTr("Retry connection")
            Accessible.name: qsTr("Retry connection")
            text: page.showAppBarLabels ? qsTr("Retry") : ""
            icon.source: "image://theme/icon-m-refresh"
            visible: !nextcloudClient.onlineReady && !page.restoringConnection
            enabled: !nextcloudClient.busy
            onClicked: nextcloudClient.retryConnection()

            Rectangle {
                objectName: "reconnectStatusIndicator"
                parent: reconnectAction.icon
                anchors.right: parent.right
                anchors.top: parent.top
                width: Theme.dp(12)
                height: width
                radius: width / 2
                color: page.syncIndicatorColor
                border.width: 0
            }
        }
        AppBarButton {
            id: uploadAction
            objectName: "uploadAction"
            context: page.showAppBarLabels ? "" : qsTr("Upload")
            Accessible.name: qsTr("Upload")
            text: page.showAppBarLabels ? qsTr("Upload") : ""
            icon.source: "image://theme/icon-m-upload"
            enabled: nextcloudClient.onlineReady && !nextcloudClient.fileOperationInProgress
            onClicked: pageStack.push(Qt.resolvedUrl("UploadPicker.qml"),
                                      { "uploadDestination": page.activePath })
        }
        AppBarButton {
            id: syncNowAction
            objectName: "syncNowAction"
            context: page.showAppBarLabels ? "" : qsTr("Sync now")
            Accessible.name: qsTr("Sync now")
            text: page.showAppBarLabels ? qsTr("Sync now") : ""
            icon.source: "image://theme/icon-m-refresh"
            visible: nextcloudClient.onlineReady || page.restoringConnection
            enabled: nextcloudClient.onlineReady && nextcloudClient.persistentFeaturesAvailable
                     && !nextcloudClient.syncing
                     && !nextcloudClient.backgroundSyncing
                     && !nextcloudClient.fileOperationInProgress
                     && !nextcloudClient.sharedScanBusy
            onClicked: nextcloudClient.previewSharedSync()

            Rectangle {
                objectName: "syncStatusIndicator"
                parent: syncNowAction.icon
                anchors.right: parent.right
                anchors.top: parent.top
                width: Theme.dp(12)
                height: width
                radius: width / 2
                color: page.syncIndicatorColor
                border.width: 0
            }
        }
        AppBarButton {
            id: profileAction
            objectName: "profileAction"
            readonly property string displayName: nextcloudClient.profileDisplayName || qsTr("Account")
            preferredWidth: page.showAppBarLabels
                            ? Math.max(Theme.dp(72),
                                       Math.min(Theme.dp(72) + profileLabel.implicitWidth
                                                + Theme.horizontalPageMargin / 2,
                                                parent ? parent.width - storageAction.width
                                                         - uploadAction.width
                                                         - (syncNowAction.visible ? syncNowAction.width
                                                                                  : reconnectAction.width)
                                                       : Theme.dp(72)))
                            : Theme.dp(72)
            context: page.showAppBarLabels ? "" : displayName
            Accessible.name: displayName
            onClicked: profilePopup.open()

            Row {
                anchors.fill: parent

                Item {
                    width: Theme.dp(72)
                    height: parent.height

                    Icon {
                        anchors.centerIn: parent
                        source: "image://theme/icon-m-contact"
                        visible: avatarImage.status !== Image.Ready
                    }

                    Image {
                        id: avatarImage
                        objectName: "profileAvatar"
                        anchors.centerIn: parent
                        width: Theme.iconSizeSmallPlus
                        height: width
                        source: nextcloudClient.profileAvatarUrl
                        sourceSize: Qt.size(width, height)
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: false
                        visible: false
                    }

                    OpacityMask {
                        anchors.fill: avatarImage
                        visible: avatarImage.status === Image.Ready
                        source: avatarImage
                        maskSource: Rectangle {
                            width: avatarImage.width
                            height: avatarImage.height
                            radius: width / 2
                            visible: false
                        }
                    }
                }

                Label {
                    id: profileLabel
                    objectName: "profileLabel"
                    anchors.verticalCenter: parent.verticalCenter
                    visible: page.showAppBarLabels
                    width: Math.max(0, parent.width - Theme.dp(72) - Theme.horizontalPageMargin / 2)
                    text: profileAction.displayName
                    font.pixelSize: Theme.fontSizeSmall
                    elide: Text.ElideRight
                }
            }

            PopupMenu {
                id: profilePopup
                objectName: "profilePopup"
                preferredWidth: Math.min(page.width - 2 * Theme.horizontalPageMargin, Theme.dp(420))
                headerBackground: PopupMenuHeader.SolidBackground
                headerText: profileAction.displayName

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
        anchors.fill: parent

        readonly property bool multiPanel:
            (page.orientation & Orientation.LandscapeMask) !== 0

        function updateDisplayMode() {
            setMinActiveItems(1, SplitView.Immediate)
            setMaxActiveItems(multiPanel ? 2 : 1, SplitView.Immediate)
        }

        onCountChanged: {
            updateDisplayMode()
            if (count > 0 && get(count - 1).path !== undefined)
                get(count - 1).SplitView.setColumnSpan(6)
            if (count > 0 && !page.updatingNavigation && get(count - 1).path !== undefined) {
                page.activePath = get(count - 1).path
                page.recordVisit(page.activePath)
            }
        }
        onMultiPanelChanged: updateDisplayMode()
        Component.onCompleted: {
            updateDisplayMode()
            push(browserPanel, { path: "" }, 6, SplitView.Immediate)
        }

        Component {
            id: reviewPanel
            PageStack {
                id: reviewStack
                objectName: "syncReviewPane"
                property var returnPage
                clip: true
                forwardNavigation: false
                Component.onCompleted: push(reviewDialog, {}, PageStackAction.Immediate)
                Component.onDestruction: {
                    if (returnPage && returnPage.path !== undefined
                            && (!page.reviewPane || page.reviewPane === reviewStack
                                || page.reviewPane.returnPage !== returnPage))
                        returnPage.SplitView.setColumnSpan(6)
                    if (page.reviewPane === reviewStack) {
                        page.reviewPane = null
                        nextcloudClient.cancelSharedReview()
                    }
                }
                Component {
                    id: reviewDialog
                    SyncReviewPage {
                        readonly property var pageStack: reviewStack
                        attachedToClient: true
                        changes: nextcloudClient.sharedSyncChanges
                        onCloseRequested: {
                            page.reviewPane = null
                            splitView.pop(reviewStack.returnPage, SplitView.Animated)
                        }
                    }
                }
            }
        }

        Component {
            id: browserPanel

            FileBrowserPanel {
                id: browserFolderPanel
                topInset: filesAppBar.height
                openChildPath: {
                    if (!splitView.multiPanel)
                        return ""
                    for (var i = 0; i + 1 < splitView.count; ++i) {
                        if (splitView.get(i) === browserFolderPanel
                                && splitView.get(i + 1).path !== undefined)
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
                                   6,
                                   SplitView.Animated)
                    page.activePath = folderPath
                    page.updatingNavigation = false
                    page.recordVisit(folderPath)
                }
            }
        }
    }
}
