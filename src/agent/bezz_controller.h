#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QThread>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>
#include <memory>
#include <mutex>
#include <optional>

#include "agent/acp_client.h"
#include "agent/cli_agent_client.h"
#include "agent/consent_store.h"
#include "agent/mcp_loopback.h"
#include "agent/omarchy_host_probe.h"
#include "connectors/content_connector.h"
#include "omarchy_kit/agent_mesh/action_gate.hpp"
#include "omarchy_kit/agent_mesh/acp_server.hpp"
#include "omarchy_kit/agent_mesh/mcp_server.hpp"
#include "omarchy_kit/agent_mesh/runtime_grant_store.hpp"
#include "omarchy_kit/agent_mesh/sqlite_store.hpp"
#include "omarchy_kit/crypto/device_identity.hpp"
#include "omarchy_kit/crypto/receipt_signer.hpp"

class Backend;
class CastManager;
class LinkedPlaylistManager;
class LocalVaultManager;
class QQuickWindow;
class SkinManager;

namespace omarchy::daemon {
class RocksDaemon;
}

// Bezz — Native Omarchy Rocks AI Curator, Co-Drive Agent Controller,
// & OmarchyKit AgentMesh/Trust Inspector Seam.
class BezzController : public QObject {
    Q_OBJECT
    Q_PROPERTY(QVariantMap hostInfo READ hostInfo NOTIFY hostChanged)
    Q_PROPERTY(QVariantMap consent READ consent NOTIFY consentChanged)
    Q_PROPERTY(bool consentGranted READ consentGranted NOTIFY consentChanged)
    Q_PROPERTY(bool acpConnected READ acpConnected NOTIFY statusChanged)
    Q_PROPERTY(bool osAgentActive READ osAgentActive NOTIFY statusChanged)
    Q_PROPERTY(bool mcpRunning READ mcpRunning NOTIFY statusChanged)
    Q_PROPERTY(QString mcpOrigin READ mcpOrigin NOTIFY statusChanged)
    Q_PROPERTY(bool loopbackTcpEnabled READ loopbackTcpEnabled NOTIFY statusChanged)
    Q_PROPERTY(QString preferredHarness READ preferredHarness NOTIFY agentSelectionChanged)
    Q_PROPERTY(QString effectiveHarness READ effectiveHarness NOTIFY agentSelectionChanged)
    Q_PROPERTY(QString effectiveHarnessBadge READ effectiveHarnessBadge NOTIFY agentSelectionChanged)
    Q_PROPERTY(QVariantList availableHarnesses READ availableHarnesses NOTIFY hostChanged)
    Q_PROPERTY(QVariantList availableModels READ availableModels NOTIFY statusChanged)
    Q_PROPERTY(QString activeModelId READ activeModelId NOTIFY statusChanged)
    Q_PROPERTY(QString drivingMode READ drivingMode WRITE setDrivingMode NOTIFY modeChanged)
    Q_PROPERTY(bool wheelHeld READ wheelHeld NOTIFY modeChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY chatChanged)
    Q_PROPERTY(QString streamingText READ streamingText NOTIFY chatChanged)
    Q_PROPERTY(QString streamingRichText READ streamingRichText NOTIFY chatChanged)
    Q_PROPERTY(QString activeToolLabel READ activeToolLabel NOTIFY chatChanged)
    Q_PROPERTY(QVariantList chatEntries READ chatEntries NOTIFY chatChanged)
    Q_PROPERTY(bool youtubeEnabled READ youtubeEnabled WRITE setYoutubeEnabled NOTIFY connectorsChanged)
    Q_PROPERTY(bool peertubeEnabled READ peertubeEnabled WRITE setPeertubeEnabled NOTIFY connectorsChanged)
    Q_PROPERTY(bool archiveEnabled READ archiveEnabled WRITE setArchiveEnabled NOTIFY connectorsChanged)
    Q_PROPERTY(bool nasaEnabled READ nasaEnabled WRITE setNasaEnabled NOTIFY connectorsChanged)
    Q_PROPERTY(bool cccEnabled READ cccEnabled WRITE setCccEnabled NOTIFY connectorsChanged)
    Q_PROPERTY(bool iptvOrgEnabled READ iptvOrgEnabled WRITE setIptvOrgEnabled NOTIFY connectorsChanged)
    Q_PROPERTY(bool localMediaEnabled READ localMediaEnabled WRITE setLocalMediaEnabled NOTIFY connectorsChanged)

