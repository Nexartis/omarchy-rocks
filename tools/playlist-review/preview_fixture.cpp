// SPDX-License-Identifier: MIT
// Exercise the actual Qt import/confirm path in a disposable profile without a desktop.
#include "backend.h"
#include "omarchy_kit/core/single_instance.hpp"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QTimer>
#include <QUrl>

#include <iostream>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    const QString root = QDir::currentPath();
    if (root != QDir::homePath() || !QFile::exists(root + "/test-only")
        || qEnvironmentVariable("XDG_CONFIG_HOME") != root + "/c")
        return 2;

    Backend backend(root + "/c/omarchy-rocks");
    OmarchyKit::Core::SingleInstance ipc(root + "/ipc");
    if (!ipc.listen())
        return 3;

    QObject::connect(&ipc, &OmarchyKit::Core::SingleInstance::commandReceived, &app, [&](const QString &msg) {
        if (!msg.startsWith("import:") || QUrl(msg.mid(7)).toLocalFile() != root + "/Temp #1 %.aimvc.json")
            return app.exit(4);
        const auto previous = backend.currentChannelId();
        backend.handleIpcCommand(msg);
        if (!backend.pendingImport().value("valid").toBool() || backend.smartChannelCount() != 0)
            return app.exit(5);
        // Simulate a second operator creating a different title with the same slug.
        const auto first = backend.createPlaylist("Temp clips!");
        const auto id = backend.confirmPendingImport(false);
        const auto *channel = backend.findSmartChannel(id);
        if (first != "smart-temp-clips" || id != "smart-temp-clips-2" || !channel
            || !backend.findSmartChannel(first) || backend.playbackRequested()
            || backend.currentChannelId() != previous)
            return app.exit(6);
        for (const auto &item : channel->items) {
            if (!ConnectorManager::isSafeLocalMediaUrl(item.sourceUri, root + "/Videos", true)
                || item.sourceUri != item.playableUrl)
                return app.exit(7);
        }
        std::cout << QJsonDocument(channel->toJson()).toJson(QJsonDocument::Compact).constData() << std::endl;
        app.exit(0);
    });
    QTimer::singleShot(5000, &app, [&] { app.exit(8); });
    std::cout << "ready" << std::endl;
    return app.exec();
}
