#pragma once

#include "omarchy_kit/agent_mesh/consent_store.hpp"
#include "omarchy_kit/core/fs_util.hpp"

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>

using AgentConsentRecord = OmarchyKit::AgentMesh::AgentConsentRecord;

class ConsentStore {
public:
    explicit ConsentStore(const QString &configDir)
        : m_store(configDir, QStringLiteral("omarchy-rocks")) {}

    QString filePath() const { return m_store.filePath(); }

    static bool validMode(const QString &mode) {
        return mode == QStringLiteral("observe") || mode == QStringLiteral("codrive") || mode == QStringLiteral("autopilot");
    }

    static AgentConsentRecord pending() {
        AgentConsentRecord record;
        record.defaultMode = QStringLiteral("observe");
        record.mcpServerName = QStringLiteral("omarchy-rocks");
        return record;
    }

    // Kit 0.4 allows omitted metadata and scope fields. Rocks requires explicit choices.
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
            || !doc.value("mcpRegistered").isBool() || doc.value("mcpServerName").toString().trimmed().isEmpty()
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
        record.mcpRegistered = record.scopeExternalMcpRegister && doc.value("mcpRegistered").toBool();
        record.updatedAt = stamp;
        return record;
    }

    std::optional<AgentConsentRecord> tryWrite(AgentConsentRecord record, QString *errorOut = nullptr) const {
        if (record.isGranted() && (!validMode(record.defaultMode)
            || !(record.scopeOsAgentAcp || record.scopeExternalMcpRegister
                 || record.scopeLiveTelemetrySpotlight || record.scopeSafeLocalWrites))) {
            if (errorOut)
                *errorOut = QStringLiteral("invalid_consent_grant");
            return std::nullopt;
        }
        record.mcpRegistered = record.isGranted() && record.scopeExternalMcpRegister && record.mcpRegistered;
        const auto written = m_store.tryWrite(record, errorOut);
        if (!written)
            return std::nullopt;
        const auto saved = read();
        if (written->isGranted() && saved.toVariantMap() != written->toVariantMap()) {
            if (errorOut)
                *errorOut = QStringLiteral("consent_restore_failed");
            return std::nullopt;
        }
        return saved;
    }

    AgentConsentRecord write(const AgentConsentRecord &record, bool *okOut = nullptr, QString *errorOut = nullptr) const {
        const auto saved = tryWrite(record, errorOut);
        if (okOut)
            *okOut = saved.has_value();
        return saved.value_or(pending());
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

    AgentConsentRecord setLocalOnly() const { return m_store.setLocalOnly(); }
    AgentConsentRecord revoke() const { return m_store.revoke(); }

private:
    OmarchyKit::AgentMesh::ConsentStore m_store;
};
