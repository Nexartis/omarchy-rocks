#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QObject>
#include <QSet>
#include <QSocketNotifier>
#include <QString>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QVector>

#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "omarchy_kit/agent_mesh/acp_server.hpp"
#include "omarchy_kit/agent_mesh/action_gate.hpp"
#include "omarchy_kit/agent_mesh/agents_dir_projection.hpp"
#include "omarchy_kit/agent_mesh/mcp_server.hpp"
#include "omarchy_kit/agent_mesh/peer_admission_policy.hpp"
#include "omarchy_kit/agent_mesh/privacy_shield_lock.hpp"
#include "omarchy_kit/agent_mesh/runtime_grant_store.hpp"
#include "omarchy_kit/agent_mesh/sqlite_store.hpp"
#include "omarchy_kit/agent_mesh/taint_latch.hpp"
#include "omarchy_kit/core/health_v2.hpp"
#include "omarchy_kit/core/peer_provenance.hpp"
#include "omarchy_kit/core/unix_json_rpc_transport.hpp"
#include "omarchy_kit/crypto/device_identity.hpp"
#include "omarchy_kit/crypto/receipt_signer.hpp"
#include "platform/app_identity.h"

class AimvcTests;

namespace omarchy::daemon {

struct HerdrContext {
    bool active = false;
    QString paneId;
    QString socketPath;
    bool socketVerified = false;

    QJsonObject toJson() const;
    static HerdrContext detect();
};

struct PendingGateRecord {
    QString challengeId;
    QString toolName;
    QJsonObject arguments;
    QString summary;
    qint64 createdAtMs = 0;
    QString retryCaller;
    QString retrySession;
    qint64 expiresAtMs = 0;
};

struct PendingElicitationRecord {
    OmarchyKit::AgentMesh::McpElicitationSpec spec;
    QString callerId;
};

struct RocksDaemonOptions {
    QString runtimeDir;
    QString stateDir;
    QString dataDir;
    QString configDir;
    QString agentsDir;
    QString identityDir;
    QString meshSocketPath;
    QString lockDir;
    QString herdrSocketPath;
    QString activeContextId = QStringLiteral("personal");
    QString encryptionKeyHex;
    QStringList extraTrustedUiBinaries{
        QStringLiteral("omarchy-rocks"),
        QStringLiteral("aimvc"),
        QStringLiteral("aimvc-omarchy"),
    };
    bool enableMldsa65 = true;
    bool allowFallbackInTests = false;
    bool startLoopbackHttp = true;
    bool requireRuntimeGrant = false;
};

// Single-owner headless Omarchy Rocks daemon (`omarchy-rocks --daemon`).
// Pure QtCore/QtNetwork + OmarchyKit (zero QtGui/Wayland display required):
// - Enforces single-owner flock on daemon.lock + 0700 runtime dir + 0600 AF_UNIX sockets
// - Supports systemd PosixListenFds (LISTEN_FDNAMES=acp:mcp:control) & SIGKILL stale-socket recovery
// - Persists threads, mcp_tasks, runtime_grants, peer_admission_policies & oplog via SqliteStore
// - Hosts bidirectional AcpServer (acp.sock), dual-spec McpServer + RuntimeGrant attenuation (mcp.sock),
//   and PeerProvenance-gated control plane (control.sock)
// - Disables 127.0.0.1 loopback TCP by default unless OMARCHY_ROCKS_ENABLE_LOOPBACK_TCP=1
// - Projects static agents.d/bezz.json & RFC 8785 signed A2A agent card
class RocksDaemon : public QObject {
    Q_OBJECT

public:
    using DeferredToolExecutor = std::function<QJsonObject(const QString &toolName, const QJsonObject &args)>;
    using HerdrPeerVerifier = std::function<bool(
        const QString &herdrSockPath,
        qint64 pid,
        quint64 startTimeTicks,
        const QString &paneId,
        QString *errorOut
    )>;

    explicit RocksDaemon(QObject *parent = nullptr);
    ~RocksDaemon() override;

    bool start(const RocksDaemonOptions &options, QString *errorOut = nullptr);
    void stop();