    // Daemon, Mesh, Privacy Shield, RuntimeGrants, Signed A2A Card, ActionGate & InlineElicitation
    Q_PROPERTY(bool daemonRunning READ daemonRunning NOTIFY trustStateChanged)
    Q_PROPERTY(bool daemonExternal READ daemonExternal NOTIFY trustStateChanged)
    Q_PROPERTY(QString daemonStatusText READ daemonStatusText NOTIFY trustStateChanged)
    Q_PROPERTY(QString acpSocketPath READ acpSocketPath NOTIFY trustStateChanged)
    Q_PROPERTY(QString mcpSocketPath READ mcpSocketPath NOTIFY trustStateChanged)
    Q_PROPERTY(QString controlSocketPath READ controlSocketPath NOTIFY trustStateChanged)
    Q_PROPERTY(bool meshConnected READ meshConnected NOTIFY trustStateChanged)
    Q_PROPERTY(QString meshSocketPath READ meshSocketPath NOTIFY trustStateChanged)
    Q_PROPERTY(QString activeDoorId READ activeDoorId NOTIFY trustStateChanged)
    Q_PROPERTY(bool privacyShieldActive READ privacyShieldActive NOTIFY privacyShieldActiveChanged)
    Q_PROPERTY(QString privacyEffectiveTier READ privacyEffectiveTier NOTIFY privacyShieldActiveChanged)
    Q_PROPERTY(QString privacyShieldReason READ privacyShieldReason NOTIFY privacyShieldActiveChanged)
    Q_PROPERTY(QString privacyShieldError READ privacyShieldError NOTIFY privacyShieldActiveChanged)
    Q_PROPERTY(QVariantList activeGrants READ activeGrants NOTIFY trustStateChanged)
    Q_PROPERTY(QVariantMap agentCardSummary READ agentCardSummary NOTIFY trustStateChanged)
    Q_PROPERTY(QString agentsManifestPath READ agentsManifestPath NOTIFY trustStateChanged)
    Q_PROPERTY(bool hasPendingExceptionGate READ hasPendingExceptionGate NOTIFY pendingExceptionGateChanged)
    Q_PROPERTY(QVariantMap pendingExceptionGate READ pendingExceptionGate NOTIFY pendingExceptionGateChanged)
    Q_PROPERTY(bool pendingExceptionGateBusy READ pendingExceptionGateBusy NOTIFY pendingExceptionGateChanged)
    Q_PROPERTY(bool hasPendingElicitation READ hasPendingElicitation NOTIFY pendingElicitationChanged)
    Q_PROPERTY(QVariantMap pendingElicitation READ pendingElicitation NOTIFY pendingElicitationChanged)
    Q_PROPERTY(bool pendingElicitationBusy READ pendingElicitationBusy NOTIFY pendingElicitationChanged)

public:
    explicit BezzController(Backend *backend, const QString &stateDir = {}, const QString &dataDir = {},
                            bool mockHost = false, bool startServer = true, const QString &omarchyDefaultsDir = {},
                            QObject *parent = nullptr);
    ~BezzController() override;

    void setCastManager(CastManager *castManager);
    void setVaultManager(LocalVaultManager *vaultManager);
    void setLinkedPlaylistManager(LinkedPlaylistManager *linkedPlaylistManager);
    void setSkinManager(SkinManager *skinManager);
    void setTrustedUiWindow(QQuickWindow *window, bool forceTrustedInTests = false);
    void setMeshSocketPath(const QString &socketPath);
    void setPrivacyLockDir(const QString &lockDir);
    void setAgentsDir(const QString &agentsDir);
    void setRuntimeDir(const QString &runtimeDir);

