#pragma once

#include <QString>
#include <QStringList>

#include "omarchy_kit/core/app_identity.hpp"

// Shared application identity passed to reusable `omarchy_platform` and
// `omarchy_agent_os` modules so future Omarchy desktop apps can adopt them
// verbatim without renaming internal strings.
struct AppIdentity {
    QString appId = QStringLiteral("omarchy-rocks");
    QString displayName = QStringLiteral("Omarchy Rocks");
    QString version = QStringLiteral("2.4.1");
    QString configFolder = QStringLiteral("omarchy-rocks");
    QString mcpServerName = QStringLiteral("omarchy-rocks");
    QString toolPrefix = QStringLiteral("bezz_");
    QString ipcServerName = QStringLiteral("omarchy-rocks-ipc");
    QString envPrefix = QStringLiteral("OMARCHY_ROCKS_");
    QStringList legacyEnvPrefixes = {QStringLiteral("AIMVC_"), QStringLiteral("OMARCHYTV_")};
    QString envTokenVar = QStringLiteral("OMARCHY_ROCKS_AGENT_OS_TOKEN");
    QString envLiveUrlVar = QStringLiteral("OMARCHY_ROCKS_LIVE_URL");
    QString envMockVar = QStringLiteral("OMARCHY_ROCKS_MOCK_OMARCHY");
    QStringList legacyAppIds = {QStringLiteral("aimvc")};

    OmarchyKit::Core::AppIdentity toKitIdentity() const {
        OmarchyKit::Core::AppIdentity kit;
        kit.appId = appId;
        kit.displayName = displayName;
        kit.version = version;
        kit.configFolder = configFolder;
        kit.dataFolder = appId;
        kit.stateFolder = appId;
        kit.ipcServerName = ipcServerName;
        QString cleanPrefix = envPrefix;
        while (cleanPrefix.endsWith(QLatin1Char('_')))
            cleanPrefix.chop(1);
        kit.envPrefix = cleanPrefix;
        return kit;
    }

    // Reads `<envPrefix><suffix>`, falling back to each `<legacyEnvPrefixes[i]><suffix>`
    // and any explicit `extraLegacyVars` in priority order.
    QString readEnv(const QString &suffix, const QStringList &extraLegacyVars = {}) const {
        auto lookup = [](const QString &varName) -> QString {
            if (varName.isEmpty())
                return {};
            return qEnvironmentVariable(varName.toUtf8().constData()).trimmed();
        };
        if (!envPrefix.isEmpty()) {
            const QString val = lookup(envPrefix + suffix);
            if (!val.isEmpty())
                return val;
        }
        for (const QString &legacyPrefix : legacyEnvPrefixes) {
            const QString val = lookup(legacyPrefix + suffix);
            if (!val.isEmpty())
                return val;
        }
        for (const QString &extraVar : extraLegacyVars) {
            const QString val = lookup(extraVar);
            if (!val.isEmpty())
                return val;
        }
        return {};
    }

    // Reads a primary full env var name, falling back to legacy prefixes when
    // `primaryVar` starts with `envPrefix`.
    QString readEnvVar(const QString &primaryVar, const QStringList &extraLegacyVars = {}) const {
        if (!primaryVar.isEmpty()) {
            const QString direct = qEnvironmentVariable(primaryVar.toUtf8().constData()).trimmed();
            if (!direct.isEmpty())
                return direct;
            if (!envPrefix.isEmpty() && primaryVar.startsWith(envPrefix))
                return readEnv(primaryVar.mid(envPrefix.size()), extraLegacyVars);
        }
        for (const QString &extraVar : extraLegacyVars) {
            const QString val = qEnvironmentVariable(extraVar.toUtf8().constData()).trimmed();
            if (!val.isEmpty())
                return val;
        }
        return {};
    }
};