    bool startLoopbackHttpIfOptedIn();
    void stopLoopbackHttp();
    bool isLoopbackHttpListening() const { return m_loopbackHttpServer && m_loopbackHttpServer->isListening(); }
    quint16 loopbackHttpPort() const { return m_loopbackHttpServer ? m_loopbackHttpServer->serverPort() : 0; }
    QString loopbackHttpOrigin() const;
    QString loopbackBearerToken() const { return m_loopbackToken; }

    bool isRunning() const { return m_running; }
    QString runtimeDir() const { return m_options.runtimeDir; }
    QString acpSocketPath() const { return m_acpSocketPath; }
    QString mcpSocketPath() const { return m_mcpSocketPath; }
    QString controlSocketPath() const { return m_controlSocketPath; }
    QString agentsManifestPath() const { return m_bezzManifestPath; }
    QString lockFilePath() const { return m_lockPath; }

    OmarchyKit::AgentMesh::SqliteStore &store() { return m_store; }
    OmarchyKit::AgentMesh::McpServer &mcpServer() { return *m_mcpServer; }
    OmarchyKit::AgentMesh::RuntimeGrantStore &grantStore() { return *m_grantStore; }
    OmarchyKit::AgentMesh::PeerAdmissionPolicyStore &admissionStore() { return *m_admissionStore; }
    OmarchyKit::AgentMesh::ActionGate &actionGate() { return *m_actionGate; }
    const OmarchyKit::Crypto::DeviceIdentity &deviceIdentity() const { return *m_deviceIdentity; }
    const OmarchyKit::Crypto::ReceiptSigner &receiptSigner() const { return *m_signer; }

    void setAcpPromptHandler(OmarchyKit::AgentMesh::AcpServer::PromptHandler handler);
    void setDeferredToolExecutor(DeferredToolExecutor executor);
    void setHerdrPeerVerifier(HerdrPeerVerifier verifier);

    bool writeBezzAgentManifest(QString *errorOut = nullptr);
    QJsonObject signedAgentCard() const;
    OmarchyKit::Core::HealthV2Report healthReport() const;

    QJsonObject dispatchMcpRpc(
        const QJsonObject &request,
        const OmarchyKit::Core::PeerProvenance &peer,
        const QString &protocolHeader = {},
        const QString &sessionHeader = {}
    );
    void dispatchMcpRpcAsync(
        const QJsonObject &request,
        const OmarchyKit::Core::PeerProvenance &peer,
        std::function<void(const QJsonObject &resp)> respond,
        std::function<void(const QString &method, const QJsonObject &params)> notify = {},
        const QString &protocolHeader = {},
        const QString &sessionHeader = {},
        const QString &connectionId = {},
        std::stop_token transportStopToken = {}
    );
    static OmarchyKit::Core::PeerProvenance makeLoopbackHttpPeer();
    QJsonObject dispatchControlRpc(
        const QString &method,
        const QJsonValue &params,
        const QJsonValue &id,
        const OmarchyKit::Core::PeerProvenance &peer
    );

    static bool isAllowedAcpPeer(const OmarchyKit::Core::PeerProvenance &peer);
    static bool isCapabilityPermittedByGrant(const QStringList &grantCaps, const QString &toolName,
                                             const HerdrContext &herdr = {});

signals:
    void pendingExceptionGatesChanged();
    void pendingElicitationsChanged();
    void shutdownRequested();

private:
    friend class ::AimvcTests;
    struct AcpPeerConn {
        QLocalSocket *socket = nullptr;
        OmarchyKit::Core::PeerProvenance provenance;
        QByteArray buffer;
        std::unique_ptr<OmarchyKit::AgentMesh::AcpServer> server;
    };

    bool acquireSingleOwnerLock(QString *errorOut);
    void releaseSingleOwnerLock();
    bool startAcpServer(int activatedFd, QString *errorOut);
    void onNewAcpConnection();
    void onAdoptedAcpAcceptReady();
    void attachAcpClientSocket(QLocalSocket *sock);
    void onAcpReadyRead(QLocalSocket *socket);
    void onAcpDisconnected(QLocalSocket *socket);
    void attachDefaultAcpHandler(OmarchyKit::AgentMesh::AcpServer *server, const OmarchyKit::Core::PeerProvenance &peer);