    // Attach all 38 bezz_* tools + deferred executor into an external/daemon McpServer or AcpServer.
    void registerToolsInto(OmarchyKit::AgentMesh::McpServer &server, OmarchyKit::AgentMesh::ActionGate *gate);
    OmarchyKit::AgentMesh::AcpServer::PromptHandler createAcpPromptHandler();
    QJsonObject executeDeferredGateTool(const QString &toolName, const QJsonObject &args);

    QVariantMap hostInfo() const { return m_hostInfo.toVariantMap(); }
    QVariantMap consent() const { return m_consent.toVariantMap(); }
    bool consentGranted() const { return m_consent.isGranted(); }
    bool acpConnected() const { return m_acp.isConnected(); }
    bool osAgentActive() const;
    bool mcpRunning() const;
    QString mcpOrigin() const;
    bool loopbackTcpEnabled() const;
    QString preferredHarness() const;
    QString effectiveHarness() const;
    QString effectiveHarnessBadge() const;
    QVariantList availableHarnesses() const;
    QVariantList availableModels() const;
    QString activeModelId() const;
    QString drivingMode() const { return m_drivingMode; }
    bool wheelHeld() const { return m_wheelHeld; }
    bool busy() const { return m_busy; }
    QString streamingText() const { return m_streamingText; }
    QString streamingRichText() const { return formatBezzRichText(m_streamingText); }
    QString activeToolLabel() const { return m_activeToolLabel; }
    QVariantList chatEntries() const { return m_chatEntries; }

    bool daemonRunning() const { return m_daemonRunning; }
    bool daemonExternal() const { return m_daemonExternal; }
    QString daemonStatusText() const { return m_daemonStatusText; }
    QString acpSocketPath() const { return m_acpSocketPath; }
    QString mcpSocketPath() const { return m_mcpSocketPath; }
    QString controlSocketPath() const { return m_controlSocketPath; }
    bool meshConnected() const { return m_meshConnected; }
    QString meshSocketPath() const { return m_meshSocketPath; }
    QString activeDoorId() const { return m_activeDoorId; }
    bool privacyShieldActive() const { return m_privacyShieldActive; }
    QString privacyEffectiveTier() const { return m_privacyEffectiveTier; }
    QString privacyShieldReason() const { return m_privacyShieldReason; }
    QString privacyShieldError() const { return m_privacyShieldError; }
    QVariantList activeGrants() const { return m_activeGrants; }
    QVariantMap agentCardSummary() const { return m_agentCardSummary; }
    QString agentsManifestPath() const { return m_agentsManifestPath; }
    bool hasPendingExceptionGate() const { return !m_pendingExceptionGate.value(QStringLiteral("challengeId")).toString().isEmpty(); }
    QVariantMap pendingExceptionGate() const { return m_pendingExceptionGate; }
    bool pendingExceptionGateBusy() const { return m_pendingExceptionGateBusy; }
    bool hasPendingElicitation() const { return !m_pendingElicitation.value(QStringLiteral("elicitationId")).toString().isEmpty(); }
    QVariantMap pendingElicitation() const { return m_pendingElicitation; }
    bool pendingElicitationBusy() const { return m_pendingElicitationBusy; }

    bool youtubeEnabled() const;
    bool peertubeEnabled() const;
    bool archiveEnabled() const;
    bool nasaEnabled() const;
    bool cccEnabled() const;
    bool iptvOrgEnabled() const;
    bool localMediaEnabled() const;
    void setYoutubeEnabled(bool on);
    void setPeertubeEnabled(bool on);
    void setArchiveEnabled(bool on);
    void setNasaEnabled(bool on);
    void setCccEnabled(bool on);
    void setIptvOrgEnabled(bool on);
    void setLocalMediaEnabled(bool on);

