import QtQuick 2.0
import Sailfish.Silica 1.0
import Nemo.Notifications 1.0
import "StatusNotifications.js" as StatusNotifications

Item {
    id: root
    property string text: ""
    property string summary: ""
    property Item hostPage: null
    visible: false
    width: 0
    height: 0

    function show(message) {
        var body = (message || "").trim()
        if (!body.length || Qt.application.state !== Qt.ApplicationActive
                || (hostPage && hostPage.status !== PageStatus.Active)
                || !StatusNotifications.claim(body, Date.now()))
            return
        notification.body = body
        notification.previewBody = body
        notification.publish()
    }

    onTextChanged: publishTimer.restart()
    Component.onCompleted: if (text.length) publishTimer.restart()

    Timer {
        id: publishTimer
        interval: 100
        onTriggered: root.show(root.text)
    }

    Notification {
        id: notification
        appName: "AuroOo"
        appIcon: "ru.arpolend.AuroOo"
        summary: root.summary
        previewSummary: summary
    }
}