    void recordMcpSideEffects(const QString &toolName, const QJsonObject &args,
                              QJsonObject &rpcResponse, const QString &callerId, const QString &sessionId);
    void handleLoopbackHttpConnection(QTcpSocket *socket);
    void processLoopbackHttpRequest(QTcpSocket *socket, const QByteArray &rawRequest);
    static void sendLoopbackHttpJson(QTcpSocket *socket, int statusCode, const QByteArray &statusText,
                                     const QByteArray &body, const QByteArray &sessionHeader = {},
                                     const QByteArray &protocolVersionHeader = {},
                                     const QByteArray &extraHeaders = {});
    QJsonObject handleGrantsMint(const QJsonValue &id, const QJsonObject &params, const OmarchyKit::Core::PeerProvenance &peer);
    QJsonObject handleGrantsVerify(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleGrantsRevoke(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleGrantsList(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleGateList(const QJsonValue &id, const OmarchyKit::Core::PeerProvenance &peer);
    QJsonObject handleGateChallenge(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleGateResolve(const QJsonValue &id, const QJsonObject &params, const OmarchyKit::Core::PeerProvenance &peer);
    QJsonObject handlePolicyList(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handlePolicySet(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleThreadsList(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleThreadsUpsert(const QJsonValue &id, const QJsonObject &params);
    QJsonObject handleMeshStatus(const QJsonValue &id) const;
    QJsonObject handleElicitationList(const QJsonValue &id, const OmarchyKit::Core::PeerProvenance &peer) const;

    static QString deriveCallerId(const OmarchyKit::Core::PeerProvenance &peer, const QString &sessionId = {});
    static bool verifyPeerViaHerdrSocket(const QString &herdrSockPath, qint64 pid, quint64 startTimeTicks,
                                         const QString &paneId, QString *errorOut);

    AppIdentity m_identity;
    RocksDaemonOptions m_options;
    QString m_bootId;
    QString m_lockPath;
    int m_lockFd = -1;
    QString m_acpSocketPath;
    QString m_mcpSocketPath;
    QString m_controlSocketPath;
    QString m_bezzManifestPath;
    bool m_ownsAcpSocketFile = false;
    bool m_running = false;

    OmarchyKit::AgentMesh::SqliteStore m_store;
    std::unique_ptr<OmarchyKit::Crypto::DeviceIdentity> m_deviceIdentity;
    std::unique_ptr<OmarchyKit::Crypto::ReceiptSigner> m_signer;
    std::unique_ptr<OmarchyKit::AgentMesh::RuntimeGrantStore> m_grantStore;
    std::unique_ptr<OmarchyKit::AgentMesh::PeerAdmissionPolicyStore> m_admissionStore;
    std::unique_ptr<OmarchyKit::AgentMesh::ActionGate> m_actionGate;
    std::unique_ptr<OmarchyKit::AgentMesh::McpServer> m_mcpServer;
    std::unique_ptr<OmarchyKit::Core::UnixJsonRpcServer> m_mcpRpcServer;
    std::unique_ptr<OmarchyKit::Core::UnixJsonRpcServer> m_controlRpcServer;
    QTcpServer *m_loopbackHttpServer = nullptr;
    QString m_loopbackToken;
    QLocalServer *m_acpLocalServer = nullptr;
    int m_adoptedAcpFd = -1;
    std::unique_ptr<QSocketNotifier> m_adoptedAcpNotifier;
    std::unordered_map<QLocalSocket *, std::unique_ptr<AcpPeerConn>> m_acpClients;

    OmarchyKit::AgentMesh::AcpServer::PromptHandler m_acpPromptHandler;
    DeferredToolExecutor m_deferredToolExecutor;
    HerdrPeerVerifier m_herdrPeerVerifier;
    QHash<QString, PendingGateRecord> m_pendingGates;
    QHash<QString, PendingGateRecord> m_approvedMcpRetries;
    QHash<QString, PendingElicitationRecord> m_pendingElicitations;
    mutable std::mutex m_sessionOwnersMutex;
    QHash<QString, QString> m_mcpSessionOwners;
    QSet<QString> m_terminatedMcpSessions;
    QHash<QString, std::shared_ptr<OmarchyKit::AgentMesh::TaintLatch>> m_sessionTaintLatches;
    quint64 m_httpConnectionSeq = 0;
};

} // namespace omarchy::daemon