    void setDrivingMode(const QString &mode);

    Q_INVOKABLE void refreshHost();
    Q_INVOKABLE void ensureAgentReady();
    Q_INVOKABLE void setPreferredHarness(const QString &harnessId);
    Q_INVOKABLE void setPreferredModel(const QString &modelId);
    Q_INVOKABLE void grantOsAgent(const QString &defaultMode, bool scopeAcp, bool scopeMcp,
                                  bool scopeTelemetry, bool scopeSafeWrites,
                                  const QString &harnessChoice = {}, const QString &modelChoice = {});
    Q_INVOKABLE void setLocalOnly();
    Q_INVOKABLE void revokeOsAgent();
    Q_INVOKABLE void takeWheel();
    Q_INVOKABLE void resumeAgent();
    Q_INVOKABLE void clearChat();

    Q_INVOKABLE void sendMessage(const QString &text);
    Q_INVOKABLE void surpriseMe();
    Q_INVOKABLE void playCardItem(const QVariantMap &itemMap);
    Q_INVOKABLE QString saveSmartChannelFromCard(int chatSeq, const QString &title, const QString &query,
                                                 const QVariantList &items, bool tuneImmediately = true);
    Q_INVOKABLE void tuneChannelId(const QString &channelId);
    Q_INVOKABLE void removeSmartChannel(const QString &channelId);

    // Trust, Mesh, RuntimeGrant, ExceptionGate & InlineElicitation APIs
    Q_INVOKABLE void refreshTrustState();
    Q_INVOKABLE void enablePrivacyShield(const QString &tier = QStringLiteral("local_only"),
                                         const QString &reason = QString());
    Q_INVOKABLE void disablePrivacyShield();
    Q_INVOKABLE bool mintLocalRuntimeGrant(const QString &subjectId = QStringLiteral("mcp.sock"),
                                           const QString &capabilitiesCsv = QStringLiteral("mcp:read"),
                                           const QString &trustTier = QStringLiteral("T1"),
                                           const QString &missionId = QStringLiteral("bezz-session"));
    Q_INVOKABLE bool revokeRuntimeGrant(const QString &grantId,
                                        const QString &reason = QStringLiteral("operator_revoked"));
    Q_INVOKABLE QVariantMap pollMeshInbox();
    Q_INVOKABLE void pollMeshApprovals();
    Q_INVOKABLE bool sendMeshMessage(const QVariantMap &params);
    Q_INVOKABLE QVariantMap fetchSignedAgentCard();
    Q_INVOKABLE QVariantMap dropScreeningMarker(const QString &verdict = QStringLiteral("note"),
                                                const QString &category = QStringLiteral("general"),
                                                const QString &note = {},
                                                qint64 rangeEndMs = -1,
                                                const QString &targetStudioApp = {},
                                                const QString &cubicleThreadId = {},
                                                const QString &assetSha256 = {},
                                                qint64 timecodeMs = -1);
    Q_INVOKABLE QJsonObject handleA2aVaultIntent(const QJsonObject &intent, bool fromRemoteMesh = false);
    Q_INVOKABLE int processMeshVaultInbox();
    Q_INVOKABLE bool triggerExceptionGateForTool(const QString &toolName, const QVariantMap &args,
                                                 const QString &summary = {});
    // A true return accepts the UI submission. For a remote socket, busy/error
    // and pendingExceptionGateChanged report completion asynchronously.
    Q_INVOKABLE bool approveExceptionGate(const QString &proposalId, const QString &nonce,
                                          const QString &authMethod = QStringLiteral("trusted_ui"));
    Q_INVOKABLE bool denyExceptionGate(const QString &proposalId, const QString &nonce);
    Q_INVOKABLE void cancelExceptionGate(const QString &proposalId);
    Q_INVOKABLE void triggerInlineElicitation(const QString &mode, const QString &title,
                                              const QString &message, const QVariantMap &payload = {});
    Q_INVOKABLE bool respondElicitation(const QString &elicitationId, const QString &action,
                                        const QVariantMap &content = {});

