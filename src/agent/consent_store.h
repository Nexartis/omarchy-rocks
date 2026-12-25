#pragma once

#include "omarchy_kit/agent_mesh/consent_store.hpp"
#include "omarchy_kit/core/fs_util.hpp"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>

using AgentConsentRecord = OmarchyKit::AgentMesh::AgentConsentRecord;

class ConsentStore : public OmarchyKit::AgentMesh::ConsentStore {
    using Store = OmarchyKit::AgentMesh::ConsentStore;

public:
    explicit ConsentStore(const QString &configDir)
        : OmarchyKit::AgentMesh::ConsentStore(configDir, QStringLiteral("omarchy-rocks")) {}

    static bool validMode(const QString &mode) {
        return mode == QStringLiteral("observe") || mode == QStringLiteral("codrive") || mode == QStringLiteral("autopilot");
    }

    static AgentConsentRecord pending() {
        AgentConsentRecord record;
        record.defaultMode = QStringLiteral("observe");
        record.mcpServerName = QStringLiteral("omarchy-rocks");
        return record;
    }

    // Kit v0.3 accepts partial records and defaults missing authority to Co-Drive.
    // Restore a grant only from a complete, private Kit v1 snapshot.
    AgentConsentRecord read() const {
        auto record = pending();
        const auto bytes = OmarchyKit::Core::FsUtil::readOwnedFileStrict(filePath(), true, 256 * 1024);
        if (!bytes)
            return record;
        const auto doc = QJsonDocument::fromJson(*bytes).object();
        const auto decision = doc.value("decision").toString();
        if (decision == QStringLiteral("revoked") || decision == QStringLiteral("local_only")) {
            record.decision = decision;
            return record;
        }
        const auto mode = doc.value("defaultMode").toString();
        const auto scopes = doc.value("scopes").toObject();
        const auto stamp = doc.value("updatedAt").toString();
        if (decision != QStringLiteral("granted") || doc.value("version") != QJsonValue(1) || !validMode(mode)
            || !QDateTime::fromString(stamp, Qt::ISODate).isValid()
            || !doc.value("preferredHarness").isString() || !doc.value("preferredModel").isString()
            || !doc.value("mcpRegistered").isBool() || doc.value("mcpServerName").toString().isEmpty()
            || !scopes.value("os_agent_acp").isBool() || !scopes.value("external_mcp_register").isBool()
            || !scopes.value("live_telemetry_spotlight").isBool() || !scopes.value("safe_local_writes").isBool())
            return record;
        record.scopeOsAgentAcp = scopes.value("os_agent_acp").toBool();
        record.scopeExternalMcpRegister = scopes.value("external_mcp_register").toBool();
        record.scopeLiveTelemetrySpotlight = scopes.value("live_telemetry_spotlight").toBool();
        record.scopeSafeLocalWrites = scopes.value("safe_local_writes").toBool();
        if (!record.scopeOsAgentAcp && !record.scopeExternalMcpRegister
            && !record.scopeLiveTelemetrySpotlight && !record.scopeSafeLocalWrites)
            return pending();
        record.decision = decision;
        record.defaultMode = mode;
        record.preferredHarness = doc.value("preferredHarness").toString();
        record.preferredModel = doc.value("preferredModel").toString();
        record.mcpServerName = doc.value("mcpServerName").toString();
        record.mcpRegistered = doc.value("mcpRegistered").toBool();
        record.updatedAt = stamp;
        return record;
    }

    AgentConsentRecord write(const AgentConsentRecord &record) const {
        // Kit returns the requested fields even on a failed save. Check the durable record.
        const auto expected = Store::write(record);
        const auto saved = read();
        return saved.toVariantMap() == expected.toVariantMap() ? saved : pending();
    }

    AgentConsentRecord grant(const QString &defaultMode, bool scopeAcp, bool scopeMcp, bool scopeTelemetry,
                             bool scopeSafeWrites, const QString &preferredHarness = {},
                             bool mcpRegistered = false, const QString &preferredModel = {},
                             const QString &mcpServerName = QStringLiteral("omarchy-rocks")) const {
        if (!validMode(defaultMode) || !(scopeAcp || scopeMcp || scopeTelemetry || scopeSafeWrites))
            return setLocalOnly();
        auto record = pending();
        record.decision = QStringLiteral("granted");
        record.defaultMode = defaultMode;
        record.scopeOsAgentAcp = scopeAcp;
        record.scopeExternalMcpRegister = scopeMcp;
        record.scopeLiveTelemetrySpotlight = scopeTelemetry;
        record.scopeSafeLocalWrites = scopeSafeWrites;
        record.preferredHarness = preferredHarness;
        record.preferredModel = preferredModel;
        record.mcpServerName = mcpServerName;
        record.mcpRegistered = scopeMcp && mcpRegistered;
        return write(record);
    }
};
