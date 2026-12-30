#include <auroraapp.h>
#include <RuntimeManager/RuntimeDispatcher>
#include <QtQuick>
#include <QTimer>
#include <QTranslator>
#include <QLocale>

#include "nextcloudclient.h"

int main(int argc, char *argv[])
{
    QScopedPointer<QGuiApplication> application(
        Aurora::Application::application(argc, argv));
    application->setOrganizationName(QStringLiteral("ru.arpolend"));
    application->setApplicationName(QStringLiteral("AuroOo"));
    application->setApplicationVersion(QStringLiteral(APP_VERSION));
    QTranslator translator;
    if (translator.load(QLocale(), QStringLiteral("nextaurocloud"),
                        QStringLiteral("_"), Aurora::Application::pathTo(
                            QStringLiteral("translations")).toLocalFile()))
        application->installTranslator(&translator);

    QScopedPointer<QQuickView> view;
    QScopedPointer<NextcloudClient> nextcloudClient;
    RuntimeManager::RuntimeDispatcher *dispatcher =
        RuntimeManager::RuntimeDispatcher::instance();

    dispatcher->onTaskStarted(QStringLiteral("NextcloudSync"),
                              [&application, &nextcloudClient](const QString &) {
        nextcloudClient.reset(new NextcloudClient);
        QObject::connect(nextcloudClient.data(), &NextcloudClient::syncFinished,
                         application.data(), [&application](bool) {
            QTimer::singleShot(0, application.data(), &QCoreApplication::quit);
        });
        nextcloudClient->runBackgroundSync();
    });

    dispatcher->onApplicationStarted(
        [&application, &view, &nextcloudClient, dispatcher]() {
        nextcloudClient.reset(new NextcloudClient);
        dispatcher->registerIntent(QStringLiteral("OpenURI"),
            [&nextcloudClient](const QJsonObject &params,
                               const RuntimeManager::RuntimeDispatcher::HandlerCb &reply) {
            if (nextcloudClient)
                nextcloudClient->requestOpenUri(QUrl(params.value(QStringLiteral("uri")).toString(),
                                                       QUrl::StrictMode));
            reply(QJsonObject());
        });
        const RuntimeManager::Error serviceError = dispatcher->startService();
        if (serviceError)
            nextcloudClient->reportIntentServiceError(serviceError.message());
        nextcloudClient->resumeLogin();
        view.reset(Aurora::Application::createView());
        view->rootContext()->setContextProperty(
            QStringLiteral("nextcloudClient"), nextcloudClient.data());
        view->setSource(Aurora::Application::pathTo(
            QStringLiteral("qml/NextcloudFiles.qml")));
        view->show();
        const QStringList arguments = QCoreApplication::arguments();
        if (arguments.size() > 1) {
            const QString argument = arguments.at(1);
            nextcloudClient->requestOpenUri(QDir::isAbsolutePath(argument)
                                             ? QUrl::fromLocalFile(argument)
                                             : QUrl(argument, QUrl::StrictMode));
        }
    });

    return application->exec();
}