    McpLoopbackServer &mcpServer() { return m_mcp; }
    OmarchyKit::AgentMesh::ActionGate *activeActionGate();
    OmarchyKit::AgentMesh::RuntimeGrantStore *activeGrantStore();
    const OmarchyKit::Crypto::ReceiptSigner *activeSigner() const;
    omarchy::daemon::RocksDaemon *embeddedDaemon() { return m_daemon.get(); }
    void registerTrustedDelegatorKey(const QString &did, const QString &ed25519PubkeyB64,
                                     const QByteArray &mlDsa65PubPem = {});

    void invokeMcpToolAsync(const QString &toolName, const QJsonObject &args,
                            McpLoopbackServer::ToolResponder respond);
    QJsonObject invokeMcpTool(const QString &toolName, const QJsonObject &args);
    static QJsonArray mcpToolSpecs();

    static QString deriveSmartChannelTitle(const QString &prompt);
    static QString formatBezzRichText(const QString &raw);
    static QString formatTotalDuration(const QList<MediaItem> &items);

signals:
    void hostChanged();
    void consentChanged();
    void statusChanged();
    void agentSelectionChanged();
    void modeChanged();
    void chatChanged();
    void connectorsChanged();
    void trustStateChanged();
    void privacyShieldActiveChanged();
    void pendingExceptionGateChanged();
    void pendingElicitationChanged();

private:
    OmarchyKit::Core::PeerProvenance selfTrustedUiProvenance() const;
    void initTrustAndDaemonSubsystem();
    void syncManifestAndCardSummary();
    void queueExceptionGateFromActionGate(const QString &challengeId, const QString &toolName, const QJsonObject &args);
    void connectSelectedTransport();
    bool refreshConsent();
    void resetActiveTurnState();
    void disconnectAgent(const AgentConsentRecord &record);
    void registerActiveDoorIfEligible();
    void unregisterActiveDoor();
    bool isDoorFocusedForPolling() const;
    void pollMeshApprovalsIfFocused();
    void presentMeshApprovals(const QJsonArray &approvals);
    bool resolvePendingGate(const QString &proposalId, const QString &nonce,
                            OmarchyKit::AgentMesh::GateResolutionAction action, const QString &authMethod);
    void configureDelegationVerifierOnMcpServer(OmarchyKit::AgentMesh::McpServer &server);
    OmarchyKit::Crypto::DelegationChainVerifier::KeyResolver buildDelegationKeyResolver() const;
    // Only daemon-delivered envelope metadata may supply sender assurance.
    QJsonObject dispatchVaultIntent(const QJsonObject &intent, bool fromRemoteMesh, const QJsonObject &envelope);
    QJsonObject verifyRemoteMeshAuthorityGrant(const QString &action, const QJsonObject &intent,
                                               const QJsonObject &envelope, bool *verifiedOut);
    bool acceptSavedGrant(const AgentConsentRecord &record);
    bool telemetryAllowed() const;
    void appendChat(const QString &sender, const QString &text, const QVariantMap &card = {});
    QVariantMap buildSmartChannelCard(const SmartChannel &sc, const QString &sourceNote = {}) const;
    void runLocalCurator(const QString &prompt);
    void dispatchOsAgentTurn(const QString &prompt);
    QString buildSystemContext() const;
    bool allowSafeWrite() const;
    bool isPrivacyShieldBlockingEgress() const;

    struct ProbeLifecycle {
        std::mutex mu;
        bool destroyed = false;
        BezzController *owner = nullptr;
    };

    AppIdentity m_identity;
    QPointer<Backend> m_backend;
    QPointer<CastManager> m_cast;
    QPointer<LocalVaultManager> m_vault;
    QPointer<LinkedPlaylistManager> m_linkedPlaylists;
    QPointer<SkinManager> m_skin;
    QPointer<QQuickWindow> m_trustedUiWindow;
    QMetaObject::Connection m_trustedWindowVisibleConn;
    QMetaObject::Connection m_trustedWindowActiveConn;
    bool m_forceTrustedUiInTests = false;
    QString m_stateDir;
    QString m_dataDir;
    QString m_runtimeDir;
    QString m_agentsDir;
    QString m_meshSocketPath;
    QString m_lockDir;
    bool m_mockHost = false;
    bool m_startServer = true;
    int m_hostGen = 0;
    bool m_agentRequested = false;
    quint64 m_consentGeneration = 0;
    std::shared_ptr<ProbeLifecycle> m_probeLifecycle;
    QPointer<QThread> m_probeThread;
    OmarchyHostInfo m_hostInfo;
    OmarchyAgentWatcher m_osAgentWatcher;
    ConsentStore m_consentStore;
    AgentConsentRecord m_consent;

    // Local/in-process fallback trust stores (used when external/embedded daemon isn't running)
    OmarchyKit::AgentMesh::SqliteStore m_localStore;
    std::unique_ptr<OmarchyKit::Crypto::DeviceIdentity> m_localIdentity;
    std::unique_ptr<OmarchyKit::Crypto::ReceiptSigner> m_localSigner;
    std::unique_ptr<OmarchyKit::AgentMesh::RuntimeGrantStore> m_localGrantStore;
    std::unique_ptr<OmarchyKit::AgentMesh::ActionGate> m_localActionGate;
    std::unique_ptr<omarchy::daemon::RocksDaemon> m_daemon;
    // --daemon hosts Bezz without giving it ownership. An expired binding
    // must never fall back to the UI's unrelated local trust database.
    std::optional<QPointer<omarchy::daemon::RocksDaemon>> m_standaloneDaemon;

    McpLoopbackServer m_mcp;
    AcpClient m_acp;
    HeadlessCliClient m_cli;
    QTimer m_meshPollTimer;

    bool m_daemonRunning = false;
    bool m_daemonExternal = false;
    bool m_externalLoopbackRunning = false;
    QString m_externalLoopbackOrigin;
    QString m_daemonStatusText;
    QString m_acpSocketPath;
    QString m_mcpSocketPath;
    QString m_controlSocketPath;
    bool m_meshConnected = false;
    QString m_activeDoorId;
    QString m_activeDoorMeshSocket;
    qint64 m_lastDoorHeartbeatMs = 0;
    QHash<QString, OmarchyKit::Crypto::PinnedSignerKey> m_trustedDelegatorKeys;
    bool m_privacyShieldActive = false;
    QString m_privacyEffectiveTier = QStringLiteral("standard");
    QString m_privacyShieldReason = QStringLiteral("clear");
    QString m_privacyShieldError;
    QVariantList m_activeGrants;
    QVariantMap m_agentCardSummary;
    QString m_agentsManifestPath;

    struct DeferredGateProposal {
        QString toolName;
        QJsonObject args;
    };
    QHash<QString, DeferredGateProposal> m_localDeferredGates;
    QVariantMap m_pendingExceptionGate;
    bool m_pendingExceptionGateBusy = false;
    bool m_approvalPollBusy = false;
    quint64 m_approvalGeneration = 0;
    QVariantMap m_pendingElicitation;
    bool m_pendingElicitationBusy = false;

    QString m_drivingMode = QStringLiteral("observe");
    bool m_wheelHeld = false;
    bool m_agentActedRecently = false;
    bool m_busy = false;
    bool m_acpTurnActive = false;
    quint64 m_turnGeneration = 0;
    QString m_cliPrompt;
    QString m_streamingText;
    QString m_activeToolLabel;
    QVariantMap m_turnPendingCard;
    QVariantList m_chatEntries;
    int m_nextChatSeq = 1;
    int m_surpriseIndex = 0;
};
